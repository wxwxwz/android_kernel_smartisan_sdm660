/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KERNEL_SCHED_OSBORN_H
#define _KERNEL_SCHED_OSBORN_H

#include <linux/osborn_idle.h>
#include <linux/osborn_topology.h>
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

struct rq;
struct task_struct;

/* A wake carries history by value, independently of scheduler wake flags. */
struct osborn_ravg_wake {
	u64 tag;
	u32 generation;
	unsigned int from;
	unsigned int to;
	u32 epoch;	/* Nonzero only for a native wakelist handoff. */
};

#ifdef CONFIG_OSBORN_RAVG
void __init osborn_ravg_init(void);
void osborn_ravg_start(struct rq *rq, struct task_struct *p);
void osborn_ravg_cancel_start(struct rq *rq, struct task_struct *p);
void osborn_ravg_retire(struct rq *rq, struct task_struct *p);
void osborn_ravg_block(struct rq *rq, struct task_struct *p);
void osborn_ravg_waking(struct rq *rq, struct task_struct *p);
void osborn_ravg_wakelist_publish(struct task_struct *p, unsigned int to, int from);
void osborn_ravg_wakelist_take(struct rq *rq, struct task_struct *p,
			      struct osborn_ravg_wake *move);
void osborn_ravg_wake_prepare(struct rq *rq, struct task_struct *p, unsigned int from,
			     struct osborn_ravg_wake *move);
void osborn_ravg_wake_finish(struct rq *rq, struct task_struct *p,
			    const struct osborn_ravg_wake *move);
void osborn_ravg_exec_clock(struct rq *rq);
void osborn_ravg_exec(struct rq *rq, struct task_struct *p, u64 delta_exec);
void osborn_ravg_trace_exec(struct rq *rq, struct task_struct *p);
void osborn_ravg_stage_migrate(struct rq *src, unsigned int to, struct task_struct *p);
void osborn_ravg_finish_migrate(struct rq *rq, struct task_struct *p, bool migrating);
void osborn_ravg_enqueue(struct rq *rq, struct task_struct *p);
void osborn_ravg_dequeue(struct rq *rq, struct task_struct *p);
void osborn_ravg_switch(struct rq *rq, struct task_struct *prev,
			struct task_struct *next, u64 wallclock);
void osborn_ravg_tick(struct rq *rq, const struct osborn_cycle_sample *sample);
void osborn_ravg_sample(unsigned int cpu, struct osborn_cycle_sample *sample);
bool osborn_ravg_rq_read(struct rq *rq, u64 *demand);
#define OSBORN_RAVG_WINDOW	(10U * NSEC_PER_MSEC)
#else
static inline void osborn_ravg_enqueue(struct rq *rq, struct task_struct *p) { }
static inline void osborn_ravg_dequeue(struct rq *rq, struct task_struct *p) { }
static inline bool osborn_ravg_rq_read(struct rq *rq, u64 *demand) { return false; }
static inline void osborn_ravg_block(struct rq *rq, struct task_struct *p) { }
static inline void osborn_ravg_waking(struct rq *rq, struct task_struct *p) { }
static inline void osborn_ravg_wakelist_publish(struct task_struct *p, unsigned int to,
					       int from) { }
static inline void osborn_ravg_wakelist_take(struct rq *rq, struct task_struct *p,
					    struct osborn_ravg_wake *move) { }
static inline void osborn_ravg_wake_prepare(struct rq *rq, struct task_struct *p,
					     unsigned int from, struct osborn_ravg_wake *move)
{
}
static inline void osborn_ravg_wake_finish(struct rq *rq, struct task_struct *p,
					    const struct osborn_ravg_wake *move)
{
}
static inline void osborn_ravg_exec_clock(struct rq *rq) { }
static inline void osborn_ravg_exec(struct rq *rq, struct task_struct *p, u64 delta_exec) { }
static inline void osborn_ravg_trace_exec(struct rq *rq, struct task_struct *p) { }
static inline void osborn_ravg_stage_migrate(struct rq *src, unsigned int to,
					     struct task_struct *p) { }
static inline void osborn_ravg_finish_migrate(struct rq *rq, struct task_struct *p,
					      bool migrating) { }
#endif

#ifdef CONFIG_OSBORN_CPU_QOS
bool osborn_spill_restricted(void);
int osborn_rt_cluster_order(int candidate, int best);
bool osborn_rt_high_irqload(int cpu, unsigned long irq_util);
#ifdef CONFIG_IRQ_TIME_ACCOUNTING
u64 osborn_irqload(int cpu);
#endif
#endif

#endif
