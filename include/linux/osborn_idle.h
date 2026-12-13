/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_IDLE_H
#define _LINUX_OSBORN_IDLE_H

#include <linux/percpu.h>

#ifdef CONFIG_OSBORN_CPU_QOS
DECLARE_PER_CPU(int, osborn_idle_index);
extern unsigned int osborn_cstate_aware;
extern bool osborn_track_idle;

static inline void osborn_idle_record(int index)
{
	if (osborn_track_idle)
		this_cpu_write(osborn_idle_index, index);
}

static inline bool osborn_idle_aware(void)
{
	return READ_ONCE(osborn_cstate_aware) != 0;
}

static inline int osborn_idle_depth(int cpu)
{
	return READ_ONCE(per_cpu(osborn_idle_index, cpu));
}
#else
static inline void osborn_idle_record(int index) {}
static inline bool osborn_idle_aware(void) { return false; }
static inline int osborn_idle_depth(int cpu) { return -1; }
#endif
#endif
