// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — hardware breakpoint engine (4.19.325 ARM64, multi-thread safe)
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>

#include "p_drv.h"

#define P_HW_MAX_THREADS 1024U

struct p_hw_binding {
	struct perf_event *perf;
	struct task_struct *task;
};

struct p_hw_point {
	bool active;
	struct p_bp_point cfg;
	struct p_hw_binding *bindings;
	u32 binding_count;
	struct p_bp_record *records;
	u32 count;
	spinlock_t lock;
};

static struct p_hw_point p_hw[P_BP_MAX_POINTS];
static DEFINE_MUTEX(p_hw_mutex);
static int p_hw_tgid;

static inline bool p_mask_nonempty(const u8 *mask, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (mask[i])
			return true;
	}
	return false;
}

static void p_hw_query_caps(u64 *brps, u64 *wrps)
{
#ifdef CONFIG_ARM64
	u64 dfr0 = 0;

	asm volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr0));
	*brps = ((dfr0 >> 12) & 0xfULL) + 1ULL;
	*wrps = ((dfr0 >> 20) & 0xfULL) + 1ULL;
#else
	*brps = 4;
	*wrps = 4;
#endif
}

static void p_hw_handler(struct perf_event *bp, struct perf_sample_data *data,
			 struct pt_regs *regs)
{
	struct p_hw_point *st = bp->overflow_handler_context;
	unsigned long flags;
	u32 i;
	int wildcard_idx = -1;

	if (!st || !regs || !user_mode(regs))
		return;
	if (!READ_ONCE(st->active) || !st->records)
		return;

	spin_lock_irqsave(&st->lock, flags);
	if (!READ_ONCE(st->active) || !st->records) {
		spin_unlock_irqrestore(&st->lock, flags);
		return;
	}

	/* 1. Exact PC match */
	for (i = 0; i < st->count; i++) {
		if (st->records[i].pc == regs->pc) {
			st->records[i].hit_count++;
			p_record_apply_mask(&st->records[i], regs);
			spin_unlock_irqrestore(&st->lock, flags);
			return;
		}
		if (wildcard_idx < 0 && st->records[i].pc == 0 &&
		    p_mask_nonempty(st->records[i].mask,
				    sizeof(st->records[i].mask))) {
			wildcard_idx = (int)i;
		}
	}

	/* 2. Pre-armed wildcard record (pc == 0 with active READ/WRITE mask) */
	if (wildcard_idx >= 0) {
		struct p_bp_record *w = &st->records[wildcard_idx];

		if (st->cfg.type == P_BP_EXECUTE)
			w->pc = regs->pc;
		w->hit_count++;
		p_record_apply_mask(w, regs);
		spin_unlock_irqrestore(&st->lock, flags);
		return;
	}

	/* 3. First hit at this PC: write directly into table (zero stack bloat) */
	if (st->count < P_BP_MAX_RECORDS) {
		struct p_bp_record *slot = &st->records[st->count];

		memset(slot, 0, sizeof(*slot));
		p_record_from_regs(slot, regs, regs->pc, regs->orig_x0,
				   regs->syscallno);
		if (slot->hit_count == 0)
			slot->hit_count = 1;
		st->count++;
	}

	spin_unlock_irqrestore(&st->lock, flags);
}

static int p_bp_type_to_hw(u32 type)
{
	switch (type) {
	case P_BP_EXECUTE:
		return HW_BREAKPOINT_X;
	case P_BP_READ:
		return HW_BREAKPOINT_R;
	case P_BP_WRITE:
		return HW_BREAKPOINT_W;
	case P_BP_READ_WRITE:
		return HW_BREAKPOINT_RW;
	default:
		return -1;
	}
}

static void p_hw_teardown_point_locked(struct p_hw_point *pt)
{
	u32 j;

	WRITE_ONCE(pt->active, false);
	smp_wmb();

	if (pt->bindings) {
		for (j = 0; j < pt->binding_count; j++) {
			if (pt->bindings[j].perf) {
				unregister_hw_breakpoint(pt->bindings[j].perf);
				pt->bindings[j].perf = NULL;
			}
			if (pt->bindings[j].task) {
				p_task_put(pt->bindings[j].task);
				pt->bindings[j].task = NULL;
			}
		}
		vfree(pt->bindings);
		pt->bindings = NULL;
	}
	pt->binding_count = 0;

	if (pt->records) {
		vfree(pt->records);
		pt->records = NULL;
	}
	pt->count = 0;
	memset(&pt->cfg, 0, sizeof(pt->cfg));
}

static void p_hw_teardown_all_locked(void)
{
	u32 i;

	for (i = 0; i < P_BP_MAX_POINTS; i++)
		p_hw_teardown_point_locked(&p_hw[i]);
	p_hw_tgid = 0;
}

static u32 p_hw_collect_threads(struct task_struct *seed, u32 scope,
				struct task_struct **out, u32 max_out)
{
	struct task_struct *leader, *t;
	u32 n = 0;

