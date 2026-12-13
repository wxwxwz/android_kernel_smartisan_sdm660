// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014-2016 Qualcomm Atheros, Inc.
 */

#include <linux/device.h>
#include "wil_platform.h"
#include "msm_11ad.h"

int __init wil_platform_modinit(void)
{
	if (IS_ENABLED(CONFIG_WIL6210_PLATFORM_MSM))
		return msm_11ad_modinit();

	return 0;
}

void wil_platform_modexit(void)
{
	if (IS_ENABLED(CONFIG_WIL6210_PLATFORM_MSM))
		msm_11ad_modexit();
}

/* wil_platform_init() - wil6210 platform module init
 *
 * The function must be called before all other functions in this module.
 * Return a handle on success, an error pointer on platform failure or
 * NULL if no operations table was provided.
 *
 */
void *wil_platform_init(struct device *dev, struct wil_platform_ops *ops,
			const struct wil_platform_rops *rops, void *wil_handle)
{
	if (!ops) {
		dev_err(dev,
			"Invalid parameter. Cannot init platform module\n");
		return NULL;
	}

	if (IS_ENABLED(CONFIG_WIL6210_PLATFORM_MSM))
		return msm_11ad_dev_init(dev, ops, rops, wil_handle);

	return ops;
}
