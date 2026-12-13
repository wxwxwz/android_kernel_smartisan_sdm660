/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_VMPRESSURE_NOTIFIER_H
#define _LINUX_VMPRESSURE_NOTIFIER_H

#include <linux/notifier.h>
#include <linux/gfp_types.h>

int vmpressure_notifier_register(struct notifier_block *nb);
int vmpressure_notifier_unregister(struct notifier_block *nb);
void vmpressure_global(gfp_t gfp, unsigned long scanned, unsigned long reclaimed);
void vmpressure_global_prio(gfp_t gfp, int prio);

#endif
