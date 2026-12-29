// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — gyro offset / pulse subsystem (4.19.325 ARM64)
 *
 * Offsets are applied to gyro events coming through the input subsystem.
 * Pulses spend the requested angular budget at a bounded rate and can be
 * queried or cancelled.  If no gyro sensor is present the calls still
 * succeed/fail cleanly by errno without touching hardware.
 */
#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/input.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include "p_drv.h"

#define P_GYRO_TICK_NS	(5ull * 1000 * 1000)	/* 5 ms */
#define P_GYRO_SCALE	1000.0f

static struct input_dev *p_gyro_in_dev;
static struct kprobe p_gyro_kp;
static struct p_gyro_state p_gyro;

/* ------------------------------------------------------------------ */
static void p_gyro_pulse_tick(struct hrtimer *t)
{
	unsigned long flags;
	u64 now = ktime_to_ns(ktime_get());
	bool again = false;

	spin_lock_irqsave(&p_gyro.lock, flags);
	if (p_gyro.pulse_active) {
		if (now >= p_gyro.pulse.deadline_ns) {
			p_gyro.pulse.status = P_GYRO_PULSE_TIMED_OUT;
			p_gyro.pulse_active = false;
		} else {
			float rx = p_gyro.pulse.target_x - p_gyro.pulse.applied_x;
			float ry = p_gyro.pulse.target_y - p_gyro.pulse.applied_y;
			float max_step = p_gyro.pulse.max_rate *
					 ((float)P_GYRO_TICK_NS / 1000000000.0f);
			float dx, dy;

			if (rx == 0.0f && ry == 0.0f) {
				p_gyro.pulse.status = P_GYRO_PULSE_COMPLETED;
				p_gyro.pulse_active = false;
			} else {
				if (rx > max_step)
					dx = max_step;
				else if (rx < -max_step)
					dx = -max_step;
				else
					dx = rx;
				if (ry > max_step)
					dy = max_step;
				else if (ry < -max_step)
					dy = -max_step;
				else
					dy = ry;

				p_gyro.pulse.applied_x += dx;
				p_gyro.pulse.applied_y += dy;
				p_gyro.off_x += dx;
				p_gyro.off_y += dy;

				if (p_gyro.pulse.applied_x == p_gyro.pulse.target_x &&
				    p_gyro.pulse.applied_y == p_gyro.pulse.target_y) {
					p_gyro.pulse.status = P_GYRO_PULSE_COMPLETED;
					p_gyro.pulse_active = false;
				} else {
					again = true;
				}
			}
		}
	}
	spin_unlock_irqrestore(&p_gyro.lock, flags);

	if (again)
		hrtimer_start_range_ns(&p_gyro.pulse_timer,
				       ktime_add_ns(ktime_get(), P_GYRO_TICK_NS),
				       0, HRTIMER_MODE_ABS);
}

long p_h_gyro_update(struct p_conn *c, unsigned long arg)
{
	struct p_gyro_update_req req;
	unsigned long flags;
	u32 mask;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mask = req.type_mask ? req.type_mask : P_GYRO_MASK_ALL;

	spin_lock_irqsave(&p_gyro.lock, flags);
	if (p_gyro.pulse_active) {
		spin_unlock_irqrestore(&p_gyro.lock, flags);
		return -EBUSY;
	}
	p_gyro.type_mask = mask;
	if (req.enable) {
		p_gyro.enable = 1;
		p_gyro.off_x = req.x;
		p_gyro.off_y = req.y;
	} else {
		p_gyro.enable = 0;
		p_gyro.off_x = 0.0f;
		p_gyro.off_y = 0.0f;
	}
	spin_unlock_irqrestore(&p_gyro.lock, flags);
	return 0;
}

static long p_gyro_submit(struct p_gyro_pulse_req *req)
{
	unsigned long flags;
	u64 now;
	int ret = 0;

	if (req->timeout_ms == 0 || req->max_rate <= 0.0f)
		return -EINVAL;

	spin_lock_irqsave(&p_gyro.lock, flags);
	if (p_gyro.enable || p_gyro.pulse_active) {
		ret = -EBUSY;
		spin_unlock_irqrestore(&p_gyro.lock, flags);
		return ret;
	}
	now = ktime_to_ns(ktime_get());
	if (++p_gyro.seq == 0)
		p_gyro.seq = 1;
	p_gyro.pulse.sequence = p_gyro.seq;
	p_gyro.pulse.status = P_GYRO_PULSE_ACTIVE;
	p_gyro.pulse.error = 0;
	p_gyro.pulse.type_mask = req->type_mask;
	p_gyro.pulse.target_x = req->x_rad;
	p_gyro.pulse.target_y = req->y_rad;
	p_gyro.pulse.max_rate = req->max_rate;
	p_gyro.pulse.applied_x = 0.0f;
	p_gyro.pulse.applied_y = 0.0f;
	p_gyro.pulse.started_ns = now;
	p_gyro.pulse.deadline_ns = now + (u64)req->timeout_ms * 1000000ull;
	p_gyro.pulse_active = true;
	req->sequence = p_gyro.pulse.sequence;
	spin_unlock_irqrestore(&p_gyro.lock, flags);

	hrtimer_start_range_ns(&p_gyro.pulse_timer,
			       ktime_add_ns(ktime_get(), P_GYRO_TICK_NS),
			       0, HRTIMER_MODE_ABS);
	return 0;
}

