/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, 2017, The Linux Foundation. All rights reserved. */

#ifndef __QPNP_MISC_H
#define __QPNP_MISC_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct device;
struct device_node;

#if IS_REACHABLE(CONFIG_QPNP_MISC)
int qpnp_misc_irqs_available(struct device *consumer_dev);
int qpnp_misc_read_reg(struct device_node *node, u16 addr, u8 *val);
#else
static inline int qpnp_misc_irqs_available(struct device *consumer_dev)
{
	return 0;
}

static inline int qpnp_misc_read_reg(struct device_node *node, u16 addr, u8 *val)
{
	/* Never tell the consumer that an uninitialized trim byte is valid. */
	return -ENODEV;
}
#endif
#endif
