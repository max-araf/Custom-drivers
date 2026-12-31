// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — hardware breakpoint engine (4.19.325 ARM64)
 *
 * Points are installed with the per-task perf hardware-breakpoint backend on
 * exactly the threads the request asks for:
 *
 *   P_BP_MAIN_THREAD   -> the thread-group leader only (UnityMain)
 *   P_BP_OTHER_THREADS -> every other thread of the process
 *   P_BP_ALL_THREADS   -> all threads of the process
 *
 * Scope is honoured at attach time, so a scope=0 request arms one thread
 * instead of stamping the breakpoint onto every thread of the process.
 * That was the cause of the FPS collapse (6 points x 100+ threads = 600+
 * perf events, reprogrammed on every context switch) and of the breakpoints
 * being visible to anti-cheat threads.
 *
 * Threads created later are picked up from a kprobe on wake_up_new_task();
 * exiting threads are released from a kprobe on do_exit() and on
 * perf_event_exit_task() (the perf core frees their events itself).
 *
 * Every hit is finished with p_bp_step_over(): arm64's breakpoint handler
 * only chooses to single-step events that use the default perf overflow
 * handler, so a module with a custom handler must do it itself.  Without
 * this the same instruction re-faults forever, which is what freezes the
 * game / crashes it to a black screen.
 *
 * Safety against teardown: every point carries an atomic "users" gate that
 * the overflow handler takes with atomic_inc_not_zero().  Tear-down closes
 * the gate, unregisters the perf events, waits for in-flight handlers to
 * drain and only then vfree()s the record table.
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
#include <linux/delay.h>

#include "p_drv.h"

#define P_HW_MAX_SLOTS		512
/* Safety net: if a main-thread execute point never fires, extend it to the
 * other threads of the process - but only to a small, bounded set, never to
 * the whole 100+ thread process. */
#define P_HW_PROMOTE_CAP	24
#define P_HW_PROMOTE_TRIES	3
#define P_HW_PROMOTE_DELAY_MS	500

struct p_hw_slot {
	struct perf_event *perf;
	struct task_struct *task;
};

struct p_hw_point {
	bool active;
	bool promoted;
	atomic_t users;		/* overflow handlers in flight */
	atomic_t hits;		/* total overflow hits */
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
static unsigned int p_hw_promote_tries;
static struct delayed_work p_hw_promote_work;

static struct kprobe p_kp_wakeup;
static struct kprobe p_kp_exit;
static struct kprobe p_kp_perf_exit;
static bool p_hw_kp_wakeup_ok;
static bool p_hw_kp_exit_ok;
static bool p_hw_kp_perf_exit_ok;

/* ------------------------------------------------------------------ */
/* breakpoint handler                                                  */
/* ------------------------------------------------------------------ */
static void p_hw_handler(struct perf_event *bp, struct perf_sample_data *data,
			 struct pt_regs *regs)
{
	struct p_hw_point *st = bp->overflow_handler_context;
	struct p_bp_record rec;
	unsigned long flags;
	u32 i;

	if (!st)
		return;
	/* Teardown in progress (or done): never touch this point again. */
	if (!READ_ONCE(st->active) || !atomic_inc_not_zero(&st->users))
		return;

	atomic_inc(&st->hits);

	/* Fast path: the PC is already known, no register snapshot needed. */
	spin_lock_irqsave(&st->lock, flags);
	for (i = 0; i < st->count; i++) {
		if (st->records[i].pc == regs->pc) {
			st->records[i].hit_count++;
			if (p_record_touches_fp(&st->records[i])) {
				spin_unlock_irqrestore(&st->lock, flags);
				p_record_fp_sync();
				spin_lock_irqsave(&st->lock, flags);
			}
			p_record_apply_mask(&st->records[i], regs);
			spin_unlock_irqrestore(&st->lock, flags);
			goto step;
		}
	}
	spin_unlock_irqrestore(&st->lock, flags);

	/* First hit at this PC: snapshot the full register file. */
	p_record_fp_sync();
	p_record_capture(&rec, regs, regs->pc, -1);
	p_mask_set_all_read(&rec);

