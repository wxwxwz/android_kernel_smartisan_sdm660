/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */

#ifndef __AUDIO_SSR_H_
#define __AUDIO_SSR_H_

#include <linux/notifier.h>

enum {
	AUDIO_SSR_DOMAIN_ADSP,
	AUDIO_SSR_DOMAIN_MODEM,
	AUDIO_SSR_DOMAIN_MAX
};

void *audio_ssr_register(int domain_id, struct notifier_block *nb);
int audio_ssr_deregister(void *handle, struct notifier_block *nb);

#endif
