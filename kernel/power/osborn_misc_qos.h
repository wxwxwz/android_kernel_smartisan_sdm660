/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_MISC_QOS_H
#define _OSBORN_MISC_QOS_H

#include <linux/cpumask.h>

int osborn_misc_qos_cpu_limit(int qos_class, int cpu);
int osborn_misc_qos_mask_limit(int qos_class, const struct cpumask *mask);

#endif
