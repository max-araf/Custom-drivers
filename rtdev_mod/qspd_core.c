// SPDX-License-Identifier: GPL-2.0
/*
 * qspd_core - cached cross-process address-space service
 *
 * Target: Linux 4.19.x, arm64 (non-GKI), 4 KB pages, 39-bit VA,
 *         CONFIG_MODVERSIONS=y, CONFIG_STRICT_KERNEL_RWX=y
 *
 * Exposes exactly one character device:
 *      /dev/<6 lowercase alnum>   char, 0600, root:root, size 0,
 *                                 st_atime == st_ctime
 * which is the fingerprint the integration header's driver_path() probes.
 *
 * ioctl ABI (raw command numbers, matches the integration header 1:1):
 *      0x800  OP_INIT_KEY          char[0x100] in, 0 out
 *      0x801  OP_READ_MEM          struct copy_memory, 0 out
 *      0x802  OP_WRITE_MEM         struct copy_memory, 0 out
 *      0x803  OP_MODULE_BASE       struct module_base, base written back
 *      0x804  OP_CMD_HWBP_ADD      no-op stub, 0
 *      0x805  OP_CMD_HWBP_GET_HITS no-op stub, real_count = 0
 *      0x806  OP_CMD_HWBP_ENABLE   no-op stub, 0
 *      0x807  OP_CMD_HWBP_CLEAR    no-op stub, 0
 *      0x809  OP_CMD_HWBP_DISABLE  no-op stub, 0
 *      0x810  OP_CMD_HIDE_PROCESS  hide caller from /proc
 *      0x811  OP_CMD_RECOVER_PROCESS restore caller
 *
 * RWX discipline (this is what the previous build got wrong):
 *  - The kernel maps a loaded module's text, .rodata and .symtab read-only
 *    in complete_formation(), which runs BEFORE module_init() is called
 *    (module_enable_ro(mod, false) then do_one_initcall()).  Any store into
 *    those ranges from init faults in EL0-less kernel context and dies in
 *    do_page_fault -> die_kernel_fault -> panic.  So this module performs
 *    NO store into module text/rodata/symtab at any point:
 *      * kallsyms st_name blanking is removed entirely.
 *      * kptr_restrict is left to the userspace loader.
 *  - struct module (section .gnu.linkonce.this_module) is SHF_WRITE, so it
 *    is placed in the writable data region and is safe to modify.
 *
 * Deferred unlink (second reason the previous build panicked):
 *  - do_init_module() still touches the module after init() returns:
 *    kobject_uevent(&mod->mkobj.kobj, KOBJ_ADD) is emitted after the init
 *    routine, so calling kobject_del() from inside init() is a
 *    use-after-free on the kobject.  The unlink therefore runs from a
 *    one-shot delayed_work 300 ms later, when the module is
 *    MODULE_STATE_LIVE and insmod has already returned.
 *
 * Address translation is a direct arm64 page-table walk (pgd/pud/pmd/pte)
 * over the cached target mm, with block (2M/1G) handling, pfn_valid()
 * verification and a phys_to_virt() copy.  The hot path never takes
 * mm->mmap_sem and never calls get_user_pages.
 *
 * The pid -> mm cache is pinned with get_task_mm()/mmput(), so validity is
 * decided by refcounted kernel helpers rather than by reading task_struct
 * fields, and the cached pair is refreshed whenever the task pointer or the
 * mm pointer changes (exec, fork+exit, mm replacement).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/random.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/time64.h>
#include <linux/dcache.h>
#include <linux/limits.h>
#include <linux/kobject.h>
#include <linux/namei.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/cred.h>
#include <linux/version.h>
#include <asm/pgtable.h>
#include <asm/memory.h>

#define BCL_NAME_LEN		6
#define BCL_KEY_LEN		0x100
#define BCL_PATH_LEN		0x100
#define BCL_MAX_XFER		(128UL * 1024 * 1024)
#define BCL_HIDE_DELAY_MS	300

/* raw ioctl numbers, straight from the integration header */
#define BCL_OP_INIT_KEY		0x800
#define BCL_OP_READ_MEM		0x801
#define BCL_OP_WRITE_MEM	0x802
#define BCL_OP_MODULE_BASE	0x803
#define BCL_OP_HWBP_ADD		0x804
#define BCL_OP_HWBP_GET_HITS	0x805
#define BCL_OP_HWBP_ENABLE	0x806
#define BCL_OP_HWBP_CLEAR	0x807
#define BCL_OP_HWBP_DISABLE	0x809
#define BCL_OP_HIDE_PROCESS	0x810
#define BCL_OP_RECOVER_PROCESS	0x811

