// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — IPI register access and periodic register sampler (4.19.325)
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/smp.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <asm/processor.h>
#include <asm/fpsimd.h>

#include "p_drv.h"

#define P_IPI_OP_REG	1
#define P_IPI_OP_PC	2

struct p_ipi_call {
	u32 tid;
	int op;			/* 0 read, 1 write reg, 2 write pc, 3 write q */
	u32 arg0;
	u64 arg1;
	u8 qval[16];
	struct p_ipi_regs regs;
	struct p_ipi_fp_regs fp;
	bool ok;
	bool fp_valid;
};

/* ------------------------------------------------------------------ */
static void p_ipi_fill_regs(struct p_ipi_regs *out, struct pt_regs *r)
{
	int i;

	memset(out, 0, sizeof(*out));
	if (!r)
		return;
	for (i = 0; i < 31; i++)
		out->x[i] = r->regs[i];
	out->sp = r->sp;
	out->pc = r->pc;
	out->pstate = r->pstate;
	out->valid = 1;
	out->is_user = ((r->pstate & 0xf) == 0) ? 1 : 0;
}

static void p_ipi_smp_fn(void *info)
{
	struct p_ipi_call *c = info;
	struct task_struct *cur = current;
	struct pt_regs *regs;

	if (cur->pid != c->tid) {
		c->ok = false;
		return;
	}

	switch (c->op) {
	case 0: /* read regs (+fp) */
		regs = task_pt_regs(cur);
		p_ipi_fill_regs(&c->regs, regs);
		if (c->fp_valid) {
			int i;

			memset(&c->fp, 0, sizeof(c->fp));
			c->fp.gp = c->regs;
			for (i = 0; i < 32; i++)
				memcpy(c->fp.q[i],
				       (u8 *)&cur->thread.uw.fpsimd_state.vregs[i],
				       16);
			c->fp.fpsr = cur->thread.uw.fpsimd_state.fpsr;
			c->fp.fpcr = cur->thread.uw.fpsimd_state.fpcr;
			c->fp.timestamp_ns = ktime_to_ns(ktime_get());
			c->fp.valid = 1;
			c->fp.fp_source = P_IPI_FP_SOURCE_MEMORY;
		}
		c->ok = true;
		break;
	case 1: /* write gp reg */
		regs = task_pt_regs(cur);
		if (c->arg0 >= 31) {
			c->ok = false;
			break;
		}
		regs->regs[c->arg0] = c->arg1;
		c->ok = true;
		break;
	case 2: /* write pc */
		regs = task_pt_regs(cur);
		regs->pc = c->arg1;
		c->ok = true;
		break;
	case 3: /* write qreg */
		if (c->arg0 >= 32) {
			c->ok = false;
			break;
		}
		memcpy((u8 *)&cur->thread.uw.fpsimd_state.vregs[c->arg0],
		       c->qval, 16);
		c->ok = true;
		break;
	default:
		c->ok = false;
		break;
	}
}

static int p_ipi_run(struct task_struct *t, struct p_ipi_call *c)
{
	int cpu;

	if (!t)
		return -ESRCH;
	if (!t->on_cpu) {
		/* try anyway: the task may be about to run */
	}
	cpu = task_cpu(t);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	c->ok = false;
	smp_call_function_single(cpu, p_ipi_smp_fn, c, 1);
	return c->ok ? 0 : -EAGAIN;
}

/* ------------------------------------------------------------------ */
/* ioctls: register read/write                                         */
/* ------------------------------------------------------------------ */
long p_h_ipi_read_regs(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_read_regs_req req;
	struct p_ipi_call *call;
	struct task_struct *t;
	int ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.tid)
		return -EINVAL;

	call = kzalloc(sizeof(*call), GFP_KERNEL);
	if (!call)
		return -ENOMEM;
	t = p_task_get(req.tid);
	if (!t) {
		kfree(call);
		return -ESRCH;
	}
	call->tid = req.tid;
	call->op = 0;
	call->fp_valid = false;
	ret = p_ipi_run(t, call);
	p_task_put(t);
	if (ret) {
		kfree(call);
		return ret;
	}
	req.regs = call->regs;
	kfree(call);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_ipi_read_fp_regs(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_read_fp_req *req;
	struct p_ipi_call *call;
	struct task_struct *t;
	int ret;

	req = vmalloc(sizeof(*req));
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, (void __user *)arg, sizeof(*req))) {
		vfree(req);
		return -EFAULT;
	}
	if (!req->tid) {
		vfree(req);
		return -EINVAL;
	}

	call = vzalloc(sizeof(*call));
	if (!call) {
		vfree(req);
		return -ENOMEM;
	}
	t = p_task_get(req->tid);
	if (!t) {
		vfree(call);
		vfree(req);
		return -ESRCH;
	}
	call->tid = req->tid;
	call->op = 0;
	call->fp_valid = true;
	ret = p_ipi_run(t, call);
	p_task_put(t);
	if (ret) {
		vfree(call);
		vfree(req);
		return ret;
	}
	req->fp = call->fp;
	vfree(call);
	if (copy_to_user((void __user *)arg, req, sizeof(*req))) {
		vfree(req);
		return -EFAULT;
	}
	vfree(req);
	return 0;
}

