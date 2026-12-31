// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — hardware breakpoint engine (4.19.325 ARM64)
 *
 * Every configured point is installed on *all* matching threads of the
 * target process group (scope: main thread / other threads / all threads)
 * using register_user_hw_breakpoint()/unregister_hw_breakpoint().
 * Threads created after the point was armed are picked up through a kprobe
 * on wake_up_new_task(); exiting threads are dropped via kprobes on
 * do_exit()/perf_event_exit_task().
 *
 * The overflow handler snapshots the full register file (X0-X30, SP, PC,
 * PSTATE, FPCR/FPSR, Q0-Q31) and applies the record mask in both directions
 * so a record can read and rewrite any register, including the SIMD one.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/kprobes.h>
#include <linux/workqueue.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>

#include "p_drv.h"

#define P_HW_MAX_SLOTS	512

struct p_hw_slot {
	struct perf_event *perf;
	struct task_struct *task;
};

struct p_hw_point {
	bool active;
	struct p_bp_point cfg;
	struct p_hw_slot slots[P_HW_MAX_SLOTS];
	struct p_bp_record *records;
	u32 count;
	spinlock_t lock;
};

static struct p_hw_point p_hw[P_BP_MAX_POINTS];
static DEFINE_MUTEX(p_hw_mutex);
static DEFINE_SPINLOCK(p_hw_slot_lock);
static int p_hw_tgid;

static struct kprobe p_kp_wakeup;
static struct kprobe p_kp_exit;
static struct kprobe p_kp_perf_exit;
static bool p_hw_kp_wakeup_ok;
static bool p_hw_kp_exit_ok;
static bool p_hw_kp_perf_exit_ok;

/* ------------------------------------------------------------------ */
/* breakpoint handler                                                  */
/* ------------------------------------------------------------------ */

#include <asm/debug-monitors.h>
#include <asm/hw_breakpoint.h>
#include <asm/sysreg.h>

#define P_DIS_EL0_REG(reg) do { \
u64 __v = read_sysreg(reg); \
if ((__v & 1ULL) && (((__v >> 1) & 3ULL) == 2ULL)) \
write_sysreg(__v & ~1ULL, reg); \
} while (0)

void p_hw_resolve_step_syms(void);
void p_hw_step_over(struct pt_regs *regs, bool is_exec);

void p_hw_resolve_step_syms(void)
{
}

static void p_disable_el0_bcr(void)
{
int i, n = ((read_sysreg(id_aa64dfr0_el1) >> 12) & 0xf) + 1;

for (i = 0; i < n; i++) {
switch (i) {
case 0:  P_DIS_EL0_REG(dbgbcr0_el1);  break;
case 1:  P_DIS_EL0_REG(dbgbcr1_el1);  break;
case 2:  P_DIS_EL0_REG(dbgbcr2_el1);  break;
case 3:  P_DIS_EL0_REG(dbgbcr3_el1);  break;
case 4:  P_DIS_EL0_REG(dbgbcr4_el1);  break;
case 5:  P_DIS_EL0_REG(dbgbcr5_el1);  break;
case 6:  P_DIS_EL0_REG(dbgbcr6_el1);  break;
case 7:  P_DIS_EL0_REG(dbgbcr7_el1);  break;
case 8:  P_DIS_EL0_REG(dbgbcr8_el1);  break;
case 9:  P_DIS_EL0_REG(dbgbcr9_el1);  break;
case 10: P_DIS_EL0_REG(dbgbcr10_el1); break;
case 11: P_DIS_EL0_REG(dbgbcr11_el1); break;
case 12: P_DIS_EL0_REG(dbgbcr12_el1); break;
case 13: P_DIS_EL0_REG(dbgbcr13_el1); break;
case 14: P_DIS_EL0_REG(dbgbcr14_el1); break;
case 15: P_DIS_EL0_REG(dbgbcr15_el1); break;
}
}
isb();
}

static void p_disable_el0_wcr(void)
{
int i, n = ((read_sysreg(id_aa64dfr0_el1) >> 20) & 0xf) + 1;

for (i = 0; i < n; i++) {
switch (i) {
case 0:  P_DIS_EL0_REG(dbgwcr0_el1);  break;
case 1:  P_DIS_EL0_REG(dbgwcr1_el1);  break;
case 2:  P_DIS_EL0_REG(dbgwcr2_el1);  break;
case 3:  P_DIS_EL0_REG(dbgwcr3_el1);  break;
case 4:  P_DIS_EL0_REG(dbgwcr4_el1);  break;
case 5:  P_DIS_EL0_REG(dbgwcr5_el1);  break;
case 6:  P_DIS_EL0_REG(dbgwcr6_el1);  break;
case 7:  P_DIS_EL0_REG(dbgwcr7_el1);  break;
case 8:  P_DIS_EL0_REG(dbgwcr8_el1);  break;
case 9:  P_DIS_EL0_REG(dbgwcr9_el1);  break;
case 10: P_DIS_EL0_REG(dbgwcr10_el1); break;
case 11: P_DIS_EL0_REG(dbgwcr11_el1); break;
case 12: P_DIS_EL0_REG(dbgwcr12_el1); break;
case 13: P_DIS_EL0_REG(dbgwcr13_el1); break;
case 14: P_DIS_EL0_REG(dbgwcr14_el1); break;
case 15: P_DIS_EL0_REG(dbgwcr15_el1); break;
}
}
isb();
}

