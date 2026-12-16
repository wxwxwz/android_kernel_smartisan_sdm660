// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan Osborn CPU and interrupt scoped DMA latency requests. */
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irq_work.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/osborn_qos.h>
#include <linux/osborn_idle.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/sched/idle.h>
#include <linux/sched/isolation.h>

#include "osborn_misc_qos.h"

static bool osborn_enabled __ro_after_init;
static LIST_HEAD(requests);
static DEFINE_RAW_SPINLOCK(vote_lock);
static DEFINE_PER_CPU(s32, latency_us) = S32_MAX;
static s32 minimum_us = S32_MAX;
static cpumask_t pending_wake;

/*
 * Affinity changes arrive under desc->lock. Never take a runqueue lock
 * there. Keep only CPU bits in the work item, never a driver's pointer.
 */
static void osborn_wake(struct irq_work *work)
{
	unsigned long flags;
	cpumask_t changed;
	int cpu;

	raw_spin_lock_irqsave(&vote_lock, flags);
	cpumask_copy(&changed, &pending_wake);
	cpumask_clear(&pending_wake);
	raw_spin_unlock_irqrestore(&vote_lock, flags);

	for_each_cpu_and(cpu, &changed, cpu_online_mask)
		if (cpu != raw_smp_processor_id() && !cpu_is_isolated(cpu))
			wake_up_if_idle(cpu);
}

static DEFINE_IRQ_WORK(wake_work, osborn_wake);

/* There are eight possible CPUs on this board. No allocation in I/O paths. */
static void recalculate_locked(void)
{
	struct osborn_qos_request *req;
	s32 minimum = S32_MAX;
	int cpu;

	lockdep_assert_held(&vote_lock);
	for_each_possible_cpu(cpu) {
		s32 limit = S32_MAX;

		list_for_each_entry(req, &requests, node)
			if (req->value >= 0 && cpumask_test_cpu(cpu, &req->cpus))
				limit = min(limit, req->value);
		minimum = min(minimum, limit);
		if (per_cpu(latency_us, cpu) == limit)
			continue;
		WRITE_ONCE(per_cpu(latency_us, cpu), limit);
		cpumask_set_cpu(cpu, &pending_wake);
	}
	WRITE_ONCE(minimum_us, minimum);
	if (!cpumask_empty(&pending_wake))
		irq_work_queue(&wake_work);
}

static void add_request(struct osborn_qos_request *req, unsigned int irq,
			const struct cpumask *mask, s32 value)
{
	unsigned long flags;

	if (!req || value < PM_QOS_DEFAULT_VALUE)
		return;

	raw_spin_lock_irqsave(&vote_lock, flags);
	if (!req->active) {
		if (!mask || !cpumask_and(&req->cpus, mask, cpu_possible_mask))
			cpumask_copy(&req->cpus, cpu_possible_mask);
		req->value = value;
		req->irq = irq;
		req->active = true;
		list_add_tail(&req->node, &requests);
		if (value >= 0)
			recalculate_locked();
	}
	raw_spin_unlock_irqrestore(&vote_lock, flags);
}

void osborn_qos_add_mask(struct osborn_qos_request *req,
			 const struct cpumask *mask, s32 value)
{
	if (osborn_enabled)
		add_request(req, 0, mask, value);
}
EXPORT_SYMBOL_GPL(osborn_qos_add_mask);

void osborn_qos_add_irq(struct osborn_qos_request *req, unsigned int irq, s32 value)
{
	struct irq_data *data;
	struct irq_desc *desc;
	unsigned long flags;

	if (!osborn_enabled)
		return;
	data = irq ? irq_get_irq_data(irq) : NULL;
	if (!data || !irq_can_set_affinity(irq)) {
		add_request(req, 0, cpu_possible_mask, value);
		return;
	}

	/* Pair the initial snapshot with subsequent changes under the same lock. */
	desc = irq_data_to_desc(data);
	raw_spin_lock_irqsave(&desc->lock, flags);
	add_request(req, irq, irq_data_get_affinity_mask(data), value);
	raw_spin_unlock_irqrestore(&desc->lock, flags);
}
EXPORT_SYMBOL_GPL(osborn_qos_add_irq);

void osborn_qos_irq_changed(unsigned int irq, const struct cpumask *mask)
{
	struct osborn_qos_request *req;
	unsigned long flags;
	bool changed = false;

	if (!osborn_enabled || !irq)
		return;

	raw_spin_lock_irqsave(&vote_lock, flags);
	list_for_each_entry(req, &requests, node) {
		if (req->irq != irq || cpumask_equal(&req->cpus, mask))
			continue;
		if (!cpumask_and(&req->cpus, mask, cpu_possible_mask))
			cpumask_copy(&req->cpus, cpu_possible_mask);
		if (req->value >= 0)
			changed = true;
	}
	if (changed)
		recalculate_locked();
	raw_spin_unlock_irqrestore(&vote_lock, flags);
}

void osborn_qos_update(struct osborn_qos_request *req, s32 value)
{
	unsigned long flags;

	if (!osborn_enabled || !req || value < PM_QOS_DEFAULT_VALUE)
		return;
	raw_spin_lock_irqsave(&vote_lock, flags);
	if (req->active && req->value != value) {
		req->value = value;
		recalculate_locked();
	}
	raw_spin_unlock_irqrestore(&vote_lock, flags);
}
EXPORT_SYMBOL_GPL(osborn_qos_update);

