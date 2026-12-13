/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sched
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_cpuhp

#if !defined(_TRACE_OSBORN_CPUHP_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OSBORN_CPUHP_H

#include <linux/tracepoint.h>

TRACE_EVENT(sched_cpu_hotplug,
	TP_PROTO(int affected_cpu, int error, int status),
	TP_ARGS(affected_cpu, error, status),
	TP_STRUCT__entry(
		__field(int, affected_cpu)
		__field(int, error)
		__field(int, status)
	),
	TP_fast_assign(
		__entry->affected_cpu = affected_cpu;
		__entry->error = error;
		__entry->status = status;
	),
	TP_printk("cpu %d %s error=%d", __entry->affected_cpu,
		  __entry->status ? "online" : "offline", __entry->error)
);
#endif

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_cpuhp
#include <trace/define_trace.h>