void p_hw_step_over(struct pt_regs *regs, bool is_exec)
{
struct debug_info *di;

if (!regs || !user_mode(regs))
return;

di = &current->thread.debug;
if (is_exec) {
di->bps_disabled = 1;
p_disable_el0_bcr();
if (di->wps_disabled)
return;
} else {
di->wps_disabled = 1;
p_disable_el0_wcr();
if (di->bps_disabled)
return;
}

if (test_thread_flag(TIF_SINGLESTEP)) {
di->suspended_step = 1;
} else if (!test_and_set_thread_flag(TIF_SINGLESTEP)) {
regs->pstate |= DBG_SPSR_SS;
}
}

static void p_hw_handler(struct perf_event *bp, struct perf_sample_data *data,
			 struct pt_regs *regs)
{
	struct p_hw_point *st = bp->overflow_handler_context;
	struct p_bp_record rec;
	unsigned long flags;
	u32 i;

	if (!st)
		return;

	/* refresh thread.uw.fpsimd_state so Q0-Q31 are the live values */
	p_record_fp_sync();
	p_record_capture(&rec, regs, regs->pc, -1);

	spin_lock_irqsave(&st->lock, flags);
	for (i = 0; i < st->count; i++) {
		if (st->records[i].pc == rec.pc) {
			st->records[i].hit_count++;
			p_record_apply_mask(&st->records[i], regs);
			spin_unlock_irqrestore(&st->lock, flags);
			goto out_step;
		}
	}
	if (st->count < P_BP_MAX_RECORDS) {
		p_mask_set_all_read(&rec);
		st->records[st->count] = rec;
		st->count++;
	}
	spin_unlock_irqrestore(&st->lock, flags);
out_step:
	p_hw_step_over(regs, st->cfg.type == P_BP_EXECUTE);
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */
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

static bool p_hw_scope_match(const struct p_bp_point *cfg,
			     struct task_struct *t)
{
	switch (cfg->scope) {
	case P_BP_MAIN_THREAD:
		return true;
	case P_BP_OTHER_THREADS:
		return t->pid != t->tgid;
	case P_BP_ALL_THREADS:
		return true;
	}
	return false;
}

static int p_hw_attach_task(struct p_hw_point *pt, struct task_struct *t)
{
	struct perf_event_attr attr;
	struct perf_event *perf;
	unsigned long flags;
	int hwtype, i, free_idx = -1;

	hwtype = p_bp_type_to_hw(pt->cfg.type);
	if (hwtype < 0)
		return -EINVAL;

	hw_breakpoint_init(&attr);
	attr.bp_addr = pt->cfg.address;
	attr.bp_len = (hwtype == HW_BREAKPOINT_X) ? HW_BREAKPOINT_LEN_4 : pt->cfg.length;
	attr.bp_type = hwtype;
	attr.disabled = 0;
	attr.exclude_kernel = 1;
	attr.exclude_hv = 1;
	attr.pinned = 1;

	perf = register_user_hw_breakpoint(&attr, p_hw_handler, pt, t);
	if (IS_ERR(perf))
		return PTR_ERR(perf);

	spin_lock_irqsave(&p_hw_slot_lock, flags);
	for (i = 0; i < P_HW_MAX_SLOTS; i++) {
		if (!pt->slots[i].perf && !pt->slots[i].task) {
			free_idx = i;
			break;
		}
	}
	if (free_idx < 0) {
		spin_unlock_irqrestore(&p_hw_slot_lock, flags);
		unregister_hw_breakpoint(perf);
		return -ENOSPC;
	}
	get_task_struct(t);
	pt->slots[free_idx].perf = perf;
	pt->slots[free_idx].task = t;
	spin_unlock_irqrestore(&p_hw_slot_lock, flags);
	return 0;
}

static int p_hw_attach_all(struct p_hw_point *pt, struct task_struct *leader)
{
	struct task_struct **batch;
	struct task_struct *t;
	int n = 0, i, ret = 0, ok = 0;

	batch = kmalloc_array(P_HW_MAX_SLOTS, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;

	rcu_read_lock();
	for_each_thread(leader, t) {
		if (n >= P_HW_MAX_SLOTS)
			break;
		if (!p_hw_scope_match(&pt->cfg, t))
			continue;
		get_task_struct(t);
		batch[n++] = t;
	}
	rcu_read_unlock();

	if (n == 0) {
		kfree(batch);
		return -ESRCH;
	}

	for (i = 0; i < n; i++) {
		int r = p_hw_attach_task(pt, batch[i]);

		if (r) {
			if (!ret)
				ret = r;
		} else {
			ok++;
		}
		put_task_struct(batch[i]);
	}
	kfree(batch);
	if (n && !ok)
		return ret ? ret : -ESRCH;
	return 0;
}

/* Drop every slot that belongs to @t without unregistering (the perf core
 * tears the events down itself while the task exits). */
static void p_hw_clear_task_slots(struct task_struct *t)
{
	unsigned long flags;
	int i, j, n = 0;

	spin_lock_irqsave(&p_hw_slot_lock, flags);
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (!p_hw[i].active)
			continue;
		for (j = 0; j < P_HW_MAX_SLOTS; j++) {
			if (p_hw[i].slots[j].task == t) {
				p_hw[i].slots[j].perf = NULL;
				p_hw[i].slots[j].task = NULL;
				n++;
			}
		}
	}
	spin_unlock_irqrestore(&p_hw_slot_lock, flags);

	while (n--)
		put_task_struct(t);
}

static void p_hw_remove_all(void)
{
	unsigned long flags;
	int i, j;

	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		struct p_hw_point *pt = &p_hw[i];

		for (j = 0; j < P_HW_MAX_SLOTS; j++) {
			struct perf_event *perf;
			struct task_struct *t;

			spin_lock_irqsave(&p_hw_slot_lock, flags);
			perf = pt->slots[j].perf;
			t = pt->slots[j].task;
			pt->slots[j].perf = NULL;
			pt->slots[j].task = NULL;
			spin_unlock_irqrestore(&p_hw_slot_lock, flags);

			if (perf)
				unregister_hw_breakpoint(perf);
			if (t)
				put_task_struct(t);
		}
		if (pt->records) {
			vfree(pt->records);
			pt->records = NULL;
		}
		pt->active = false;
		pt->count = 0;
		memset(&pt->cfg, 0, sizeof(pt->cfg));
	}
}

