/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */

#ifndef __MFD_CDC_PINCTRL_H_
#define __MFD_CDC_PINCTRL_H_

#include <linux/kconfig.h>
#include <linux/types.h>

struct device_node;

#if IS_REACHABLE(CONFIG_MSM_CDC_PINCTRL)
int msm_cdc_pinctrl_select_sleep_state(struct device_node *np);
int msm_cdc_pinctrl_select_active_state(struct device_node *np);
bool msm_cdc_pinctrl_get_state(struct device_node *np);
int msm_cdc_get_gpio_state(struct device_node *np);
#else
static inline int msm_cdc_pinctrl_select_sleep_state(struct device_node *np)
{
	return 0;
}

static inline int msm_cdc_pinctrl_select_active_state(struct device_node *np)
{
	return 0;
}

static inline bool msm_cdc_pinctrl_get_state(struct device_node *np)
{
	return false;
}

static inline int msm_cdc_get_gpio_state(struct device_node *np)
{
	return 0;
}
#endif

#endif
