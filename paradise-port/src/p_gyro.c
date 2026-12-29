// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — gyro offset / pulse subsystem (4.19.325 ARM64, FP-free)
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
#include <linux/string.h>

#include "p_drv.h"


#define P_GYRO_TICK_NS (5ull * 1000 * 1000)
#define P_GYRO_FP_SCALE 1000000LL
#define P_GYRO_FP_CLAMP 1000000000000LL

static struct input_dev *p_gyro_in_dev;
static struct kprobe p_gyro_kp;
static struct p_gyro_state p_gyro;

/* Fixed-point micro-unit shadow state (avoids FP/NEON in kernel mode) */
static s64 p_gyro_off_x_u;
static s64 p_gyro_off_y_u;
static s64 p_gyro_target_x_u;
static s64 p_gyro_target_y_u;
static s64 p_gyro_max_rate_u;
static s64 p_gyro_applied_x_u;
static s64 p_gyro_applied_y_u;

static bool p_f32_is_pos(u32 bits)
{
u32 exp = (bits >> 23) & 0xffU;
u32 mag = bits & 0x7fffffffU;

if (bits & 0x80000000U)
return false;
if (exp == 0xffU)
return false;
return mag != 0U;
}

static s64 p_f32_to_micro(u32 bits)
{
u32 sign = (bits >> 31) & 1U;
u32 exp_raw = (bits >> 23) & 0xffU;
u64 mant;
int shift;
u64 mag;

if (exp_raw == 0U || exp_raw == 0xffU)
return 0;

shift = (int)exp_raw - 127 - 23;
mant = (u64)((bits & 0x7fffffU) | 0x800000U);

if (shift >= 0) {
if (shift >= 19)
mag = (u64)P_GYRO_FP_CLAMP;
else
mag = (mant * (u64)P_GYRO_FP_SCALE) << shift;
} else {
int rshift = -shift;

if (rshift >= 63)
mag = 0;
else
mag = (mant * (u64)P_GYRO_FP_SCALE) >> rshift;
}

if (mag > (u64)P_GYRO_FP_CLAMP)
mag = (u64)P_GYRO_FP_CLAMP;

return sign ? -(s64)mag : (s64)mag;
}

static u64 p_micro_to_f64_bits(s64 val)
{
u64 sign;
u64 num;
u64 den_s = (u64)P_GYRO_FP_SCALE;
u64 mant = 0;
int e = 0;
int i;

if (val == 0)
return 0ULL;

sign = (val < 0) ? 1ULL : 0ULL;
num = (val < 0) ? ((u64)(-(val + 1)) + 1ULL) : (u64)val;
if (num > (u64)P_GYRO_FP_CLAMP)
num = (u64)P_GYRO_FP_CLAMP;

if (num >= den_s) {
while (den_s <= (num >> 1)) {
den_s <<= 1;
e++;
}
} else {
while (num < den_s) {
num <<= 1;
e--;
}
}

for (i = 52; i >= 0; i--) {
if (num >= den_s) {
mant |= (1ULL << i);
num -= den_s;
}
if (i > 0)
num <<= 1;
}

return (sign << 63) | ((u64)(1023 + e) << 52) |
       (mant & ((1ULL << 52) - 1ULL));
}

static enum hrtimer_restart p_gyro_pulse_tick(struct hrtimer *t)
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
s64 rx = p_gyro_target_x_u - p_gyro_applied_x_u;
s64 ry = p_gyro_target_y_u - p_gyro_applied_y_u;
s64 max_step = (p_gyro_max_rate_u * 5LL) / 1000LL;
s64 dx, dy;

if (max_step <= 0)
max_step = 1;

if (rx == 0 && ry == 0) {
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

p_gyro_applied_x_u += dx;
p_gyro_applied_y_u += dy;
p_gyro_off_x_u += dx;
p_gyro_off_y_u += dy;

if (p_gyro_applied_x_u == p_gyro_target_x_u &&
    p_gyro_applied_y_u == p_gyro_target_y_u) {
p_gyro.pulse.status = P_GYRO_PULSE_COMPLETED;
p_gyro.pulse_active = false;
} else {
again = true;
}
}
}
}
spin_unlock_irqrestore(&p_gyro.lock, flags);

if (again) {
hrtimer_forward_now(t, ns_to_ktime(P_GYRO_TICK_NS));
return HRTIMER_RESTART;
}
return HRTIMER_NORESTART;
}

