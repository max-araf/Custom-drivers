// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — Linux 4.19.325 ARM64 (Non-GKI) port
 *
 * Supercall entry: the userspace library issues
 *
 *     syscall(142, 0x7a3b9c4d, 0x2f8e1d6b, 0, &fd)   (__NR_reboot)
 *
 * ARM64 4.19 routes syscalls through the generated wrapper
 *   asmlinkage long __arm64_sys_reboot(const struct pt_regs *regs)
 * so the syscall arguments are found inside the pt_regs that x0 points at
 * (not in the kprobe's own pt_regs).  Because CONFIG_VMAP_STACK=y, that
 * pointer lives in the vmalloc range which sits *below* PAGE_OFFSET, so the
 * usual PAGE_OFFSET comparison is wrong here — we accept any canonical
 * kernel address ((ptr >> 48) == 0xffff) and read the arguments with
 * __copy_from_user() (fault-fixup aware, no access_ok check).
 *
 * Once the magic pair matches, a task_work callback is queued on the caller.
 * It runs on the return-to-userspace path (process context) where it can
 * allocate the connection, create the anon_inode file and install the fd
 * with fd_install(), then write the descriptor back through put_user().
 *
 * Stealth: 300 ms after init_module returns the module is unlinked from the
 * module list (/proc/modules, lsmod) and its sysfs kobject is deleted
 * (/sys/module/paradise).  No symbol is exported and nothing is printed to
 * the kernel log.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/anon_inodes.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/kprobes.h>
#include <linux/task_work.h>
#include <linux/errno.h>
#include <linux/version.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>

#include "p_drv.h"

#define P_SUPER_MAGIC1	0x7a3b9c4du
#define P_SUPER_MAGIC2	0x2f8e1d6bu

int p_shadow_hook_mask = 1;

/* module_mutex is EXPORT_SYMBOL_GPL on this kernel */
extern struct mutex module_mutex;

static long p_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
static int p_release(struct inode *inode, struct file *file);

static const struct file_operations p_anon_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = p_ioctl,
	.release = p_release,
	.llseek = no_llseek,
};

/* ------------------------------------------------------------------ */
/* kprobe based symbol lookup (kallsyms_lookup_name is not exported)   */
/* ------------------------------------------------------------------ */
void *p_klookup(const char *name)
{
	struct kprobe kp;
	unsigned long addr;

	memset(&kp, 0, sizeof(kp));
	kp.symbol_name = name;
	if (register_kprobe(&kp) < 0)
		return NULL;
	addr = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return (void *)addr;
}

/* ------------------------------------------------------------------ */
/* connection state                                                    */
/* ------------------------------------------------------------------ */
static struct p_conn *p_conn_alloc(void)
{
	struct p_conn *c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	mutex_init(&c->lock);
	spin_lock_init(&c->ipi.lock);
	spin_lock_init(&c->udp.lock);
	hrtimer_init(&c->ipi.timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	p_ipi_conn_init(c);
	return c;
}

static void p_conn_free(struct p_conn *c)
{
	if (!c)
		return;
	kfree(c);
}

/* ------------------------------------------------------------------ */
/* deferred fd installation (task_work on the syscall return path)     */
/* ------------------------------------------------------------------ */
struct p_task_work {
	struct callback_head cb;
	void __user *out;
};

typedef int (*p_task_work_add_t)(struct task_struct *, struct callback_head *,
				 bool);
static p_task_work_add_t p_task_work_add_fn;

static void p_fd_install_cb(struct callback_head *head)
{
	struct p_task_work *w = container_of(head, struct p_task_work, cb);
	struct p_conn *c;
	struct file *file;
	int fd;

	c = p_conn_alloc();
	if (!c)
		goto out;

	file = anon_inode_getfile(P_NAME, &p_anon_fops, c, O_RDWR);
	if (IS_ERR(file)) {
		p_conn_free(c);
		goto out;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(file);
		goto out;
	}
	fd_install(fd, file);
	if (w->out)
		put_user(fd, (int __user *)w->out);
out:
	kfree(w);
}

/* Runs in kprobe context: atomic allocation + queue only. */
static void p_supercall_schedule(void __user *out)
{
	struct p_task_work *w;

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w)
		return;
	w->out = out;
	init_task_work(&w->cb, p_fd_install_cb);
	if (p_task_work_add_fn &&
	    p_task_work_add_fn(current, &w->cb, true) == 0)
		return;
	kfree(w);

	/*
	 * Fallback when task_work_add cannot be resolved: install directly.
	 * This path runs with preemption disabled, so only used as a last
	 * resort (it is not expected to be taken on this kernel).
	 */
	{
		struct p_conn *c = p_conn_alloc();
		struct file *file;
		int fd;

		if (!c)
			return;
		file = anon_inode_getfile(P_NAME, &p_anon_fops, c, O_RDWR);
		if (IS_ERR(file)) {
			p_conn_free(c);
			return;
		}
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			fput(file);
			return;
		}
		fd_install(fd, file);
		if (out)
			put_user(fd, (int __user *)out);
	}
}

/* ------------------------------------------------------------------ */
/* supercall hook                                                      */
/* ------------------------------------------------------------------ */
static inline bool p_is_kaddr(u64 v)
{
	/* canonical 48-bit sign-extended kernel pointer (vmalloc included) */
	return (v >> 48) == 0xfffful;
}

