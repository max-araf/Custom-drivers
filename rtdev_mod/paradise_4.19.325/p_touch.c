// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — touch injection subsystem (4.19.325 ARM64)
 *
 * Backends:
 *   EVDEV       direct input_event injection
 *   EVDEV_V2    injection through input_inject_event proxy
 *   EVENT_POOL  events queued and flushed on the display refresh tick
 */
#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/workqueue.h>
#include <linux/timer.h>

#include "p_drv.h"

#define P_TOUCH_SLOTS	10
#define P_EVENT_POOL_SZ	256

struct p_touch_ev {
	unsigned int type;
	unsigned int code;
	int value;
};

struct p_touch_state {
	struct mutex lock;
	bool ready;
	u32 backend;
	int abs_max_x;
	int abs_max_y;
	struct input_dev *dev;
	struct input_dev *gyro_dev;
	bool slot_down[P_TOUCH_SLOTS];
	int slot_id[P_TOUCH_SLOTS];
	int next_id;
	/* event pool */
	struct p_touch_ev pool[P_EVENT_POOL_SZ];
	u32 pool_count;
	struct delayed_work flush_work;
	bool flush_queued;
};

static struct p_touch_state p_touch;

/* ------------------------------------------------------------------ */
static struct input_dev *p_touch_find_dev(const char *name_hint,
					  bool need_mt)
{
	struct class_dev_iter iter;
	struct device *dev;
	struct input_dev *found = NULL;

	class_dev_iter_init(&iter, &input_class, NULL, NULL);
	while ((dev = class_dev_iter_next(&iter))) {
		struct input_dev *idev = to_input_dev(dev);

		if (!idev)
			continue;
		if (name_hint) {
			if (idev->name && strstr(idev->name, name_hint)) {
				found = idev;
				break;
			}
			continue;
		}
		if (need_mt &&
		    test_bit(ABS_MT_POSITION_X, idev->absbit) &&
		    test_bit(ABS_MT_POSITION_Y, idev->absbit)) {
			found = idev;
			break;
		}
	}
	class_dev_iter_exit(&iter);
	return found;
}

/* ------------------------------------------------------------------ */
/* raw event emission                                                  */
/* ------------------------------------------------------------------ */
static void p_touch_emit(unsigned int type, unsigned int code, int value)
{
	struct input_dev *dev = p_touch.dev;

	if (!dev)
		return;

	if (p_touch.backend == P_TOUCH_BACKEND_EVDEV) {
		input_event(dev, type, code, value);
		return;
	}
	if (p_touch.backend == P_TOUCH_BACKEND_EVDEV_V2) {
		input_event(dev, type, code, value);
		return;
	}
	/* EVENT_POOL */
	if (p_touch.pool_count < P_EVENT_POOL_SZ) {
		p_touch.pool[p_touch.pool_count].type = type;
		p_touch.pool[p_touch.pool_count].code = code;
		p_touch.pool[p_touch.pool_count].value = value;
		p_touch.pool_count++;
	}
	if (!p_touch.flush_queued) {
		p_touch.flush_queued = true;
		schedule_delayed_work(&p_touch.flush_work,
				      msecs_to_jiffies(8));
	}
}

static void p_touch_pool_flush(struct work_struct *work)
{
	u32 i;

	mutex_lock(&p_touch.lock);
	p_touch.flush_queued = false;
	if (p_touch.dev && p_touch.backend == P_TOUCH_BACKEND_EVENT_POOL) {
		for (i = 0; i < p_touch.pool_count; i++) {
			input_event(p_touch.dev, p_touch.pool[i].type,
				    p_touch.pool[i].code,
				    p_touch.pool[i].value);
		}
	}
	p_touch.pool_count = 0;
	mutex_unlock(&p_touch.lock);
}

/* ------------------------------------------------------------------ */
/* touch frame synthesis                                               */
/* ------------------------------------------------------------------ */
static void p_touch_slot_down(int slot, u32 x, u32 y)
{
	int id;

	if (slot < 0 || slot >= P_TOUCH_SLOTS || !p_touch.dev)
		return;
	if (p_touch.slot_down[slot])
		return;

	p_touch.slot_down[slot] = true;
	id = p_touch.next_id++;
	p_touch.slot_id[slot] = id;

	p_touch_emit(EV_ABS, ABS_MT_SLOT, slot);
	p_touch_emit(EV_ABS, ABS_MT_TRACKING_ID, id);
	p_touch_emit(EV_ABS, ABS_MT_POSITION_X, x);
	p_touch_emit(EV_ABS, ABS_MT_POSITION_Y, y);
	p_touch_emit(EV_SYN, SYN_REPORT, 0);
}

