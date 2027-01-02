// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — memory, process and module query subsystem (4.19.325)
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mm_types.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/thread_info.h>
#include <asm/fpsimd.h>
#include <asm/neon.h>
#include <asm/barrier.h>
#include <asm/ptrace.h>
#include <asm/processor.h>
#include <asm/memory.h>

#include "p_drv.h"

#define P_THREAD(t) ((struct thread_struct *)((u8 *)&((t)->thread) - 16))

struct task_struct *p_task_get(pid_t pid)
{
	struct pid *pidp;
	struct task_struct *t;

	if (pid <= 0)
		return NULL;
	pidp = find_get_pid(pid);
	if (!pidp)
		return NULL;
	t = get_pid_task(pidp, PIDTYPE_PID);
	put_pid(pidp);
	return t;
}

void p_task_put(struct task_struct *t)
{
	if (t)
		put_task_struct(t);
}

/* ------------------------------------------------------------------ */
/* find process by name                                                */
/* ------------------------------------------------------------------ */
/* defined in the memory-transfer section below */
static u64 p_va_to_pa(struct mm_struct *mm, u64 va, u64 *avail);
static int p_mm_read(struct mm_struct *mm, u64 addr, void *dst, u64 size);

static bool p_task_name_match(struct task_struct *t, const char *name)
{
	char buf[256];
	struct mm_struct *mm;
	char *base;

	if (!strcmp(t->comm, name))
		return true;
	if (!t->mm)
		return false;

	mm = get_task_mm(t);
	if (!mm)
		return false;
	{
		unsigned long a_start = mm->arg_start;
		unsigned long a_end = mm->arg_end;
		size_t alen = (a_end > a_start) ? (a_end - a_start) : 0;

		if (!alen) {
			mmput(mm);
			return false;
		}
		if (alen > sizeof(buf) - 1)
			alen = sizeof(buf) - 1;
		if (p_mm_read(mm, a_start, buf, alen)) {
			mmput(mm);
			return false;
		}
		buf[alen] = 0;
	}
	mmput(mm);
	base = strrchr(buf, '/');
	base = base ? base + 1 : buf;
	return strcmp(base, name) == 0;
}

long p_h_get_pid(unsigned long arg)
{
	struct p_pid_req req;
	struct task_struct *p;
	u32 found = 0;
	u32 pid;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	req.name[sizeof(req.name) - 1] = 0;
	if (!req.name[0])
		return -EINVAL;

	for (pid = 1; pid < 65536; pid++) {
		p = p_task_get(pid);
		if (!p)
			continue;
		if (p_task_name_match(p, req.name)) {
			found = p->pid;
			p_task_put(p);
			break;
		}
		p_task_put(p);
	}

	req.pid = found;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* module bounds                                                       */
/* ------------------------------------------------------------------ */
long p_h_module_bounds(unsigned long arg)
{
	struct p_module_req req;
	struct task_struct *task;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	u64 base = 0, end = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	req.name[sizeof(req.name) - 1] = 0;
	if (!req.name[0])
		return -EINVAL;

	task = p_task_get(req.pid);
	if (!task)
		return -ESRCH;
	mm = get_task_mm(task);
	if (!mm) {
		p_task_put(task);
		return -ESRCH;
	}

	down_read(&mm->mmap_sem);
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		const char *fn;

		if (!vma->vm_file)
			continue;
		fn = vma->vm_file->f_path.dentry->d_name.name;
		if (fn && !strcmp(fn, req.name)) {
			base = vma->vm_start;
			end = vma->vm_end;
			break;
		}
	}
	up_read(&mm->mmap_sem);
	mmput(mm);
	p_task_put(task);

	req.base = base;
	req.end = end;
	req.reserved = 0;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return base ? 0 : -ENOENT;
}

/* ------------------------------------------------------------------ */
/* page-table walk: user VA -> physical page (no faults, no GUP)       */
/* ------------------------------------------------------------------ */
/*
 * The official 5.10 module never goes through the kernel's process-VM
 * accessors (they force-fault pages in),
 * change residency/accessed bits and trip guard/trap pages - all of which
 * the anti-cheat watches.  We do what the official driver does instead:
 * follow_pte_pmd() under mm->mmap_sem (read), translate the PFN through
 * the linear map, and plain memcpy.
 *
 * Unmapped, swapped, PROT_NONE and non-RAM pages are simply refused; we
 * never fault anything in.
 *
 * Returns the physical address backing @va and the number of bytes left in
 * the mapped page/huge page, or ~0ULL when there is no usable mapping.
 */