long p_h_gyro_pulse(struct p_conn *c, unsigned long arg)
{
	struct p_gyro_pulse_req req;
	unsigned long flags;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	switch (req.op) {
	case P_GYRO_PULSE_SUBMIT: {
		long r = p_gyro_submit(&req);

		if (r)
			return r;
		break;
	}
	case P_GYRO_PULSE_CANCEL:
		spin_lock_irqsave(&p_gyro.lock, flags);
		if (!p_gyro.pulse_active ||
		    p_gyro.pulse.sequence != req.sequence) {
			spin_unlock_irqrestore(&p_gyro.lock, flags);
			return -ENOENT;
		}
		p_gyro.pulse.status = P_GYRO_PULSE_CANCELLED;
		p_gyro.pulse_active = false;
		spin_unlock_irqrestore(&p_gyro.lock, flags);
		hrtimer_cancel(&p_gyro.pulse_timer);
		return 0;
	case P_GYRO_PULSE_QUERY:
		spin_lock_irqsave(&p_gyro.lock, flags);
		if (p_gyro.pulse.sequence != req.sequence) {
			spin_unlock_irqrestore(&p_gyro.lock, flags);
			return -ENOENT;
		}
		req.status = p_gyro.pulse.status;
		req.error = p_gyro.pulse.error;
		{
			double dx = (double)p_gyro.pulse.applied_x;
			double dy = (double)p_gyro.pulse.applied_y;

			memcpy(&req.executed_x_bits, &dx, sizeof(dx));
			memcpy(&req.executed_y_bits, &dy, sizeof(dy));
		}
		spin_unlock_irqrestore(&p_gyro.lock, flags);
		break;
	default:
		return -EINVAL;
	}

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* input_event hook: apply offsets to gyro sensor events               */
/* ------------------------------------------------------------------ */
static int p_gyro_input_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct input_dev *dev = (struct input_dev *)regs->regs[0];
	unsigned int type = (unsigned int)regs->regs[1];
	unsigned int code = (unsigned int)regs->regs[2];
	int value = (int)regs->regs[3];
	unsigned long flags;
	float off = 0.0f;

	if (!p_gyro_in_dev || dev != p_gyro_in_dev)
		return 0;
	if (type != EV_ABS)
		return 0;
	if (code != ABS_X && code != ABS_Y && code != ABS_RX &&
	    code != ABS_RY)
		return 0;

	spin_lock_irqsave(&p_gyro.lock, flags);
	if (p_gyro.enable) {
		if (code == ABS_X || code == ABS_RX)
			off = p_gyro.off_x;
		else
			off = p_gyro.off_y;
	}
	spin_unlock_irqrestore(&p_gyro.lock, flags);

	if (off != 0.0f)
		regs->regs[3] = (u64)(value + (int)(off * P_GYRO_SCALE));
	return 0;
}

int p_gyro_init(void)
{
	struct class_dev_iter iter;
	struct device *dev;

	memset(&p_gyro, 0, sizeof(p_gyro));
	spin_lock_init(&p_gyro.lock);
	hrtimer_init(&p_gyro.pulse_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	p_gyro.pulse_timer.function = p_gyro_pulse_tick;

	p_gyro_in_dev = NULL;
	class_dev_iter_init(&iter, input_class, NULL, NULL);
	while ((dev = class_dev_iter_next(&iter))) {
		struct input_dev *idev = to_input_dev(dev);

		if (idev && idev->name &&
		    (strstr(idev->name, "gyro") || strstr(idev->name, "Gyro"))) {
			p_gyro_in_dev = idev;
			break;
		}
	}
	class_dev_iter_exit(&iter);

	memset(&p_gyro_kp, 0, sizeof(p_gyro_kp));
	p_gyro_kp.symbol_name = "input_event";
	p_gyro_kp.pre_handler = p_gyro_input_pre;
	register_kprobe(&p_gyro_kp);
	return 0;
}

void p_gyro_exit(void)
{
	unregister_kprobe(&p_gyro_kp);
	hrtimer_cancel(&p_gyro.pulse_timer);
}

void p_gyro_conn_stop(struct p_conn *c)
{
	hrtimer_cancel(&p_gyro.pulse_timer);
	p_gyro.pulse_active = false;
	p_gyro.enable = 0;
}
