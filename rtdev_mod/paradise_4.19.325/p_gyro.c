// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — gyro subsystem stubs (4.19.325 ARM64)
 *
 * The Galaxy A13 4G (SM-A135F) has no gyroscope sensor, and the kernel is
 * built with -mgeneral-regs-only so no floating point may be used here.
 * The gyro IOCTL entries are kept in the dispatch table as clean no-op
 * stubs returning -ENODEV so the userspace ABI never breaks and the library
 * degrades gracefully.
 */
#include <linux/kernel.h>
#include <linux/errno.h>

#include "p_drv.h"

int p_gyro_init(void)
{
	return 0;
}

void p_gyro_exit(void)
{
}

void p_gyro_conn_init(struct p_conn *c)
{
}

void p_gyro_conn_stop(struct p_conn *c)
{
}

long p_h_gyro_update(struct p_conn *c, unsigned long arg)
{
	return -ENODEV;
}

long p_h_gyro_pulse(struct p_conn *c, unsigned long arg)
{
	return -ENODEV;
}