static u64 p_va_to_pa(struct mm_struct *mm, u64 va, u64 *avail)
{
	pte_t *pte = NULL;
	pmd_t *pmd = NULL;
	spinlock_t *ptl = NULL;
	u64 pfn;

	/* 4.19.325-Darknight carries the 6-arg follow_pte_pmd (range ptr). */
	if (follow_pte_pmd(mm, (unsigned long)va, NULL, &pte, &pmd, &ptl))
		return ~0ULL;

	if (pte) {
		pte_t v = *pte;

		pte_unmap_unlock(pte, ptl);
		if (!(pte_val(v) & PTE_VALID) || (pte_val(v) & PTE_PROT_NONE))
			return ~0ULL;
		pfn = pte_pfn(v);
		if (!pfn_valid(pfn))
			return ~0ULL;
		*avail = PAGE_SIZE - (va & ~PAGE_MASK);
		return (pfn << PAGE_SHIFT) + (va & ~PAGE_MASK);
	}

	if (pmd) {
		pmd_t v = *pmd;

		spin_unlock(ptl);
		if (!(pmd_val(v) & PTE_VALID) || (pmd_val(v) & PTE_PROT_NONE))
			return ~0ULL;
		pfn = pmd_pfn(v);
		if (!pfn_valid(pfn))
			return ~0ULL;
		*avail = PMD_SIZE - (va & ~PMD_MASK);
		return (pfn << PAGE_SHIFT) + (va & ~PMD_MASK);
	}
	return ~0ULL;
}

static inline u64 p_untag_addr(u64 addr)
{
	if (!(addr & (1ULL << 55)))
		addr &= 0x00ffffffffffffffULL;
	return addr;
}

static int p_mm_read_locked(struct mm_struct *mm, u64 addr, void *dst, u64 size)
{
	u64 done = 0;
	addr = p_untag_addr(addr);
	while (done < size) {
		u64 avail = 0, pa = p_va_to_pa(mm, addr + done, &avail), n;
		if (pa == ~0ULL) return -EIO;
		n = min_t(u64, avail, size - done);
		memcpy((u8 *)dst + done, __va(pa), n);
		done += n;
	}
	return 0;
}

static int p_mm_write_locked(struct mm_struct *mm, u64 addr, const void *src, u64 size)
{
	u64 done = 0;
	addr = p_untag_addr(addr);
	while (done < size) {
		u64 avail = 0, pa = p_va_to_pa(mm, addr + done, &avail), n;
		if (pa == ~0ULL) return -EIO;
		n = min_t(u64, avail, size - done);
		memcpy(__va(pa), (const u8 *)src + done, n);
		done += n;
	}
	return 0;
}

static int p_mm_read(struct mm_struct *mm, u64 addr, void *dst, u64 size)
{
	int ret;
	down_read(&mm->mmap_sem);
	ret = p_mm_read_locked(mm, addr, dst, size);
	up_read(&mm->mmap_sem);
	return ret;
}

static int p_mm_write(struct mm_struct *mm, u64 addr, const void *src, u64 size)
{
	int ret;
	down_read(&mm->mmap_sem);
	ret = p_mm_write_locked(mm, addr, src, size);
	up_read(&mm->mmap_sem);
	return ret;
}

/* Take a reference on the struct page backing @va, without faulting. */
struct page *p_mm_get_page(struct mm_struct *mm, u64 va)
{
	u64 avail = 0, pa;
	struct page *page;

	down_read(&mm->mmap_sem);
	pa = p_va_to_pa(mm, va, &avail);
	up_read(&mm->mmap_sem);
	if (pa == ~0ULL)
		return NULL;
	page = pfn_to_page(pa >> PAGE_SHIFT);
	if (!page)
		return NULL;
	get_page(page);
	return page;
}

