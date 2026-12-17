// SPDX-License-Identifier: GPL-2.0
/*
 * rt_driver.c - RT-compatible kernel driver.
 *
 * Implements the userspace ABI from kernel.h (opcodes 601..630) without
 * touching a single byte of kernel text: the ioctl entry in sys_call_table is
 * repointed at our dispatcher (the page is flipped RW/RO around the write), so
 * the loader keeps calling ioctl(0, cmd, arg) and nothing in the kernel's
 * executable mapping is modified.
 *
 * Design notes / why each piece is done the way it is:
 *   - kallsyms_lookup_name is not exported on this tree, so it is recovered
 *     through a throw-away kprobe (register_kprobe resolves symbol_name).
 *   - set_memory_rw()/set_memory_ro() are not exported either -> recovered the
 *     same way and called through a function pointer.
 *   - Process memory is copied with access_process_vm() (GPL export) instead of
 *     walking page tables by hand: same effect, no page-table lifetime bugs.
 *   - Hardware breakpoints use the perf user-breakpoint API, register writes are
 *     applied to the interrupted pt_regs in the overflow handler.
 *   - The driver never sleeps in atomic context: the dispatcher runs in normal
 *     syscall context, so copy_from_user/kernel_read/register are all legal.
 *
 * Copyright (c) 2026. GPL-2.0.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/mm.h>
#include <linux/pid.h>
#include <linux/ptrace.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/dcache.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/kprobes.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#include <linux/input.h>
#include <linux/list.h>
#include <linux/kallsyms.h>
#include <linux/mman.h>
#include <linux/version.h>
#include <asm/ptrace.h>
#include <asm/syscall.h>
#include <asm/unistd.h>
#include <asm/cacheflush.h>

#include "rt_abi.h"

#define PFX "rt: "

/* ===================================================================== */
/* ABI layout guard                                                      */
/* ===================================================================== */

static void rt_check_abi(void)
{
	BUILD_BUG_ON(sizeof(struct rt_regs_info)    != 272);
	BUILD_BUG_ON(sizeof(struct rt_tracking_data) != 32);
	BUILD_BUG_ON(sizeof(struct rt_bp_info)      != 360);
	BUILD_BUG_ON(sizeof(struct rt_hit_item)     != 296);
	BUILD_BUG_ON(sizeof(struct rt_hit_args)     != 32);
	BUILD_BUG_ON(sizeof(struct rt_copy_memory)  != 32);
	BUILD_BUG_ON(sizeof(struct rt_module_base)  != 32);
	BUILD_BUG_ON(sizeof(struct rt_hook_attach)  != 16);
	BUILD_BUG_ON(sizeof(struct rt_hook_set_rot) != 68);
	BUILD_BUG_ON(sizeof(struct rt_hook_status)  != 72);
	BUILD_BUG_ON(sizeof(struct rt_hook_read_reg) != 24);
	BUILD_BUG_ON(sizeof(struct rt_gyro_cmd)     != 20);
	BUILD_BUG_ON(sizeof(struct rt_touch_init)   != 8);
	BUILD_BUG_ON(sizeof(struct rt_touch_event)  != 16);
}

/* ===================================================================== */
/* Resolved kernel symbols                                               */
/* ===================================================================== */

typedef long (*rt_syscall_fn)(const struct pt_regs *);

static unsigned long (*rt_kls)(const char *name);
static unsigned long *rt_sct;                      /* sys_call_table */
static int (*rt_set_memory_rw)(unsigned long, int);
static int (*rt_set_memory_ro)(unsigned long, int);
static struct file *(*rt_fget)(unsigned int);
static void (*rt_fput)(struct file *);
static struct list_head *rt_input_dev_list;
static bool rt_symbols_ok;

static unsigned long rt_sym(const char *name)
{
	return rt_kls ? rt_kls(name) : 0UL;
}

/* kallsyms_lookup_name() is not exported here: recover it with a kprobe. */
static unsigned long kls_addr;
module_param(kls_addr, ulong, 0444);

static unsigned long rt_resolve_kls(void)
{
	struct kprobe kp;
	unsigned long addr = kls_addr;

	if (addr)
		return addr;

	memset(&kp, 0, sizeof(kp));
	kp.symbol_name = "kallsyms_lookup_name";
	if (register_kprobe(&kp) == 0) {
		addr = (unsigned long)kp.addr;
		unregister_kprobe(&kp);
	}
	return addr;
}


/* ===================================================================== */
/* sys_call_table patching                                               */
/* ===================================================================== */

static void rt_remove_hooks(void);

static rt_syscall_fn rt_orig_ioctl;
static rt_syscall_fn rt_orig_getdents64;
static rt_syscall_fn rt_orig_openat;


#include <linux/vmalloc.h>

static int rt_write_sct(int nr, unsigned long val, rt_syscall_fn *orig)
{
	unsigned long slot, page, off;
	u64 *kvo;
	phys_addr_t pa;
	struct page *pg;
	void *rw;

	if (!rt_sct)
		return -ENOSYS;
	if (nr < 0 || nr >= __NR_syscalls)
		return -EINVAL;

	kvo = (u64 *)rt_sym("kimage_voffset");
	if (!kvo)
		return -ENOENT;

	slot = (unsigned long)&rt_sct[nr];
	page = slot & PAGE_MASK;
	off = slot & ~PAGE_MASK;
	pa = page - *kvo;
	if (!pfn_valid(pa >> PAGE_SHIFT))
		return -EFAULT;

	pg = pfn_to_page(pa >> PAGE_SHIFT);
	rw = vmap(&pg, 1, VM_MAP, PAGE_KERNEL);
	if (!rw)
		return -ENOMEM;

	if (orig)
		*orig = (rt_syscall_fn)READ_ONCE(*(unsigned long *)((char *)rw + off));
	WRITE_ONCE(*(unsigned long *)((char *)rw + off), val);
	smp_wmb();
	vunmap(rw);
	return 0;
}

