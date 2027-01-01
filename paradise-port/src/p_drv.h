/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _P_DRV_H
#define _P_DRV_H

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include "p_abi.h"

#define P_NAME "paradise"

/* ---- symbol resolution ------------------------------------------- */
void *p_klookup(const char *name);
/* kprobe lookup first, kallsyms_lookup_name() fallback for data syms */
void *p_klookup_any(const char *name);

/* ---- helpers ------------------------------------------------------ */
struct task_struct *p_task_get(pid_t pid);
struct page *p_mm_get_page(struct mm_struct *mm, u64 va);
void p_task_put(struct task_struct *t);

/* ---- connection state -------------------------------------------- */
/*
 * This handset has no gyroscope and the kernel is built with
 * -mgeneral-regs-only: the gyro subsystem is compiled out and its ioctls
 * are safe no-op stubs that only report -ENODEV.
 */
struct p_gyro_state {
	u32 enable;
};

struct p_ipi_state {
	spinlock_t lock;
	u32 tid;
	bool running;
	u32 interval_us;
	u32 jitter_pct;
	u32 capacity;
	struct hrtimer timer;
	struct work_struct work;
	struct p_ipi_regs *ring;
	u32 head;
	u32 tail;
	u32 count;
	u64 attempts;
	u64 valid;
	u64 not_running;
	u64 invalid;
	u64 send_errors;
	u64 coalesced;
	u64 overwritten;
	u64 reported_dropped;
};

struct p_udp_state {
	spinlock_t lock;
	bool running;
	bool bound;
	u32 pid;
	uid_t uid;
	u16 min_payload;
	u16 max_payload;
	struct sock *bound_sk;
	u64 generation;
	u64 cutover_ns;
	u64 captured;
	u64 overflow;
	u64 seq;
	struct p_udp_packet *packets;
	u32 head;
	u32 count;
};

struct p_conn {
	struct mutex lock;
	struct p_gyro_state gyro;
	struct p_ipi_state ipi;
	struct p_udp_state udp;
};

/* ---- ioctl handlers ---------------------------------------------- */
/* mem */
long p_h_get_pid(unsigned long arg);
long p_h_module_bounds(unsigned long arg);
long p_h_read(unsigned long arg);
long p_h_write(unsigned long arg);
long p_h_read_batch(unsigned long arg);
long p_h_is_alive(unsigned long arg);
long p_h_list_processes(unsigned long arg);
long p_h_get_elf0(unsigned long arg);
long p_h_get_tpidr(unsigned long arg);
long p_h_get_pacga(unsigned long arg);
long p_h_get_pacia(unsigned long arg);
long p_h_bind_pacga(unsigned long arg);

/* bp */
long p_h_hwbp_set(unsigned long arg);
long p_h_hwbp_remove(unsigned long arg);
long p_h_hwbp_get_config(unsigned long arg);
long p_h_hwbp_get_records(unsigned long arg);
long p_h_hwbp_set_record(unsigned long arg);
long p_h_hwbp_clear_records(unsigned long arg);

long p_h_ptebp_set(unsigned long arg);
long p_h_ptebp_remove(unsigned long arg);
long p_h_ptebp_get_config(unsigned long arg);
long p_h_ptebp_get_records(unsigned long arg);
long p_h_ptebp_set_record(unsigned long arg);
long p_h_ptebp_clear_records(unsigned long arg);
long p_h_ptebp_get_coords(unsigned long arg);

long p_h_clonebp_set(unsigned long arg);
long p_h_clonebp_remove(unsigned long arg);
long p_h_clonebp_get_config(unsigned long arg);
long p_h_clonebp_get_records(unsigned long arg);
long p_h_clonebp_set_record(unsigned long arg);
long p_h_clonebp_clear_records(unsigned long arg);

/* touch */
long p_h_touch_init(unsigned long arg);
long p_h_touch_init2(unsigned long arg);
long p_h_touch_init3(unsigned long arg);
long p_h_touch_event(unsigned long arg);
long p_h_touch_event16(unsigned long arg);
long p_h_touch_status(unsigned long arg);
long p_h_touch_destroy(unsigned long arg);

/* stealth */
long p_h_hide_process(unsigned long arg);
long p_h_hide_path(unsigned long arg);
void p_stealth_init(void);
void p_stealth_exit(void);

/* gyro */
long p_h_gyro_update(struct p_conn *c, unsigned long arg);
long p_h_gyro_pulse(struct p_conn *c, unsigned long arg);

/* ipi */
long p_h_ipi_read_regs(struct p_conn *c, unsigned long arg);
long p_h_ipi_read_fp_regs(struct p_conn *c, unsigned long arg);
long p_h_ipi_write_reg(struct p_conn *c, unsigned long arg);
long p_h_ipi_write_qreg(struct p_conn *c, unsigned long arg);
long p_h_ipi_write_pc(struct p_conn *c, unsigned long arg);
long p_h_ipi_sample_start(struct p_conn *c, unsigned long arg);
long p_h_ipi_sample_stop(struct p_conn *c, unsigned long arg);
long p_h_ipi_sample_fetch(struct p_conn *c, unsigned long arg);
long p_h_ipi_sample_stats(struct p_conn *c, unsigned long arg);

/* udp */
long p_h_udp_init(struct p_conn *c, unsigned long arg);
long p_h_udp_bind_fd(struct p_conn *c, unsigned long arg);
long p_h_udp_read(struct p_conn *c, unsigned long arg);
long p_h_udp_stop(struct p_conn *c, unsigned long arg);

/* ---- per-connection stop ---------------------------------------- */
void p_ipi_conn_stop(struct p_conn *c);
void p_ipi_conn_init(struct p_conn *c);
void p_udp_conn_stop(struct p_conn *c);
void p_gyro_conn_stop(struct p_conn *c);

/* ---- subsystem init/exit ----------------------------------------- */
int p_mem_init(void);
void p_mem_exit(void);

int p_shadow_init(void);
void p_shadow_exit(void);

int p_hwbp_init(void);
void p_hwbp_exit(void);

int p_ptebp_init(void);
void p_ptebp_exit(void);

int p_clonebp_init(void);
void p_clonebp_exit(void);

int p_touch_init(void);
void p_touch_exit(void);

int p_gyro_init(void);
void p_gyro_exit(void);

int p_ipi_init(void);
void p_ipi_exit(void);

int p_udp_init(void);
void p_udp_exit(void);

/* ---- shared bp record helpers ------------------------------------ */
void p_record_fp_sync(void);
bool p_record_touches_fp(const struct p_bp_record *rec);
void p_mask_set_all_read(struct p_bp_record *rec);
void p_record_capture(struct p_bp_record *rec, const struct pt_regs *regs,
		      u64 pc, int syscallno);

/*
 * Finish an ARM64 hardware breakpoint/watchpoint hit so the faulting
 * instruction executes exactly once: disables the EL0 debug registers for
 * this thread and arms PSTATE.SS.  arch/arm64's single-step handler then
 * re-arms them through reinstall_suspended_bps() and delivers no signal.
 * Needed because arm64's breakpoint_handler() only steps over events that
 * use the *default* perf overflow handler; ours is custom.
 */
void p_bp_step_over(struct pt_regs *regs, bool is_exec);
void p_record_apply_mask(struct p_bp_record *rec, struct pt_regs *regs);
int p_record_store(struct p_bp_record *table, u32 *count,
		   const struct p_bp_record *rec);

extern int p_shadow_hook_mask;

#endif /* _P_DRV_H */