static inline bool p_magic_match(u64 a0, u64 a1)
{
	return (a0 & 0xfffffffful) == P_SUPER_MAGIC1 &&
	       (a1 & 0xfffffffful) == P_SUPER_MAGIC2;
}

static int p_reboot_pre(struct kprobe *kp, struct pt_regs *regs)
{
	u64 a0 = regs->regs[0], a1 = regs->regs[1];
	u64 a2 = regs->regs[2], a3 = regs->regs[3];

	if (!p_magic_match(a0, a1)) {
		/*
		 * __arm64_sys_reboot(regs): x0 is a pointer to the syscall's
		 * pt_regs (on the vmalloc'd kernel stack with VMAP_STACK).
		 */
		if (!p_is_kaddr(a0))
			return 0;
		/* __copy_from_user() has fault fixups and no access_ok check,
		 * so it is safe for this kernel-stack pointer. */
		if (a0 & 7)
			return 0;
		{
			const struct pt_regs *uregs = (const struct pt_regs *)a0;
			a0 = uregs->regs[0];
			a1 = uregs->regs[1];
			a2 = uregs->regs[2];
			a3 = uregs->regs[3];
		}
		if (!p_magic_match(a0, a1))
			return 0;
	}

	if ((a2 & 0xfffffffful) != 0)
		return 0;

	p_supercall_schedule((void __user *)a3);
	/* let the real reboot() run and fail harmlessly */
	return 0;
}

static struct kprobe p_reboot_kp = {
	.symbol_name = "__arm64_sys_reboot",
	.pre_handler = p_reboot_pre,
};

static const char *const p_reboot_syms[] = {
	"__arm64_sys_reboot",
	"__se_sys_reboot",
	"sys_reboot",
	"SyS_reboot",
	"__do_sys_reboot",
};

static int p_reboot_hook_install(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(p_reboot_syms); i++) {
		memset(&p_reboot_kp, 0, sizeof(p_reboot_kp));
		p_reboot_kp.symbol_name = p_reboot_syms[i];
		p_reboot_kp.pre_handler = p_reboot_pre;
		if (register_kprobe(&p_reboot_kp) == 0)
			return 0;
	}
	return -ENOENT;
}

/* ------------------------------------------------------------------ */
/* stealth: hide module from /proc/modules and /sys/module             */
/* ------------------------------------------------------------------ */
static void p_stealth_fn(struct work_struct *work)
{
	struct module *m = THIS_MODULE;

	mutex_lock(&module_mutex);
	list_del_init(&m->list);
	mutex_unlock(&module_mutex);

	kobject_del(&m->mkobj.kobj);
}

static DECLARE_DELAYED_WORK(p_stealth_work, p_stealth_fn);

/* ------------------------------------------------------------------ */
/* file operations                                                     */
/* ------------------------------------------------------------------ */
enum {
	P_OP_IPI_WRITE_REG = 1,
	P_OP_IPI_WRITE_PC = 2,
};



static int p_release(struct inode *inode, struct file *file)
{
	struct p_conn *c = file->private_data;

	if (c) {
		p_ipi_conn_stop(c);
		p_udp_conn_stop(c);
		p_conn_free(c);
	}
	file->private_data = NULL;
	return 0;
}

/* ------------------------------------------------------------------ */
/* module init / exit                                                  */
/* ------------------------------------------------------------------ */
static int __init p_init(void)
{
	int ret;

	p_task_work_add_fn = (p_task_work_add_t)p_klookup("task_work_add");

	ret = p_mem_init();
	if (ret)
		return ret;
	ret = p_shadow_init();
	if (ret)
		goto err_shadow;
	ret = p_hwbp_init();
	if (ret)
		goto err_hwbp;
	ret = p_ptebp_init();
	if (ret)
		goto err_ptebp;
	ret = p_clonebp_init();
	if (ret)
		goto err_clonebp;
	ret = p_touch_init();
	if (ret)
		goto err_touch;
	ret = p_gyro_init();
	if (ret)
		goto err_gyro;
	ret = p_ipi_init();
	if (ret)
		goto err_ipi;
	ret = p_udp_init();
	if (ret)
		goto err_udp;

	if (p_reboot_hook_install()) {
		ret = -ENOENT;
		goto err_kprobe;
	}

	/* unlink from /proc/modules + /sys/module once insmod has returned */
	schedule_delayed_work(&p_stealth_work, msecs_to_jiffies(300));
	return 0;

err_kprobe:
	p_udp_exit();
err_udp:
	p_ipi_exit();
err_ipi:
	p_gyro_exit();
err_gyro:
	p_touch_exit();
err_touch:
	p_clonebp_exit();
err_clonebp:
	p_ptebp_exit();
err_ptebp:
	p_hwbp_exit();
err_hwbp:
	p_shadow_exit();
err_shadow:
	p_mem_exit();
	return ret;
}

static void __exit p_exit(void)
{
	cancel_delayed_work_sync(&p_stealth_work);
	unregister_kprobe(&p_reboot_kp);
	p_udp_exit();
	p_ipi_exit();
	p_gyro_exit();
	p_touch_exit();
	p_clonebp_exit();
	p_ptebp_exit();
	p_hwbp_exit();
	p_shadow_exit();
	p_mem_exit();
}

module_init(p_init);
module_exit(p_exit);

MODULE_DESCRIPTION("Android ARM64 instrumentation driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("paradise");