/* ---- user ABI mirrors (identical layout to the integration header) ---- */

struct bcl_copy_memory {
	pid_t pid;
	unsigned long addr;
	void __user *buffer;
	size_t size;
};

struct bcl_module_base {
	pid_t pid;
	char __user *name;
	unsigned long base;
	short index;
};

struct bcl_hwbp_hit_args {
	pid_t pid;
	unsigned long addr;
	void __user *out_buf;
	int out_len;
	int real_count;
};

/* ---- state ---- */

static char bcl_name[BCL_NAME_LEN + 1];
static dev_t bcl_devt;
static struct cdev bcl_cdev;
static struct class *bcl_class;
static struct device *bcl_dev;
static bool bcl_unlinked;
static struct delayed_work bcl_unlink_work;

struct bcl_target {
	pid_t pid;
	struct task_struct *task;
	struct mm_struct *mm;
};

static struct bcl_target bcl_tgt;
static DEFINE_MUTEX(bcl_tgt_lock);

struct bcl_file {
	struct task_struct *hidden;
	pid_t saved_pid;
	pid_t saved_tgid;
};

extern struct mutex module_mutex;

/* ------------------------------------------------------------------ */
/* pid -> mm cache (refcount driven, no direct task_struct probing)     */
/* ------------------------------------------------------------------ */

static void bcl_target_drop_locked(void)
{
	if (bcl_tgt.mm) {
		mmput(bcl_tgt.mm);
		bcl_tgt.mm = NULL;
	}
	if (bcl_tgt.task) {
		put_task_struct(bcl_tgt.task);
		bcl_tgt.task = NULL;
	}
	bcl_tgt.pid = 0;
}

/*
 * Return the target mm with one reference held on behalf of the cache,
 * or NULL when the pid is gone / kernel-threaded / exiting.
 */
static struct mm_struct *bcl_target_get(pid_t pid)
{
	struct task_struct *task;
	struct mm_struct *mm;
	struct pid *pidp;

	if (pid <= 0)
		return NULL;

	mutex_lock(&bcl_tgt_lock);

	rcu_read_lock();
	pidp = find_vpid(pid);
	task = pidp ? get_pid_task(pidp, PIDTYPE_PID) : NULL;
	rcu_read_unlock();

	if (!task) {
		bcl_target_drop_locked();
		mutex_unlock(&bcl_tgt_lock);
		return NULL;
	}

	mm = get_task_mm(task);		/* pins mm_users -> page tables stay */
	if (!mm) {
		put_task_struct(task);
		bcl_target_drop_locked();
		mutex_unlock(&bcl_tgt_lock);
		return NULL;
	}

	if (bcl_tgt.task == task && bcl_tgt.mm == mm) {
		/* cache hit: drop the temporary references, keep the cache's */
		mmput(mm);
		put_task_struct(task);
		mm = bcl_tgt.mm;
	} else {
		bcl_target_drop_locked();
		bcl_tgt.pid = pid;
		bcl_tgt.task = task;
		bcl_tgt.mm = mm;
	}

	mutex_unlock(&bcl_tgt_lock);
	return mm;
}

/* ------------------------------------------------------------------ */
/* direct page-table walk (no get_user_pages, no mmap_sem)             */
/* ------------------------------------------------------------------ */

/*
 * Translate one user VA of @mm into its physical address.
 * Handles 4K pages, 2M PMD blocks and 1G PUD blocks (4-level builds).
 * Returns 0 and the exact PA of @va on success.
 */
static int bcl_va_to_pa(struct mm_struct *mm, unsigned long va,
			unsigned long *pa)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;
	unsigned long phys;

	pgd = pgd_offset(mm, va);
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return -EFAULT;

	p4d = p4d_offset(pgd, va);
	if (p4d_none(*p4d) || p4d_bad(*p4d))
		return -EFAULT;

	pud = pud_offset(p4d, va);
	if (pud_none(*pud))
		return -EFAULT;

#if CONFIG_PGTABLE_LEVELS > 3
	if (pud_sect(*pud)) {
		phys = (pud_pfn(*pud) << PAGE_SHIFT) | (va & ~PUD_MASK);
		*pa = phys;
		return 0;
	}
	if (pud_bad(*pud))
		return -EFAULT;
