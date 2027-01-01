// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — touch subsystem (4.19.325 ARM64), 1:1 with the official 5.10.252
 * module.
 *
 * The official driver does NOT push MT events into the input core.  It keeps
 * a 10-entry slot table and emits the event stream from the evdev read()
 * proxy (p_touch_proxy.c): every read() by the reader (uid 1000, the Android
 * InputReader) is turned into a re-synthesised stream built from this table,
 * so real touches and injected ones travel through the same path.
 *
 * Command word -> handler (exactly the 5.10.252 ioctl switch):
 *   0x4008571e  touch_init     arg { u32 w; u32 h; }              8 bytes
 *   0x4010571f  touch_event    arg { u32 slot; u32 x; u32 y; u32 state; }
 *                                                              16 bytes
 *   0x80885721  touch_status   copy-out 136-byte status block
 *   0xc0205720  touch_destroy  no argument
 *
 * Legacy command words kept for older panels:
 *   0x8008571e  init2  { u32 max_x; u32 max_y; }  (writes abs max back)
 *   0xc0105722  init3  { u32 backend; u32 pad; u32 max_x; u32 max_y; }
 *   0x4018571f  event24 { u64 cmd; u32 x; u32 y; u32 mask; u32 pad; }
 */
#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/string.h>

#include "p_drv.h"
#include "p_touch.h"

static struct p_touch_state p_touch_ctx;

struct p_touch_state *p_touch_state_get(void)
{
	return &p_touch_ctx;
}

/* ------------------------------------------------------------------ */
/* device discovery                                                    */
/* ------------------------------------------------------------------ */
static bool p_dev_is_input_node(struct device *d)
{
	const char *n = dev_name(d);

	return n && !strncmp(n, "input", 5);
}

static struct input_dev *p_touch_find_mt_dev(void)
{
	struct class_dev_iter iter;
	struct device *d;
	struct input_dev *found = NULL;

	class_dev_iter_init(&iter, &input_class, NULL, NULL);
	while ((d = class_dev_iter_next(&iter))) {
		struct input_dev *idev;

		/* eventN nodes live in the same class - skip them, their
		 * container_of() would not be a struct input_dev */
		if (!p_dev_is_input_node(d))
			continue;
		idev = to_input_dev(d);
		if (!idev)
			continue;
		if (test_bit(EV_ABS, idev->evbit) &&
		    test_bit(ABS_MT_POSITION_X, idev->absbit) &&
		    test_bit(ABS_MT_POSITION_Y, idev->absbit) &&
		    test_bit(ABS_MT_TRACKING_ID, idev->absbit)) {
			found = idev;
			break;
		}
	}
	class_dev_iter_exit(&iter);
	return found;
}

/*
 * Find the /dev/input/eventN device that belongs to the MT input_dev and
 * remember its dev_t + node name.  Runs in process context (ioctl).
 */
static void p_touch_resolve_evdev_locked(struct input_dev *idev)
{
	struct class_dev_iter iter;
	struct device *d;

	class_dev_iter_init(&iter, &input_class, NULL, NULL);
	while ((d = class_dev_iter_next(&iter))) {
		const char *n = dev_name(d);

		if (!n || strncmp(n, "event", 5))
			continue;
		if (d->parent != &idev->dev)
			continue;
		p_touch_ctx.rdev = d->devt;
		snprintf(p_touch_ctx.devpath, sizeof(p_touch_ctx.devpath),
			 "/dev/input/%s", n);
		break;
	}
	class_dev_iter_exit(&iter);
}

static s32 p_abs_min(struct input_dev *d, unsigned int axis)
{
	return d->absinfo ? d->absinfo[axis].minimum : 0;
}

static s32 p_abs_max(struct input_dev *d, unsigned int axis)
{
	return d->absinfo ? d->absinfo[axis].maximum : 0;
}

static void p_touch_refresh_locked(void)
{
	struct input_dev *idev;

	if (!p_touch_ctx.dev)
		p_touch_ctx.dev = p_touch_find_mt_dev();
	idev = p_touch_ctx.dev;
	if (!idev)
		return;

	p_touch_ctx.xmin = p_abs_min(idev, ABS_MT_POSITION_X);
	p_touch_ctx.xmax = p_abs_max(idev, ABS_MT_POSITION_X);
	p_touch_ctx.ymin = p_abs_min(idev, ABS_MT_POSITION_Y);
	p_touch_ctx.ymax = p_abs_max(idev, ABS_MT_POSITION_Y);

	memset(&p_touch_ctx.caps, 0, sizeof(p_touch_ctx.caps));
	p_touch_ctx.caps.slot = test_bit(ABS_MT_SLOT, idev->absbit) ? 1 : 0;
	p_touch_ctx.caps.tid = test_bit(ABS_MT_TRACKING_ID, idev->absbit) ? 1 : 0;
	p_touch_ctx.caps.major = test_bit(ABS_MT_TOUCH_MAJOR, idev->absbit) ? 1 : 0;
	p_touch_ctx.caps.pressure = test_bit(ABS_MT_PRESSURE, idev->absbit) ? 1 : 0;
	p_touch_ctx.caps.btn_touch = test_bit(BTN_TOUCH, idev->keybit) ? 1 : 0;
	p_touch_ctx.caps.btn_finger = test_bit(BTN_TOOL_FINGER, idev->keybit) ? 1 : 0;

	if (!p_touch_ctx.rdev)
		p_touch_resolve_evdev_locked(idev);
}