/* ------------------------------------------------------------------ */
/* raw read / write                                                    */
/* ------------------------------------------------------------------ */
static long p_mem_xfer(u32 pid, u64 addr, u64 ubuf, u64 size, bool write)
{
	struct task_struct *task;
	struct mm_struct *mm;
	u8 sbuf[256];
	void *kbuf;
	u64 done = 0;
	int ret = 0;
	const size_t chunk = 0x10000;

	if (!addr || !ubuf || !size || size > (64ull << 20)) return -EINVAL;
	task = p_task_get(pid);
	if (!task) return -ESRCH;
	mm = get_task_mm(task);
	p_task_put(task);
	if (!mm) return -ESRCH;

	if (size <= sizeof(sbuf)) {
		kbuf = sbuf;
	} else {
		kbuf = kmalloc(min_t(u64, chunk, size), GFP_KERNEL);
		if (!kbuf) { mmput(mm); return -ENOMEM; }
	}

	while (done < size) {
		size_t n = min_t(u64, (kbuf == sbuf) ? sizeof(sbuf) : chunk, size - done);
		if (write) {
			if (copy_from_user(kbuf, (void __user *)(ubuf + done), n)) { ret = -EFAULT; break; }
			ret = p_mm_write(mm, addr + done, kbuf, n);
		} else {
			ret = p_mm_read(mm, addr + done, kbuf, n);
			if (!ret && copy_to_user((void __user *)(ubuf + done), kbuf, n)) ret = -EFAULT;
		}
		if (ret) break;
		done += n;
	}

	if (kbuf != sbuf) kfree(kbuf);
	mmput(mm);
	return ret ? ret : (done == size ? 0 : -EIO);
}

long p_h_read(unsigned long arg)
{
	struct p_read_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	return p_mem_xfer(req.pid, req.addr, req.buf, req.size, false);
}

long p_h_write(unsigned long arg)
{
	struct p_write_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	return p_mem_xfer(req.pid, req.addr, req.buf, req.size, true);
}

long p_h_read_batch(unsigned long arg)
{
	struct p_batch_req req;
	struct p_batch_item sitems[16], *items = NULL;
	struct task_struct *task;
	struct mm_struct *mm;
	u8 stmp[256], *tmp = NULL;
	u64 total = 0;
	u32 i;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req))) return -EFAULT;
	if (!req.count || req.count > P_MAX_BATCH_READ || !req.items || !req.buf) return -EINVAL;

	if (req.count <= ARRAY_SIZE(sitems)) {
		if (copy_from_user(sitems, (void __user *)req.items, sizeof(*items) * req.count)) return -EFAULT;
		items = sitems;
	} else {
		items = memdup_user((void __user *)req.items, sizeof(*items) * req.count);
		if (IS_ERR(items)) return PTR_ERR(items);
	}

	for (i = 0; i < req.count; i++) {
		if (!items[i].size) { ret = -EINVAL; goto out; }
		total += items[i].size;
		if (total > P_BATCH_DATA_SIZE) { ret = -EINVAL; goto out; }
	}
	if (req.len < total) { ret = -EINVAL; goto out; }

	task = p_task_get(req.pid);
	if (!task) { ret = -ESRCH; goto out; }
	mm = get_task_mm(task);
	p_task_put(task);
	if (!mm) { ret = -ESRCH; goto out; }

	if (total <= sizeof(stmp)) {
		tmp = stmp;
		memset(tmp, 0, total);
	} else {
		tmp = kzalloc(total, GFP_KERNEL);
		if (!tmp) { ret = -ENOMEM; mmput(mm); goto out; }
	}

	total = 0;
	down_read(&mm->mmap_sem);
	for (i = 0; i < req.count; i++) {
		if (p_mm_read_locked(mm, items[i].addr, tmp + total, items[i].size)) { ret = -EIO; break; }
		total += items[i].size;
	}
	up_read(&mm->mmap_sem);
	mmput(mm);

	if (!ret && copy_to_user((void __user *)req.buf, tmp, total)) ret = -EFAULT;
	if (tmp != stmp) kfree(tmp);
out:
	if (items != sitems) kfree(items);
	return ret;
}