#endif

	pmd = pmd_offset(pud, va);
	if (pmd_none(*pmd))
		return -EFAULT;

	if (pmd_sect(*pmd)) {
		phys = (pmd_pfn(*pmd) << PAGE_SHIFT) | (va & ~PMD_MASK);
		*pa = phys;
		return 0;
	}

	pte = pte_offset_map(pmd, va);
	if (!pte)
		return -EFAULT;
	if (!pte_present(*pte)) {
		pte_unmap(pte);
		return -EFAULT;
	}
	phys = (pte_pfn(*pte) << PAGE_SHIFT) | (va & ~PAGE_MASK);
	pte_unmap(pte);

	*pa = phys;
	return 0;
}

static int bcl_xfer(struct mm_struct *mm, unsigned long va,
		    void __user *ubuf, size_t size, bool to_user)
{
	size_t done = 0;

	while (done < size) {
		unsigned long addr = va + done;
		unsigned long pa, pfn, off;
		size_t chunk;
		void *kva;
		int ret;

		if (addr < va)			/* wrap */
			return done ? 0 : -EFAULT;

		ret = bcl_va_to_pa(mm, addr, &pa);
		if (ret)
			return done ? 0 : ret;	/* short read is success */

		pfn = pa >> PAGE_SHIFT;
		if (!pfn_valid(pfn))
			return done ? 0 : -EFAULT;

		off = pa & ~PAGE_MASK;
		chunk = min_t(size_t, size - done, PAGE_SIZE - off);

		/*
		 * arm64 has a flat linear map for all RAM, so phys_to_virt()
		 * gives a sleepable kernel alias and the uaccess copy can
		 * fault normally.  Doing it under kmap_atomic() would
		 * schedule in atomic context.
		 */
		kva = phys_to_virt((phys_addr_t)(pfn << PAGE_SHIFT));
		if (!virt_addr_valid(kva))
			return done ? 0 : -EFAULT;

		if (to_user) {
			if (copy_to_user(ubuf + done, (char *)kva + off, chunk))
				return -EFAULT;
		} else {
			if (copy_from_user((char *)kva + off, ubuf + done,
					   chunk))
				return -EFAULT;
		}

		done += chunk;
		cond_resched();
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* OP_MODULE_BASE                                                      */
/* ------------------------------------------------------------------ */

static int bcl_module_base(struct bcl_module_base *mb,
			   struct bcl_module_base __user *umb)
{
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	char name[BCL_PATH_LEN];
	char *pathbuf;
	unsigned long base, first = 0, nth = 0;
	int want, seen = 0;

	if (copy_from_user(name, mb->name, sizeof(name) - 1))
		return -EFAULT;
	name[sizeof(name) - 1] = '\0';
	if (!name[0])
		return -EINVAL;

	want = mb->index < 0 ? 0 : mb->index;

	mm = bcl_target_get(mb->pid);
	if (!mm)
		return -ESRCH;

	pathbuf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!pathbuf)
		return -ENOMEM;

	down_read(&mm->mmap_sem);
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		const char *p, *bn;
		char *res;

		if (!vma->vm_file)
			continue;

		res = d_path(&vma->vm_file->f_path, pathbuf, PATH_MAX);
		if (IS_ERR(res))
			continue;

		p = strrchr(res, '/');
		bn = p ? p + 1 : res;

		if (strcmp(bn, name))
			continue;

		if (!first)
			first = vma->vm_start;
		if (seen == want)
			nth = vma->vm_start;
		seen++;
	}
	up_read(&mm->mmap_sem);

	/*
	 * The integration header leaves .index uninitialised, so only honour
	 * it when it actually addresses one of the mappings we found.
	 */
	base = (want >= 0 && want < seen) ? nth : first;

	kfree(pathbuf);

	if (!base)
		return -ENOENT;

	if (put_user(base, &umb->base))
		return -EFAULT;

	return 0;
}

/* ------------------------------------------------------------------ */
/* hide / recover                                                      */
/* ------------------------------------------------------------------ */

static int bcl_hide_task(struct bcl_file *cf)
{
	struct task_struct *t = current;

	if (cf->hidden)
		return 0;
	if (t->flags & PF_KTHREAD)
		return -EINVAL;
	if (!t->mm)
		return -EINVAL;

	get_task_struct(t);
	cf->saved_pid = t->pid;
	cf->saved_tgid = t->tgid;
	cf->hidden = t;

	/* /proc readdir/lookup name here becomes 0 -> not enumerable */
	WRITE_ONCE(t->pid, 0);
	WRITE_ONCE(t->tgid, 0);

	return 0;
}

