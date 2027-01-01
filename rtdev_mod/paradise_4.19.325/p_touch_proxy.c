// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — evdev read() proxy (4.19.325 ARM64 port of the 5.10.252 logic).
 *
 * The official 5.10 module hooks __arm64_sys_read with a kprobe.  When the
 * reader (uid 1000, Android's InputReader) reads /dev/input/eventN of the
 * multi-touch device, the handler swaps that file's ->f_op for a copy whose
 * ->read is touch_read_proxy().  Every subsequent read is then:
 *
 *   1. the original evdev read fills the user buffer with real events;
 *   2. those events are folded into the slot table (p_touch_ingest);
 *   3. the buffer is replaced by a freshly synthesised MT stream built from
 *      the slot table (p_touch_synthesize) - real + injected touches alike.
 *
 * This is what makes injected touches indistinguishable from the real
 * touchscreen stream.  Once the swap is done the probe is unregistered.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/input.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/sched.h>
#include <linux/uidgid.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/path.h>
#include <linux/stat.h>

#include "p_drv.h"
#include "p_touch.h"

#define P_TR_BUF_SIZE	0x1800	/* 256 input_event slots, as in 5.10 */

static struct kprobe p_tr_kp;
static bool p_tr_kp_on;
static bool p_tr_installed;
static bool p_tr_work_ready;
static struct file_operations p_tr_fops;
static const struct file_operations *p_tr_orig_fops;
static struct file *p_tr_file;	/* reference held while our f_op is live */
static ssize_t (*p_tr_orig_read)(struct file *, char __user *, size_t,
				 loff_t *);
static char p_tr_in[P_TR_BUF_SIZE];
static char p_tr_out[P_TR_BUF_SIZE];
static struct work_struct p_tr_stop_work;

static const char *const p_tr_syms[] = {
	"__arm64_sys_read",
	"__se_sys_read",
	"sys_read",
	"SyS_read",
	"__do_sys_read",
};

static inline bool p_tr_is_kaddr(u64 v)
{
	return (v >> 48) == 0xfffful;
}

static void p_tr_stop_workfn(struct work_struct *work)
{
	(void)work;
	if (p_tr_kp_on) {
		unregister_kprobe(&p_tr_kp);
		p_tr_kp_on = false;
	}
}

static ssize_t p_touch_read_proxy(struct file *file, char __user *ubuf,
				  size_t count, loff_t *ppos);

static int p_touch_read_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct p_touch_state *ts = p_touch_state_get();
	u64 a0 = regs->regs[0];
	u64 args[4];
	struct file *f;
	struct inode *ino;
	const struct file_operations *fop;

	(void)kp;

	if (READ_ONCE(p_tr_installed))
		return 0;
	if (__kuid_val(current_uid()) != ts->uid)
		return 0;
	if (!ts->rdev)
		return 0;

	/*
	 * __arm64_sys_read(regs): x0 points at the syscall's pt_regs, so the
	 * fd/buf/count live there, not in the kprobe's own pt_regs.
	 */
	if (!p_tr_is_kaddr(a0))
		return 0;
	if (__copy_from_user(args, (const void __user *)a0, sizeof(args)))
		return 0;

	f = fget((int)args[0]);
	if (!f || IS_ERR(f))
		return 0;

	ino = file_inode(f);
	if (!ino || !S_ISCHR(ino->i_mode) || ino->i_rdev != ts->rdev)
		goto out;

	fop = READ_ONCE(f->f_op);
	if (!fop || !fop->read)
		goto out;

	if (READ_ONCE(p_tr_installed))
		goto out;

	/* point the file at our read() and keep the original to call into */
	memcpy(&p_tr_fops, fop, sizeof(p_tr_fops));
	p_tr_orig_read = fop->read;
	p_tr_fops.read = p_touch_read_proxy;
	p_tr_orig_fops = fop;
	WRITE_ONCE(f->f_op, &p_tr_fops);

	strscpy(ts->comm, current->comm, sizeof(ts->comm));
	WRITE_ONCE(ts->active, 1);
	WRITE_ONCE(p_tr_installed, true);

	/* keep our reference: it is dropped (and f_op restored) in exit */
	p_tr_file = f;

	if (p_tr_work_ready)
		queue_work(system_wq, &p_tr_stop_work);
	return 0;

out:
	fput(f);
	return 0;
}

static ssize_t p_touch_read_proxy(struct file *file, char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct p_touch_state *ts = p_touch_state_get();
	struct input_event *out = (struct input_event *)p_tr_out;
	ssize_t ret;
	u32 n, i;

	if (!p_tr_orig_read)
		return -EIO;

	ret = p_tr_orig_read(file, ubuf, count, ppos);
	if (ret < (ssize_t)sizeof(struct input_event) ||
	    (ret % (ssize_t)sizeof(struct input_event)) ||
	    (size_t)ret > sizeof(p_tr_in))
		return ret;

	mutex_lock(&ts->lock);
	memset(p_tr_in, 0, sizeof(p_tr_in));
	if (copy_from_user(p_tr_in, ubuf, (unsigned long)ret)) {
		mutex_unlock(&ts->lock);
		return -EFAULT;
	}

	p_touch_ingest(p_tr_in, (size_t)ret);
	{
		size_t max_bytes = min_t(size_t, sizeof(p_tr_out), count);
		u32 max_ev = (u32)(max_bytes / sizeof(struct input_event));

		n = max_ev ? p_touch_synthesize(p_tr_out, max_ev) : 0;
		if (n > max_ev)
			n = max_ev;
	}
	/* every event carries the timestamp of the first real event */
	for (i = 0; i < n; i++)
		memcpy(&out[i], p_tr_in, offsetof(struct input_event, type));

	if (n && copy_to_user(ubuf, p_tr_out, (unsigned long)n * sizeof(*out))) {
		mutex_unlock(&ts->lock);
		return -EFAULT;
	}
	mutex_unlock(&ts->lock);
	return (ssize_t)(n * sizeof(*out));
}

void p_touch_proxy_arm(void)
{
	int i;

	if (READ_ONCE(p_tr_kp_on) || READ_ONCE(p_tr_installed))
		return;

	for (i = 0; i < ARRAY_SIZE(p_tr_syms); i++) {
		memset(&p_tr_kp, 0, sizeof(p_tr_kp));
		p_tr_kp.symbol_name = p_tr_syms[i];
		p_tr_kp.pre_handler = p_touch_read_pre;
		if (register_kprobe(&p_tr_kp) == 0) {
			WRITE_ONCE(p_tr_kp_on, true);
			return;
		}
	}
}

int p_touch_proxy_init(void)
{
	INIT_WORK(&p_tr_stop_work, p_tr_stop_workfn);
	p_tr_work_ready = true;
	return 0;
}

void p_touch_proxy_exit(void)
{
	if (READ_ONCE(p_tr_kp_on)) {
		unregister_kprobe(&p_tr_kp);
		p_tr_kp_on = false;
	}
	if (p_tr_work_ready) {
		cancel_work_sync(&p_tr_stop_work);
		p_tr_work_ready = false;
	}
	/* give the file back its original ->f_op and drop our reference */
	if (p_tr_file) {
		if (p_tr_orig_fops)
			WRITE_ONCE(p_tr_file->f_op, p_tr_orig_fops);
		fput(p_tr_file);
		p_tr_file = NULL;
	}
	p_tr_installed = false;
}
