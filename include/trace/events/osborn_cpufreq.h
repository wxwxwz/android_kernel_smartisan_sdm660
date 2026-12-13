/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM power
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_cpufreq

#if !defined(_TRACE_OSBORN_CPUFREQ_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OSBORN_CPUFREQ_H

#include <linux/tracepoint.h>

/* The 4.4 power:cpu_capacity event used the same fields as cpu_idle. */
TRACE_EVENT(cpu_capacity,
	TP_PROTO(unsigned int state, unsigned int cpu_id),
	TP_ARGS(state, cpu_id),
	TP_STRUCT__entry(
		__field(u32, state)
		__field(u32, cpu_id)
	),
	TP_fast_assign(
		__entry->state = state;
		__entry->cpu_id = cpu_id;
	),
	TP_printk("state=%lu cpu_id=%lu", (unsigned long)__entry->state,
		  (unsigned long)__entry->cpu_id)
);
#endif

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_cpufreq
#include <trace/define_trace.h>
