// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — shared execute breakpoint engine used by the page-table
 * breakpoint and clone-page breakpoint subsystems (4.19.325 ARM64).
 *
 * Both engines expose the full ioctl surface and fire on instruction
 * execution in the target process, collecting register records, applying
 * per-record masks and (for ptebp) sampling object coordinates from the
 * live register state.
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
#include <asm/processor.h>
#include <asm/fpsimd.h>

#include "p_drv.h"
#include "p_engine.h"

extern void p_hw_resolve_step_syms(void);
extern void p_hw_step_over(struct pt_regs *regs, bool is_exec);

static bool p_eng_scope_match(struct p_eng *e, struct p_bp_point *cfg)
{
	/* For clonebp the scope is relative to the selected tid; for ptebp it
	 * is relative to the process main thread.
	 */
	pid_t cur_pid = current->pid;
	pid_t cur_tgid = current->tgid;
	int target = e->tgid;

	if (e->is_clone) {
		/* target is a tid: find its tgid via the group */
		struct task_struct *t = p_task_get(target);
		pid_t target_tgid = t ? t->tgid : target;

		p_task_put(t);
		switch (cfg->scope) {
		case P_BP_MAIN_THREAD:
			return cur_tgid == target_tgid;
		case P_BP_OTHER_THREADS:
			return cur_tgid == target_tgid && cur_pid != target;
		case P_BP_ALL_THREADS:
			return cur_tgid == target_tgid;
		}
		return false;
	}

	switch (cfg->scope) {
	case P_BP_MAIN_THREAD:
		return cur_tgid == target;
	case P_BP_OTHER_THREADS:
		return cur_tgid == target && cur_pid != target;
	case P_BP_ALL_THREADS:
		return cur_tgid == target;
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
	u32 i;

	if (!pt)
		return;
	e = pt->eng;
	if (!e)
		return;

	if (!p_eng_scope_match(e, &pt->cfg))
		return;

	p_record_fp_sync();
	p_record_capture(&rec, regs, regs->pc, -1);

	spin_lock_irqsave(&pt->lock, flags);

	for (i = 0; i < pt->count; i++) {
		if (pt->records[i].pc == rec.pc) {
			pt->records[i].hit_count++;
			p_record_apply_mask(&pt->records[i], regs);
			break;
		}
	}
	if (i == pt->count && pt->count < P_BP_MAX_RECORDS) {
		pt->records[pt->count] = rec;
		pt->count++;
	}

	if (pt->coord_mode && pt->samples) {
		struct p_ptebp_coord_sample s;

		memset(&s, 0, sizeof(s));
		pt->sample_seq++;
		s.sequence = pt->sample_seq;
		s.hit_count = rec.hit_count;
		s.pc = rec.pc;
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
	p_hw_step_over(regs, true);
}

void p_eng_setup(struct p_eng *e, bool is_clone)
{
	memset(e, 0, sizeof(*e));
	e->is_clone = is_clone;
	mutex_init(&e->mtx);
}

long p_eng_set(struct p_eng *e, unsigned long arg)
{
	struct p_bp_set_req req;
	const struct p_bp_point *pts;
	struct task_struct *task;
	u32 i;
	int ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.point_count == 0 || req.point_count > P_BP_MAX_POINTS)
		return -EINVAL;

	task = p_task_get(req.tgid);
	if (!task)
		return -ESRCH;

	p_hw_resolve_step_syms();
	mutex_lock(&e->mtx);

	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (e->pts[i].perf) {
			unregister_hw_breakpoint(e->pts[i].perf);
			e->pts[i].perf = NULL;
		}
		if (e->pts[i].records) {
			vfree(e->pts[i].records);
			e->pts[i].records = NULL;
		}
		if (e->pts[i].samples) {
			vfree(e->pts[i].samples);
			e->pts[i].samples = NULL;
		}
		e->pts[i].active = false;
		e->pts[i].count = 0;
		e->pts[i].sample_count = 0;
		e->pts[i].sample_seq = 0;
		memset(&e->pts[i].cfg, 0, sizeof(e->pts[i].cfg));
	}
	e->tgid = req.tgid;

	pts = req.points;
	if (req.points[0].address < 0x10000ULL) {
		const struct p_bp_config *cfg_req =
			(const struct p_bp_config *)&req;
		if (cfg_req->points[0].address >= 0x10000ULL)
			pts = cfg_req->points;
	}

	for (i = 0; i < req.point_count; i++) {
		struct p_bp_point pt_local = pts[i];
		struct p_bp_point *pt = &pt_local;
		struct perf_event_attr attr;

		if (pt->type == P_BP_EXECUTE)
			pt->length = 4;
		if (!pt->address || (pt->address & 3) || pt->type != P_BP_EXECUTE ||
		    pt->length != 4 || pt->scope > P_BP_ALL_THREADS) {
			ret = -EINVAL;
			break;
		}
		if (e->is_clone && pt->reserved) {
			ret = -EINVAL;
			break;
		}
		if (!e->is_clone &&
		    (pt->reserved & ~(P_PTEBP_COORD_X0_Q0_Q1_Q2 |
				      P_PTEBP_COORD_X20_XY_X8_Z_X9 |
				      P_PTEBP_COORD_X19_XY_X9_Z_X8 |
				      P_PTEBP_COORD_X19_Q0_Q1_Q2 |
				      P_PTEBP_COORD_X22_XY_X8_Z_X10))) {
			ret = -EINVAL;
			break;
		}

		e->pts[i].records = vzalloc(P_BP_MAX_RECORDS *
					    sizeof(struct p_bp_record));
		if (!e->pts[i].records) {
			ret = -ENOMEM;
			break;
		}
		if (!e->is_clone && pt->reserved) {
			e->pts[i].samples = vzalloc(
				P_PTEBP_MAX_COORD_SAMPLES *
				sizeof(struct p_ptebp_coord_sample));
			if (!e->pts[i].samples) {
				vfree(e->pts[i].records);
				e->pts[i].records = NULL;
				ret = -ENOMEM;
				break;
			}
			e->pts[i].coord_mode = pt->reserved;
		}
		spin_lock_init(&e->pts[i].lock);
		e->pts[i].eng = e;
		e->pts[i].cfg = *pt;
		e->pts[i].count = 0;

		hw_breakpoint_init(&attr);
		attr.bp_addr = pt->address;
		attr.bp_len = 4;
		attr.bp_type = HW_BREAKPOINT_X;
		attr.disabled = 0;
		attr.exclude_kernel = 1;
		attr.exclude_hv = 1;

		e->pts[i].perf = register_user_hw_breakpoint(&attr,
							     p_eng_handler,
							     &e->pts[i], task);
		if (IS_ERR(e->pts[i].perf)) {
			ret = PTR_ERR(e->pts[i].perf);
			e->pts[i].perf = NULL;
			break;
		}
		e->pts[i].active = true;
	}

	mutex_unlock(&e->mtx);
	p_task_put(task);
	return ret;
}

long p_eng_remove(struct p_eng *e, unsigned long arg)
{
	u32 i;

	mutex_lock(&e->mtx);
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (e->pts[i].perf) {
			unregister_hw_breakpoint(e->pts[i].perf);
			e->pts[i].perf = NULL;
		}
		if (e->pts[i].records) {
			vfree(e->pts[i].records);
			e->pts[i].records = NULL;
		}
		if (e->pts[i].samples) {
			vfree(e->pts[i].samples);
			e->pts[i].samples = NULL;
		}
		e->pts[i].active = false;
		e->pts[i].count = 0;
		e->pts[i].sample_count = 0;
		memset(&e->pts[i].cfg, 0, sizeof(e->pts[i].cfg));
	}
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
	cfg.tgid = e->tgid;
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