static long p_ipi_write_common(unsigned long arg, int op)
{
	struct p_ipi_write_req req;
	struct p_ipi_call *call;
	struct task_struct *t;
	int ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.tid)
		return -EINVAL;

	call = kzalloc(sizeof(*call), GFP_KERNEL);
	if (!call)
		return -ENOMEM;
	call->tid = req.tid;
	if (op == P_IPI_OP_REG) {
		if (req.reg_idx >= 31) {
			kfree(call);
			return -EINVAL;
		}
		call->op = 1;
		call->arg0 = req.reg_idx;
		call->arg1 = req.value;
	} else {
		if (req.target_pc & 3) {
			kfree(call);
			return -EINVAL;
		}
		call->op = 2;
		call->arg1 = req.target_pc;
	}
	t = p_task_get(req.tid);
	if (!t) {
		kfree(call);
		return -ESRCH;
	}
	ret = p_ipi_run(t, call);
	p_task_put(t);
	req.status = call->ok ? 1 : 0;
	kfree(call);
	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_ipi_write_reg(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_write_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	/* op field of the wire struct is 1 for register writes */
	return p_ipi_write_common(arg, P_IPI_OP_REG);
}

long p_h_ipi_write_pc(struct p_conn *conn, unsigned long arg)
{
	return p_ipi_write_common(arg, P_IPI_OP_PC);
}

long p_h_ipi_write_qreg(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_write_qreg_req req;
	struct p_ipi_call *call;
	struct task_struct *t;
	int ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.tid || req.reg_idx >= 32)
		return -EINVAL;

	call = kzalloc(sizeof(*call), GFP_KERNEL);
	if (!call)
		return -ENOMEM;
	call->tid = req.tid;
	call->op = 3;
	call->arg0 = req.reg_idx;
	memcpy(call->qval, req.value, 16);

	t = p_task_get(req.tid);
	if (!t) {
		kfree(call);
		return -ESRCH;
	}
	ret = p_ipi_run(t, call);
	p_task_put(t);
	req.status = call->ok ? 1 : 0;
	kfree(call);
	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* sampler                                                             */
/* ------------------------------------------------------------------ */
static void p_ipi_sample_work(struct work_struct *w)
{
	struct p_ipi_state *st = container_of(w, struct p_ipi_state, work);
	struct p_ipi_call *call;
	struct task_struct *t;
	u64 now;
	unsigned long flags;

	if (!READ_ONCE(st->running))
		return;

	now = ktime_to_ns(ktime_get());
	if (st->tid == 0)
		return;

	call = kzalloc(sizeof(*call), GFP_KERNEL);
	if (!call)
		return;
	call->tid = st->tid;
	call->op = 0;

	t = p_task_get(st->tid);
	if (!t) {
		kfree(call);
		spin_lock_irqsave(&st->lock, flags);
		st->not_running++;
		spin_unlock_irqrestore(&st->lock, flags);
		return;
	}
	if (p_ipi_run(t, call)) {
		p_task_put(t);
		kfree(call);
		spin_lock_irqsave(&st->lock, flags);
		if (current->on_cpu)
			st->not_running++;
		else
			st->not_running++;
		spin_unlock_irqrestore(&st->lock, flags);
		return;
	}
	p_task_put(t);

	spin_lock_irqsave(&st->lock, flags);
	st->attempts++;
	if (call->regs.valid && call->regs.is_user) {
		st->valid++;
		if (st->ring && st->capacity) {
			if (st->count < st->capacity) {
				u32 idx = (st->tail + 1) % st->capacity;

				if (idx == st->head) {
					st->overwritten++;
					st->head = (st->head + 1) % st->capacity;
				}
				st->ring[st->tail] = call->regs;
				st->tail = idx;
				if (st->count < st->capacity)
					st->count++;
			}
		}
	} else {
		st->invalid++;
	}
	spin_unlock_irqrestore(&st->lock, flags);
	(void)now;
	kfree(call);
}

static enum hrtimer_restart p_ipi_timer_fn(struct hrtimer *tm)
{
	struct p_ipi_state *st = container_of(tm, struct p_ipi_state, timer);
	unsigned long flags;
	bool busy;

	if (!READ_ONCE(st->running))
		return HRTIMER_NORESTART;

	spin_lock_irqsave(&st->lock, flags);
	busy = work_pending(&st->work);
	if (busy)
		st->coalesced++;
	spin_unlock_irqrestore(&st->lock, flags);

	if (!busy)
		schedule_work(&st->work);

	hrtimer_forward_now(tm, ktime_set(0, (u64)st->interval_us * 1000ull));
	return HRTIMER_RESTART;
}

