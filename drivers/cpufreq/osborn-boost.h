/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_BOOST_H
#define _OSBORN_BOOST_H
#include <linux/cpufreq.h>

struct osborn_boost {
	struct list_head node;
	struct cpufreq_policy *policy;
	struct freq_qos_request floor;
};

#if IS_BUILTIN(CONFIG_INPUT)
void osborn_boost_attach(struct osborn_boost *boost, struct cpufreq_policy *policy);
void osborn_boost_detach(struct osborn_boost *boost);
#else
static inline void osborn_boost_attach(struct osborn_boost *b, struct cpufreq_policy *p) {}
static inline void osborn_boost_detach(struct osborn_boost *b) {}
#endif
#endif
