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

#include "p_drv.h"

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
static bool p_task_name_match(struct task_struct *t, const char *name)
{
	char buf[256];
	int n;
	char *base;

	if (!strcmp(t->comm, name))
		return true;
	if (!t->mm)
		return false;

	n = access_process_vm(t, t->mm->arg_start, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return false;
	buf[n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1] = 0;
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
/* raw read / write                                                    */
/* ------------------------------------------------------------------ */
static long p_mem_xfer(u32 pid, u64 addr, u64 ubuf, u64 size, bool write)
{
	struct task_struct *task;
	void *kbuf;
	u64 done = 0;
	int ret = 0;
	const size_t chunk = 0x10000;

	if (!addr || !ubuf || !size)
		return -EINVAL;
	if (size > (64ull << 20))
		return -EINVAL;

	task = p_task_get(pid);
	if (!task)
		return -ESRCH;

	kbuf = kmalloc(chunk, GFP_KERNEL);
	if (!kbuf) {
		p_task_put(task);
		return -ENOMEM;
	}

	while (done < size) {
		size_t n = min_t(u64, chunk, size - done);
		int got;

		if (write) {
			if (copy_from_user(kbuf, (void __user *)(ubuf + done), n)) {
				ret = -EFAULT;
				break;
			}
			got = access_process_vm(task, addr + done, kbuf, n,
						FOLL_FORCE | FOLL_WRITE);
		} else {
			got = access_process_vm(task, addr + done, kbuf, n,
						FOLL_FORCE);
		}
		if (got <= 0) {
			ret = -EIO;
			break;
		}
		if (!write) {
			if (copy_to_user((void __user *)(ubuf + done), kbuf, got)) {
				ret = -EFAULT;
				break;
			}
		}
		done += got;
		if ((size_t)got < n)
			break;
	}

	kfree(kbuf);
	p_task_put(task);
	if (ret)
		return ret;
	return done == size ? 0 : -EIO;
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
	struct p_batch_item *items = NULL;
	struct task_struct *task;
	u8 *tmp = NULL;
	u64 total = 0;
	u32 i;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.count == 0 || req.count > P_MAX_BATCH_READ)
		return -EINVAL;
	if (!req.items || !req.buf)
		return -EINVAL;

	items = memdup_user((void __user *)req.items,
			    sizeof(*items) * req.count);
	if (IS_ERR(items))
		return PTR_ERR(items);

	for (i = 0; i < req.count; i++) {
		if (!items[i].size) {
			ret = -EINVAL;
			goto out;
		}
		total += items[i].size;
		if (total > P_BATCH_DATA_SIZE) {
			ret = -EINVAL;
			goto out;
		}
	}
	if (req.len < total) {
		ret = -EINVAL;
		goto out;
	}

	task = p_task_get(req.pid);
	if (!task) {
		ret = -ESRCH;
		goto out;
	}

	tmp = kzalloc(total, GFP_KERNEL);
	if (!tmp) {
		ret = -ENOMEM;
		p_task_put(task);
		goto out;
	}

	total = 0;
	for (i = 0; i < req.count; i++) {
		int got = access_process_vm(task, items[i].addr, tmp + total,
					    items[i].size, FOLL_FORCE);
		if (got != (int)items[i].size) {
			ret = -EIO;
			break;
		}
		total += items[i].size;
	}
	p_task_put(task);
	if (!ret && copy_to_user((void __user *)req.buf, tmp, total))
		ret = -EFAULT;
	kfree(tmp);
out:
	kfree(items);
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
	req.value = leader ? leader->thread.uw.tp_value : 0;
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
	req.value = t->thread.uw.tp_value;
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
void p_record_from_regs(struct p_bp_record *rec, const struct pt_regs *regs,
			u64 pc, u64 orig_x0, int syscallno)
{
	int i;

	memset(rec, 0, sizeof(*rec));
	rec->hit_count = 1;
	rec->pc = pc;
	rec->lr = regs->regs[30];
	rec->sp = regs->sp;
	rec->orig_x0 = orig_x0;
	rec->syscallno = syscallno;
	rec->pstate = regs->pstate;
	for (i = 0; i < 30; i++)
		rec->x[i] = regs->regs[i];
	rec->fpsr = 0;
	rec->fpcr = 0;
}

/*
 * Apply the mask write operations to the live pt_regs.
 * mask has 2 bits per register: 0 none, 1 read, 2 write.
 */
void p_record_apply_mask(struct p_bp_record *rec, struct pt_regs *regs)
{
	int i;

	for (i = 0; i < 30; i++) {
		int byte = i >> 2;
		int off = (i & 3) << 1;
		u8 op = (rec->mask[byte] >> off) & 0x3;

		if (op == P_BP_OP_WRITE)
			regs->regs[i] = rec->x[i];
	}
	/* PC */
	{
		int byte = 0 >> 2, off = 0;
		u8 op = (rec->mask[byte] >> off) & 0x3;
		if (op == P_BP_OP_WRITE)
			regs->pc = rec->pc;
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
