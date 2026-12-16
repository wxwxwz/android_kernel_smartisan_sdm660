/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */

#ifndef __AUDIO_NOTIFIER_H_
#define __AUDIO_NOTIFIER_H_

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/notifier.h>

/* State of the notifier domain */
enum {
	AUDIO_NOTIFIER_SERVICE_DOWN,
	AUDIO_NOTIFIER_SERVICE_UP
};

/* Service order determines connection priority
 * Highest number connected first
 */
enum {
	AUDIO_NOTIFIER_SSR_SERVICE,
	AUDIO_NOTIFIER_PDR_SERVICE,
	AUDIO_NOTIFIER_MAX_SERVICES
};

enum {
	AUDIO_NOTIFIER_ADSP_DOMAIN,
	AUDIO_NOTIFIER_MODEM_DOMAIN,
	AUDIO_NOTIFIER_MAX_DOMAINS
};

/* Structure populated in void *data of nb function
 * callback used for audio_notifier_register
 */
struct audio_notifier_cb_data {
	int service;
	int domain;
};

#if IS_REACHABLE(CONFIG_SND_SOC_OSBORN)
int audio_notifier_register(char *client_name, int domain, struct notifier_block *nb);
int audio_notifier_deregister(char *client_name);
#else
static inline int audio_notifier_register(char *client_name, int domain,
					  struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int audio_notifier_deregister(char *client_name)
{
	return 0;
}
#endif

#endif
