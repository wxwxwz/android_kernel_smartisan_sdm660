/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, 2016 The Linux Foundation. All rights reserved. */

#ifndef _LINUX_OF_BATTERYDATA_H
#define _LINUX_OF_BATTERYDATA_H

#include <linux/batterydata-lib.h>
#include <linux/err.h>
#include <linux/of.h>

#ifdef CONFIG_OF_BATTERYDATA
/* Returns an owned node, NULL for no match, or an error pointer. */
struct device_node *of_batterydata_get_best_profile(const struct device_node *container,
						    int batt_id_kohm, const char *batt_type);
int of_batterydata_read_data(struct device_node *container,
			     struct bms_battery_data *batt_data, int batt_id_uv);
#else
static inline struct device_node *
of_batterydata_get_best_profile(const struct device_node *container,
				int batt_id_kohm, const char *batt_type)
{
	return ERR_PTR(-ENXIO);
}

static inline int of_batterydata_read_data(struct device_node *container,
					   struct bms_battery_data *batt_data, int batt_id_uv)
{
	return -ENXIO;
}
#endif
#endif
