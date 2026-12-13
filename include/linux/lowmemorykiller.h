/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_LOWMEMORYKILLER_H
#define _LINUX_LOWMEMORYKILLER_H
#include <linux/gfp_types.h>
#ifdef CONFIG_ANDROID_LOW_MEMORY_KILLER
void android_lmk_reclaim(gfp_t mask, unsigned long scanned, unsigned long eligible);
#else
static inline void android_lmk_reclaim(gfp_t mask, unsigned long scanned,
				       unsigned long eligible) {}
#endif
#endif