/* ------------------------------------------------------------------ */
/* process liveness and pid bitmap                                     */
/* ------------------------------------------------------------------ */
long p_h_is_alive(unsigned long arg)
{
	struct p_alive_req req;
	struct task_struct *t;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	t = p_task_get(req.pid);
	req.alive = t ? 1 : 0;
	p_task_put(t);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_list_processes(unsigned long arg)
{
	struct p_list_proc_req req;
	u8 *bitmap;
	struct task_struct *p, *t;
	u64 count = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.bitmap || req.bitmap_size < 8192)
		return -EINVAL;

	bitmap = vzalloc(8192);
	if (!bitmap)
		return -ENOMEM;

	rcu_read_lock();
	for_each_process(p) {
		if (p->pid < 65536) {
			__set_bit(p->pid, (unsigned long *)bitmap);
			count++;
		}
		for_each_thread(p, t) {
			if (t->pid < 65536) {
				__set_bit(t->pid, (unsigned long *)bitmap);
				count++;
			}
		}
	}
	rcu_read_unlock();

	if (copy_to_user((void __user *)req.bitmap, bitmap, 8192)) {
		vfree(bitmap);
		return -EFAULT;
	}
	vfree(bitmap);
	req.process_count = count;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* TPIDR_EL0 and PAC keys                                              */
/* ------------------------------------------------------------------ */
long p_h_get_elf0(unsigned long arg)
{
	struct p_tid_ptr_req req;
	struct task_struct *t, *leader;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	t = p_task_get(req.tid);
	if (!t)
		return -ESRCH;
	leader = t->group_leader;
	req.value = leader ? P_THREAD(leader)->uw.tp_value : 0;
	p_task_put(t);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_get_tpidr(unsigned long arg)
{
	struct p_tid_ptr_req req;
	struct task_struct *t;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	t = p_task_get(req.tid);
	if (!t)
		return -ESRCH;
	req.value = P_THREAD(t)->uw.tp_value;
	p_task_put(t);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/*
 * Per-thread PAC keys are not part of the arm64 thread_struct in 4.19.
 * Report EOPNOTSUPP so userspace degrades cleanly on PAC-less kernels.
 */
long p_h_get_pacga(unsigned long arg)
{
	struct p_pac_key_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	req.lo = 0;
	req.hi = 0;
	req.algo = 0;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return -EOPNOTSUPP;
}

long p_h_get_pacia(unsigned long arg)
{
	struct p_pac_key_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	req.lo = 0;
	req.hi = 0;
	req.algo = 0;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return -EOPNOTSUPP;
}

long p_h_bind_pacga(unsigned long arg)
{
	struct p_bind_key_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	return -EOPNOTSUPP;
}

/* ------------------------------------------------------------------ */
/* breakpoint record helpers                                           */
/* ------------------------------------------------------------------ */
static inline u8 p_mask_get(const u8 *mask, int f)
{
	return (u8)((mask[f >> 2] >> ((f & 3) * 2)) & 0x3);
}

static inline void p_mask_put(u8 *mask, int f, u8 op)
{
	u8 sh = (u8)((f & 3) * 2);
	u8 *b = &mask[f >> 2];

	*b = (u8)((*b & ~(0x3u << sh)) | ((op & 0x3u) << sh));
}

void p_mask_set_all_read(struct p_bp_record *rec)
{
	int f;

	memset(rec->mask, 0, sizeof(rec->mask));
	for (f = 0; f < P_BP_MASK_FIELDS; f++)
		p_mask_put(rec->mask, f, P_BP_OP_READ);
}

/*
 * Refresh the FP/SIMD snapshot stored in current->thread.uw.fpsimd_state.
 *
 * When TIF_FOREIGN_FPSTATE is clear the hardware registers still hold the
 * interrupted task's live FP state and the in-memory copy is stale.
 * kernel_neon_begin() saves the live state into thread.uw.fpsimd_state and
 * marks the task as foreign, so the return-to-user path reloads the (possibly
 * modified) memory state back into hardware.
 */
void p_record_fp_sync(void)
{
	if (test_thread_flag(TIF_FOREIGN_FPSTATE))
		return;

	kernel_neon_begin();
	kernel_neon_end();
}

/* True when the mask reads or writes any FP/SIMD field. */
bool p_record_touches_fp(const struct p_bp_record *rec)
{
	int f;

	for (f = P_BP_MFIELD_FPCR; f < P_BP_MASK_FIELDS; f++)
		if (p_mask_get(rec->mask, f))
			return true;
	return false;
}

/* ------------------------------------------------------------------ */
/* ARM64 hardware breakpoint / watchpoint step-over                    */
/* ------------------------------------------------------------------ */
/*
 * arch/arm64's breakpoint_handler() only arms the single-step machinery
 * when the perf event uses the *default* overflow handler.  A custom one
 * (ours) returns to userspace at the same instruction with the breakpoint
 * still enabled, so the CPU takes the very same debug exception again and
 * again: the thread never advances.  That is the game freeze.
 *
 * Mirror what the kernel does for itself (arch/arm64/kernel/hw_breakpoint.c):
 *   1. flag bps_disabled / wps_disabled on the current thread,
 *   2. clear the enable bit of the EL0 breakpoint/watchpoint control regs,
 *   3. set TIF_SINGLESTEP and PSTATE.SS for the return to userspace.
 * The single-step exception that follows runs reinstall_suspended_bps(),
 * which re-arms the EL0 debug registers from perf's per-CPU slot table and
 * clears TIF_SINGLESTEP - so no SIGTRAP is ever delivered to the game.
 */
#define P_SPSR_SS		(1UL << 21)	/* DBG_SPSR_SS */
#define P_DBG_BCR_MAX		6
#define P_DBG_WCR_MAX		4

/* Number of implemented debug registers from ID_AA64DFR0_EL1 (clamped). */
static u32 p_dbg_reg_count(u32 shift, u32 max)
{
	u64 v;
	u32 n;

	asm volatile("mrs %0, id_aa64dfr0_el1" : "=r"(v));
	n = (u32)((v >> shift) & 0xf) + 1;
	return n > max ? max : n;
}

static void p_dbg_clear_bcr(void)
{
	u64 v;
	u32 n = p_dbg_reg_count(12, P_DBG_BCR_MAX);	/* BRPs[15:12] */

	if (n > 0) {
		asm volatile("mrs %0, dbgbcr0_el1" : "=r"(v));
		asm volatile("msr dbgbcr0_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 1) {
		asm volatile("mrs %0, dbgbcr1_el1" : "=r"(v));
		asm volatile("msr dbgbcr1_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 2) {
		asm volatile("mrs %0, dbgbcr2_el1" : "=r"(v));
		asm volatile("msr dbgbcr2_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 3) {
		asm volatile("mrs %0, dbgbcr3_el1" : "=r"(v));
		asm volatile("msr dbgbcr3_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 4) {
		asm volatile("mrs %0, dbgbcr4_el1" : "=r"(v));
		asm volatile("msr dbgbcr4_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 5) {
		asm volatile("mrs %0, dbgbcr5_el1" : "=r"(v));
		asm volatile("msr dbgbcr5_el1, %0" :: "r"(v & ~1UL));
	}
}

static void p_dbg_clear_wcr(void)
{
	u64 v;
	u32 n = p_dbg_reg_count(20, P_DBG_WCR_MAX);	/* WRPs[23:20] */

	if (n > 0) {
		asm volatile("mrs %0, dbgwcr0_el1" : "=r"(v));
		asm volatile("msr dbgwcr0_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 1) {
		asm volatile("mrs %0, dbgwcr1_el1" : "=r"(v));
		asm volatile("msr dbgwcr1_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 2) {
		asm volatile("mrs %0, dbgwcr2_el1" : "=r"(v));
		asm volatile("msr dbgwcr2_el1, %0" :: "r"(v & ~1UL));
	}
	if (n > 3) {
		asm volatile("mrs %0, dbgwcr3_el1" : "=r"(v));
		asm volatile("msr dbgwcr3_el1, %0" :: "r"(v & ~1UL));
	}
}

void p_bp_step_over(struct pt_regs *regs, bool is_exec)
{
	struct debug_info *d = &P_THREAD(current)->debug;
	bool stepping;

	if (!user_mode(regs))
		return;

	/* Another breakpoint of the same exception already armed the step. */
	if (d->bps_disabled || d->wps_disabled)
		return;

	stepping = test_thread_flag(TIF_SINGLESTEP);
	if (stepping)
		/* A debugger owns the step state: let the kernel deliver it. */
		d->suspended_step = 1;

	if (is_exec) {
		d->bps_disabled = 1;
		p_dbg_clear_bcr();
	} else {
		d->wps_disabled = 1;
		p_dbg_clear_wcr();
	}

	if (!stepping) {
		set_thread_flag(TIF_SINGLESTEP);
		regs->pstate |= P_SPSR_SS;
		isb();
	}
}

static void p_field_store(struct p_bp_record *rec, struct pt_regs *regs,
			  struct user_fpsimd_state *fp, int f)
{
	if (f == P_BP_MFIELD_PC)
		rec->pc = regs->pc;
	else if (f == P_BP_MFIELD_LR)
		rec->lr = regs->regs[30];
	else if (f == P_BP_MFIELD_SP)
		rec->sp = regs->sp;
	else if (f == P_BP_MFIELD_ORIG_X0)
		rec->orig_x0 = regs->regs[0];
	else if (f == P_BP_MFIELD_SYSCALLNO)
		rec->syscallno = -1;
	else if (f == P_BP_MFIELD_PSTATE)
		rec->pstate = regs->pstate;
	else if (f >= P_BP_MFIELD_X0 && f < P_BP_MFIELD_X0 + 30)
		rec->x[f - P_BP_MFIELD_X0] = regs->regs[f - P_BP_MFIELD_X0];
	else if (f == P_BP_MFIELD_FPCR)
		rec->fpcr = fp->fpcr;
	else if (f == P_BP_MFIELD_FPSR)
		rec->fpsr = fp->fpsr;
	else if (f >= P_BP_MFIELD_Q0 && f < P_BP_MASK_FIELDS)
		memcpy(&rec->q[f - P_BP_MFIELD_Q0],
		       &fp->vregs[f - P_BP_MFIELD_Q0], 16);
}

static void p_field_apply(struct p_bp_record *rec, struct pt_regs *regs,
			  struct user_fpsimd_state *fp, int f)
{
	if (f == P_BP_MFIELD_PC)
		regs->pc = rec->pc;
	else if (f == P_BP_MFIELD_LR)
		regs->regs[30] = rec->lr;
	else if (f == P_BP_MFIELD_SP)
		regs->sp = rec->sp;
	else if (f == P_BP_MFIELD_PSTATE)
		regs->pstate = rec->pstate;
	else if (f >= P_BP_MFIELD_X0 && f < P_BP_MFIELD_X0 + 30)
		regs->regs[f - P_BP_MFIELD_X0] = rec->x[f - P_BP_MFIELD_X0];
	else if (f == P_BP_MFIELD_FPCR)
		fp->fpcr = rec->fpcr;
	else if (f == P_BP_MFIELD_FPSR)
		fp->fpsr = rec->fpsr;
	else if (f >= P_BP_MFIELD_Q0 && f < P_BP_MASK_FIELDS)
		memcpy(&fp->vregs[f - P_BP_MFIELD_Q0],
		       &rec->q[f - P_BP_MFIELD_Q0], 16);
	/* orig_x0 / syscallno have no pt_regs storage on 4.19: writes ignored */
}

/* Fill every field of a record from the live CPU state. */
void p_record_capture(struct p_bp_record *rec, const struct pt_regs *regs,
		      u64 pc, int syscallno)
{
	struct user_fpsimd_state *fp = &P_THREAD(current)->uw.fpsimd_state;
	int i;

	memset(rec, 0, sizeof(*rec));
	rec->hit_count = 1;
	rec->pc = pc;
	rec->lr = regs->regs[30];
	rec->sp = regs->sp;
	rec->orig_x0 = regs->regs[0];
	rec->syscallno = syscallno;
	rec->pstate = regs->pstate;
	for (i = 0; i < 30; i++)
		rec->x[i] = regs->regs[i];
	rec->fpcr = fp->fpcr;
	rec->fpsr = fp->fpsr;
	for (i = 0; i < 32; i++)
		memcpy(&rec->q[i], &fp->vregs[i], 16);
}

/*
 * Walk the 2-bit-per-field mask:
 *   op 1 (READ)  live -> record
 *   op 2 (WRITE) record -> live
 * Matches the official 5.10.252 module field order (see p_abi.h).
 */
void p_record_apply_mask(struct p_bp_record *rec, struct pt_regs *regs)
{
	struct user_fpsimd_state *fp = &P_THREAD(current)->uw.fpsimd_state;
	int f;

	for (f = 0; f < P_BP_MASK_FIELDS; f++) {
		u8 op = p_mask_get(rec->mask, f);

		if (op == P_BP_OP_READ)
			p_field_store(rec, regs, fp, f);
		else if (op == P_BP_OP_WRITE)
			p_field_apply(rec, regs, fp, f);
	}
}

int p_record_store(struct p_bp_record *table, u32 *count,
		   const struct p_bp_record *rec)
{
	u32 i;

	for (i = 0; i < *count; i++) {
		if (table[i].pc == rec->pc) {
			table[i].hit_count++;
			return i;
		}
	}
	if (*count >= P_BP_MAX_RECORDS)
		return -ENOSPC;
	table[*count] = *rec;
	(*count)++;
	return *count - 1;
}

/* ------------------------------------------------------------------ */
int p_mem_init(void)
{
	return 0;
}

void p_mem_exit(void)
{
}