	rcu_read_lock();
	leader = seed->group_leader ? seed->group_leader : seed;

	if (scope == 0) { /* PARADISE_BP_MAIN_THREAD */
		if (pid_alive(leader) && !(leader->flags & PF_EXITING) &&
		    leader->exit_state == 0) {
			get_task_struct(leader);
			out[n++] = leader;
		}
	} else {
		for_each_thread(leader, t) {
			if (n >= max_out)
				break;
			if (scope == 1 && t == leader) /* OTHER_THREADS */
				continue;
			if (!pid_alive(t) || (t->flags & PF_EXITING) ||
			    t->exit_state != 0)
				continue;
			get_task_struct(t);
			out[n++] = t;
		}
	}

	rcu_read_unlock();
	return n;
}

long p_h_hwbp_set(unsigned long arg)
{
	struct p_bp_set_req *req;
	struct task_struct *seed;
	struct task_struct **targets = NULL;
	u32 i, j;
	int ret = 0;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(req, (void __user *)arg, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}
	if (req->point_count == 0 || req->point_count > P_BP_MAX_POINTS) {
		kfree(req);
		return -EINVAL;
	}

	seed = p_task_get(req->tgid);
	if (!seed) {
		kfree(req);
		return -ESRCH;
	}

	targets = vzalloc(P_HW_MAX_THREADS * sizeof(*targets));
	if (!targets) {
		p_task_put(seed);
		kfree(req);
		return -ENOMEM;
	}

	mutex_lock(&p_hw_mutex);
	p_hw_teardown_all_locked();
	p_hw_tgid = req->tgid;

	for (i = 0; i < req->point_count; i++) {
		struct p_bp_point *pt = &req->points[i];
		struct perf_event_attr attr;
		u32 t_count, b_idx = 0;
		int hwtype;
		int last_err = -ESRCH;

		if (!pt->address || pt->length < 1 || pt->length > 8 ||
		    pt->scope > P_BP_ALL_THREADS) {
			ret = -EINVAL;
			break;
		}
		hwtype = p_bp_type_to_hw(pt->type);
		if (hwtype < 0) {
			ret = -EINVAL;
			break;
		}

		t_count = p_hw_collect_threads(seed, pt->scope, targets,
					       P_HW_MAX_THREADS);
		if (t_count == 0) {
			ret = -ESRCH;
			break;
		}

		p_hw[i].records = vzalloc(P_BP_MAX_RECORDS *
					  sizeof(struct p_bp_record));
		p_hw[i].bindings = vzalloc(t_count *
					   sizeof(struct p_hw_binding));
		if (!p_hw[i].records || !p_hw[i].bindings) {
			for (j = 0; j < t_count; j++)
				p_task_put(targets[j]);
			ret = -ENOMEM;
			break;
		}

		spin_lock_init(&p_hw[i].lock);
		p_hw[i].cfg = *pt;
		p_hw[i].count = 0;
		p_hw[i].binding_count = 0;
		WRITE_ONCE(p_hw[i].active, true);
		smp_wmb();

		hw_breakpoint_init(&attr);
		if (pt->type == P_BP_EXECUTE) {
			attr.bp_addr = pt->address & ~3ULL;
			attr.bp_len = HW_BREAKPOINT_LEN_4;
		} else {
			attr.bp_addr = pt->address;
			attr.bp_len = pt->length;
		}
		attr.bp_type = hwtype;
		attr.disabled = 0;
		attr.exclude_kernel = 1;
		attr.exclude_hv = 1;
		attr.inherit = (pt->scope != 0) ? 1 : 0;

		for (j = 0; j < t_count; j++) {
			struct task_struct *t = targets[j];
			struct perf_event *ev;

			ev = register_user_hw_breakpoint(&attr, p_hw_handler,
							 &p_hw[i], t);
			if (IS_ERR(ev) && PTR_ERR(ev) == -EINVAL &&
			    attr.inherit) {
				attr.inherit = 0;
				ev = register_user_hw_breakpoint(&attr,
								 p_hw_handler,
								 &p_hw[i], t);
			}

			if (IS_ERR(ev)) {
				last_err = (int)PTR_ERR(ev);
				p_task_put(t);
				/* Skip short-lived threads that already exited */
				if (pt->scope != 0 && last_err == -ESRCH)
					continue;
				if (last_err == -ENOSPC) {
					ret = -ENOSPC;
					/* Release remaining unconsumed refs */
					for (j = j + 1; j < t_count; j++)
						p_task_put(targets[j]);
					break;
				}
				continue;
			}

			p_hw[i].bindings[b_idx].perf = ev;
			p_hw[i].bindings[b_idx].task = t;
			b_idx++;
		}

		p_hw[i].binding_count = b_idx;

		if (ret)
			break;
		if (b_idx == 0) {
			ret = last_err;
			break;
		}
	}

	if (ret)
		p_hw_teardown_all_locked();

	mutex_unlock(&p_hw_mutex);
	vfree(targets);
	p_task_put(seed);
	kfree(req);
	return ret;
}

