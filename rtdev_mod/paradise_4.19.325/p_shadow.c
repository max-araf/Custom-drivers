// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — shadow page engine (4.19.325 ARM64)
 *
 * Copies a page of the target process into a private shadow page so that
 * instructions can be inspected/patched without touching the original page.
 *
 * Hard rules (learned the hard way):
 *   - NO kprobe handler here ever takes a sleeping lock.  The old
 *     mmput/exit_mmap kprobes called into this table while holding a mutex
 *     inside atomic kprobe context and crashed at mmput+0x0.  The table is
 *     now protected by a spinlock and no kprobe is registered at all.
 *   - The original page is obtained through the page-table walker
 *     (p_mm_get_page), never through the kernel GUP helpers: nothing is
 *     faulted in, so no guard/trap page is ever touched.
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
#include <linux/highmem.h>

#include "p_drv.h"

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
static struct p_shadow_entry p_shadow_tbl[P_SHADOW_MAX];

/* ------------------------------------------------------------------ */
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

	page = p_mm_get_page(mm, addr);
	if (!page) {
		mmput(mm);
		return -EIO;
	}

	/* alloc_page() -> alloc_pages_current() and alloc_pages_node() ->
	 * numa_mem_id() are NOT exported on this kernel (insmod would fail
	 * with err -2).  __alloc_pages_nodemask() is exported. */
	shadow = __alloc_pages_nodemask(GFP_KERNEL | __GFP_ZERO, 0, 0, NULL);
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

	spin_lock(&p_shadow_lock);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (!p_shadow_tbl[i].used) {
			p_shadow_tbl[i].used = true;
			p_shadow_tbl[i].mm = mm;
			p_shadow_tbl[i].addr = addr;
			p_shadow_tbl[i].orig = page;
			p_shadow_tbl[i].shadow = shadow;
			p_shadow_tbl[i].orig_insn = *orig_insn;
			found = 1;
			break;
		}
	}
	spin_unlock(&p_shadow_lock);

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
	u32 insn = 0;
	int i;

	spin_lock(&p_shadow_lock);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (p_shadow_tbl[i].used &&
		    (p_shadow_tbl[i].addr & PAGE_MASK) == (addr & PAGE_MASK)) {
			unsigned long off = addr & ~PAGE_MASK;
			void *k = kmap(p_shadow_tbl[i].shadow);

			insn = *(u32 *)((u8 *)k + off);
			kunmap(p_shadow_tbl[i].shadow);
			break;
		}
	}
	spin_unlock(&p_shadow_lock);
	return insn;
}

bool p_shadow_active_for(struct mm_struct *mm, unsigned long addr)
{
	bool found = false;
	int i;

	if (!mm || !(p_shadow_hook_mask & 1))
		return false;
	spin_lock(&p_shadow_lock);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (p_shadow_tbl[i].used && p_shadow_tbl[i].mm == mm &&
		    (p_shadow_tbl[i].addr & PAGE_MASK) == (addr & PAGE_MASK)) {
			found = true;
			break;
		}
	}
	spin_unlock(&p_shadow_lock);
	return found;
}

/* Atomic-safe release: may be called from any context. */
void p_shadow_release_mm(struct mm_struct *mm)
{
	unsigned long flags;
	struct page *free_orig[P_SHADOW_MAX];
	struct page *free_shadow[P_SHADOW_MAX];
	int i, n = 0;

	if (!mm)
		return;

	spin_lock_irqsave(&p_shadow_lock, flags);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (p_shadow_tbl[i].used && p_shadow_tbl[i].mm == mm) {
			free_orig[n] = p_shadow_tbl[i].orig;
			free_shadow[n] = p_shadow_tbl[i].shadow;
			n++;
			p_shadow_tbl[i].used = false;
			p_shadow_tbl[i].mm = NULL;
		}
	}
	spin_unlock_irqrestore(&p_shadow_lock, flags);

	for (i = 0; i < n; i++) {
		if (free_orig[i])
			put_page(free_orig[i]);
		if (free_shadow[i])
			__free_pages(free_shadow[i], 0);
	}
}

int p_shadow_init(void)
{
	memset(p_shadow_tbl, 0, sizeof(p_shadow_tbl));
	return 0;
}

void p_shadow_exit(void)
{
	unsigned long flags;
	struct page *free_orig[P_SHADOW_MAX];
	struct page *free_shadow[P_SHADOW_MAX];
	int i, n = 0;

	spin_lock_irqsave(&p_shadow_lock, flags);
	for (i = 0; i < P_SHADOW_MAX; i++) {
		if (p_shadow_tbl[i].used) {
			free_orig[n] = p_shadow_tbl[i].orig;
			free_shadow[n] = p_shadow_tbl[i].shadow;
			n++;
			p_shadow_tbl[i].used = false;
			p_shadow_tbl[i].mm = NULL;
		}
	}
	spin_unlock_irqrestore(&p_shadow_lock, flags);

	for (i = 0; i < n; i++) {
		if (free_orig[i])
			put_page(free_orig[i]);
		if (free_shadow[i])
			__free_pages(free_shadow[i], 0);
	}
}
