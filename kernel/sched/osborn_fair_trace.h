/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sched
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_fair

#if !defined(_OSBORN_FAIR_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _OSBORN_FAIR_TRACE_H

#include <linux/tracepoint.h>

/* Preserve the Osborn field layout. Values describe the active ACK scheduler. */
TRACE_EVENT(sched_load_balance,

	TP_PROTO(int cpu, enum cpu_idle_type idle, int balance,
		 unsigned long group_mask, int busiest_nr_running,
		 unsigned long imbalance, unsigned int env_flags, int ld_moved,
		 unsigned int balance_interval),

	TP_ARGS(cpu, idle, balance, group_mask, busiest_nr_running,
		imbalance, env_flags, ld_moved, balance_interval),

	TP_STRUCT__entry(
		__field(	int,			cpu)
		__field(	enum cpu_idle_type,	idle)
		__field(	int,			balance)
		__field(	unsigned long,		group_mask)
		__field(	int,			busiest_nr_running)
		__field(	unsigned long,		imbalance)
		__field(	unsigned int,		env_flags)
		__field(	int,			ld_moved)
		__field(	unsigned int,		balance_interval)
	),

	TP_fast_assign(
		__entry->cpu			= cpu;
		__entry->idle			= idle;
		__entry->balance		= balance;
		__entry->group_mask		= group_mask;
		__entry->busiest_nr_running	= busiest_nr_running;
		__entry->imbalance		= imbalance;
		__entry->env_flags		= env_flags;
		__entry->ld_moved		= ld_moved;
		__entry->balance_interval	= balance_interval;
	),

	TP_printk("cpu=%d state=%s balance=%d group=%#lx busy_nr=%d imbalance=%lu flags=%#x ld_moved=%d bal_int=%u",
		  __entry->cpu,
		  __entry->idle == CPU_IDLE ? "idle" :
		  (__entry->idle == CPU_NEWLY_IDLE ? "newly_idle" : "busy"),
		  __entry->balance,
		  __entry->group_mask, __entry->busiest_nr_running,
		  __entry->imbalance, __entry->env_flags, __entry->ld_moved,
		  __entry->balance_interval)
);

TRACE_EVENT(sched_load_avg_task,

	TP_PROTO(struct task_struct *tsk, struct sched_avg *avg),

	TP_ARGS(tsk, avg),

	TP_STRUCT__entry(
		__array( char,	comm,	TASK_COMM_LEN		)
		__field( pid_t,	pid				)
		__field( int,	cpu				)
		__field( unsigned long,	load_avg		)
		__field( unsigned long,	util_avg		)
		__field( u64,		load_sum		)
		__field( u32,		util_sum		)
		__field( u32,		period_contrib		)
	),

	TP_fast_assign(
		memcpy(__entry->comm, tsk->comm, TASK_COMM_LEN);
		__entry->pid			= tsk->pid;
		__entry->cpu			= task_cpu(tsk);
		__entry->load_avg		= avg->load_avg;
		__entry->util_avg		= avg->util_avg;
		__entry->load_sum		= avg->load_sum;
		__entry->util_sum		= avg->util_sum;
		__entry->period_contrib		= avg->period_contrib;
	),

	TP_printk("comm=%s pid=%d cpu=%d load_avg=%lu util_avg=%lu load_sum=%llu"
		  " util_sum=%u period_contrib=%u",
		  __entry->comm,
		  __entry->pid,
		  __entry->cpu,
		  __entry->load_avg,
		  __entry->util_avg,
		  (u64)__entry->load_sum,
		  (u32)__entry->util_sum,
		  (u32)__entry->period_contrib)
);

TRACE_EVENT(sched_load_avg_cpu,

	TP_PROTO(int cpu, struct cfs_rq *cfs_rq),

	TP_ARGS(cpu, cfs_rq),

	TP_STRUCT__entry(
		__field( int,	cpu				)
		__field( unsigned long,	load_avg		)
		__field( unsigned long,	util_avg		)
	),

	TP_fast_assign(
		__entry->cpu			= cpu;
		__entry->load_avg		= cfs_rq->avg.load_avg;
		__entry->util_avg		= cfs_rq->avg.util_avg;
	),

	TP_printk("cpu=%d load_avg=%lu util_avg=%lu",
		  __entry->cpu, __entry->load_avg, __entry->util_avg)
);

#ifdef CONFIG_CFS_BANDWIDTH
/* The sampled load is PELT, not the legacy HMP demand window. */
TRACE_EVENT(sched_cfs_bandwidth,

	TP_PROTO(int cpu, u64 cgroup, bool throttled, s64 runtime_remaining,
		 unsigned int rq_nr_running, unsigned int group_nr_runnable,
		 unsigned long group_runnable_avg_pelt),

	TP_ARGS(cpu, cgroup, throttled, runtime_remaining, rq_nr_running,
		group_nr_runnable, group_runnable_avg_pelt),

	TP_STRUCT__entry(
		__field(int, cpu)
		__field(u64, cgroup)
		__field(bool, throttled)
		__field(s64, runtime_remaining)
		__field(unsigned int, rq_nr_running)
		__field(unsigned int, group_nr_runnable)
		__field(unsigned long, group_runnable_avg_pelt)
	),

	TP_fast_assign(
		__entry->cpu = cpu;
		__entry->cgroup = cgroup;
		__entry->throttled = throttled;
		__entry->runtime_remaining = runtime_remaining;
		__entry->rq_nr_running = rq_nr_running;
		__entry->group_nr_runnable = group_nr_runnable;
		__entry->group_runnable_avg_pelt = group_runnable_avg_pelt;
	),

	TP_printk("cpu=%d cgroup=%llu throttled=%d runtime_remaining_ns=%lld rq_nr_running=%u group_nr_runnable=%u runnable_avg_pelt=%lu",
		  __entry->cpu, __entry->cgroup, __entry->throttled,
		  __entry->runtime_remaining, __entry->rq_nr_running,
		  __entry->group_nr_runnable, __entry->group_runnable_avg_pelt)
);
#endif

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../kernel/sched
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_fair_trace
#include <trace/define_trace.h>
