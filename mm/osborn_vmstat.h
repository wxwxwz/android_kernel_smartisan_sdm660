/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MM_OSBORN_VMSTAT_H
#define MM_OSBORN_VMSTAT_H

#include <linux/percpu.h>

extern bool osborn_vmstat;
DECLARE_PER_CPU(unsigned long, osborn_pgpgoutclean);

static inline void osborn_count_clean(unsigned long nr_pages)
{
	if (IS_ENABLED(CONFIG_VM_EVENT_COUNTERS) && osborn_vmstat)
		this_cpu_add(osborn_pgpgoutclean, nr_pages);
}

#endif