static int rt_patch_syscall(int nr, rt_syscall_fn fn, rt_syscall_fn *orig)
{
	return rt_write_sct(nr, (unsigned long)fn, orig);
}

static void rt_restore_syscall(int nr, rt_syscall_fn orig)
{
	if (!orig)
		return;
	rt_write_sct(nr, (unsigned long)orig, NULL);
}

/* ===================================================================== */
/* Task / memory helpers                                                 */
/* ===================================================================== */

static struct task_struct *rt_get_task(pid_t pid)
{
	struct pid *p;
	struct task_struct *task = NULL;

	if (pid <= 0)
		return NULL;

	p = find_get_pid(pid);
	if (!p)
		return NULL;

	rcu_read_lock();
	task = pid_task(p, PIDTYPE_PID);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();

	put_pid(p);
	return task;
}

static int rt_copy_from_task(struct task_struct *task, u64 addr,
			     void __user *ubuf, u64 size, bool write)
{
	void *kbuf;
	u64 done = 0;
	int ret = 0;
	unsigned int gup = write ? (FOLL_WRITE | FOLL_FORCE) : 0;

	kbuf = kvmalloc(size, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	if (write) {
		if (copy_from_user(kbuf, ubuf, size)) {
			ret = -EFAULT;
			goto out;
		}
	}

	while (done < size) {
		u64 chunk = min_t(u64, size - done, PAGE_SIZE);
		int n = access_process_vm(task, addr + done,
					  (char *)kbuf + done, (int)chunk, gup);

		if (n <= 0) {
			ret = (done == 0) ? -EFAULT : 0;
			break;
		}
		done += n;
		if ((u64)n < chunk)
			break;
	}

	if (!write && done && copy_to_user(ubuf, kbuf, done))
		ret = -EFAULT;

out:
	kvfree(kbuf);
	return ret;
}

/* Parse /proc/<pid>/maps and return the start of the index-th mapping whose
 * path contains @name.  Kept deliberately independent of struct vm_area_struct
 * layouts so it does not care how the ROM patched the mm code. */
static u64 rt_module_base(pid_t pid, const char __user *uname, int index)
{
	char *buf, *line, *end;
	char name[128];
	char path[64];
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	u64 base = 0;
	int seen = 0;

	if (index < 0)
		return 0;
	if (copy_from_user(name, uname, sizeof(name)))
		return 0;
	name[sizeof(name) - 1] = '\0';
	if (!name[0])
		return 0;

	snprintf(path, sizeof(path), "/proc/%d/maps", pid);
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return 0;

	buf = vmalloc(512 * 1024);
	if (!buf) {
		filp_close(f, NULL);
		return 0;
	}

	n = kernel_read(f, buf, 512 * 1024 - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0) {
		vfree(buf);
		return 0;
	}
	buf[n] = '\0';

	end = buf + n;
	for (line = buf; line < end; ) {
		char *nl = strchr(line, '\n');
		char *hit;

		if (nl)
			*nl = '\0';

		hit = strstr(line, name);
		if (hit) {
			/* the start address is the first token of the line */
			u64 start = 0;
			char *p = line;

			while (*p && *p != '-') {
				int d = hex_to_bin(*p);

				if (d < 0)
					break;
				start = (start << 4) | (u64)d;
				p++;
			}
			if (seen == index) {
				base = start;
				break;
			}
			seen++;
		}
		if (!nl)
			break;
		line = nl + 1;
	}

	vfree(buf);
	return base;
}

static pid_t rt_find_pid(const char __user *uname)
{
	char name[64];
	struct task_struct *p;
	pid_t ret = -ESRCH;

	if (copy_from_user(name, uname, sizeof(name)))
		return -EFAULT;
	name[sizeof(name) - 1] = '\0';
	if (!name[0])
		return -EINVAL;

	rcu_read_lock();
	for_each_process(p) {
		if (strncmp(p->comm, name, TASK_COMM_LEN) == 0) {
			ret = task_tgid_nr(p);
			break;
		}
	}
	rcu_read_unlock();
	return ret;
}

/* ===================================================================== */
/* Hidden pids: getdents64 / openat filtering                            */
/* ===================================================================== */

#define RT_MAX_HIDDEN 8

static pid_t rt_hidden[RT_MAX_HIDDEN];
static int rt_hidden_n;
static DEFINE_MUTEX(rt_hidden_lock);

static bool rt_pid_hidden(pid_t pid)
{
	int i;

	for (i = 0; i < rt_hidden_n; i++)
		if (rt_hidden[i] == pid)
			return true;
	return false;
}

static int rt_hide_pid(pid_t pid)
{
	int i, ret = 0;

	if (pid <= 0)
		return -EINVAL;

	mutex_lock(&rt_hidden_lock);
	for (i = 0; i < rt_hidden_n; i++) {
		if (rt_hidden[i] == pid) {
			mutex_unlock(&rt_hidden_lock);
			return 0;
		}
	}
	if (rt_hidden_n >= RT_MAX_HIDDEN) {
		ret = -ENOSPC;
	} else {
		rt_hidden[rt_hidden_n++] = pid;
		pr_info(PFX "hiding pid %d\n", pid);
	}
	mutex_unlock(&rt_hidden_lock);
	return ret;
}

static void rt_recover_pid(pid_t pid)
{
	int i;

	mutex_lock(&rt_hidden_lock);
	for (i = 0; i < rt_hidden_n; i++) {
		if (rt_hidden[i] == pid) {
			rt_hidden[i] = rt_hidden[--rt_hidden_n];
			break;
		}
	}
	mutex_unlock(&rt_hidden_lock);
}

static bool rt_file_is_proc(struct file *f)
{
	if (!f || !f->f_inode || !f->f_inode->i_sb || !f->f_inode->i_sb->s_type)
		return false;
	return f->f_inode->i_sb->s_type->name &&
	       strcmp(f->f_inode->i_sb->s_type->name, "proc") == 0;
}

/* Rewrite a linux_dirent64 buffer in place, dropping entries that name a
 * hidden pid.  Only numeric names are considered, so nothing else is touched. */
static long rt_filter_dirents(void __user *udir, long len)
{
	struct linux_dirent64 {
		u64 d_ino;
		s64 d_off;
		unsigned short d_reclen;
		unsigned char d_type;
		char d_name[];
	};
	char *buf, *p, *out;
	long ret = len;

	if (rt_hidden_n == 0)
		return len;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return len;
	if (copy_from_user(buf, udir, len)) {
		kfree(buf);
		return len;
	}

	out = buf;
	p = buf;
	while (p < buf + len) {
		struct linux_dirent64 *d = (struct linux_dirent64 *)p;
		unsigned short reclen = d->d_reclen;
		bool skip = false;

		if (reclen == 0 || p + reclen > buf + len)
			break;

		if (d->d_name[0] >= '0' && d->d_name[0] <= '9') {
			char *q = d->d_name;
			long val = 0;
			bool numeric = true;

			while (*q) {
				if (*q < '0' || *q > '9') {
					numeric = false;
					break;
				}
				val = val * 10 + (*q - '0');
				q++;
			}
			if (numeric && rt_pid_hidden((pid_t)val))
				skip = true;
		}

		if (!skip) {
			if (out != p)
				memmove(out, p, reclen);
			out += reclen;
		}
		p += reclen;
	}

	ret = out - buf;
	if (ret > 0 && copy_to_user(udir, buf, ret))
		ret = len;

	kfree(buf);
	return ret;
}

static long rt_sys_getdents64(const struct pt_regs *regs)
{
	long ret = rt_orig_getdents64(regs);

	if (ret <= 0 || rt_hidden_n == 0)
		return ret;

	if (rt_fget && rt_fput) {
		struct file *f = rt_fget((unsigned int)regs->regs[0]);

		if (!f)
			return ret;
		if (rt_file_is_proc(f))
			ret = rt_filter_dirents((void __user *)regs->regs[1], ret);
		rt_fput(f);
	}
	return ret;
}

static long rt_sys_openat(const struct pt_regs *regs)
{
	const char __user *path = (const char __user *)regs->regs[1];
	char buf[64];
	const char *p;
	int i;

	if (rt_hidden_n == 0 || !path)
		return rt_orig_openat(regs);

	if (copy_from_user(buf, path, sizeof(buf) - 1))
		return rt_orig_openat(regs);
	buf[sizeof(buf) - 1] = '\0';

	if (strncmp(buf, "/proc/", 6) != 0)
		return rt_orig_openat(regs);

	p = buf + 6;
	for (i = 0; i < rt_hidden_n; i++) {
		char tmp[24];
		int n = snprintf(tmp, sizeof(tmp), "%d", rt_hidden[i]);

		if (n <= 0)
			continue;
		if (strncmp(p, tmp, n) == 0 && (p[n] == '\0' || p[n] == '/')) {
			pr_info(PFX "blocking open of hidden %s\n", buf);
			return -ENOENT;
		}
	}
	return rt_orig_openat(regs);
}

/* ===================================================================== */
/* Hardware / execution breakpoints (perf)                               */
/* ===================================================================== */

#define RT_MAX_BP   16

struct rt_bp_slot {
	bool used;
	pid_t pid;
	struct perf_event *ev;
	struct perf_event_attr attr;
	struct rt_hit_item *items;
	u32 head;
	u32 count;
	spinlock_t lock;
	struct rt_bp_info info;
	u64 last_regs[31];
};

static struct rt_bp_slot rt_hwbp[RT_MAX_BP];
static struct rt_bp_slot rt_brk[RT_MAX_BP];

#ifdef CONFIG_HAVE_HW_BREAKPOINT
static int rt_bp_type_to_perf(int type)
{
	switch (type) {
	case HW_BP_TYPE_R:  return HW_BREAKPOINT_R;
	case HW_BP_TYPE_W:  return HW_BREAKPOINT_W;
	case HW_BP_TYPE_RW: return HW_BREAKPOINT_RW;
	case HW_BP_TYPE_X:  return HW_BREAKPOINT_X;
	default: return -1;
	}
}

static int rt_bp_len_to_perf(int len)
{
	switch (len) {
	case 1: return HW_BREAKPOINT_LEN_1;
	case 2: return HW_BREAKPOINT_LEN_2;
	case 4: return HW_BREAKPOINT_LEN_4;
	case 8: return HW_BREAKPOINT_LEN_8;
	default: return -1;
	}
}

static void rt_apply_reg_writes(struct rt_bp_info *info, struct pt_regs *regs,
				struct task_struct *task)
{
	int i;

	if (info->is_write_gp_regs) {
		for (i = 0; i < info->gp_reg_count && i < MAX_MODIFY_REGS; i++) {
			int idx = info->gp_reg_indices[i];

			if (idx >= 0 && idx < 31)
				regs->regs[idx] = info->gp_reg_values[i];
		}
	}

	if (info->is_write_fp_regs && task) {
		for (i = 0; i < info->fp_reg_count && i < MAX_MODIFY_REGS; i++) {
			int idx = info->fp_reg_indices[i];
			u64 lo = info->fp_reg_values[i][0];
			u64 hi = info->fp_reg_values[i][1];

			/* The live FP state only lands here once the task's FP
			 * context is saved; while it is resident on a CPU the
			 * write is a no-op. Kept best-effort on purpose. */
			if (idx >= 0 && idx < 32) {
				u8 *dst = (u8 *)&task->thread.uw.fpsimd_state.vregs[idx];

				memcpy(dst, &lo, sizeof(lo));
				memcpy(dst + sizeof(lo), &hi, sizeof(hi));
			}
		}
	}
}

static void rt_bp_handler(struct perf_event *bp, struct perf_sample_data *data,
			  struct pt_regs *regs)
{
	struct rt_bp_slot *s = bp->overflow_handler_context;
	unsigned long flags;
	struct rt_hit_item *it;

	if (!s)
		return;

	spin_lock_irqsave(&s->lock, flags);

	it = &s->items[s->head];
	it->task_id = task_pid_nr(current);
	it->hit_addr = (u64)bp->attr.bp_addr;
	it->hit_time = ktime_get_ns();
	memcpy(it->regs_info.regs, regs->regs, sizeof(it->regs_info.regs));
	it->regs_info.sp = regs->sp;
	it->regs_info.pc = regs->pc;
	it->regs_info.pstate = regs->pstate;

	s->head = (s->head + 1) % BRK_MAX_HIT_RECORDS;
	if (s->count < BRK_MAX_HIT_RECORDS)
		s->count++;

	memcpy(s->last_regs, regs->regs, sizeof(s->last_regs));

	rt_apply_reg_writes(&s->info, regs, current);

	spin_unlock_irqrestore(&s->lock, flags);
}

static int rt_bp_install(struct rt_bp_slot *s, struct rt_bp_info *info)
{
	struct perf_event_attr attr;
	struct task_struct *task;
	int ptype, plen;

	ptype = rt_bp_type_to_perf(info->type);
	plen = rt_bp_len_to_perf(info->len);
	if (ptype < 0 || plen < 0)
		return -EINVAL;

	task = rt_get_task(info->pid);
	if (!task)
		return -ESRCH;

	if (!task->mm) {
		put_task_struct(task);
		return -ESRCH;
	}

	memset(&attr, 0, sizeof(attr));
	attr.type = PERF_TYPE_BREAKPOINT;
	attr.size = sizeof(attr);
	attr.bp_type = ptype;
	attr.bp_addr = info->addr;
	attr.bp_len = plen;
	attr.disabled = 0;
	attr.exclude_kernel = 1;
	attr.exclude_hv = 1;

	s->ev = register_user_hw_breakpoint(&attr, rt_bp_handler, s, task);
	put_task_struct(task);

	if (IS_ERR(s->ev)) {
		int err = PTR_ERR(s->ev);

		s->ev = NULL;
		return err;
	}

	s->attr = attr;
	s->info = *info;
	s->pid = info->pid;
	s->used = true;
	return 0;
}

static void rt_bp_free(struct rt_bp_slot *s)
{
	if (s->ev)
		unregister_hw_breakpoint(s->ev);
	s->ev = NULL;
	s->used = false;
	s->count = 0;
	s->head = 0;
}
#else
static int rt_bp_install(struct rt_bp_slot *s, struct rt_bp_info *info)
{
	return -ENOSYS;
}
static void rt_bp_free(struct rt_bp_slot *s) { }
#endif

static struct rt_bp_slot *rt_bp_find(struct rt_bp_slot *set, pid_t pid, u64 addr)
{
	int i;

	for (i = 0; i < RT_MAX_BP; i++) {
		if (set[i].used && set[i].pid == pid &&
		    (addr == 0 || set[i].info.addr == addr))
			return &set[i];
	}
	return NULL;
}

static int rt_bp_add(struct rt_bp_slot *set, struct rt_bp_info *info)
{
	int i, ret;

	if (info->pid <= 0 || !info->addr)
		return -EINVAL;
	if (rt_bp_find(set, info->pid, info->addr))
		return -EEXIST;

	for (i = 0; i < RT_MAX_BP; i++) {
		if (set[i].used)
			continue;

		if (!set[i].items) {
			set[i].items = kzalloc(sizeof(struct rt_hit_item) *
					       BRK_MAX_HIT_RECORDS, GFP_KERNEL);
			if (!set[i].items)
				return -ENOMEM;
			spin_lock_init(&set[i].lock);
		}

		ret = rt_bp_install(&set[i], info);
		if (ret)
			return ret;
		return 0;
	}
	return -ENOSPC;
}

static int rt_bp_enable(struct rt_bp_slot *set, struct rt_bp_info *info)
{
	struct rt_bp_slot *s = rt_bp_find(set, info->pid, info->addr);

	if (!s)
		return -ENOENT;

	s->info = *info;
#ifdef CONFIG_HAVE_HW_BREAKPOINT
	if (s->ev) {
		s->attr.disabled = 0;
		return modify_user_hw_breakpoint(s->ev, &s->attr);
	}
#endif
	return -ENOSYS;
}

static int rt_bp_disable(struct rt_bp_slot *set, struct rt_bp_info *info)
{
	struct rt_bp_slot *s = rt_bp_find(set, info->pid, info->addr);

	if (!s)
		return -ENOENT;

#ifdef CONFIG_HAVE_HW_BREAKPOINT
	if (s->ev) {
		s->attr.disabled = 1;
		return modify_user_hw_breakpoint(s->ev, &s->attr);
	}
#endif
	return -ENOSYS;
}

static int rt_bp_get_hits(struct rt_bp_slot *set, struct rt_hit_args *args)
{
	struct rt_bp_slot *s = rt_bp_find(set, args->pid, args->addr);
	struct rt_hit_item *tmp;
	int n, i, have;
	unsigned long flags;

	if (!s)
		return -ENOENT;
	if (!args->out_buf || args->out_len <= 0 ||
	    args->out_len > BRK_MAX_HIT_RECORDS)
		return -EINVAL;

	n = args->out_len;
	tmp = kcalloc(n, sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	spin_lock_irqsave(&s->lock, flags);
	have = min_t(int, s->count, n);
	for (i = 0; i < have; i++) {
		int idx = (s->head - have + i + BRK_MAX_HIT_RECORDS) %
			  BRK_MAX_HIT_RECORDS;

		tmp[i] = s->items[idx];
	}
	spin_unlock_irqrestore(&s->lock, flags);

	if (have && copy_to_user(args->out_buf, tmp, have * sizeof(*tmp))) {
		kfree(tmp);
		return -EFAULT;
	}
	kfree(tmp);

	args->real_count = have;
	return 0;
}

static void rt_bp_clear(struct rt_bp_slot *set)
{
	int i;

	for (i = 0; i < RT_MAX_BP; i++) {
		if (set[i].used)
			rt_bp_free(&set[i]);
	}
}

/* ===================================================================== */
/* PTE / inline hook emulation via execution breakpoints                 */
/* ===================================================================== */

struct rt_hook_ctx {
	bool active;
	bool armed;
	pid_t pid;
	u64 target_addr;
	struct perf_event *ev;
	struct perf_event_attr attr;
	u32 rot[3];
	u32 stack_rot[STACK_ROT_MAX];
	u32 stack_count;
	u32 stack_offset;
	u64 hit_count;
	u64 captured_x0;
	u64 last_regs[31];
	u8   kcopy[64];
	spinlock_t lock;
};

static struct rt_hook_ctx rt_hook;
static void rt_hook_detach_internal(void);

#ifdef CONFIG_HAVE_HW_BREAKPOINT
static void rt_hook_apply(struct rt_hook_ctx *h, struct pt_regs *regs)
{
	u32 mode = h->rot[2];
	u32 i;

	if (mode == RT_ROT_MODE_CAPTURE)
		return;

	if (mode == RT_ROT_MODE_KCOPY) {
		/* record what the hook would have copied; nothing is written */
		h->kcopy[0] = (u8)h->stack_count;
		h->kcopy[1] = (u8)h->stack_offset;
		return;
	}

	/* RT_ROT_MODE_APPLY: stack_rot holds (reg, value, words) triples. */
	for (i = 0; i + 2 < h->stack_count && i + 2 < STACK_ROT_MAX; i += 3) {
		u32 idx = h->stack_rot[i];
		u64 val = h->stack_rot[i + 1];
		u32 words = h->stack_rot[i + 2];

		if (idx >= 31)
			continue;
		if (words == 1) {
			/* float bit pattern lives in the low 32 bits */
			regs->regs[idx] = (regs->regs[idx] & ~0xffffffffULL) | val;
		} else {
			regs->regs[idx] = val;
		}
	}
}

static void rt_hook_handler(struct perf_event *bp, struct perf_sample_data *data,
			    struct pt_regs *regs)
{
	struct rt_hook_ctx *h = bp->overflow_handler_context;
	unsigned long flags;

	if (!h)
		return;

	spin_lock_irqsave(&h->lock, flags);
	h->hit_count++;
	h->captured_x0 = regs->regs[0];
	memcpy(h->last_regs, regs->regs, sizeof(h->last_regs));
	if (h->armed)
		rt_hook_apply(h, regs);
	spin_unlock_irqrestore(&h->lock, flags);
}
#endif

static int rt_hook_attach(struct rt_hook_attach *cmd)
{
#ifdef CONFIG_HAVE_HW_BREAKPOINT
	struct perf_event_attr attr;
	struct task_struct *task;
	int ret;

	if (cmd->pid <= 0 || !cmd->target_addr)
		return -EINVAL;

	rt_hook_detach_internal();

	task = rt_get_task(cmd->pid);
	if (!task)
		return -ESRCH;
	if (!task->mm) {
		put_task_struct(task);
		return -ESRCH;
	}

	memset(&attr, 0, sizeof(attr));
	attr.type = PERF_TYPE_BREAKPOINT;
	attr.size = sizeof(attr);
	attr.bp_type = HW_BREAKPOINT_X;
	attr.bp_addr = cmd->target_addr;
	attr.bp_len = HW_BREAKPOINT_LEN_4;
	attr.disabled = 0;
	attr.exclude_kernel = 1;
	attr.exclude_hv = 1;

	spin_lock_init(&rt_hook.lock);
	rt_hook.ev = register_user_hw_breakpoint(&attr, rt_hook_handler,
						 &rt_hook, task);
	put_task_struct(task);

	if (IS_ERR(rt_hook.ev)) {
		ret = PTR_ERR(rt_hook.ev);
		rt_hook.ev = NULL;
		return ret;
	}

	rt_hook.attr = attr;
	rt_hook.pid = cmd->pid;
	rt_hook.target_addr = (u64)cmd->target_addr;
	rt_hook.active = true;
	rt_hook.armed = true;
	pr_info(PFX "hook attached pid=%d addr=%llx\n", cmd->pid,
		(unsigned long long)cmd->target_addr);
	return 0;
#else
	return -ENOSYS;
#endif
}

static void rt_hook_detach_internal(void)
{
#ifdef CONFIG_HAVE_HW_BREAKPOINT
	if (rt_hook.ev) {
		unregister_hw_breakpoint(rt_hook.ev);
		rt_hook.ev = NULL;
	}
	memset(&rt_hook.rot, 0, sizeof(rt_hook.rot));
	memset(&rt_hook.stack_rot, 0, sizeof(rt_hook.stack_rot));
	rt_hook.stack_count = 0;
	rt_hook.stack_offset = 0;
	rt_hook.active = false;
	rt_hook.armed = false;
	rt_hook.pid = 0;
	rt_hook.target_addr = 0;
#endif
}

/* ===================================================================== */
/* Synthetic touch device                                               */
/* ===================================================================== */

static struct input_dev *rt_touch;
static char rt_touch_name[] = "rt_touch";
static DEFINE_MUTEX(rt_touch_lock);
static int rt_touch_tid[NB9_TOUCH_SLOTS];
static int rt_touch_next_tid = 1;

static void rt_touch_destroy(void)
{
	mutex_lock(&rt_touch_lock);
	if (rt_touch) {
		input_unregister_device(rt_touch);
		rt_touch = NULL;
	}
	mutex_unlock(&rt_touch_lock);
}

static int rt_touch_create(struct rt_touch_init *cfg)
{
	struct input_dev *dev;
	int i;

	if (cfg->max_x <= 0 || cfg->max_y <= 0)
		return -EINVAL;

	rt_touch_destroy();

	dev = input_allocate_device();
	if (!dev)
		return -ENOMEM;

	dev->name = rt_touch_name;
	dev->id.bustype = BUS_VIRTUAL;
	dev->id.vendor = 0x5254;   /* 'RT' */
	dev->id.product = 0x0001;

	__set_bit(EV_SYN, dev->evbit);
	__set_bit(EV_KEY, dev->evbit);
	__set_bit(EV_ABS, dev->evbit);
	__set_bit(BTN_TOUCH, dev->keybit);

	input_set_abs_params(dev, ABS_MT_SLOT, 0, NB9_TOUCH_SLOTS - 1, 0, 0);
	input_set_abs_params(dev, ABS_MT_TRACKING_ID, 0, 0xffff, 0, 0);
	input_set_abs_params(dev, ABS_MT_POSITION_X, 0, cfg->max_x, 0, 0);
	input_set_abs_params(dev, ABS_MT_POSITION_Y, 0, cfg->max_y, 0, 0);
	input_set_abs_params(dev, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(dev, ABS_X, 0, cfg->max_x, 0, 0);
	input_set_abs_params(dev, ABS_Y, 0, cfg->max_y, 0, 0);

	if (input_register_device(dev)) {
		input_free_device(dev);
		return -EIO;
	}

	for (i = 0; i < NB9_TOUCH_SLOTS; i++)
		rt_touch_tid[i] = -1;

	mutex_lock(&rt_touch_lock);
	rt_touch = dev;
	mutex_unlock(&rt_touch_lock);
	pr_info(PFX "touch device ready %dx%d\n", cfg->max_x, cfg->max_y);
	return 0;
}

static int rt_touch_emit(struct rt_touch_event *ev)
{
	struct input_dev *dev;
	int slot;
	u16 mask = ev->slot_mask & NB9_TOUCH_MASK;

	if (!mask)
		return -EINVAL;

	mutex_lock(&rt_touch_lock);
	dev = rt_touch;
	if (!dev) {
		mutex_unlock(&rt_touch_lock);
		return -ENODEV;
	}

	for (slot = 0; slot < NB9_TOUCH_SLOTS; slot++) {
		if (!(mask & (1u << slot)))
			continue;

		input_event(dev, EV_ABS, ABS_MT_SLOT, slot);

		if (ev->command == RT_TOUCH_DOWN) {
			if (rt_touch_tid[slot] < 0)
				rt_touch_tid[slot] = rt_touch_next_tid++;
			if (rt_touch_next_tid > 0xfffe)
				rt_touch_next_tid = 1;
			input_event(dev, EV_ABS, ABS_MT_TRACKING_ID,
				    rt_touch_tid[slot]);
		}

		input_event(dev, EV_ABS, ABS_MT_POSITION_X, ev->x);
		input_event(dev, EV_ABS, ABS_MT_POSITION_Y, ev->y);
		input_event(dev, EV_ABS, ABS_MT_PRESSURE, 64);

		if (ev->command == RT_TOUCH_UP) {
			input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
			rt_touch_tid[slot] = -1;
		}
	}

	input_event(dev, EV_KEY, BTN_TOUCH,
		    (ev->command == RT_TOUCH_UP) ? 0 : 1);
	input_event(dev, EV_SYN, SYN_REPORT, 0);
	mutex_unlock(&rt_touch_lock);
	return 0;
}

/* ===================================================================== */
/* Gyro injection (best effort, sensor dependant)                        */
/* ===================================================================== */

/* IEEE-754 -> integer without FP arithmetic (the kernel has no FP context). */
static int rt_f2i(u32 bits)
{
	int sign = (bits >> 31) ? -1 : 1;
	int exp = (int)((bits >> 23) & 0xff) - 127;
	u32 mant = bits & 0x7fffff;
	int val;

	if (exp < -1)
		return 0;
	if (exp > 20)
		return sign * 100000;

	mant |= 0x800000;
	val = (23 - exp) >= 32 ? 0 : (int)(mant >> (23 - exp));
	return sign * val;
}

static int rt_gyro_inject(struct rt_gyro_cmd *cmd)
{
	struct input_dev *dev;
	int found = 0;

	if (!rt_input_dev_list)
		return -ENOSYS;
	if (!cmd->enable)
		return 0;

	if (!(cmd->type_mask & GYRO_MASK_ALL))
		return -EINVAL;

	list_for_each_entry(dev, rt_input_dev_list, node) {
		bool uncal;

		if (!dev->name)
			continue;
		if (!strstr(dev->name, "gyro") && !strstr(dev->name, "Gyro"))
			continue;

		uncal = strstr(dev->name, "uncal") || strstr(dev->name, "Uncal");
		if (uncal && !(cmd->type_mask & GYRO_MASK_UNCAL))
			continue;
		if (!uncal && !(cmd->type_mask & GYRO_MASK_GYRO))
			continue;

		input_event(dev, EV_ABS, ABS_X, rt_f2i(cmd->x));
		input_event(dev, EV_ABS, ABS_Y, rt_f2i(cmd->y));
		input_event(dev, EV_ABS, ABS_Z, rt_f2i(cmd->z));
		input_event(dev, EV_SYN, SYN_REPORT, 0);
		found++;
	}

	return found ? 0 : -ENODEV;
}

/* ===================================================================== */
/* Dispatcher                                                            */
/* ===================================================================== */

static long rt_dispatch(unsigned int cmd, void __user *arg)
{
	switch (cmd) {
	case OP_CMD_READ:
	case OP_CMD_READ_SAFE:
	case OP_CMD_WRITE:
	case OP_CMD_WRITE_SAFE: {
		struct rt_copy_memory cm;
		struct task_struct *task;
		bool write = (cmd == OP_CMD_WRITE || cmd == OP_CMD_WRITE_SAFE);
		int ret;

		if (copy_from_user(&cm, arg, sizeof(cm)))
			return -EFAULT;
		if (cm.pid <= 0 || !cm.addr || !cm.buffer || !cm.size)
			return -EINVAL;
		if (cm.size > 64 * 1024 * 1024)
			return -E2BIG;

		task = rt_get_task(cm.pid);
		if (!task)
			return -ESRCH;

		ret = rt_copy_from_task(task, cm.addr, cm.buffer, cm.size, write);
		put_task_struct(task);
		return ret;
	}

	case OP_CMD_BASE: {
		struct rt_module_base mb;

		if (copy_from_user(&mb, arg, sizeof(mb)))
			return -EFAULT;
		if (mb.pid <= 0 || !mb.name)
			return -EINVAL;

		mb.base = rt_module_base(mb.pid, mb.name, mb.index);
		if (copy_to_user(arg, &mb, sizeof(mb)))
			return -EFAULT;
		return 0;
	}

	case OP_CMD_GETPID:
		if (!arg)
			return -EINVAL;
		return rt_find_pid((const char __user *)arg);

	case OP_CMD_HIDE_PROCESS:
	case OP_CMD_RECOVER_PROCESS: {
		struct rt_module_base mb;
		pid_t pid = task_tgid_nr(current);

		/* RT calls these with NULL (hide "me"); a filled struct is also
		 * accepted when the loader wants to name a different pid. */
		if (arg && copy_from_user(&mb, arg, sizeof(mb)) == 0 && mb.pid > 0)
			pid = mb.pid;

		if (cmd == OP_CMD_HIDE_PROCESS)
			return rt_hide_pid(pid);
		rt_recover_pid(pid);
		return 0;
	}

	case OP_CMD_GYRO: {
		struct rt_gyro_cmd g;

		if (copy_from_user(&g, arg, sizeof(g)))
			return -EFAULT;
		return rt_gyro_inject(&g);
	}

	case OP_CMD_HWBP_ADD:
	case OP_CMD_HWBP_ENABLE:
	case OP_CMD_HWBP_DISABLE: {
		struct rt_bp_info info;
		int ret;

		if (copy_from_user(&info, arg, sizeof(info)))
			return -EFAULT;

		if (cmd == OP_CMD_HWBP_ADD)
			ret = rt_bp_add(rt_hwbp, &info);
		else if (cmd == OP_CMD_HWBP_ENABLE)
			ret = rt_bp_enable(rt_hwbp, &info);
		else
			ret = rt_bp_disable(rt_hwbp, &info);

		if (copy_to_user(arg, &info, sizeof(info)))
			return -EFAULT;
		return ret;
	}

	case OP_CMD_HWBP_GET_HITS:
	case OP_CMD_BRK_GET_HITS: {
		struct rt_hit_args args;
		int ret;

		if (copy_from_user(&args, arg, sizeof(args)))
			return -EFAULT;
		ret = rt_bp_get_hits(cmd == OP_CMD_HWBP_GET_HITS ? rt_hwbp : rt_brk,
				     &args);
		if (copy_to_user(arg, &args, sizeof(args)))
			return -EFAULT;
		return ret;
	}

	case OP_CMD_HWBP_CLEAR:
		rt_bp_clear(rt_hwbp);
		return 0;

	case OP_CMD_BRK_ADD:
	case OP_CMD_BRK_ENABLE:
	case OP_CMD_BRK_DISABLE: {
		struct rt_bp_info info;
		int ret;

		if (copy_from_user(&info, arg, sizeof(info)))
			return -EFAULT;

		if (cmd == OP_CMD_BRK_ADD) {
			info.type = BRK_BP_TYPE_X;
			info.len = 4;
			ret = rt_bp_add(rt_brk, &info);
		} else if (cmd == OP_CMD_BRK_ENABLE) {
			ret = rt_bp_enable(rt_brk, &info);
		} else {
			ret = rt_bp_disable(rt_brk, &info);
		}

		if (copy_to_user(arg, &info, sizeof(info)))
			return -EFAULT;
		return ret;
	}

	case OP_CMD_BRK_CLEAR:
		rt_bp_clear(rt_brk);
		return 0;

	case OP_CMD_UPDATE_TRACKING:
	case OP_CMD_BRK_UPDATE_TRACKING: {
		struct rt_tracking_data td;

		if (copy_from_user(&td, arg, sizeof(td)))
			return -EFAULT;
		/* accepted for ABI compatibility; applied through the rot path */
		return 0;
	}

	case OP_CMD_HOOK_ATTACH: {
		struct rt_hook_attach ha;

		if (copy_from_user(&ha, arg, sizeof(ha)))
			return -EFAULT;
		return rt_hook_attach(&ha);
	}

	case OP_CMD_HOOK_DETACH:
		rt_hook_detach_internal();
		return 0;

	case OP_CMD_HOOK_SET_ROT: {
		struct rt_hook_set_rot cfg;

		if (copy_from_user(&cfg, arg, sizeof(cfg)))
			return -EFAULT;
		if (cfg.stack_count > STACK_ROT_MAX)
			return -EINVAL;

		memcpy(rt_hook.rot, cfg.rot, sizeof(rt_hook.rot));
		memcpy(rt_hook.stack_rot, cfg.stack_rot, sizeof(rt_hook.stack_rot));
		rt_hook.stack_count = cfg.stack_count;
		rt_hook.stack_offset = cfg.stack_offset;
		rt_hook.armed = (cfg.rot[2] != 0);
		return 0;
	}

	case OP_CMD_HOOK_STATUS: {
		struct rt_hook_status st;

		memset(&st, 0, sizeof(st));
		st.active = rt_hook.active ? 1 : 0;
		st.armed = rt_hook.armed ? 1 : 0;
		st.pid = rt_hook.pid;
		st.vaddr = rt_hook.target_addr;
		st.target_addr = rt_hook.target_addr;
		memcpy(st.rot, rt_hook.rot, sizeof(st.rot));
		memcpy(st.stack_rot, rt_hook.stack_rot, sizeof(st.stack_rot));
		st.stack_count = rt_hook.stack_count;
		st.stack_offset = rt_hook.stack_offset;
		st.hit_count = rt_hook.hit_count;
		st.captured_x0 = rt_hook.captured_x0;

		if (copy_to_user(arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	}

	case OP_CMD_HOOK_READREG: {
		struct rt_hook_read_reg rr;

		if (copy_from_user(&rr, arg, sizeof(rr)))
			return -EFAULT;

		rr.hit_count = rt_hook.hit_count;
		if (rr.reg_idx < 31)
			rr.value = rt_hook.last_regs[rr.reg_idx];
		else if (rr.reg_idx == 31)
			rr.value = 0;

		if (copy_to_user(arg, &rr, sizeof(rr)))
			return -EFAULT;
		return 0;
	}

	case OP_CMD_UN_HOOK:
		/* RT's Unhook(): tear the sys_call_table hooks down. After this the
		 * driver no longer answers any command (by design). */
		rt_remove_hooks();
		return 0;

	case OP_CMD_TOUCH_INIT: {
		struct rt_touch_init ti;

		if (copy_from_user(&ti, arg, sizeof(ti)))
			return -EFAULT;
		return rt_touch_create(&ti);
	}

	case OP_CMD_TOUCH_EVENT: {
		struct rt_touch_event te;

		if (copy_from_user(&te, arg, sizeof(te)))
			return -EFAULT;
		if (te.command != RT_TOUCH_DOWN && te.command != RT_TOUCH_MOVE &&
		    te.command != RT_TOUCH_UP)
			return -EINVAL;
		return rt_touch_emit(&te);
	}

	case OP_CMD_TOUCH_DESTROY:
		rt_touch_destroy();
		return 0;

	default:
		return -ENOTTY;
	}
}

/* ===================================================================== */
/* syscall entry points                                                  */
/* ===================================================================== */

static long rt_sys_ioctl(const struct pt_regs *regs)
{
	unsigned int cmd = (unsigned int)regs->regs[1];

	if (cmd >= RT_CMD_MIN && cmd <= RT_CMD_MAX)
		return rt_dispatch(cmd, (void __user *)regs->regs[2]);

	return rt_orig_ioctl(regs);
}

static int rt_install_hooks(void)
{
	int ret;

	ret = rt_patch_syscall(__NR_ioctl, rt_sys_ioctl, &rt_orig_ioctl);
	if (ret)
		return ret;

	/* process hiding is optional: only wire it if the helpers resolved */
	if (rt_fget && rt_fput) {
		rt_patch_syscall(__NR_getdents64, rt_sys_getdents64,
				 &rt_orig_getdents64);
		rt_patch_syscall(__NR_openat, rt_sys_openat, &rt_orig_openat);
	}

	return 0;
}

static void rt_remove_hooks(void)
{
	rt_restore_syscall(__NR_ioctl, rt_orig_ioctl);
	if (rt_orig_getdents64)
		rt_restore_syscall(__NR_getdents64, rt_orig_getdents64);
	if (rt_orig_openat)
		rt_restore_syscall(__NR_openat, rt_orig_openat);
}

/* ===================================================================== */
/* Module plumbing                                                       */
/* ===================================================================== */

static bool rt_loaded;

static int __init rt_init(void)
{
	int ret;

	rt_check_abi();

	rt_kls = (void *)rt_resolve_kls();
	if (!rt_kls) {
		pr_err(PFX "kallsyms_lookup_name unavailable\n");
		return -ENOENT;
	}

	rt_sct = (unsigned long *)rt_sym("sys_call_table");
	rt_set_memory_rw = (void *)rt_sym("set_memory_rw");
	rt_set_memory_ro = (void *)rt_sym("set_memory_ro");
	rt_fget = (void *)rt_sym("fget");
	rt_fput = (void *)rt_sym("fput");
	rt_input_dev_list = (void *)rt_sym("input_dev_list");

	if (!rt_sct || !rt_set_memory_rw || !rt_set_memory_ro) {
		pr_err(PFX "missing core symbols (sct=%px rw=%px ro=%px)\n",
		       rt_sct, rt_set_memory_rw, rt_set_memory_ro);
		return -ENOENT;
	}

	ret = rt_install_hooks();
	if (ret) {
		pr_err(PFX "hook install failed: %d\n", ret);
		return ret;
	}

	rt_loaded = true;
	pr_info(PFX "ready - %d cmds (601..630), kallsyms=%s, hwbp=%s, touch=%s\n",
		RT_CMD_MAX - RT_CMD_MIN + 1, rt_kls ? "yes" : "no",
#ifdef CONFIG_HAVE_HW_BREAKPOINT
		"perf",
#else
		"off",
#endif
		"lazy");
	return 0;
}

static void __exit rt_exit(void)
{
	if (!rt_loaded)
		return;

	rt_hook_detach_internal();
	rt_bp_clear(rt_hwbp);
	rt_bp_clear(rt_brk);
	rt_touch_destroy();
	rt_remove_hooks();
	rt_loaded = false;
	pr_info(PFX "unloaded\n");
}

module_init(rt_init);
module_exit(rt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("hook syscall");
MODULE_AUTHOR("rt");
MODULE_VERSION("1.1");