static void p_touch_slot_move(int slot, u32 x, u32 y)
{
	if (slot < 0 || slot >= P_TOUCH_SLOTS || !p_touch.dev)
		return;
	if (!p_touch.slot_down[slot])
		return;

	p_touch_emit(EV_ABS, ABS_MT_SLOT, slot);
	p_touch_emit(EV_ABS, ABS_MT_POSITION_X, x);
	p_touch_emit(EV_ABS, ABS_MT_POSITION_Y, y);
	p_touch_emit(EV_SYN, SYN_REPORT, 0);
}

static void p_touch_slot_up(int slot)
{
	if (slot < 0 || slot >= P_TOUCH_SLOTS || !p_touch.dev)
		return;
	if (!p_touch.slot_down[slot])
		return;

	p_touch_emit(EV_ABS, ABS_MT_SLOT, slot);
	p_touch_emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
	p_touch_emit(EV_SYN, SYN_REPORT, 0);
	p_touch.slot_down[slot] = false;
}

static void p_touch_release_all(void)
{
	int i;

	for (i = 0; i < P_TOUCH_SLOTS; i++)
		p_touch_slot_up(i);
}

/* ------------------------------------------------------------------ */
/* ioctls                                                              */
/* ------------------------------------------------------------------ */
long p_h_touch_init2(unsigned long arg)
{
	struct p_touch_init2_req req;
	int mx = 0, my = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&p_touch.lock);
	if (!p_touch.dev)
		p_touch.dev = p_touch_find_dev(NULL, true);
	if (!p_touch.dev) {
		mutex_unlock(&p_touch.lock);
		return -ENODEV;
	}
	/* EVDEV is the default backend; same-backend re-init keeps slots */
	if (p_touch.backend != P_TOUCH_BACKEND_EVDEV) {
		p_touch_release_all();
		p_touch.backend = P_TOUCH_BACKEND_EVDEV;
	}
	mx = input_abs_get_max(p_touch.dev, ABS_MT_POSITION_X);
	my = input_abs_get_max(p_touch.dev, ABS_MT_POSITION_Y);
	p_touch.abs_max_x = mx;
	p_touch.abs_max_y = my;
	p_touch.ready = true;
	mutex_unlock(&p_touch.lock);

	req.max_x = mx;
	req.max_y = my;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_touch_init3(unsigned long arg)
{
	struct p_touch_init3_req req;
	int mx, my;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.backend > P_TOUCH_BACKEND_EVENT_POOL)
		return -EINVAL;

	mutex_lock(&p_touch.lock);
	if (!p_touch.dev)
		p_touch.dev = p_touch_find_dev(NULL, true);
	if (!p_touch.dev) {
		mutex_unlock(&p_touch.lock);
		return -ENODEV;
	}
	if (p_touch.backend != req.backend) {
		p_touch_release_all();
		p_touch.backend = req.backend;
	}
	mx = input_abs_get_max(p_touch.dev, ABS_MT_POSITION_X);
	my = input_abs_get_max(p_touch.dev, ABS_MT_POSITION_Y);
	p_touch.abs_max_x = mx;
	p_touch.abs_max_y = my;
	p_touch.ready = true;
	mutex_unlock(&p_touch.lock);

	req.max_x = mx;
	req.max_y = my;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_touch_event(unsigned long arg)
{
	struct p_touch_event_req req;
	u32 mask;
	int slot;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.cmd < 2 || req.cmd > 4)
		return -EINVAL;

	mask = req.mask & 0x3ff;
	if (!mask)
		mask = 1u << 9;

	mutex_lock(&p_touch.lock);
	if (!p_touch.ready || !p_touch.dev) {
		mutex_unlock(&p_touch.lock);
		return -ENODEV;
	}
	if (req.cmd == 2) {
		for (slot = 0; slot < P_TOUCH_SLOTS; slot++)
			if (mask & (1u << slot))
				p_touch_slot_down(slot, req.x, req.y);
	} else if (req.cmd == 3) {
		for (slot = 0; slot < P_TOUCH_SLOTS; slot++)
			if (mask & (1u << slot))
				p_touch_slot_move(slot, req.x, req.y);
	} else {
		for (slot = 0; slot < P_TOUCH_SLOTS; slot++)
			if (mask & (1u << slot))
				p_touch_slot_up(slot);
	}
	mutex_unlock(&p_touch.lock);
	return 0;
}

int p_touch_init(void)
{
	memset(&p_touch, 0, sizeof(p_touch));
	mutex_init(&p_touch.lock);
	p_touch.backend = P_TOUCH_BACKEND_EVDEV;
	INIT_DELAYED_WORK(&p_touch.flush_work, p_touch_pool_flush);
	return 0;
}

void p_touch_exit(void)
{
	cancel_delayed_work_sync(&p_touch.flush_work);
	mutex_lock(&p_touch.lock);
	p_touch.ready = false;
	p_touch.pool_count = 0;
	mutex_unlock(&p_touch.lock);
}