static void p_touch_reset_slots_locked(void)
{
	int i;

	for (i = 0; i < P_TOUCH_SLOTS; i++) {
		memset(&p_touch_ctx.slots[i], 0, sizeof(p_touch_ctx.slots[i]));
		p_touch_ctx.slots[i].tid = -1;
	}
	p_touch_ctx.finger_down = 0;
}

/* ------------------------------------------------------------------ */
/* wake-up kick: the reader is blocked in the evdev poll/read          */
/* ------------------------------------------------------------------ */
static void p_touch_kick_locked(void)
{
	struct input_dev *dev = p_touch_ctx.dev;

	if (!dev)
		return;
	input_event(dev, EV_SYN, 1, 0);
	input_event(dev, EV_SYN, SYN_REPORT, 0);
}

/* ------------------------------------------------------------------ */
/* slot <-> screen coordinate scaling (5.10 formula)                   */
/* ------------------------------------------------------------------ */
static s32 p_touch_scale(s32 v, s32 lo, s32 hi, u32 screen)
{
	s64 span = (s64)hi - lo + 1;
	s64 vv, scaled, q;

	if (v < 0)
		vv = 0;
	else if ((u32)v >= screen)
		vv = screen - 1;
	else
		vv = v;

	q = span / (s64)screen;
	if (q >= 1)
		scaled = q * vv;
	else
		scaled = (span * vv + (s64)(screen / 2)) / (s64)screen;

	scaled += lo;
	if (scaled > hi)
		scaled = hi;
	if (scaled < lo)
		scaled = lo;
	return (s32)scaled;
}

/* ------------------------------------------------------------------ */
/* single slot update (16-byte 5.10 event form)                        */
/* ------------------------------------------------------------------ */
static long p_touch_apply(u32 slot, s32 x, s32 y, u32 state)
{
	struct p_touch_slot *s;
	s32 outx, outy;

	if (slot >= P_TOUCH_SLOTS)
		return -EINVAL;

	s = &p_touch_ctx.slots[slot];

	if (state == 0) {
		if (s->down || s->tid != -1) {
			s->down = 0;
			s->used = 1;
			s->tid = -1;
			s->updated = 1;
			p_touch_kick_locked();
		}
		return 0;
	}

	/* same preconditions as 5.10: proxy must be armed + screen known */
	if (!p_touch_ctx.active ||
	    p_touch_ctx.scr_a < 2 || p_touch_ctx.scr_b < 2)
		return -EINVAL;
	if (p_touch_ctx.xmax <= p_touch_ctx.xmin ||
	    p_touch_ctx.ymax <= p_touch_ctx.ymin)
		return -EINVAL;

	outx = p_touch_scale(x, p_touch_ctx.xmin, p_touch_ctx.xmax,
			     p_touch_ctx.scr_a);
	outy = p_touch_scale(y, p_touch_ctx.ymin, p_touch_ctx.ymax,
			     p_touch_ctx.scr_b);

	s->down = 1;
	s->used = 1;
	s->tid = P_TOUCH_TID_BASE + (s32)slot;
	s->x = outx;
	s->y = outy;
	s->updated = 1;
	p_touch_kick_locked();
	return 0;
}

