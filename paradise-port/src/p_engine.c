// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — shared execute breakpoint engine used by the page-table
 * breakpoint and clone-page breakpoint subsystems (4.19.325 ARM64).
 *
 * Both engines expose the full ioctl surface and fire on instruction
 * execution in the target process, collecting register records, applying
 * per-record masks and (for ptebp) sampling object coordinates from the
 * live register state.
 *
 * Same two hard requirements as the HWBP engine:
 *   - the overflow handler must finish each hit with p_bp_step_over(),
 *     otherwise the hooked instruction re-faults forever and the process
 *     freezes;
 *   - teardown must drain in-flight handlers before vfree()ing the record
 *     tables (atomic "users" gate).
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <asm/processor.h>
#include <asm/fpsimd.h>

#include "p_drv.h"
#include "p_engine.h"

/* Attach-time scope filter.  For clonebp the "main thread" is the requested
 * tid; for ptebp it is the thread-group leader. */
static bool p_eng_want_thread(struct p_eng *e, const struct p_bp_point *cfg,
			      struct task_struct *t)
{
	if ((t->flags & PF_EXITING) || !t->mm)
		return false;
	switch (cfg->scope) {
	case P_BP_MAIN_THREAD:
		return e->is_clone ? (t->pid == e->tid) :
		       (t->pid == t->tgid ||
			!strncmp(t->comm, "UnityMain", 9) ||
			!strncmp(t->comm, "GameThread", 10));
	case P_BP_OTHER_THREADS:
		return t->pid != t->tgid;
	case P_BP_ALL_THREADS:
		return true;
	}
	return false;
}

/* Extract float bits from a general register pair and read coords. */
static u32 p_eng_read_vreg_bits(int q)
{
	const struct user_fpsimd_state *fs = &current->thread.uw.fpsimd_state;

	if (q < 0 || q >= 32)
		return 0;
	return *(const u32 *)((const u8 *)&fs->vregs[q]);
}

static void p_eng_sample(struct p_eng_point *pt, struct p_ptebp_coord_sample *s,
			 const struct pt_regs *regs)
{
	u32 mode = pt->coord_mode;
	u64 component = 0;
	u32 xb = 0, yb = 0, zb = 0;

	if (mode == P_PTEBP_COORD_X0_Q0_Q1_Q2) {
		component = regs->regs[0];
		xb = p_eng_read_vreg_bits(0);
		yb = p_eng_read_vreg_bits(1);
		zb = p_eng_read_vreg_bits(2);
	} else if (mode == P_PTEBP_COORD_X20_XY_X8_Z_X9) {
		u64 xy = regs->regs[8];
		u64 z = regs->regs[9];
		component = regs->regs[20];
		xb = (u32)(xy & 0xffffffffu);
		yb = (u32)(xy >> 32);
		zb = (u32)(z & 0xffffffffu);
	} else if (mode == P_PTEBP_COORD_X19_XY_X9_Z_X8) {
		u64 xy = regs->regs[9];
		u64 z = regs->regs[8];
		component = regs->regs[19];
		xb = (u32)(xy & 0xffffffffu);
		yb = (u32)(xy >> 32);
		zb = (u32)(z & 0xffffffffu);
	} else if (mode == P_PTEBP_COORD_X19_Q0_Q1_Q2) {
		component = regs->regs[19];
		xb = p_eng_read_vreg_bits(0);
		yb = p_eng_read_vreg_bits(1);
		zb = p_eng_read_vreg_bits(2);
	} else if (mode == P_PTEBP_COORD_X22_XY_X8_Z_X10) {
		u64 xy = regs->regs[8];
		u64 z = regs->regs[10];
		component = regs->regs[22];
		xb = (u32)(xy & 0xffffffffu);
		yb = (u32)(xy >> 32);
		zb = (u32)(z & 0xffffffffu);
	} else {
		s->x_bits = s->y_bits = s->z_bits = 0;
		s->component = 0;
		return;
	}
	s->component = component;
	s->x_bits = xb;
	s->y_bits = yb;
	s->z_bits = zb;
}

static void p_eng_handler(struct perf_event *bp, struct perf_sample_data *data,
			  struct pt_regs *regs)
{
	struct p_eng_point *pt = bp->overflow_handler_context;
	struct p_eng *e;
	struct p_bp_record rec;
	unsigned long flags;
	u64 hit_count = 0;
	u32 i;

	if (!pt)
		return;
	if (!READ_ONCE(pt->active) || !atomic_inc_not_zero(&pt->users))
		return;

	e = pt->eng;
	if (!e || !pt->records) {
		p_bp_step_over(regs, true);
		atomic_dec(&pt->users);
		return;
	}
	/* Only the target process may take this hit. */
	if (current->tgid != e->tgid) {
		p_bp_step_over(regs, true);
		atomic_dec(&pt->users);
		return;
	}