long p_h_hwbp_remove(unsigned long arg)
{
	(void)arg;
	mutex_lock(&p_hw_mutex);
	p_hw_teardown_all_locked();
	mutex_unlock(&p_hw_mutex);
	return 0;
}

long p_h_hwbp_get_config(unsigned long arg)
{
	struct p_bp_config *cfg;
	u32 i, n = 0;
	int ret = 0;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg)
		return -ENOMEM;

	mutex_lock(&p_hw_mutex);
	cfg->tgid = p_hw_tgid;
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (p_hw[i].active && n < P_BP_MAX_POINTS)
			cfg->points[n++] = p_hw[i].cfg;
	}
	cfg->point_count = n;
	mutex_unlock(&p_hw_mutex);

	p_hw_query_caps(&cfg->num_brps, &cfg->num_wrps);

	if (copy_to_user((void __user *)arg, cfg, sizeof(*cfg)))
		ret = -EFAULT;

	kfree(cfg);
	return ret;
}

long p_h_hwbp_get_records(unsigned long arg)
{
	struct p_bp_records_req req;
	struct p_hw_point *st;
	struct p_bp_record *tmp = NULL;
	unsigned long flags;
	u32 n = 0, avail = 0;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.point_index >= P_BP_MAX_POINTS || req.capacity == 0 ||
	    req.capacity > P_BP_MAX_RECORDS || !req.records)
		return -EINVAL;

	st = &p_hw[req.point_index];
	mutex_lock(&p_hw_mutex);
	if (!st->active || !st->records) {
		mutex_unlock(&p_hw_mutex);
		return -ENOENT;
	}

	spin_lock_irqsave(&st->lock, flags);
	if (req.start_index < st->count) {
		avail = st->count - req.start_index;
		if (avail > req.capacity)
			avail = req.capacity;
	}
	spin_unlock_irqrestore(&st->lock, flags);

	if (avail) {
		tmp = vmalloc(avail * sizeof(struct p_bp_record));
		if (!tmp) {
			mutex_unlock(&p_hw_mutex);
			return -ENOMEM;
		}
		spin_lock_irqsave(&st->lock, flags);
		if (req.start_index < st->count) {
			u32 cur_avail = st->count - req.start_index;

			n = (cur_avail < avail) ? cur_avail : avail;
			if (n)
				memcpy(tmp, &st->records[req.start_index],
				       n * sizeof(struct p_bp_record));
		}
		spin_unlock_irqrestore(&st->lock, flags);
	}
	mutex_unlock(&p_hw_mutex);

	if (n && copy_to_user((void __user *)req.records, tmp,
			      n * sizeof(struct p_bp_record)))
		ret = -EFAULT;
	if (tmp)
		vfree(tmp);

	req.count = ret ? 0 : n;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		ret = -EFAULT;
	return ret;
}

long p_h_hwbp_set_record(unsigned long arg)
{
	struct p_bp_set_record_req *req;
	struct p_hw_point *st;
	unsigned long flags;

	req = vmalloc(sizeof(*req));
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, (void __user *)arg, sizeof(*req))) {
		vfree(req);
		return -EFAULT;
	}
	if (req->point_index >= P_BP_MAX_POINTS ||
	    req->record_index >= P_BP_MAX_RECORDS) {
		vfree(req);
		return -EINVAL;
	}

	st = &p_hw[req->point_index];
	mutex_lock(&p_hw_mutex);
	if (!st->active || !st->records) {
		mutex_unlock(&p_hw_mutex);
		vfree(req);
		return -ENOENT;
	}

	spin_lock_irqsave(&st->lock, flags);
	st->records[req->record_index] = req->record;
	if (st->count <= req->record_index)
		st->count = req->record_index + 1;
	spin_unlock_irqrestore(&st->lock, flags);
	mutex_unlock(&p_hw_mutex);

	vfree(req);
	return 0;
}

long p_h_hwbp_clear_records(unsigned long arg)
{
	struct p_bp_clear_req req;
	unsigned long flags;
	u32 i;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&p_hw_mutex);
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (req.point_index != -1 && (int)i != req.point_index)
			continue;
		if (p_hw[i].records) {
			spin_lock_irqsave(&p_hw[i].lock, flags);
			memset(p_hw[i].records, 0,
			       P_BP_MAX_RECORDS * sizeof(struct p_bp_record));
			p_hw[i].count = 0;
			spin_unlock_irqrestore(&p_hw[i].lock, flags);
		}
	}
	mutex_unlock(&p_hw_mutex);
	return 0;
}

int p_hwbp_init(void)
{
	memset(p_hw, 0, sizeof(p_hw));
	p_hw_tgid = 0;
	return 0;
}

void p_hwbp_exit(void)
{
	p_h_hwbp_remove(0);
}
