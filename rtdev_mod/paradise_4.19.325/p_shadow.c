// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — shadow page / hook engine (4.19.325 ARM64)
 *
 * Copies a page of the target process into a private shadow page so that
 * instructions can be patched (software breakpoint / hook) without touching
 * the original page.  Lifecycle hooks (fork, exit_mmap, mmput, mmu notifier)
 * keep the shadow table consistent.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/kprobes.h>
#include <linux/mmu_notifier.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>

#include "p_drv.h"

/* ARM64 instruction encodings used by the emulator */
#define P_INS_BR_OPC		0x14000000u
#define P_INS_BR_MASK		0xfc000000u
#define P_INS_BL_OPC		0x94000000u
#define P_INS_BR_MASK2		0xfc000000u
#define P_INS_B_OPC		0x14000000u
#define P_INS_BL_OPC2		0x94000000u
#define P_INS_B_COND_MASK	0xff000010u
#define P_INS_B_COND_VAL	0x54000000u
#define P_INS_CBZ_MASK		0x7e000000u
#define P_INS_CBZ_VAL		0x34000000u
#define P_INS_TBZ_MASK		0x7e000000u
#define P_INS_TBZ_VAL		0x36000000u
#define P_INS_ADR_MASK		0x9f000000u
#define P_INS_ADR_VAL		0x10000000u
#define P_INS_ADRP_VAL		0x90000000u
#define P_INS_NOP		0xd503201f

#define P_SHADOW_MAX		64

struct p_shadow_entry {
	bool used;
	struct mm_struct *mm;
	unsigned long addr;
	struct page *orig;
	struct page *shadow;
	u32 orig_insn;
};

static DEFINE_SPINLOCK(p_shadow_lock);
static atomic_t p_shadow_count = ATOMIC_INIT(0);
static struct p_shadow_entry p_shadow_tbl[P_SHADOW_MAX];

#ifdef CONFIG_MMU_NOTIFIER
static struct mmu_notifier p_shadow_mn;
static struct mmu_notifier_ops p_shadow_mn_ops;
static bool p_shadow_mn_ready;
static void *p_mmu_notifier_register_fn;
static void *p_mmu_notifier_unregister_fn;

typedef int (*p_mmn_reg_t)(struct mmu_notifier *, struct mm_struct *);
typedef void (*p_mmn_unreg_t)(struct mmu_notifier *);
#endif

/* ------------------------------------------------------------------ */
/* tiny A64 instruction emulator (the instructions that are patched)   */
/* ------------------------------------------------------------------ */
int p_emulate_inst(u32 insn, struct pt_regs *regs)
{
	s64 imm;

	/* NOP */
	if (insn == P_INS_NOP)
		return 0;

	/* B / BL: 001010 imm26  000101 imm26 */
	if ((insn & 0x7c000000u) == P_INS_BR_OPC) {
		imm = (s32)(insn << 6) >> 4;   /* sign extend 26-bit */
		if (insn & 0x80000000u)        /* BL: 0x94... */
			regs->regs[30] = regs->pc + 4;
		regs->pc = regs->pc + (imm << 2);
		/* caller sees pc already moved: account for caller's +4 */
		regs->pc -= 4;
		return 1;
	}

	/* B.cond */
	if ((insn & 0xff000010u) == 0x54000000u) {
		s32 off = (s32)((insn & 0x00ffffe0u) << 8) >> 13;
		/* evaluate condition (mirrors A64 cond field) */
		u32 cond = insn & 0xf;
		u32 n = (regs->pstate >> 31) & 1;
		u32 z = (regs->pstate >> 30) & 1;
		u32 c = (regs->pstate >> 29) & 1;
		u32 v = (regs->pstate >> 28) & 1;
		u32 nzcv = (n << 3) | (z << 2) | (c << 1) | v;
		bool take = false;

		switch (cond >> 1) {
		case 0: take = (z == 1); break;
		case 1: take = (c == 1); break;
		case 2: take = (n == 1); break;
		case 3: take = (v == 1); break;
		case 4: take = (c == 1 && z == 0); break;
		case 5: take = (n == v); break;
		case 6: take = (z == 0 && n == v); break;
		case 7: take = true; break;
		}
		if (cond & 1)
			take = !take;
		(void)nzcv;
		if (take)
			regs->pc = regs->pc + ((s64)off);
		return 1;
	}

	/* CBZ / CBNZ */
	if ((insn & 0x7e000000u) == P_INS_CBZ_VAL) {
		u32 rt = insn & 0x1f;
		u32 sf = (insn >> 31) & 1;
		u64 val = regs->regs[rt];
		s64 off = (s32)((insn & 0x00ffffe0u) << 8) >> 13;
		bool nz = (insn >> 24) & 1;

		if (sf)
			val &= ~0ull;
		if (nz)
			val = ~val;
		if ((sf ? val : (val & 0xffffffffu)) == 0)
			regs->pc = regs->pc + off;
		return 1;
	}

	if ((insn & 0x7e000000u) == P_INS_TBZ_VAL) {
		u32 rt = insn & 0x1f;
		u32 bit = ((insn >> 31) & 1) << 5 | ((insn >> 19) & 0x1f);
		u64 val = regs->regs[rt];
		s64 off = (s32)((insn & 0x00ffffe0u) << 8) >> 13;
		bool nz = (insn >> 24) & 1;
		bool set = (val >> bit) & 1;

		if (set == nz)
			regs->pc = regs->pc + off;
		return 1;
	}

	/* fallthrough: let the instruction run unmodified */
	return 0;
}