void osborn_qos_remove(struct osborn_qos_request *req)
{
	unsigned long flags;

	if (!osborn_enabled || !req)
		return;
	raw_spin_lock_irqsave(&vote_lock, flags);
	if (req->active) {
		list_del_init(&req->node);
		req->active = false;
		if (req->value >= 0)
			recalculate_locked();
	}
	raw_spin_unlock_irqrestore(&vote_lock, flags);
}
EXPORT_SYMBOL_GPL(osborn_qos_remove);

s32 osborn_qos_cpu_limit(unsigned int cpu)
{
	s32 limit = READ_ONCE(per_cpu(latency_us, cpu));

	if (limit != S32_MAX && cpu_is_isolated(cpu))
		return S32_MAX;
	return limit;
}

/* Keep a coherent cluster snapshot when a vote moves between two CPUs. */
s32 osborn_qos_mask_limit(const struct cpumask *mask)
{
	unsigned long flags;
	s32 limit = S32_MAX;
	int cpu;

	if (READ_ONCE(minimum_us) == S32_MAX)
		return limit;
	raw_spin_lock_irqsave(&vote_lock, flags);
	for_each_cpu_and(cpu, mask, cpu_online_mask)
		limit = min(limit, osborn_qos_cpu_limit(cpu));
	raw_spin_unlock_irqrestore(&vote_lock, flags);
	return limit;
}

s32 osborn_qos_min_limit(void)
{
	return READ_ONCE(minimum_us);
}

DEFINE_PER_CPU(int, osborn_idle_index) = -1;
unsigned int osborn_cstate_aware;
bool osborn_track_idle __ro_after_init;

int pm_qos_request_for_cpu(int pm_qos_class, int cpu)
{
	if (!osborn_enabled)
		return -EOPNOTSUPP;
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return -EINVAL;
	if (pm_qos_class != PM_QOS_CPU_DMA_LATENCY)
		return osborn_misc_qos_cpu_limit(pm_qos_class, cpu);
	if (cpu_is_isolated(cpu))
		return S32_MAX;
	return min_t(s32, PM_QOS_CPU_LATENCY_DEFAULT_VALUE,
		     min(cpu_latency_qos_limit(), osborn_qos_cpu_limit(cpu)));
}
EXPORT_SYMBOL(pm_qos_request_for_cpu);

int pm_qos_request_for_cpumask(int pm_qos_class, struct cpumask *mask)
{
	s32 latency = PM_QOS_CPU_LATENCY_DEFAULT_VALUE;
	s32 global;
	unsigned long flags;
	int cpu;

	if (!osborn_enabled)
		return -EOPNOTSUPP;
	if (!mask)
		return -EINVAL;
	if (pm_qos_class != PM_QOS_CPU_DMA_LATENCY)
		return osborn_misc_qos_mask_limit(pm_qos_class, mask);
	/* The 4.4 interface considered offline possible CPUs too. Empty and
	 * fully isolated masks keep the class default, even with a global vote.
	 */
	global = cpu_latency_qos_limit();
	raw_spin_lock_irqsave(&vote_lock, flags);
	for_each_cpu_and(cpu, mask, cpu_possible_mask)
		if (!cpu_is_isolated(cpu))
			latency = min3(latency, global, per_cpu(latency_us, cpu));
	raw_spin_unlock_irqrestore(&vote_lock, flags);
	return latency;
}
EXPORT_SYMBOL(pm_qos_request_for_cpumask);

static const struct ctl_table osborn_idle_sysctl[] = {
	{
		.procname = "sched_cstate_aware",
		.data = &osborn_cstate_aware,
		.maxlen = sizeof(osborn_cstate_aware),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
};

static int __init osborn_qos_init(void)
{
	osborn_enabled = of_machine_is_compatible("smartisan,osborn");
	if (osborn_enabled) {
		osborn_track_idle = true;
		WRITE_ONCE(osborn_cstate_aware, 1);
		register_sysctl_init("kernel", osborn_idle_sysctl);
	}
	return 0;
}
arch_initcall(osborn_qos_init);

#ifdef CONFIG_DEBUG_FS
static int osborn_cpu_latency_qos_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	s32 *limits;
	int cpu;

	limits = kcalloc(nr_cpu_ids, sizeof(*limits), GFP_KERNEL);
	if (!limits)
		return -ENOMEM;

	/*
	 * Report the scoped requests together, including possible offline CPUs.
	 * This is not the effective cpuidle limit: global PM QoS, isolation
	 * and CPU online state remain separate policy inputs.
	 */
	raw_spin_lock_irqsave(&vote_lock, flags);
	for_each_possible_cpu(cpu)
		limits[cpu] = per_cpu(latency_us, cpu);
	raw_spin_unlock_irqrestore(&vote_lock, flags);

	seq_puts(m, "cpu scoped_latency_us\n");
	for_each_possible_cpu(cpu) {
		if (limits[cpu] == S32_MAX)
			seq_printf(m, "%d none\n", cpu);
		else
			seq_printf(m, "%d %d\n", cpu, limits[cpu]);
	}
	kfree(limits);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_cpu_latency_qos);

static int __init osborn_cpu_latency_debugfs_init(void)
{
	if (osborn_enabled)
		debugfs_create_file("osborn_cpu_latency_qos", 0400, NULL, NULL,
				    &osborn_cpu_latency_qos_fops);
	return 0;
}
late_initcall(osborn_cpu_latency_debugfs_init);
#endif
