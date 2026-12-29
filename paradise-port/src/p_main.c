// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — Linux 4.19.325 ARM64 (Non-GKI) port
 *
 * Entry points: the userspace library issues
 *     syscall(__NR_reboot, 0x7a3b9c4d, 0x2f8e1d6b, 0, &fd)
 * A kprobe on __arm64_sys_reboot recognises the magic pair, allocates an
 * anon_inode file backed by the driver fops and installs its descriptor in
 * the caller with task_work.  The real reboot() then returns -EINVAL and the
 * library finds the installed fd in its out parameter.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fdtable.h>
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
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/anon_inodes.h>
#include "p_drv.h"

#define P_SUPER_MAGIC1	0x7a3b9c4du
#define P_SUPER_MAGIC2	0x2f8e1d6bu

int p_shadow_hook_mask = 1;
module_param_named(shadow_hook_mask, p_shadow_hook_mask, int, 0444);
MODULE_PARM_DESC(shadow_hook_mask, "shadow page hook mask");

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
EXPORT_SYMBOL_GPL(p_klookup);

/* ------------------------------------------------------------------ */
/* deferred fd installation                                            */
/* ------------------------------------------------------------------ */
struct p_task_work {
	struct callback_head cb;
	struct file *file;
	void __user *out;
};

typedef int (*p_task_work_add_t)(struct task_struct *, struct callback_head *,
				  bool);
static p_task_work_add_t p_task_work_add_fn;
typedef void (*p_get_files_struct_t)(struct task_struct *);
typedef struct files_struct *(*p_get_files_struct_real_t)(struct task_struct *);
static p_get_files_struct_real_t p_get_files_struct_fn;

static void p_fd_install_cb(struct callback_head *head)
{
	struct p_task_work *w = container_of(head, struct p_task_work, cb);
	struct files_struct *files = current->files;
	int fd;

	if (!files) {
		fput(w->file);
		goto out;
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(w->file);
		goto out;
	}
	fd_install(fd, w->file);
	if (w->out)
		put_user(fd, (int __user *)w->out);
out:
	kfree(w);
}

static struct p_conn *p_conn_alloc(void)
{
	struct p_conn *c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	mutex_init(&c->lock);
	spin_lock_init(&c->gyro.lock);
	spin_lock_init(&c->ipi.lock);
	spin_lock_init(&c->udp.lock);
	hrtimer_init(&c->gyro.pulse_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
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

static void p_supercall_create(struct pt_regs *regs)
{
	struct p_conn *c;
	struct file *file;
	struct p_task_work *w;
	void __user *out = (void __user *)regs->regs[3];

	c = p_conn_alloc();
	if (!c)
		return;

	file = anon_inode_getfile(P_NAME, &p_anon_fops, c, O_RDWR);
	if (IS_ERR(file)) {
		p_conn_free(c);
		return;
	}

	if (p_task_work_add_fn) {
		w = kzalloc(sizeof(*w), GFP_KERNEL);
		if (w) {
			init_task_work(&w->cb, p_fd_install_cb);
			w->file = file;
			w->out = out;
			if (p_task_work_add_fn(current, &w->cb, true) == 0)
				return;
			kfree(w);
		}
	}

	/* fallback: install directly (kprobe context, caller's files) */
	{
		struct files_struct *files = current->files;
		int fd;

		if (!files) {
			fput(file);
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

static int p_reboot_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs = regs;

	(void)kp;
	if ((u32)regs->regs[0] != P_SUPER_MAGIC1) {
		if (regs->regs[0] < PAGE_OFFSET)
			return 0;
		uregs = (struct pt_regs *)regs->regs[0];
	}

	if ((u32)uregs->regs[0] != P_SUPER_MAGIC1)
		return 0;
	if ((u32)uregs->regs[1] != P_SUPER_MAGIC2)
		return 0;
	if ((u32)uregs->regs[2] != 0)
		return 0;

	p_supercall_create(uregs);
	/* let reboot() run and return -EINVAL; the fd is ready on return */
	return 0;
}

static struct kprobe p_reboot_kp = {
	.symbol_name = "__arm64_sys_reboot",
	.pre_handler = p_reboot_pre,
};

/* ------------------------------------------------------------------ */
/* file operations                                                     */
/* ------------------------------------------------------------------ */
enum {
	P_OP_IPI_WRITE_REG = 1,
	P_OP_IPI_WRITE_PC = 2,
};

static long p_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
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

static int p_release(struct inode *inode, struct file *file)
{
	struct p_conn *c = file->private_data;

	if (c) {
		p_ipi_conn_stop(c);
		p_udp_conn_stop(c);
		p_gyro_conn_stop(c);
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
	p_get_files_struct_fn =
		(p_get_files_struct_real_t)p_klookup("get_files_struct");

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

	if (register_kprobe(&p_reboot_kp) < 0) {
		/* try the syscall alias used on some 4.19 builds */
		p_reboot_kp.symbol_name = "sys_reboot";
		if (register_kprobe(&p_reboot_kp) < 0) {
			p_reboot_kp.symbol_name = "SyS_reboot";
			if (register_kprobe(&p_reboot_kp) < 0) {
				pr_err(P_NAME ": cannot hook reboot syscall\n");
				ret = -ENOENT;
				goto err_kprobe;
			}
		}
	}

	pr_info(P_NAME ": loaded (4.19.325 port)\n");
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
	pr_info(P_NAME ": unloaded\n");
}

module_init(p_init);
module_exit(p_exit);

MODULE_DESCRIPTION("Paradise Android ARM64 instrumentation driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("paradise");
