// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — page-table execute breakpoints (4.19.325 ARM64)
 */
#include <linux/kernel.h>
#include "p_drv.h"
#include "p_engine.h"

static struct p_eng p_ptebp_eng;

int p_ptebp_init(void)
{
	p_eng_setup(&p_ptebp_eng, false);
	return 0;
}

void p_ptebp_exit(void)
{
	p_eng_cleanup(&p_ptebp_eng);
}

long p_h_ptebp_set(unsigned long arg)
{
	return p_eng_set(&p_ptebp_eng, arg);
}

long p_h_ptebp_remove(unsigned long arg)
{
	return p_eng_remove(&p_ptebp_eng, arg);
}

long p_h_ptebp_get_config(unsigned long arg)
{
	return p_eng_get_config(&p_ptebp_eng, arg);
}

long p_h_ptebp_get_records(unsigned long arg)
{
	return p_eng_get_records(&p_ptebp_eng, arg);
}

long p_h_ptebp_set_record(unsigned long arg)
{
	return p_eng_set_record(&p_ptebp_eng, arg);
}

long p_h_ptebp_clear_records(unsigned long arg)
{
	return p_eng_clear_records(&p_ptebp_eng, arg);
}

long p_h_ptebp_get_coords(unsigned long arg)
{
	return p_eng_get_coords(&p_ptebp_eng, arg);
}