	spin_lock_irqsave(&pt->lock, flags);
	for (i = 0; i < pt->count; i++) {
		if (pt->records[i].pc == regs->pc) {
			pt->records[i].hit_count++;
			hit_count = pt->records[i].hit_count;
			if (p_record_touches_fp(&pt->records[i])) {
				spin_unlock_irqrestore(&pt->lock, flags);
				p_record_fp_sync();
				spin_lock_irqsave(&pt->lock, flags);
			}
			p_record_apply_mask(&pt->records[i], regs);
			goto sampled;
		}
	}
	spin_unlock_irqrestore(&pt->lock, flags);

	p_record_fp_sync();
	p_record_capture(&rec, regs, regs->pc, -1);
	p_mask_set_all_read(&rec);
	hit_count = 1;

	spin_lock_irqsave(&pt->lock, flags);
	if (pt->count < P_BP_MAX_RECORDS)
		pt->records[pt->count++] = rec;

sampled:
	if (pt->coord_mode && pt->samples) {
		struct p_ptebp_coord_sample s;

		memset(&s, 0, sizeof(s));
		pt->sample_seq++;
		s.sequence = pt->sample_seq;
		s.hit_count = hit_count;
		s.pc = regs->pc;
		p_eng_sample(pt, &s, regs);
		if (pt->sample_count < P_PTEBP_MAX_COORD_SAMPLES) {
			pt->samples[pt->sample_count++] = s;
		} else {
			memmove(pt->samples, pt->samples + 1,
				(P_PTEBP_MAX_COORD_SAMPLES - 1) *
				sizeof(struct p_ptebp_coord_sample));
			pt->samples[P_PTEBP_MAX_COORD_SAMPLES - 1] = s;
		}
	}

	spin_unlock_irqrestore(&pt->lock, flags);
	/* Let the hooked instruction execute exactly once. */
	p_bp_step_over(regs, true);
	atomic_dec(&pt->users);
}

static void p_eng_teardown_point(struct p_eng_point *pt)
{
	unsigned long flags;
	int i, j;

	WRITE_ONCE(pt->active, false);

	for (j = 0; j < P_ENG_MAX_SLOTS; j++) {
		struct perf_event *perf;
		struct task_struct *t;

		spin_lock_irqsave(&pt->lock, flags);
		perf = pt->perf[j];
		t = pt->task[j];
		pt->perf[j] = NULL;
		pt->task[j] = NULL;
		spin_unlock_irqrestore(&pt->lock, flags);

		/* perf core frees the events of a task that is already exiting. */
		if (perf && !(t && (t->flags & PF_EXITING)))
			unregister_hw_breakpoint(perf);
		if (t)
			put_task_struct(t);
	}
	pt->nperf = 0;

	if (atomic_read(&pt->users) > 0)
		atomic_dec(&pt->users);
	for (i = 0; i < 1000 && atomic_read(&pt->users) > 0; i++)
		msleep(1);

	if (pt->records) {
		vfree(pt->records);
		pt->records = NULL;
	}
	if (pt->samples) {
		vfree(pt->samples);
		pt->samples = NULL;
	}
	pt->count = 0;
	pt->sample_count = 0;
	pt->sample_seq = 0;
	pt->coord_mode = 0;
	memset(&pt->cfg, 0, sizeof(pt->cfg));
}

void p_eng_setup(struct p_eng *e, bool is_clone)
{
	memset(e, 0, sizeof(*e));
	e->is_clone = is_clone;
	mutex_init(&e->mtx);
}

static int p_eng_attach_threads(struct p_eng_point *pt, struct task_struct *leader)
{
	struct p_eng *e = pt->eng;
	struct task_struct *batch[P_ENG_MAX_SLOTS];
	struct perf_event_attr attr;
	struct task_struct *t;
	int n = 0, i, ok = 0;

	rcu_read_lock();
	for_each_thread(leader, t) {
		if (n >= P_ENG_MAX_SLOTS)
			break;
		if (!p_eng_want_thread(e, &pt->cfg, t))
			continue;
		get_task_struct(t);
		batch[n++] = t;
	}
	rcu_read_unlock();

	for (i = 0; i < n; i++) {
		struct perf_event *perf;

		hw_breakpoint_init(&attr);
		attr.bp_addr = pt->cfg.address;
		attr.bp_len = 4;
		attr.bp_type = HW_BREAKPOINT_X;
		attr.disabled = 0;
		attr.exclude_kernel = 1;
		attr.exclude_hv = 1;
		attr.pinned = 1;

		perf = register_user_hw_breakpoint(&attr, p_eng_handler,
						   pt, batch[i]);
		if (IS_ERR(perf)) {
			put_task_struct(batch[i]);
			continue;
		}
		pt->perf[i] = perf;
		pt->task[i] = batch[i];
		pt->nperf++;
		ok++;
	}
	return ok ? 0 : -ENOSPC;
}