/* ------------------------------------------------------------------ */
/* thread lifecycle hooks                                              */
/* ------------------------------------------------------------------ */
struct p_hw_attach {
	struct work_struct work;
	struct task_struct *task;
};

static void p_hw_attach_work(struct work_struct *work)
{
	struct p_hw_attach *w = container_of(work, struct p_hw_attach, work);
	struct task_struct *t = w->task;
	int i;

	p_hw_resolve_step_syms();
	mutex_lock(&p_hw_mutex);
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (p_hw[i].active && p_hw_scope_match(&p_hw[i].cfg, t))
			p_hw_attach_task(&p_hw[i], t);
	}
	mutex_unlock(&p_hw_mutex);

	kfree(w);
	put_task_struct(t);
}

static int p_hw_wakeup_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct task_struct *p = (struct task_struct *)regs->regs[0];
	struct p_hw_attach *w;
	int tgid;

	if (!p)
		return 0;
	tgid = READ_ONCE(p_hw_tgid);
	if (!tgid || p->tgid != tgid)
		return 0;

	w = kmalloc(sizeof(*w), GFP_ATOMIC);
	if (!w)
		return 0;
	get_task_struct(p);
	w->task = p;
	INIT_WORK(&w->work, p_hw_attach_work);
	schedule_work(&w->work);
	return 0;
}

static int p_hw_exit_pre(struct kprobe *kp, struct pt_regs *regs)
{
	p_hw_clear_task_slots(current);
	return 0;
}

static int p_hw_perf_exit_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct task_struct *t = (struct task_struct *)regs->regs[0];

	if (t)
		p_hw_clear_task_slots(t);
	return 0;
}

