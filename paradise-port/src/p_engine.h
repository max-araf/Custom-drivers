/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _P_ENGINE_H
#define _P_ENGINE_H

#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/perf_event.h>
#include <linux/mutex.h>
#include "p_abi.h"

struct p_eng;
struct p_eng_point {
	bool active;
	struct p_eng *eng;
	struct p_bp_point cfg;
	struct perf_event *perf;
	struct p_bp_record *records;
	u32 count;
	spinlock_t lock;
	/* coordinate sampling */
	u32 coord_mode;
	struct p_ptebp_coord_sample *samples;
	u32 sample_count;
	u64 sample_seq;
};

struct p_eng {
	bool is_clone;
	int tgid;
	struct mutex mtx;
	struct p_eng_point pts[P_BP_MAX_POINTS];
};

void p_eng_setup(struct p_eng *e, bool is_clone);
long p_eng_set(struct p_eng *e, unsigned long arg);
long p_eng_remove(struct p_eng *e, unsigned long arg);
long p_eng_get_config(struct p_eng *e, unsigned long arg);
long p_eng_get_records(struct p_eng *e, unsigned long arg);
long p_eng_set_record(struct p_eng *e, unsigned long arg);
long p_eng_clear_records(struct p_eng *e, unsigned long arg);
long p_eng_get_coords(struct p_eng *e, unsigned long arg);
void p_eng_cleanup(struct p_eng *e);

#endif