long p_eng_set(struct p_eng *e, unsigned long arg)
{
	struct p_bp_set_req req;
	struct task_struct *task;
	u32 i;
	int ret = 0, armed = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.point_count == 0 || req.point_count > P_BP_MAX_POINTS)
		return -EINVAL;

	/* Auto-detect 16-byte header padding (struct p_bp_config layout: offset 24) */
	if (req.points[0].address < 0x10000ULL) {
		const struct p_bp_point *p24 =
			(const struct p_bp_point *)((const u8 *)&req + 24);
		if (p24->address >= 0x10000ULL)
			memmove(req.points, p24, sizeof(req) - 24);
	}

	task = p_task_get(req.tgid);
	if (!task)
		return -ESRCH;

	mutex_lock(&e->mtx);

	for (i = 0; i < P_BP_MAX_POINTS; i++)
		p_eng_teardown_point(&e->pts[i]);
	e->tgid = task->tgid;
	e->tid = req.tgid;

	for (i = 0; i < req.point_count; i++) {
		struct p_bp_point *pc = &req.points[i];
		struct p_eng_point *pt = &e->pts[i];

		if (!pc->address || (pc->address & 3) || pc->type != P_BP_EXECUTE ||
		    pc->length != 4 || pc->scope > P_BP_ALL_THREADS) {
			ret = -EINVAL;
			break;
		}
		if (e->is_clone && pc->reserved) {
			ret = -EINVAL;
			break;
		}
		if (!e->is_clone &&
		    (pc->reserved & ~(P_PTEBP_COORD_X0_Q0_Q1_Q2 |
				      P_PTEBP_COORD_X20_XY_X8_Z_X9 |
				      P_PTEBP_COORD_X19_XY_X9_Z_X8 |
				      P_PTEBP_COORD_X19_Q0_Q1_Q2 |
				      P_PTEBP_COORD_X22_XY_X8_Z_X10))) {
			ret = -EINVAL;
			break;
		}

		pt->records = vzalloc(P_BP_MAX_RECORDS *
				      sizeof(struct p_bp_record));
		if (!pt->records) {
			ret = -ENOMEM;
			break;
		}
		if (!e->is_clone && pc->reserved) {
			pt->samples = vzalloc(P_PTEBP_MAX_COORD_SAMPLES *
					      sizeof(struct p_ptebp_coord_sample));
			if (!pt->samples) {
				vfree(pt->records);
				pt->records = NULL;
				ret = -ENOMEM;
				break;
			}
			pt->coord_mode = pc->reserved;
		}
		spin_lock_init(&pt->lock);
		pt->eng = e;
		pt->cfg = *pc;
		pt->count = 0;
		pt->nperf = 0;
		atomic_set(&pt->users, 1);
		pt->active = true;

		ret = p_eng_attach_threads(pt, task);
		if (ret) {
			p_eng_teardown_point(pt);
			continue;
		}
		armed++;
	}

	mutex_unlock(&e->mtx);
	p_task_put(task);
	if (!armed && !ret)
		ret = -ENOSPC;
	return armed ? 0 : ret;
}

long p_eng_remove(struct p_eng *e, unsigned long arg)
{
	u32 i;

	mutex_lock(&e->mtx);
	for (i = 0; i < P_BP_MAX_POINTS; i++)
		p_eng_teardown_point(&e->pts[i]);
	e->tgid = 0;
	e->tid = 0;
	mutex_unlock(&e->mtx);
	return 0;
}

long p_eng_get_config(struct p_eng *e, unsigned long arg)
{
	struct p_bp_config cfg;
	u32 i, n = 0;

	if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
		return -EFAULT;
	memset(&cfg, 0, sizeof(cfg));

	mutex_lock(&e->mtx);
	cfg.tgid = e->tid;
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (e->pts[i].active && n < P_BP_MAX_POINTS)
			cfg.points[n++] = e->pts[i].cfg;
	}
	cfg.point_count = n;
	mutex_unlock(&e->mtx);
	cfg.num_brps = 0;
	cfg.num_wrps = 0;

	if (copy_to_user((void __user *)arg, &cfg, sizeof(cfg)))
		return -EFAULT;
	return 0;
}

