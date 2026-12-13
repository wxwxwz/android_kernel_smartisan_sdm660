/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM osborn_ffs

#if !defined(_TRACE_OSBORN_FFS_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OSBORN_FFS_H
#include <linux/tracepoint.h>

TRACE_EVENT(osborn_ffs_call,
	TP_PROTO(const char *name, bool entering),
	TP_ARGS(name, entering),
	TP_STRUCT__entry(
		__string(name, name)
		__field(bool, entering)
	),
	TP_fast_assign(
		__assign_str(name);
		__entry->entering = entering;
	),
	TP_printk("%s %s", __get_str(name), __entry->entering ? "enter" : "exit")
);

TRACE_EVENT(osborn_ffs_state,
	TP_PROTO(const char *name, bool entering, int state, int setup,
		 unsigned long flags, int opened, unsigned int endpoints),
	TP_ARGS(name, entering, state, setup, flags, opened, endpoints),
	TP_STRUCT__entry(
		__string(name, name)
		__field(bool, entering)
		__field(int, state)
		__field(int, setup)
		__field(unsigned long, flags)
		__field(int, opened)
		__field(unsigned int, endpoints)
	),
	TP_fast_assign(
		__assign_str(name);
		__entry->entering = entering;
		__entry->state = state;
		__entry->setup = setup;
		__entry->flags = flags;
		__entry->opened = opened;
		__entry->endpoints = endpoints;
	),
	TP_printk("%s %s state=%d setup=%d flags=%lx opened=%d eps=%u",
		  __get_str(name), __entry->entering ? "enter" : "exit",
		  __entry->state, __entry->setup, __entry->flags,
		  __entry->opened, __entry->endpoints)
);

TRACE_EVENT(osborn_ffs_value,
	TP_PROTO(const char *name, const char *key, s64 value),
	TP_ARGS(name, key, value),
	TP_STRUCT__entry(
		__string(name, name)
		__string(key, key)
		__field(s64, value)
	),
	TP_fast_assign(
		__assign_str(name);
		__assign_str(key);
		__entry->value = value;
	),
	TP_printk("%s %s=%lld", __get_str(name), __get_str(key), __entry->value)
);
#endif
#include <trace/define_trace.h>