static void bcl_unhide_task(struct bcl_file *cf)
{
	struct task_struct *t = cf->hidden;

	if (!t)
		return;

	WRITE_ONCE(t->pid, cf->saved_pid);
	WRITE_ONCE(t->tgid, cf->saved_tgid);

	put_task_struct(t);
	cf->hidden = NULL;
}

/* ------------------------------------------------------------------ */
/* file operations                                                     */
/* ------------------------------------------------------------------ */

static int bcl_open(struct inode *inode, struct file *file)
{
	struct bcl_file *cf;

	cf = kzalloc(sizeof(*cf), GFP_KERNEL);
	if (!cf)
		return -ENOMEM;

	file->private_data = cf;
	return 0;
}

static int bcl_release(struct inode *inode, struct file *file)
{
	struct bcl_file *cf = file->private_data;

	if (cf) {
		bcl_unhide_task(cf);
		kfree(cf);
		file->private_data = NULL;
	}
	return 0;
}

static long bcl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct bcl_file *cf = file->private_data;

	switch (cmd) {
	case BCL_OP_INIT_KEY: {
		char key[BCL_KEY_LEN];

		if (!arg)
			return -EINVAL;
		if (copy_from_user(key, (void __user *)arg, sizeof(key)))
			return -EFAULT;
		memzero_explicit(key, sizeof(key));
		return 0;
	}

	case BCL_OP_READ_MEM:
	case BCL_OP_WRITE_MEM: {
		struct bcl_copy_memory cm;
		struct mm_struct *mm;

		if (!arg)
			return -EINVAL;
		if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
			return -EFAULT;
		if (!cm.buffer || !cm.size)
			return -EINVAL;
		if (cm.size > BCL_MAX_XFER)
			return -E2BIG;

		mm = bcl_target_get(cm.pid);
		if (!mm)
			return -ESRCH;

		return bcl_xfer(mm, cm.addr, cm.buffer, cm.size,
				cmd == BCL_OP_READ_MEM);
	}

	case BCL_OP_MODULE_BASE: {
		struct bcl_module_base mb;

		if (!arg)
			return -EINVAL;
		if (copy_from_user(&mb, (void __user *)arg, sizeof(mb)))
			return -EFAULT;
		if (!mb.name)
			return -EINVAL;
		return bcl_module_base(&mb,
				       (struct bcl_module_base __user *)arg);
	}

	case BCL_OP_HWBP_ADD:
	case BCL_OP_HWBP_ENABLE:
	case BCL_OP_HWBP_CLEAR:
	case BCL_OP_HWBP_DISABLE:
		return 0;

	case BCL_OP_HWBP_GET_HITS: {
		struct bcl_hwbp_hit_args ha;

		if (!arg)
			return 0;
		if (copy_from_user(&ha, (void __user *)arg, sizeof(ha)))
			return -EFAULT;
		if (put_user(0, &((struct bcl_hwbp_hit_args __user *)arg)
				  ->real_count))
			return -EFAULT;
		return 0;
	}

	case BCL_OP_HIDE_PROCESS:
		if (!cf)
			return -EINVAL;
		return bcl_hide_task(cf);

	case BCL_OP_RECOVER_PROCESS:
		if (!cf)
			return -EINVAL;
		bcl_unhide_task(cf);
		return 0;

	default:
		return -EINVAL;
	}
}

static const struct file_operations bcl_fops = {
	.owner		= THIS_MODULE,
	.open		= bcl_open,
	.release	= bcl_release,
	.unlocked_ioctl	= bcl_ioctl,
	.llseek		= no_llseek,
};

/* ------------------------------------------------------------------ */
/* device node                                                         */
/* ------------------------------------------------------------------ */

static bool bcl_dev_present(const char *name)
{
	struct path path;
	char p[BCL_NAME_LEN + 8];
	bool found;

	snprintf(p, sizeof(p), "/dev/%s", name);
	found = (kern_path(p, 0, &path) == 0);
	if (found)
		path_put(&path);
	return found;
}

static int bcl_pick_name(void)
{
	static const char charset[] =
		"abcdefghijklmnopqrstuvwxyz0123456789";
	u8 rnd[BCL_NAME_LEN];
	int i, tries;

	for (tries = 0; tries < 256; tries++) {
		get_random_bytes(rnd, sizeof(rnd));
		for (i = 0; i < BCL_NAME_LEN; i++)
			bcl_name[i] = charset[rnd[i] % (sizeof(charset) - 1)];
		bcl_name[BCL_NAME_LEN] = '\0';

		if (!bcl_dev_present(bcl_name))
			return 0;
	}
	return -EEXIST;
}