/* ------------------------------------------------------------------ */
/* ioctls                                                              */
/* ------------------------------------------------------------------ */
long p_h_hwbp_set(unsigned long arg)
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

	mutex_lock(&p_hw_mutex);
	p_hw_remove_all();
	p_hw_tgid = req.tgid;

	pts = req.points;
	if (req.points[0].address < 0x10000ULL) {
		const struct p_bp_config *cfg_req =
			(const struct p_bp_config *)&req;
		if (cfg_req->points[0].address >= 0x10000ULL)
			pts = cfg_req->points;
	}

	for (i = 0; i < req.point_count; i++) {
		struct p_bp_point pc_local = pts[i];
		struct p_bp_point *pc = &pc_local;
		struct p_hw_point *pt = &p_hw[i];

		if (pc->type == P_BP_EXECUTE)
			pc->length = 4;
		if (!pc->address || pc->length < 1 || pc->length > 8 ||
		    pc->scope > P_BP_ALL_THREADS) {
			ret = -EINVAL;
			break;
		}
		if (p_bp_type_to_hw(pc->type) < 0) {
			ret = -EINVAL;
			break;
		}
		if (pc->type == P_BP_EXECUTE && (pc->address & 3)) {
			ret = -EINVAL;
			break;
		}

		pt->records = vzalloc(P_BP_MAX_RECORDS *
				      sizeof(struct p_bp_record));
		if (!pt->records) {
			ret = -ENOMEM;
			break;
		}
		spin_lock_init(&pt->lock);
		pt->cfg = *pc;
		pt->count = 0;

		ret = p_hw_attach_all(pt, task);
		if (ret)
			break;
		pt->active = true;
	}
	mutex_unlock(&p_hw_mutex);
	p_task_put(task);
	return ret;
}

long p_h_hwbp_remove(unsigned long arg)
{
	mutex_lock(&p_hw_mutex);
	p_hw_remove_all();
	p_hw_tgid = 0;
	mutex_unlock(&p_hw_mutex);
	return 0;
}

long p_h_hwbp_get_config(unsigned long arg)
{
	struct p_bp_config cfg;
	u32 i, n = 0;

	if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
		return -EFAULT;
	memset(&cfg, 0, sizeof(cfg));

	mutex_lock(&p_hw_mutex);
	cfg.tgid = p_hw_tgid;
	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		if (p_hw[i].active && n < P_BP_MAX_POINTS)
			cfg.points[n++] = p_hw[i].cfg;
	}
	cfg.point_count = n;
	mutex_unlock(&p_hw_mutex);

	cfg.num_brps = 4;
	cfg.num_wrps = 2;

	if (copy_to_user((void __user *)arg, &cfg, sizeof(cfg)))
		return -EFAULT;
	return 0;
}

long p_h_hwbp_get_records(unsigned long arg)
{
	struct p_bp_records_req req;
	struct p_hw_point *st;
	struct p_bp_record *tmp = NULL;
	unsigned long flags;
	u32 n = 0, avail;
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
	if (req.start_index < st->count)
		avail = st->count - req.start_index;
	else
		avail = 0;
	if (avail > req.capacity)
		avail = req.capacity;
	spin_unlock_irqrestore(&st->lock, flags);

	if (avail) {
		tmp = vmalloc(avail * sizeof(struct p_bp_record));
		if (!tmp) {
			mutex_unlock(&p_hw_mutex);
			return -ENOMEM;
		}
		spin_lock_irqsave(&st->lock, flags);
		memcpy(tmp, &st->records[req.start_index],
		       avail * sizeof(struct p_bp_record));
		spin_unlock_irqrestore(&st->lock, flags);
		n = avail;
	}
	mutex_unlock(&p_hw_mutex);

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

long p_h_hwbp_set_record(unsigned long arg)
{
	struct p_bp_set_record_req *req;
	struct p_hw_point *st;
	unsigned long flags;
	int ret = 0;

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
	return ret;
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

/* ------------------------------------------------------------------ */
int p_hwbp_init(void)
{
	memset(p_hw, 0, sizeof(p_hw));

	memset(&p_kp_wakeup, 0, sizeof(p_kp_wakeup));
	p_kp_wakeup.symbol_name = "wake_up_new_task";
	p_kp_wakeup.pre_handler = p_hw_wakeup_pre;
	p_hw_kp_wakeup_ok = register_kprobe(&p_kp_wakeup) == 0;

	memset(&p_kp_exit, 0, sizeof(p_kp_exit));
	p_kp_exit.symbol_name = "do_exit";
	p_kp_exit.pre_handler = p_hw_exit_pre;
	p_hw_kp_exit_ok = register_kprobe(&p_kp_exit) == 0;

	memset(&p_kp_perf_exit, 0, sizeof(p_kp_perf_exit));
	p_kp_perf_exit.symbol_name = "perf_event_exit_task";
	p_kp_perf_exit.pre_handler = p_hw_perf_exit_pre;
	p_hw_kp_perf_exit_ok = register_kprobe(&p_kp_perf_exit) == 0;
	return 0;
}

void p_hwbp_exit(void)
{
	if (p_hw_kp_wakeup_ok)
		unregister_kprobe(&p_kp_wakeup);
	if (p_hw_kp_exit_ok)
		unregister_kprobe(&p_kp_exit);
	if (p_hw_kp_perf_exit_ok)
		unregister_kprobe(&p_kp_perf_exit);
	mutex_lock(&p_hw_mutex);
	p_hw_remove_all();
	p_hw_tgid = 0;
	mutex_unlock(&p_hw_mutex);
}