	spin_lock_irqsave(&st->lock, flags);
	if (st->count < P_BP_MAX_RECORDS)
		st->records[st->count++] = rec;
	spin_unlock_irqrestore(&st->lock, flags);

step:
	/* Let the faulting instruction run exactly once. */
	p_bp_step_over(regs, st->cfg.type == P_BP_EXECUTE);
	atomic_dec(&st->users);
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

static bool p_hw_task_ok(struct task_struct *t)
{
	if (t->flags & PF_EXITING)
		return false;
	if (!t->mm)			/* kernel thread */
		return false;
	return true;
}

static bool p_hw_want_thread(const struct p_hw_point *pt, struct task_struct *t)
{
	if (pt->promoted)
		return true;
	switch (pt->cfg.scope) {
	case P_BP_MAIN_THREAD:
		return t->pid == t->tgid ||
		       !strncmp(t->comm, "UnityMain", 9) ||
		       !strncmp(t->comm, "GameThread", 10);
	case P_BP_OTHER_THREADS:
		return t->pid != t->tgid;
	case P_BP_ALL_THREADS:
		return true;
	}
	return false;
}

static int p_hw_attach_one(struct p_hw_point *pt, struct task_struct *t)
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
	attr.bp_len = pt->cfg.length;
	attr.bp_type = hwtype;
	attr.disabled = 0;
	attr.exclude_kernel = 1;
	attr.exclude_hv = 1;
	attr.pinned = 1;

	/* All attach paths hold p_hw_mutex, so slot search + store is serialized. */
	perf = register_user_hw_breakpoint(&attr, p_hw_handler, pt, t);
	if (IS_ERR(perf))
		return PTR_ERR(perf);

	get_task_struct(t);
	spin_lock_irqsave(&p_hw_slot_lock, flags);
	for (i = 0; i < P_HW_MAX_SLOTS; i++) {
		if (!pt->slots[i].perf && !pt->slots[i].task) {
			free_idx = i;
			break;
		}
	}
	if (free_idx >= 0) {
		pt->slots[free_idx].perf = perf;
		pt->slots[free_idx].task = t;
	}
	spin_unlock_irqrestore(&p_hw_slot_lock, flags);

