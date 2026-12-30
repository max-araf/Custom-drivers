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

static long p_ioctl_inner(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct p_conn *c = f->private_data;

	switch (cmd) {
	case P_IOC_READ:
		return p_h_read(arg);
	case P_IOC_WRITE:
		return p_h_write(arg);
	case P_IOC_READ_BATCH:
		return p_h_read_batch(arg);
	case P_IOC_GET_PID:
		return p_h_get_pid(arg);
	case P_IOC_MODULE_BOUNDS:
		return p_h_module_bounds(arg);
	case P_IOC_IS_ALIVE:
		return p_h_is_alive(arg);
	case P_IOC_LIST_PROCESSES:
		return p_h_list_processes(arg);
	case P_IOC_GET_ELF0:
		return p_h_get_elf0(arg);
	case P_IOC_GET_TPIDR:
		return p_h_get_tpidr(arg);
	case P_IOC_GET_PACGA:
		return p_h_get_pacga(arg);
	case P_IOC_GET_PACIA:
		return p_h_get_pacia(arg);
	case P_IOC_BIND_PACGA:
		return p_h_bind_pacga(arg);

	case P_IOC_HWBP_SET:
		return p_h_hwbp_set(arg);
	case P_IOC_HWBP_REMOVE:
		return p_h_hwbp_remove(arg);
	case P_IOC_HWBP_GET_CONFIG:
		return p_h_hwbp_get_config(arg);
	case P_IOC_HWBP_GET_RECORDS:
		return p_h_hwbp_get_records(arg);
	case P_IOC_HWBP_SET_RECORD:
		return p_h_hwbp_set_record(arg);
	case P_IOC_HWBP_CLEAR_REC:
		return p_h_hwbp_clear_records(arg);

	case P_IOC_PTEBP_SET:
		return p_h_ptebp_set(arg);
	case P_IOC_PTEBP_REMOVE:
		return p_h_ptebp_remove(arg);
	case P_IOC_PTEBP_GET_CONFIG:
		return p_h_ptebp_get_config(arg);
	case P_IOC_PTEBP_GET_RECORDS:
		return p_h_ptebp_get_records(arg);
	case P_IOC_PTEBP_SET_RECORD:
		return p_h_ptebp_set_record(arg);
	case P_IOC_PTEBP_CLEAR_REC:
		return p_h_ptebp_clear_records(arg);
	case P_IOC_PTEBP_GET_COORDS:
		return p_h_ptebp_get_coords(arg);

	case P_IOC_CLONEBP_SET:
		return p_h_clonebp_set(arg);
	case P_IOC_CLONEBP_REMOVE:
		return p_h_clonebp_remove(arg);
	case P_IOC_CLONEBP_GET_CONFIG:
		return p_h_clonebp_get_config(arg);
	case P_IOC_CLONEBP_GET_RECORDS:
		return p_h_clonebp_get_records(arg);
	case P_IOC_CLONEBP_SET_RECORD:
		return p_h_clonebp_set_record(arg);
	case P_IOC_CLONEBP_CLEAR_REC:
		return p_h_clonebp_clear_records(arg);

	case P_IOC_TOUCH_INIT2:
		return p_h_touch_init2(arg);
	case P_IOC_TOUCH_INIT3:
		return p_h_touch_init3(arg);
	case P_IOC_TOUCH_EVENT:
		return p_h_touch_event(arg);

	case P_IOC_GYRO_UPDATE:
		return p_h_gyro_update(c, arg);
	case P_IOC_GYRO_PULSE:
		return p_h_gyro_pulse(c, arg);

	case P_IOC_IPI_READ_REGS:
		return p_h_ipi_read_regs(c, arg);
	case P_IOC_IPI_READ_FP_REGS:
		return p_h_ipi_read_fp_regs(c, arg);
	case P_IOC_IPI_WRITE:
		return p_h_ipi_write_reg(c, arg);
	case P_IOC_IPI_WRITE_QREG:
		return p_h_ipi_write_qreg(c, arg);
	case P_IOC_IPI_SAMPLE_START:
		return p_h_ipi_sample_start(c, arg);
	case P_IOC_IPI_SAMPLE_STOP:
		return p_h_ipi_sample_stop(c, arg);
	case P_IOC_IPI_SAMPLE_FETCH:
		return p_h_ipi_sample_fetch(c, arg);
	case P_IOC_IPI_SAMPLE_STATS:
		return p_h_ipi_sample_stats(c, arg);

	case P_IOC_UDP_INIT:
		return p_h_udp_init(c, arg);
	case P_IOC_UDP_BIND_FD:
		return p_h_udp_bind_fd(c, arg);
	case P_IOC_UDP_READ:
		return p_h_udp_read(c, arg);
	case P_IOC_UDP_STOP:
		return p_h_udp_stop(c, arg);
	}
	return -ENOTTY;
}

static long p_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	static int dbg_cnt;
	long ret = p_ioctl_inner(f, cmd, arg);
	if (cmd != P_IOC_READ && cmd != P_IOC_READ_BATCH &&
	    cmd != P_IOC_IS_ALIVE && cmd != P_IOC_TOUCH_EVENT &&
	    dbg_cnt < 100) {
		dbg_cnt++;
		printk(KERN_INFO "p_dbg ioctl cmd=0x%x ret=%ld\n", cmd, ret);
	}
	return ret;
}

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