long p_h_touch_event16(unsigned long arg)
{
	struct p_touch_event16_req req;
	long ret;

	if (!arg)
		return -EINVAL;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&p_touch_ctx.lock);
	ret = p_touch_apply(req.slot, (s32)req.x, (s32)req.y, req.state);
	mutex_unlock(&p_touch_ctx.lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* legacy 24-byte event form                                           */
/* ------------------------------------------------------------------ */
long p_h_touch_event(unsigned long arg)
{
	struct p_touch_event_req req;
	u32 mask;
	int i;
	long ret = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mask = req.mask & 0x3ffu;
	if (!mask)
		mask = 1u << (P_TOUCH_SLOTS - 1);

	if (req.cmd < 2 || req.cmd > 4)
		return -EINVAL;

	mutex_lock(&p_touch_ctx.lock);
	for (i = 0; i < P_TOUCH_SLOTS; i++) {
		if (!(mask & (1u << i)))
			continue;
		ret = p_touch_apply(i, (s32)req.x, (s32)req.y,
				    req.cmd == 4 ? 0 : 1);
		if (ret)
			break;
	}
	mutex_unlock(&p_touch_ctx.lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* init / destroy                                                      */
/* ------------------------------------------------------------------ */
static long p_touch_init_common(u32 w, u32 h, bool write_back, unsigned long arg)
{
	int i;

	if ((s32)w < 2 || (s32)h < 2)
		return -EINVAL;

	mutex_lock(&p_touch_ctx.lock);
	p_touch_ctx.scr_a = min(w, h);
	p_touch_ctx.scr_b = max(w, h);
	for (i = 0; i < P_TOUCH_SLOTS; i++) {
		memset(&p_touch_ctx.slots[i], 0, sizeof(p_touch_ctx.slots[i]));
		p_touch_ctx.slots[i].tid = -1;
	}
	p_touch_ctx.finger_down = 0;
	p_touch_ctx.uid = P_TOUCH_READER_UID;
	p_touch_refresh_locked();
	mutex_unlock(&p_touch_ctx.lock);

	/* install the __arm64_sys_read probe (no-op if already armed) */
	p_touch_proxy_arm();

	if (write_back) {
		struct p_touch_init2_req r2;

		r2.max_x = p_touch_ctx.xmax;
		r2.max_y = p_touch_ctx.ymax;
		if (copy_to_user((void __user *)arg, &r2, sizeof(r2)))
			return -EFAULT;
	}

	return 0;
}

/* 0x4008571e — official 5.10 touch_init { u32 w; u32 h; } */
long p_h_touch_init(unsigned long arg)
{
	struct p_touch_init_req req;

	if (!arg)
		return -EINVAL;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if ((s32)req.w < 2 || (s32)req.h < 2)
		return -EINVAL;
	return p_touch_init_common(req.w, req.h, false, arg);
}

/* 0x8008571e — legacy init2, writes abs max back to the caller */
long p_h_touch_init2(unsigned long arg)
{
	struct p_touch_init2_req req;

	if (!arg)
		return -EINVAL;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	return p_touch_init_common(req.max_x, req.max_y, true, arg);
}

/* 0xc0105722 — legacy init3 (backend selector + max_x/max_y) */
long p_h_touch_init3(unsigned long arg)
{
	struct p_touch_init3_req req;
	long ret;

	if (!arg)
		return -EINVAL;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	ret = p_touch_init_common(req.max_x, req.max_y, false, arg);
	if (ret)
		return ret;

	req.max_x = p_touch_ctx.xmax;
	req.max_y = p_touch_ctx.ymax;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* 0xc0205720 — touch_destroy: release everything, forget the screen */
long p_h_touch_destroy(unsigned long arg)
{
	int i;

	(void)arg;
	mutex_lock(&p_touch_ctx.lock);
	for (i = 0; i < P_TOUCH_SLOTS; i++) {
		struct p_touch_slot *s = &p_touch_ctx.slots[i];

		if (!s->down && s->tid == -1)
			continue;
		s->down = 0;
		s->used = 1;
		s->tid = -1;
		s->updated = 1;
		p_touch_kick_locked();
	}
	p_touch_ctx.scr_a = 0;
	p_touch_ctx.scr_b = 0;
	mutex_unlock(&p_touch_ctx.lock);
	return 0;
}

/* 0x80885721 — 136-byte status block, exact 5.10 field offsets */
long p_h_touch_status(unsigned long arg)
{
	u8 st[136];

	if (!arg)
		return -EINVAL;
	memset(st, 0, sizeof(st));

	mutex_lock(&p_touch_ctx.lock);
	*(u32 *)(st + 0x00) = p_touch_ctx.active;
	*(u32 *)(st + 0x04) = p_touch_ctx.uid;
	strscpy(st + 0x08, p_touch_ctx.devpath, 64);
	strscpy(st + 0x48, p_touch_ctx.comm, 16);
	*(s32 *)(st + 0x58) = p_touch_ctx.xmin;
	*(s32 *)(st + 0x5c) = p_touch_ctx.xmax;
	*(s32 *)(st + 0x60) = p_touch_ctx.ymin;
	*(s32 *)(st + 0x64) = p_touch_ctx.ymax;
	*(u32 *)(st + 0x68) = p_touch_ctx.caps.slot;
	*(u32 *)(st + 0x6c) = p_touch_ctx.caps.tid;
	*(u32 *)(st + 0x70) = p_touch_ctx.caps.btn_touch;
	*(u32 *)(st + 0x74) = 0;
	mutex_unlock(&p_touch_ctx.lock);

	if (copy_to_user((void __user *)arg, st, sizeof(st)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* read() proxy side: ingest real events, synthesise the output stream */
/* ------------------------------------------------------------------ */
void p_touch_ingest(const void *buf, size_t len)
{
	const struct input_event *ev = buf;
	size_t n = len / sizeof(struct input_event);
	size_t i;
	int cur = -1;

	for (i = 0; i < n; i++) {
		u16 type = ev[i].type;
		u16 code = ev[i].code;
		s32 val = ev[i].value;
		struct p_touch_slot *s;

		if (type != EV_ABS)
			continue;
		if (code == ABS_MT_SLOT) {
			if (val >= 0 && val < P_TOUCH_SLOTS)
				cur = val;
			continue;
		}
		if (cur < 0)
			continue;
		s = &p_touch_ctx.slots[cur];
		switch (code) {
		case ABS_MT_POSITION_X:
			s->x = val;
			s->updated = 1;
			if (!s->down)
				s->down = 1;
			break;
		case ABS_MT_POSITION_Y:
			s->y = val;
			s->updated = 1;
			break;
		case ABS_MT_TRACKING_ID:
			s->tid = val;
			s->used = val > (P_TOUCH_TID_BASE - 1);
			s->down = val >= 0;
			s->updated = 1;
			break;
		default:
			break;
		}
	}
}

struct p_synth_ctx {
	struct input_event *ev;
	u32 n;
	u32 max;
};

static void p_touch_emit(struct p_synth_ctx *c, u16 type, u16 code, s32 value)
{
	if (c->n >= c->max)
		return;
	memset(&c->ev[c->n], 0, sizeof(c->ev[c->n]));
	c->ev[c->n].type = type;
	c->ev[c->n].code = code;
	c->ev[c->n].value = value;
	c->n++;
}

u32 p_touch_synthesize(void *out, u32 max_events)
{
	struct p_synth_ctx c;
	bool any_down = false;
	int i;

	c.ev = out;
	c.n = 0;
	c.max = max_events;

	for (i = 0; i < P_TOUCH_SLOTS; i++) {
		struct p_touch_slot *s = &p_touch_ctx.slots[i];

		if (!s->updated)
			continue;

		if (p_touch_ctx.caps.slot)
			p_touch_emit(&c, EV_ABS, ABS_MT_SLOT, i);

		if (s->down) {
			any_down = true;
			if (p_touch_ctx.caps.tid)
				p_touch_emit(&c, EV_ABS, ABS_MT_TRACKING_ID, s->tid);
			if (p_touch_ctx.caps.major)
				p_touch_emit(&c, EV_ABS, ABS_MT_TOUCH_MAJOR, 2);
			if (p_touch_ctx.caps.pressure)
				p_touch_emit(&c, EV_ABS, ABS_MT_PRESSURE, 1);
			if (p_touch_ctx.caps.btn_touch)
				p_touch_emit(&c, EV_KEY, BTN_TOUCH, 1);
			if (p_touch_ctx.caps.btn_finger && !p_touch_ctx.finger_down)
				p_touch_emit(&c, EV_KEY, BTN_TOOL_FINGER, 1);
			p_touch_emit(&c, EV_ABS, ABS_MT_POSITION_X, s->x);
			p_touch_emit(&c, EV_ABS, ABS_MT_POSITION_Y, s->y);
			p_touch_emit(&c, EV_SYN, SYN_REPORT, 0);
			p_touch_ctx.finger_down = 1;
		} else {
			if (p_touch_ctx.caps.major)
				p_touch_emit(&c, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
			if (p_touch_ctx.caps.pressure)
				p_touch_emit(&c, EV_ABS, ABS_MT_PRESSURE, 0);
			if (p_touch_ctx.caps.tid)
				p_touch_emit(&c, EV_ABS, ABS_MT_TRACKING_ID, -1);
		}
		s->updated = 0;
	}

	if (!any_down && p_touch_ctx.finger_down) {
		p_touch_ctx.finger_down = 0;
		if (p_touch_ctx.caps.btn_touch)
			p_touch_emit(&c, EV_KEY, BTN_TOUCH, 0);
		if (p_touch_ctx.caps.btn_finger)
			p_touch_emit(&c, EV_KEY, BTN_TOOL_FINGER, 0);
	}
	p_touch_emit(&c, EV_SYN, SYN_REPORT, 0);

	return c.n;
}

/* ------------------------------------------------------------------ */
int p_touch_init(void)
{
	memset(&p_touch_ctx, 0, sizeof(p_touch_ctx));
	mutex_init(&p_touch_ctx.lock);
	p_touch_ctx.uid = P_TOUCH_READER_UID;
	p_touch_reset_slots_locked();
	return p_touch_proxy_init();
}

void p_touch_exit(void)
{
	p_touch_proxy_exit();
	mutex_lock(&p_touch_ctx.lock);
	p_touch_ctx.scr_a = 0;
	p_touch_ctx.scr_b = 0;
	mutex_unlock(&p_touch_ctx.lock);
}