	if (free_idx < 0) {
		put_task_struct(t);
		unregister_hw_breakpoint(perf);
		return -ENOSPC;
	}
	return 0;
}

static int p_hw_attach_threads(struct p_hw_point *pt, struct task_struct *leader,
			       int max_threads, bool skip_leader)
{
	struct task_struct **batch;
	struct task_struct *t;
	int n = 0, i, ret = 0, ok = 0;

	if (max_threads > P_HW_MAX_SLOTS)
		max_threads = P_HW_MAX_SLOTS;

	/* Heap, not stack: 512 pointers would blow the 2K frame budget. */
	batch = kcalloc(max_threads, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;

	rcu_read_lock();
	for_each_thread(leader, t) {
		if (n >= max_threads)
			break;
		if (skip_leader && t->pid == t->tgid)
			continue;
		if (!p_hw_task_ok(t))
			continue;
		if (!p_hw_want_thread(pt, t))
			continue;
		get_task_struct(t);
		batch[n++] = t;
	}
	rcu_read_unlock();

	for (i = 0; i < n; i++) {
		int r = p_hw_attach_one(pt, batch[i]);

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

static void p_hw_teardown_point(struct p_hw_point *pt)
{
	unsigned long flags;
	int i, j;

	WRITE_ONCE(pt->active, false);
	pt->promoted = false;

	for (j = 0; j < P_HW_MAX_SLOTS; j++) {
		struct perf_event *perf;
		struct task_struct *t;

		spin_lock_irqsave(&p_hw_slot_lock, flags);
		perf = pt->slots[j].perf;
		t = pt->slots[j].task;
		pt->slots[j].perf = NULL;
		pt->slots[j].task = NULL;
		spin_unlock_irqrestore(&p_hw_slot_lock, flags);

		/*
		 * A task that is already exiting has its perf events released
		 * by perf_event_exit_task() (our kprobe on it drops the slot
		 * first).  Unregistering again would double-release the event.
		 */
		if (perf && !(t && (t->flags & PF_EXITING)))
			unregister_hw_breakpoint(perf);
		if (t)
			put_task_struct(t);
	}

	/* Drain handlers that already entered before the gate closed. */
	if (atomic_read(&pt->users) > 0)
		atomic_dec(&pt->users);
	for (i = 0; i < 1000 && atomic_read(&pt->users) > 0; i++)
		msleep(1);

	if (pt->records) {
		vfree(pt->records);
		pt->records = NULL;
	}
	pt->count = 0;
	atomic_set(&pt->hits, 0);
	memset(&pt->cfg, 0, sizeof(pt->cfg));
}

static void p_hw_remove_all(void)
{
	int i;

	for (i = 0; i < P_BP_MAX_POINTS; i++)
		p_hw_teardown_point(&p_hw[i]);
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

	mutex_lock(&p_hw_mutex);
	if (p_hw_task_ok(t)) {
		for (i = 0; i < P_BP_MAX_POINTS; i++) {
			if (p_hw[i].active && p_hw_want_thread(&p_hw[i], t))
				p_hw_attach_one(&p_hw[i], t);
		}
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
/* bounded scope promotion (safety net)                                */
/* ------------------------------------------------------------------ */
/*
 * A scope=MAIN_THREAD execute point is attached to the thread-group leader
 * only.  If the hooked function turns out to be called from a worker thread
 * the point never fires; in that case - and only then - the point is
 * extended to a bounded set of the process' other threads.
 */
static void p_hw_promote_fn(struct work_struct *work)
{
	struct task_struct *leader;
	int i, promoted = 0;

	mutex_lock(&p_hw_mutex);
	if (!p_hw_tgid) {
		mutex_unlock(&p_hw_mutex);
		return;
	}

	leader = p_task_get(p_hw_tgid);
	if (!leader) {
		mutex_unlock(&p_hw_mutex);
		return;
	}

	for (i = 0; i < P_BP_MAX_POINTS; i++) {
		struct p_hw_point *pt = &p_hw[i];

		if (!pt->active || pt->promoted ||
		    pt->cfg.scope != P_BP_MAIN_THREAD ||
		    pt->cfg.type != P_BP_EXECUTE)
			continue;
		if (atomic_read(&pt->hits))
			continue;	/* the leader is hitting: nothing to do */

		pt->promoted = true;
		p_hw_attach_threads(pt, leader, P_HW_PROMOTE_CAP, true);
		promoted++;
	}
	p_task_put(leader);

	if (promoted && ++p_hw_promote_tries < P_HW_PROMOTE_TRIES)
		schedule_delayed_work(&p_hw_promote_work,
				      msecs_to_jiffies(P_HW_PROMOTE_DELAY_MS));

	mutex_unlock(&p_hw_mutex);
}

/* ------------------------------------------------------------------ */
/* ioctls                                                              */
/* ------------------------------------------------------------------ */
long p_h_hwbp_set(unsigned long arg)
{
	struct p_bp_set_req req;
	struct task_struct *task;
	u32 i;
	int ret = 0, armed = 0, need_promote = 0;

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

	cancel_delayed_work_sync(&p_hw_promote_work);

	mutex_lock(&p_hw_mutex);
	p_hw_remove_all();
	p_hw_tgid = 0;
	p_hw_promote_tries = 0;

	for (i = 0; i < req.point_count; i++) {
		struct p_bp_point *pc = &req.points[i];
		struct p_hw_point *pt = &p_hw[i];

		if (!pc->address || pc->length < 1 || pc->length > 8 ||
		    pc->scope > P_BP_ALL_THREADS) {
			ret = -EINVAL;
			break;
		}
		if (p_bp_type_to_hw(pc->type) < 0) {
			ret = -EINVAL;
			break;
		}
		/* an execute breakpoint must be 4-byte aligned, length 4 */
		if (pc->type == P_BP_EXECUTE &&
		    ((pc->address & 3) || pc->length != 4)) {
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
		atomic_set(&pt->hits, 0);
		atomic_set(&pt->users, 1);	/* gate open */
		pt->cfg = *pc;
		pt->count = 0;
		pt->promoted = false;
		pt->active = true;

		ret = p_hw_attach_threads(pt, task, P_HW_MAX_SLOTS, false);
		if (ret) {
			/*
			 * This point could not be armed at all (for example the
			 * 5th execute point on a 4-BRP core).  Keep the ones
			 * that did arm instead of failing the whole request.
			 */
			p_hw_teardown_point(pt);
			continue;
		}
		armed++;
		if (pc->scope == P_BP_MAIN_THREAD &&
		    pc->type == P_BP_EXECUTE)
			need_promote = 1;
	}
	p_hw_tgid = armed ? req.tgid : 0;
	mutex_unlock(&p_hw_mutex);
	p_task_put(task);

	if (need_promote)
		schedule_delayed_work(&p_hw_promote_work,
				      msecs_to_jiffies(P_HW_PROMOTE_DELAY_MS));

	if (!armed)
		return ret ? ret : -ENOSPC;
	return 0;
}

long p_h_hwbp_remove(unsigned long arg)
{
	cancel_delayed_work_sync(&p_hw_promote_work);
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
	INIT_DELAYED_WORK(&p_hw_promote_work, p_hw_promote_fn);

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
	cancel_delayed_work_sync(&p_hw_promote_work);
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