long p_eng_get_records(struct p_eng *e, unsigned long arg)
{
	struct p_bp_records_req req;
	struct p_eng_point *pt;
	struct p_bp_record *tmp = NULL;
	unsigned long flags;
	u32 avail, n = 0;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.point_index >= P_BP_MAX_POINTS || req.capacity == 0 ||
	    req.capacity > P_BP_MAX_RECORDS || !req.records)
		return -EINVAL;

	pt = &e->pts[req.point_index];
	mutex_lock(&e->mtx);
	if (!pt->active || !pt->records) {
		mutex_unlock(&e->mtx);
		return -ENOENT;
	}
	spin_lock_irqsave(&pt->lock, flags);
	avail = req.start_index < pt->count ?
		pt->count - req.start_index : 0;
	if (avail > req.capacity)
		avail = req.capacity;
	spin_unlock_irqrestore(&pt->lock, flags);

	if (avail) {
		tmp = vmalloc(avail * sizeof(struct p_bp_record));
		if (!tmp) {
			mutex_unlock(&e->mtx);
			return -ENOMEM;
		}
		spin_lock_irqsave(&pt->lock, flags);
		memcpy(tmp, &pt->records[req.start_index],
		       avail * sizeof(struct p_bp_record));
		spin_unlock_irqrestore(&pt->lock, flags);
		n = avail;
	}
	mutex_unlock(&e->mtx);

	if (n && copy_to_user((void __user *)req.records, tmp,
			      n * sizeof(struct p_bp_record)))
		ret = -EFAULT;
	if (tmp)
		vfree(tmp);
	req.count = n;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		ret = -EFAULT;
	return ret;
}

long p_eng_set_record(struct p_eng *e, unsigned long arg)
{
	struct p_bp_set_record_req *req;
	struct p_eng_point *pt;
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

	pt = &e->pts[req->point_index];
	mutex_lock(&e->mtx);
	if (!pt->active || !pt->records) {
		mutex_unlock(&e->mtx);
		vfree(req);
		return -ENOENT;
	}
	spin_lock_irqsave(&pt->lock, flags);
	pt->records[req->record_index] = req->record;
	if (pt->count <= req->record_index)
		pt->count = req->record_index + 1;
	spin_unlock_irqrestore(&pt->lock, flags);
	mutex_unlock(&e->mtx);
	vfree(req);
	return 0;
}

long p_eng_clear_records(struct p_eng *e, unsigned long arg)
{
	struct p_bp_clear_req req;
	unsigned long flags;
	u32 i;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&e->mtx);
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (req.point_index != -1 && (int)i != req.point_index)
			continue;
		if (e->pts[i].records) {
			spin_lock_irqsave(&e->pts[i].lock, flags);
			memset(e->pts[i].records, 0,
			       P_BP_MAX_RECORDS * sizeof(struct p_bp_record));
			e->pts[i].count = 0;
			spin_unlock_irqrestore(&e->pts[i].lock, flags);
		}
	}
	mutex_unlock(&e->mtx);
	return 0;
}

long p_eng_get_coords(struct p_eng *e, unsigned long arg)
{
	struct p_ptebp_coord_req req;
	struct p_eng_point *pt;
	struct p_ptebp_coord_sample *tmp = NULL;
	unsigned long flags;
	u32 i, n = 0, first = 0;
	u64 newest = 0;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.capacity == 0 || req.capacity > P_PTEBP_MAX_COORD_SAMPLES ||
	    !req.samples)
		return -EINVAL;

	mutex_lock(&e->mtx);
	/* find the first point with coordinate sampling enabled */
	pt = NULL;
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (e->pts[i].active && e->pts[i].samples) {
			pt = &e->pts[i];
			break;
		}
	}
	if (!pt) {
		mutex_unlock(&e->mtx);
		return -ENOENT;
	}
	spin_lock_irqsave(&pt->lock, flags);
	newest = pt->sample_seq;
	for (i = 0; i < pt->sample_count; i++) {
		if (pt->samples[i].sequence > req.after_sequence) {
			first = i;
			n = pt->sample_count - i;
			break;
		}
	}
	if (n > req.capacity) {
		spin_unlock_irqrestore(&pt->lock, flags);
		mutex_unlock(&e->mtx);
		return -ENOSPC;
	}
	if (n) {
		tmp = vmalloc(n * sizeof(struct p_ptebp_coord_sample));
		if (!tmp) {
			spin_unlock_irqrestore(&pt->lock, flags);
			mutex_unlock(&e->mtx);
			return -ENOMEM;
		}
		memcpy(tmp, &pt->samples[first],
		       n * sizeof(struct p_ptebp_coord_sample));
	}
	spin_unlock_irqrestore(&pt->lock, flags);
	mutex_unlock(&e->mtx);

	if (n && copy_to_user((void __user *)req.samples, tmp,
			      n * sizeof(struct p_ptebp_coord_sample)))
		ret = -EFAULT;
	if (tmp)
		vfree(tmp);
	req.count = n;
	req.newest_sequence = newest;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		ret = -EFAULT;
	return ret;
}

void p_eng_cleanup(struct p_eng *e)
{
	p_eng_remove(e, 0);
}