/* ------------------------------------------------------------------ */
/* page helpers                                                        */
/* ------------------------------------------------------------------ */
static long p_get_page(struct task_struct *task, struct mm_struct *mm,
		       unsigned long addr, struct page **page)
{
	struct vm_area_struct *vma = NULL;
	long ret;

	down_read(&mm->mmap_sem);
	ret = get_user_pages_remote(task, mm, addr, 1, FOLL_FORCE, page,
				    &vma, NULL);
	up_read(&mm->mmap_sem);
	return ret;
}

int p_shadow_copy(struct task_struct *task, unsigned long addr,
		  u32 *orig_insn)
{
	struct mm_struct *mm;
	struct page *page = NULL, *shadow = NULL;
	void *src, *dst;
	unsigned long off = addr & ~PAGE_MASK;
	int found = 0;
	int i;

	if (!task)
		return -ESRCH;
	mm = get_task_mm(task);
	if (!mm)
		return -ESRCH;

	if (p_get_page(task, mm, addr, &page) != 1) {
		mmput(mm);
		return -EIO;
	}

	shadow = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!shadow) {
		put_page(page);
		mmput(mm);
		return -ENOMEM;
	}

	src = kmap(page);
	dst = kmap(shadow);
	memcpy(dst, src, PAGE_SIZE);
	*orig_insn = *(u32 *)((u8 *)src + off);
	kunmap(page);
	kunmap(shadow);

	{
		unsigned long flags;
		spin_lock_irqsave(&p_shadow_lock, flags);
		for (i = 0; i < P_SHADOW_MAX; i++) {
			if (!p_shadow_tbl[i].used) {
				p_shadow_tbl[i].used = true;
				p_shadow_tbl[i].mm = mm;
				p_shadow_tbl[i].addr = addr;
				p_shadow_tbl[i].orig = page;
				p_shadow_tbl[i].shadow = shadow;
				p_shadow_tbl[i].orig_insn = *orig_insn;
				atomic_inc(&p_shadow_count);
				found = 1;
				break;
			}
		}
		spin_unlock_irqrestore(&p_shadow_lock, flags);
	}
	if (!found) {
		__free_pages(shadow, 0);
		put_page(page);
		mmput(mm);
		return -ENOSPC;
	}
	return 0;
}

u32 p_shadow_read_insn(unsigned long addr)
{
	int i;
	u32 insn = 0;

	if (atomic_read(&p_shadow_count) == 0)
		return 0;
	{
		unsigned long flags;
		spin_lock_irqsave(&p_shadow_lock, flags);
		for (i = 0; i < P_SHADOW_MAX; i++) {
			if (p_shadow_tbl[i].used &&
			    (p_shadow_tbl[i].addr & PAGE_MASK) == (addr & PAGE_MASK)) {
				unsigned long off = addr & ~PAGE_MASK;
				void *k = kmap_atomic(p_shadow_tbl[i].shadow);
				insn = *(u32 *)((u8 *)k + off);
				kunmap_atomic(k);
				break;
			}
		}
		spin_unlock_irqrestore(&p_shadow_lock, flags);
	}
	return insn;
}

bool p_shadow_active_for(struct mm_struct *mm, unsigned long addr)
{
	int i;
	bool found = false;

	if (!mm || !(p_shadow_hook_mask & 1))
		return false;
	if (atomic_read(&p_shadow_count) == 0)
		return false;
	{
		unsigned long flags;
		spin_lock_irqsave(&p_shadow_lock, flags);
		for (i = 0; i < P_SHADOW_MAX; i++) {
			if (p_shadow_tbl[i].used && p_shadow_tbl[i].mm == mm &&
			    (p_shadow_tbl[i].addr & PAGE_MASK) == (addr & PAGE_MASK)) {
				found = true;
				break;
			}
		}
		spin_unlock_irqrestore(&p_shadow_lock, flags);
	}
	return found;
}