/*
 * devtmpfs stamps the inode with creation time; driver_path() requires
 * atime == ctime, size 0, root:root, 0600.  Normalise it once, after the
 * node exists.  (inode is slab memory - writable, not module rodata.)
 */
static void bcl_normalize_node(void)
{
	struct timespec64 now;
	struct inode *inode;
	struct path path;
	char p[BCL_NAME_LEN + 8];
	int i;

	snprintf(p, sizeof(p), "/dev/%s", bcl_name);
	ktime_get_real_ts64(&now);

	for (i = 0; i < 100; i++) {
		if (kern_path(p, 0, &path) == 0) {
			inode = d_inode(path.dentry);
			if (inode) {
				inode->i_atime = now;
				inode->i_ctime = now;
				inode->i_mtime = now;
				inode->i_uid = GLOBAL_ROOT_UID;
				inode->i_gid = GLOBAL_ROOT_GID;
				inode->i_mode = (inode->i_mode & S_IFMT) | 0600;
				inode->i_size = 0;
			}
			path_put(&path);
			return;
		}
		msleep(10);
	}
}

static int bcl_node_create(void)
{
	int ret;

	ret = alloc_chrdev_region(&bcl_devt, 0, 1, bcl_name);
	if (ret)
		return ret;

	cdev_init(&bcl_cdev, &bcl_fops);
	bcl_cdev.owner = THIS_MODULE;

	ret = cdev_add(&bcl_cdev, bcl_devt, 1);
	if (ret)
		goto err_region;

	bcl_class = class_create(THIS_MODULE, bcl_name);
	if (IS_ERR(bcl_class)) {
		ret = PTR_ERR(bcl_class);
		bcl_class = NULL;
		goto err_cdev;
	}

	bcl_dev = device_create(bcl_class, NULL, bcl_devt, NULL, bcl_name);
	if (IS_ERR(bcl_dev)) {
		ret = PTR_ERR(bcl_dev);
		bcl_dev = NULL;
		goto err_class;
	}

	bcl_normalize_node();
	return 0;

err_class:
	class_destroy(bcl_class);
	bcl_class = NULL;
err_cdev:
	cdev_del(&bcl_cdev);
err_region:
	unregister_chrdev_region(bcl_devt, 1);
	return ret;
}

/* ------------------------------------------------------------------ */
/* deferred unlink                                                     */
/* ------------------------------------------------------------------ */

/*
 * Runs 300 ms after insmod returned.  Only writes to:
 *   - struct module itself (.gnu.linkonce.this_module, SHF_WRITE -> the
 *     writable data region of the module, never RO);
 *   - the module list head it is linked into.
 * It never touches module text, .rodata or .symtab, so STRICT_KERNEL_RWX
 * cannot fault here.
 */
static void bcl_unlink_fn(struct work_struct *w)
{
	struct module *m = THIS_MODULE;

	if (xchg(&bcl_unlinked, true))
		return;

	/* /sys/module/<name> */
	if (m->mkobj.kobj.state_initialized)
		kobject_del(&m->mkobj.kobj);

	/* /proc/modules */
	mutex_lock(&module_mutex);
	list_del_init(&m->list);
	mutex_unlock(&module_mutex);
}

/* ------------------------------------------------------------------ */
/* module init / exit                                                  */
/* ------------------------------------------------------------------ */

static int __init bcl_init(void)
{
	int ret;

	ret = bcl_pick_name();
	if (ret)
		return ret;

	ret = bcl_node_create();
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&bcl_unlink_work, bcl_unlink_fn);
	schedule_delayed_work(&bcl_unlink_work,
			      msecs_to_jiffies(BCL_HIDE_DELAY_MS));

	/* deliberately silent: no printk, no dmesg trail */
	return 0;
}

static void __exit bcl_exit(void)
{
	/* unreachable in practice: the module is off the module list */
	cancel_delayed_work_sync(&bcl_unlink_work);

	if (bcl_dev) {
		device_destroy(bcl_class, bcl_devt);
		bcl_dev = NULL;
	}
	if (bcl_class) {
		class_destroy(bcl_class);
		bcl_class = NULL;
	}
	cdev_del(&bcl_cdev);
	unregister_chrdev_region(bcl_devt, 1);
}

module_init(bcl_init);
module_exit(bcl_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("cached address space service");
MODULE_AUTHOR("bcl");
