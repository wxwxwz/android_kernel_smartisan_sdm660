/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KERNEL_SCHED_OSBORN_H
#define _KERNEL_SCHED_OSBORN_H

#include <linux/osborn_idle.h>
#include <linux/sched/isolation.h>

static inline bool osborn_sched_active(void)
{
#ifdef CONFIG_OSBORN_CPU_QOS
	return osborn_track_idle;
#else
	return false;
#endif
}

static inline bool osborn_sched_isolated(int cpu)
{
	return osborn_sched_active() && cpu_is_isolated(cpu);
}

#endif