long p_h_gyro_update(struct p_conn *c, unsigned long arg)
{
struct p_gyro_update_req req;
unsigned long flags;
u32 mask, xb, yb;

(void)c;
if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
return -EFAULT;

mask = req.type_mask ? req.type_mask : P_GYRO_MASK_ALL;
memcpy(&xb, &req.x, sizeof(xb));
memcpy(&yb, &req.y, sizeof(yb));

spin_lock_irqsave(&p_gyro.lock, flags);
if (p_gyro.pulse_active) {
spin_unlock_irqrestore(&p_gyro.lock, flags);
return -EBUSY;
}
p_gyro.type_mask = mask;
if (req.enable) {
p_gyro.enable = 1;
p_gyro_off_x_u = p_f32_to_micro(xb);
p_gyro_off_y_u = p_f32_to_micro(yb);
} else {
p_gyro.enable = 0;
p_gyro_off_x_u = 0;
p_gyro_off_y_u = 0;
}
spin_unlock_irqrestore(&p_gyro.lock, flags);
return 0;
}

static long p_gyro_submit(struct p_gyro_pulse_req *req)
{
unsigned long flags;
u64 now;
u32 xb, yb, mr_bits;
s64 mr_u;

memcpy(&xb, &req->x_rad, sizeof(xb));
memcpy(&yb, &req->y_rad, sizeof(yb));
memcpy(&mr_bits, &req->max_rate, sizeof(mr_bits));

if (req->timeout_ms == 0 || !p_f32_is_pos(mr_bits))
return -EINVAL;

mr_u = p_f32_to_micro(mr_bits);
if (mr_u <= 0)
mr_u = 1;

spin_lock_irqsave(&p_gyro.lock, flags);
if (p_gyro.enable || p_gyro.pulse_active) {
spin_unlock_irqrestore(&p_gyro.lock, flags);
return -EBUSY;
}
now = ktime_to_ns(ktime_get());
if (++p_gyro.seq == 0)
p_gyro.seq = 1;
p_gyro.pulse.sequence = p_gyro.seq;
p_gyro.pulse.status = P_GYRO_PULSE_ACTIVE;
p_gyro.pulse.error = 0;
p_gyro.pulse.type_mask = req->type_mask;
p_gyro_target_x_u = p_f32_to_micro(xb);
p_gyro_target_y_u = p_f32_to_micro(yb);
p_gyro_max_rate_u = mr_u;
p_gyro_applied_x_u = 0;
p_gyro_applied_y_u = 0;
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

(void)c;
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
req.executed_x_bits = p_micro_to_f64_bits(p_gyro_applied_x_u);
req.executed_y_bits = p_micro_to_f64_bits(p_gyro_applied_y_u);
spin_unlock_irqrestore(&p_gyro.lock, flags);
break;
default:
return -EINVAL;
}

if (copy_to_user((void __user *)arg, &req, sizeof(req)))
return -EFAULT;
return 0;
}

static int p_gyro_input_pre(struct kprobe *kp, struct pt_regs *regs)
{
struct input_dev *dev = (struct input_dev *)regs->regs[0];
unsigned int type = (unsigned int)regs->regs[1];
unsigned int code = (unsigned int)regs->regs[2];
int value = (int)regs->regs[3];
unsigned long flags;
s64 off_u = 0;

(void)kp;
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
off_u = p_gyro_off_x_u;
else
off_u = p_gyro_off_y_u;
}
spin_unlock_irqrestore(&p_gyro.lock, flags);

if (off_u != 0)
regs->regs[3] = (u64)(value + (int)(off_u / 1000LL));
return 0;
}

int p_gyro_init(void)
{
struct class_dev_iter iter;
struct device *dev;

memset(&p_gyro, 0, sizeof(p_gyro));
p_gyro_off_x_u = 0;
p_gyro_off_y_u = 0;
p_gyro_target_x_u = 0;
p_gyro_target_y_u = 0;
p_gyro_max_rate_u = 0;
p_gyro_applied_x_u = 0;
p_gyro_applied_y_u = 0;

spin_lock_init(&p_gyro.lock);
hrtimer_init(&p_gyro.pulse_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
p_gyro.pulse_timer.function = p_gyro_pulse_tick;

p_gyro_in_dev = NULL;
class_dev_iter_init(&iter, &input_class, NULL, NULL);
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
unsigned long flags;

(void)c;
hrtimer_cancel(&p_gyro.pulse_timer);
spin_lock_irqsave(&p_gyro.lock, flags);
p_gyro.pulse_active = false;
p_gyro.enable = 0;
p_gyro_off_x_u = 0;
p_gyro_off_y_u = 0;
spin_unlock_irqrestore(&p_gyro.lock, flags);
}
