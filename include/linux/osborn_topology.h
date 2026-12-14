/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_TOPOLOGY_H
#define _LINUX_OSBORN_TOPOLOGY_H

#include <linux/types.h>

#ifdef CONFIG_OSBORN_RAVG
/* A single raw OSM reading is not a frequency measurement. */
struct osborn_cycle_sample {
	u64 time;
	u32 cycles;
	u32 generation;
	u32 epoch;
	u32 floor_khz;
	u32 limit_khz;
	u32 max_khz;
	u32 efficiency;
};

#ifdef CONFIG_ARM_OSBORN_CPUFREQ
bool osborn_osm_exec_domain(unsigned int cpu, u32 *generation, u8 *mask);
bool osborn_osm_sample_current(u32 generation);
void osborn_osm_sample(unsigned int cpu, struct osborn_cycle_sample *sample);
#else
static inline bool osborn_osm_exec_domain(unsigned int cpu, u32 *generation, u8 *mask)
{
	return false;
}

static inline bool osborn_osm_sample_current(u32 generation)
{
	return false;
}

static inline void osborn_osm_sample(unsigned int cpu, struct osborn_cycle_sample *sample)
{
	sample->time = 0;
}
#endif
#endif

#ifdef CONFIG_OSBORN_CORE_COMPAT
unsigned long arch_get_cpu_efficiency(int cpu);
#endif
#endif
