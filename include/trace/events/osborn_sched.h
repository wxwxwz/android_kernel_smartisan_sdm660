/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sched
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_sched

#if !defined(_TRACE_OSBORN_SCHED_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OSBORN_SCHED_H

#include <linux/tracepoint.h>

/* Keep the tracepoint prototype stable for existing consumers. */
#ifdef CONFIG_OSBORN_RAVG
#define OSBORN_RAVG_FIELD(name) __field(unsigned int, name)
#define OSBORN_BURST_FIELD(name) __field(u64, name)
#define OSBORN_RAVG_STORE(p)						\
	do {								\
		osborn_ravg_read(p, &__entry->demand, &__entry->pred_demand); \
		osborn_ravg_burst_read(p, &__entry->avg_burst, &__entry->avg_sleep); \
		osborn_ravg_exec_trace_read(p, &__entry->rq_exec_curr, &__entry->rq_exec_prev); \
	} while (0)
#define OSBORN_RAVG_PRINT(fmt, ...)					\
	TP_printk(fmt " demand=%u pred_demand=%u avg_burst=%llu avg_sleep=%llu" \
		  " rq_exec_curr=%llu rq_exec_prev=%llu",		\
		  __VA_ARGS__, __entry->demand, __entry->pred_demand,	\
		  __entry->avg_burst, __entry->avg_sleep,		\
		  __entry->rq_exec_curr, __entry->rq_exec_prev)
#else
#define OSBORN_RAVG_FIELD(name)
#define OSBORN_BURST_FIELD(name)
#define OSBORN_RAVG_STORE(p)
#define OSBORN_RAVG_PRINT TP_printk
#endif

TRACE_EVENT(sched_enq_deq_task,
	TP_PROTO(struct task_struct *p, bool enqueue, unsigned int running,
		 unsigned long load, unsigned int rt_running),
	TP_ARGS(p, enqueue, running, load, rt_running),
	TP_STRUCT__entry(
		__array(char, comm, TASK_COMM_LEN)
		__field(pid_t, pid)
		__field(int, prio)
		__field(int, cpu)
		__field(bool, enqueue)
		__field(unsigned int, nr_running)
		__field(unsigned long, cpu_load)
		__field(unsigned int, rt_nr_running)
		__field(unsigned int, cpus_allowed)
		OSBORN_RAVG_FIELD(demand)
		OSBORN_RAVG_FIELD(pred_demand)
		OSBORN_BURST_FIELD(avg_burst)
		OSBORN_BURST_FIELD(avg_sleep)
		OSBORN_BURST_FIELD(rq_exec_curr)
		OSBORN_BURST_FIELD(rq_exec_prev)
	),
	TP_fast_assign(
		memcpy(__entry->comm, p->comm, TASK_COMM_LEN);
		__entry->pid = p->pid;
		__entry->prio = p->prio;
		__entry->cpu = task_cpu(p);
		__entry->enqueue = enqueue;
		__entry->nr_running = running;
		__entry->cpu_load = load;
		__entry->rt_nr_running = rt_running;
		__entry->cpus_allowed = cpumask_bits(p->cpus_ptr)[0];
		OSBORN_RAVG_STORE(p);
	),
	OSBORN_RAVG_PRINT(
		"cpu=%d %s comm=%s pid=%d prio=%d nr_running=%u cpu_load=%lu rt_nr_running=%u affine=%x",
		__entry->cpu, __entry->enqueue ? "enqueue" : "dequeue",
		__entry->comm, __entry->pid, __entry->prio, __entry->nr_running,
		__entry->cpu_load, __entry->rt_nr_running, __entry->cpus_allowed)
);

#undef OSBORN_RAVG_FIELD
#undef OSBORN_BURST_FIELD
#undef OSBORN_RAVG_STORE
#undef OSBORN_RAVG_PRINT
#endif

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_sched
#include <trace/define_trace.h>
