/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sched
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_sched

#if !defined(_TRACE_OSBORN_SCHED_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_OSBORN_SCHED_H

#include <linux/tracepoint.h>

/* Report the ACK runqueue load. There is no vendor HMP prediction on ACK. */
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
	),
	TP_printk("cpu=%d %s comm=%s pid=%d prio=%d nr_running=%u cpu_load=%lu rt_nr_running=%u affine=%x",
		  __entry->cpu, __entry->enqueue ? "enqueue" : "dequeue",
		  __entry->comm, __entry->pid, __entry->prio, __entry->nr_running,
		  __entry->cpu_load, __entry->rt_nr_running, __entry->cpus_allowed)
);
#endif

#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_sched
#include <trace/define_trace.h>
