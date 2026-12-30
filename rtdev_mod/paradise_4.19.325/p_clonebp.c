// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — clone-page execute breakpoints (4.19.325 ARM64)
 */
#include <linux/kernel.h>
#include "p_drv.h"
#include "p_engine.h"

static struct p_eng p_clonebp_eng;

int p_clonebp_init(void)
{
	p_eng_setup(&p_clonebp_eng, true);
	return 0;
}

void p_clonebp_exit(void)
{
	p_eng_cleanup(&p_clonebp_eng);
}

long p_h_clonebp_set(unsigned long arg)
{
	return p_eng_set(&p_clonebp_eng, arg);
}

long p_h_clonebp_remove(unsigned long arg)
{
	return p_eng_remove(&p_clonebp_eng, arg);
}

long p_h_clonebp_get_config(unsigned long arg)
{
	return p_eng_get_config(&p_clonebp_eng, arg);
}

long p_h_clonebp_get_records(unsigned long arg)
{
	return p_eng_get_records(&p_clonebp_eng, arg);
}

long p_h_clonebp_set_record(unsigned long arg)
{
	return p_eng_set_record(&p_clonebp_eng, arg);
}

long p_h_clonebp_clear_records(unsigned long arg)
{
	return p_eng_clear_records(&p_clonebp_eng, arg);
}