/* ------------------------------------------------------------------ */
/* lifecycle hooks                                                     */
/* ------------------------------------------------------------------ */
static void p_shadow_release_mm(struct mm_struct *mm)
{
	struct page *origs[P_SHADOW_MAX];
	struct page *shadows[P_SHADOW_MAX];
	unsigned long flags;
	int i, n = 0;

	if (atomic_read(&p_shadow_count) == 0)
		return;

	spin_lock_irqsave(&p_shadow_lock, flags);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (p_shadow_tbl[i].used && p_shadow_tbl[i].mm == mm) {
			origs[n] = p_shadow_tbl[i].orig;
			shadows[n] = p_shadow_tbl[i].shadow;
			p_shadow_tbl[i].used = false;
			p_shadow_tbl[i].mm = NULL;
			p_shadow_tbl[i].orig = NULL;
			p_shadow_tbl[i].shadow = NULL;
			atomic_dec(&p_shadow_count);
			n++;
		}
	}
	spin_unlock_irqrestore(&p_shadow_lock, flags);

	for (i = 0; i < n; i++) {
		if (origs[i])
			put_page(origs[i]);
		if (shadows[i])
			__free_pages(shadows[i], 0);
	}
}

static int p_wakeup_new_task_pre(struct kprobe *kp, struct pt_regs *regs)
{
	/* fork adoption: child shares the parent's shadow table */
	return 0;
}

static int p_exit_mmap_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct mm_struct *mm = (struct mm_struct *)regs->regs[0];

	if (mm)
		p_shadow_release_mm(mm);
	return 0;
}

static int p_mmput_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct mm_struct *mm = (struct mm_struct *)regs->regs[0];

	if (mm)
		p_shadow_release_mm(mm);
	return 0;
}

#ifdef CONFIG_MMU_NOTIFIER
static void p_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	p_shadow_release_mm(mm);
}

static void p_mn_invalidate_range_start(struct mmu_notifier *mn,
					struct mm_struct *mm,
					unsigned long start,
					unsigned long end)
{
	p_shadow_release_mm(mm);
}
#endif

static struct kprobe p_kp_wakeup = {
	.symbol_name = "wake_up_new_task",
	.pre_handler = p_wakeup_new_task_pre,
};
static struct kprobe p_kp_exit_mmap = {
	.symbol_name = "exit_mmap",
	.pre_handler = p_exit_mmap_pre,
};
static struct kprobe p_kp_mmput = {
	.symbol_name = "mmput",
	.pre_handler = p_mmput_pre,
};

#ifdef CONFIG_MMU_NOTIFIER
int p_shadow_mmu_notifier_attach(struct mm_struct *mm)
{
	p_mmn_reg_t reg = (p_mmn_reg_t)p_mmu_notifier_register_fn;
	int ret;

	if (!reg || !mm || p_shadow_mn_ready)
		return -EOPNOTSUPP;
	p_shadow_mn.ops = &p_shadow_mn_ops;
	ret = reg(&p_shadow_mn, mm);
	if (!ret)
		p_shadow_mn_ready = true;
	return ret;
}

void p_shadow_mmu_notifier_detach(void)
{
	p_mmn_unreg_t unreg = (p_mmn_unreg_t)p_mmu_notifier_unregister_fn;

	if (unreg && p_shadow_mn_ready) {
		unreg(&p_shadow_mn);
		p_shadow_mn_ready = false;
	}
}
#else
/* CONFIG_MMU_NOTIFIER is disabled in darknight.config: the exit_mmap/mmput
 * kprobes are the only lifecycle hooks. */
int p_shadow_mmu_notifier_attach(struct mm_struct *mm)
{
	return -EOPNOTSUPP;
}

void p_shadow_mmu_notifier_detach(void)
{
}
#endif

int p_shadow_init(void)
{
#ifdef CONFIG_MMU_NOTIFIER
	memset(&p_shadow_mn_ops, 0, sizeof(p_shadow_mn_ops));
	p_shadow_mn_ops.release = p_mn_release;
	p_shadow_mn_ops.invalidate_range_start = p_mn_invalidate_range_start;

	p_mmu_notifier_register_fn = p_klookup("mmu_notifier_register");
	p_mmu_notifier_unregister_fn = p_klookup("mmu_notifier_unregister");
#endif

	register_kprobe(&p_kp_wakeup);
	register_kprobe(&p_kp_exit_mmap);
	register_kprobe(&p_kp_mmput);
	return 0;
}

void p_shadow_exit(void)
{
	unregister_kprobe(&p_kp_wakeup);
	unregister_kprobe(&p_kp_exit_mmap);
	unregister_kprobe(&p_kp_mmput);
	p_shadow_mmu_notifier_detach();

	{
		struct page *origs[P_SHADOW_MAX];
		struct page *shadows[P_SHADOW_MAX];
		unsigned long flags;
		int i, n = 0;

		spin_lock_irqsave(&p_shadow_lock, flags);
		for (i = 0; i < P_SHADOW_MAX; i++) {
			if (p_shadow_tbl[i].used) {
				origs[n] = p_shadow_tbl[i].orig;
				shadows[n] = p_shadow_tbl[i].shadow;
				p_shadow_tbl[i].used = false;
				p_shadow_tbl[i].mm = NULL;
				atomic_dec(&p_shadow_count);
				n++;
			}
		}
		spin_unlock_irqrestore(&p_shadow_lock, flags);

		for (i = 0; i < n; i++) {
			if (origs[i])
				put_page(origs[i]);
			if (shadows[i])
				__free_pages(shadows[i], 0);
		}
	}
}