long p_h_ipi_sample_start(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_sample_start_req req;
	struct p_ipi_state *st = &conn->ipi;
	struct task_struct *t;
	unsigned long flags;
	u32 interval, jitter, capacity;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.tid)
		return -EINVAL;

	interval = req.interval_us ? req.interval_us :
		   P_IPI_SAMPLE_DEFAULT_INTERVAL_US;
	if (interval < 100 || interval > 1000000)
		return -EINVAL;
	jitter = req.jitter_pct;
	if (jitter > 50)
		return -EINVAL;
	capacity = req.max_samples ? req.max_samples : 256;
	if (capacity > P_IPI_SAMPLE_MAX_CAPACITY)
		return -EINVAL;

	t = p_task_get(req.tid);
	if (!t)
		return -ESRCH;

	/* stop any previous run */
	p_h_ipi_sample_stop(conn, 0);

	mutex_lock(&conn->lock);
	spin_lock_irqsave(&st->lock, flags);
	st->ring = vzalloc(capacity * sizeof(struct p_ipi_regs));
	if (!st->ring) {
		spin_unlock_irqrestore(&st->lock, flags);
		mutex_unlock(&conn->lock);
		p_task_put(t);
		return -ENOMEM;
	}
	st->tid = req.tid;
	st->interval_us = interval;
	st->jitter_pct = jitter;
	st->capacity = capacity;
	st->head = st->tail = st->count = 0;
	st->attempts = st->valid = st->not_running = st->invalid = 0;
	st->send_errors = st->coalesced = st->overwritten = 0;
	st->reported_dropped = 0;
	st->running = true;
	spin_unlock_irqrestore(&st->lock, flags);
	mutex_unlock(&conn->lock);
	p_task_put(t);

	hrtimer_start_range_ns(&st->timer,
			       ktime_add_ns(ktime_get(),
					    (u64)interval * 1000ull),
			       0, HRTIMER_MODE_ABS);
	return 0;
}

long p_h_ipi_sample_stop(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_state *st = &conn->ipi;
	unsigned long flags;

	WRITE_ONCE(st->running, false);
	hrtimer_try_to_cancel(&st->timer);
	spin_lock_irqsave(&st->lock, flags);
	st->tid = 0;
	st->capacity = 0;
	st->count = 0;
	if (st->ring) {
		vfree(st->ring);
		st->ring = NULL;
	}
	spin_unlock_irqrestore(&st->lock, flags);
	return 0;
}

long p_h_ipi_sample_fetch(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_fetch_req req;
	struct p_ipi_state *st = &conn->ipi;
	struct p_ipi_regs *tmp = NULL;
	unsigned long flags;
	u32 n = 0, i;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.capacity == 0 || req.capacity > P_IPI_SAMPLE_MAX_CAPACITY)
		return -EINVAL;

	spin_lock_irqsave(&st->lock, flags);
	n = st->count < req.capacity ? st->count : req.capacity;
	if (n && st->ring) {
		tmp = vmalloc(n * sizeof(struct p_ipi_regs));
		if (!tmp) {
			spin_unlock_irqrestore(&st->lock, flags);
			return -ENOMEM;
		}
		for (i = 0; i < n; i++) {
			tmp[i] = st->ring[st->head];
			st->head = (st->head + 1) % st->capacity;
		}
		st->count -= n;
	}
	req.fetched = n;
	req.dropped = (u32)(st->overwritten - st->reported_dropped);
	st->reported_dropped = st->overwritten;
	spin_unlock_irqrestore(&st->lock, flags);

	if (n && copy_to_user((void __user *)req.out, tmp,
			      n * sizeof(struct p_ipi_regs))) {
		vfree(tmp);
		return -EFAULT;
	}
	if (tmp)
		vfree(tmp);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_ipi_sample_stats(struct p_conn *conn, unsigned long arg)
{
	struct p_ipi_state *st = &conn->ipi;
	struct p_ipi_stats stats;
	unsigned long flags;

	spin_lock_irqsave(&st->lock, flags);
	memset(&stats, 0, sizeof(stats));
	stats.attempts = st->attempts;
	stats.valid = st->valid;
	stats.not_running = st->not_running;
	stats.invalid = st->invalid;
	stats.send_errors = st->send_errors;
	stats.coalesced = st->coalesced;
	stats.overwritten = st->overwritten;
	stats.tid = st->tid;
	stats.running = st->running ? 1 : 0;
	stats.capacity = st->capacity;
	stats.buffered = st->count;
	spin_unlock_irqrestore(&st->lock, flags);

	if (copy_to_user((void __user *)arg, &stats, sizeof(stats)))
		return -EFAULT;
	return 0;
}

void p_ipi_conn_init(struct p_conn *c)
{
	INIT_WORK(&c->ipi.work, p_ipi_sample_work);
	c->ipi.timer.function = p_ipi_timer_fn;
}

int p_ipi_init(void)
{
	return 0;
}

void p_ipi_exit(void)
{
}

void p_ipi_conn_stop(struct p_conn *c)
{
	struct p_ipi_state *st = &c->ipi;
	unsigned long flags;

	WRITE_ONCE(st->running, false);
	hrtimer_try_to_cancel(&st->timer);
	flush_work(&st->work);
	spin_lock_irqsave(&st->lock, flags);
	if (st->ring) {
		vfree(st->ring);
		st->ring = NULL;
	}
	st->count = 0;
	spin_unlock_irqrestore(&st->lock, flags);
}
