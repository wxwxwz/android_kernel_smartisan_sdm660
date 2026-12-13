// SPDX-License-Identifier: GPL-2.0-only
/* Legacy Osborn schedtune v1 groups on the ACK fair scheduler. */
#include <linux/cgroup.h>
#include <linux/cpuidle.h>
#include <linux/sysctl.h>
#include <linux/idr.h>
#include <linux/osborn_wake.h>
#include <linux/slab.h>
#include "sched.h"
#include "osborn.h"
#include "osborn_tune.h"

#define ST_GROUPS 5
static int boosts[ST_GROUPS];

#ifdef CONFIG_SYSCTL
static const struct ctl_table st_sysctls[] = {
	{
		.procname = "sched_cfs_boost",
		.data = &boosts[0],
		.maxlen = sizeof(boosts[0]),
		.mode = IS_ENABLED(CONFIG_CGROUP_SCHEDTUNE) ? 0444 : 0644,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE_HUNDRED,
	},
};

static int __init st_sysctl_init(void)
{
	register_sysctl_init("kernel", st_sysctls);
	return 0;
}
late_initcall(st_sysctl_init);
#endif

static unsigned long st_spc(unsigned long util, int boost)
{
	if (util >= SCHED_CAPACITY_SCALE || boost <= 0)
		return util;
	return util + (((SCHED_CAPACITY_SCALE - util) * boost * 1311) >> 17);
}

#ifdef CONFIG_CGROUP_SCHEDTUNE
struct st_css {
	struct cgroup_subsys_state css;
	int slot;
	unsigned int prefer_idle;
	bool enabled;
	bool enabled_backup;
	bool no_override;
	int colocate;
};

static struct st_css st_root = {
	.enabled = true, .enabled_backup = true, .colocate = -1,
};
static DEFINE_IDA(st_ids);
static DEFINE_MUTEX(st_policy_lock);
static struct st_css *st_groups[ST_GROUPS] = { &st_root };
static int st_policy;

bool osborn_full_boost(void)
{
	return READ_ONCE(st_policy) == 1;
}

/* Both active modes target the higher-capacity cluster on SDM660. */
bool osborn_st_boost_on_big(void)
{
	int policy = READ_ONCE(st_policy);

	return policy == 1 || policy == 2;
}

bool sched_get_wake_up_idle(const struct task_struct *p)
{
	return !!(READ_ONCE(p->osborn_st_slot) & OSBORN_WAKE_IDLE);
}

void sched_set_wake_up_idle(struct task_struct *p, bool enable)
{
	struct rq_flags rf;
	struct rq *rq = task_rq_lock(p, &rf);
	u8 state = p->osborn_st_slot & OSBORN_ST_SLOT_MASK;

	WRITE_ONCE(p->osborn_st_slot, state | (enable ? OSBORN_WAKE_IDLE : 0));
	task_rq_unlock(rq, p, &rf);
}

#ifdef CONFIG_SYSCTL
/* The legacy interface accepts a transition to or from zero only. */
static int st_set_policy(int mode)
{
	int i;

	if (!!mode == !!st_policy || mode < 0 || mode > 3)
		return -EINVAL;
	/* Restrained boost requires the factory RTG frequency aggregator. */
	if (mode == 3)
		return -EOPNOTSUPP;

	if (mode == 2 || st_policy == 2) {
		for (i = 0; i < ST_GROUPS; i++) {
			struct st_css *st = st_groups[i];

			if (!st)
				continue;
			if (!mode)
				WRITE_ONCE(st->enabled, st->enabled_backup);
			else if (!st->no_override)
				WRITE_ONCE(st->enabled, false);
		}
	}
	WRITE_ONCE(st_policy, mode);
	return 0;
}

static int st_policy_handler(const struct ctl_table *table, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	struct ctl_table tmp = *table;
	int mode, ret;

	mutex_lock(&st_policy_lock);
	mode = st_policy;
	tmp.data = &mode;
	ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);
	if (!ret && write)
		ret = st_set_policy(mode);
	mutex_unlock(&st_policy_lock);
	return ret;
}

static const struct ctl_table st_policy_sysctls[] = {
	{
		.procname = "sched_boost",
		.data = &st_policy,
		.maxlen = sizeof(st_policy),
		.mode = 0644,
		.proc_handler = st_policy_handler,
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_THREE,
	},
};

static int __init st_policy_init(void)
{
	if (osborn_sched_active())
		register_sysctl_init("kernel", st_policy_sysctls);
	return 0;
}
late_initcall(st_policy_init);
#endif

struct st_counts {
	unsigned int nr[ST_GROUPS];
};
static DEFINE_PER_CPU(struct st_counts, st_runnable);

static struct st_css *to_st(struct cgroup_subsys_state *css)
{
	return css ? container_of(css, struct st_css, css) : &st_root;
}

/*
 * The HMP placement path overrides background classification only for
 * groups participating in full or conservative boost.
 */
bool osborn_st_capacity_boost(struct task_struct *p)
{
	int policy = READ_ONCE(st_policy);
	bool enabled;

	if (policy != 1 && policy != 2)
		return false;

	rcu_read_lock();
	enabled = READ_ONCE(to_st(task_css(p, schedtune_cgrp_id))->enabled);
	rcu_read_unlock();
	return enabled;
}

static struct cgroup_subsys_state *st_alloc(struct cgroup_subsys_state *parent)
{
	struct st_css *st;
	int id;

	if (!parent)
		return &st_root.css;
	if (parent != &st_root.css)
		return ERR_PTR(-ENOMEM);
	id = ida_alloc_range(&st_ids, 1, ST_GROUPS - 1, GFP_KERNEL);
	if (id < 0)
		return ERR_PTR(id);
	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st) {
		ida_free(&st_ids, id);
		return ERR_PTR(-ENOMEM);
	}
	st->slot = id;
	st->enabled = true;
	st->enabled_backup = true;
	st->colocate = -1;
	mutex_lock(&st_policy_lock);
	st_groups[id] = st;
	mutex_unlock(&st_policy_lock);
	return &st->css;
}

static void st_free(struct cgroup_subsys_state *css)
{
	struct st_css *st = to_st(css);

	if (st == &st_root)
		return;
	mutex_lock(&st_policy_lock);
	st_groups[st->slot] = NULL;
	mutex_unlock(&st_policy_lock);
	WRITE_ONCE(boosts[st->slot], 0);
	ida_free(&st_ids, st->slot);
	kfree(st);
}

/* rq->lock serializes enqueue, delayed dequeue, migration and attach.
 * Slot zero needs no reference count since root is always active.
 */
static void st_move(struct task_struct *p, int cpu, int slot)
{
	struct st_counts *c = &per_cpu(st_runnable, cpu);
	int old = p->osborn_st_slot & OSBORN_ST_SLOT_MASK;

	BUILD_BUG_ON(ST_GROUPS > OSBORN_ST_SLOT_MASK + 1);

	if (old == slot)
		return;
	if (old)
		WRITE_ONCE(c->nr[old], c->nr[old] - 1);
	if (slot)
		WRITE_ONCE(c->nr[slot], c->nr[slot] + 1);
	WRITE_ONCE(p->osborn_st_slot, (p->osborn_st_slot & OSBORN_WAKE_IDLE) | slot);
}

void osborn_st_dequeue(struct task_struct *p, int cpu)
{
	if (p->osborn_st_slot & OSBORN_ST_SLOT_MASK)
		st_move(p, cpu, 0);
}

void osborn_st_enqueue(struct task_struct *p, int cpu)
{
	if (p->sched_class != &fair_sched_class || p->se.sched_delayed)
		return;
	rcu_read_lock();
	st_move(p, cpu, to_st(task_css(p, schedtune_cgrp_id))->slot);
	rcu_read_unlock();
}

/* Only account successful css switches, including already runnable tasks. */
static void st_attach(struct cgroup_taskset *tset)
{
	struct cgroup_subsys_state *css;
	struct task_struct *p;

	cgroup_taskset_for_each(p, css, tset) {
		struct rq_flags rf;
		struct rq *rq = task_rq_lock(p, &rf);

		if (task_on_rq_queued(p) && p->sched_class == &fair_sched_class &&
		    !p->se.sched_delayed)
			st_move(p, cpu_of(rq), to_st(css)->slot);
		task_rq_unlock(rq, p, &rf);
	}
}

unsigned long osborn_st_util(int cpu, unsigned long util)
{
	struct st_counts *c = &per_cpu(st_runnable, cpu);
	int boost = READ_ONCE(boosts[0]);
	int i;

	for (i = 1; i < ST_GROUPS; i++)
		if (READ_ONCE(c->nr[i]))
			boost = max(boost, READ_ONCE(boosts[i]));
	return st_spc(util, boost);
}

/* Stay in the scheduling root domain and respect affinity and hotplug. */
int osborn_st_idle(struct task_struct *p, int prev)
{
	struct st_css *st;
	int cpu, best = -1, boost;
	bool boost_big;
	unsigned long cap = 0;
	unsigned int best_latency = UINT_MAX;

	rcu_read_lock();
	st = to_st(task_css(p, schedtune_cgrp_id));
	boost_big = READ_ONCE(st_policy) && READ_ONCE(st->enabled);
	if (!READ_ONCE(st->prefer_idle) && !boost_big &&
	    !(osborn_sched_active() && (sched_get_wake_up_idle(current) ||
					 sched_get_wake_up_idle(p))))
		goto out;
	boost = READ_ONCE(st->enabled) ? READ_ONCE(boosts[st->slot]) : 0;
	if (boost_big)
		boost = 1;
	for_each_cpu_and(cpu, p->cpus_ptr, cpu_rq(prev)->rd->span) {
		unsigned long scale;
		unsigned int latency = 0;

		if (!cpu_active(cpu) || !available_idle_cpu(cpu))
			continue;
		if (osborn_sched_active()) {
			struct cpuidle_state *idle;

			if (osborn_sched_isolated(cpu) ||
			    !sched_core_cookie_match(cpu_rq(cpu), p))
				continue;
			idle = idle_get_state(cpu_rq(cpu));
			if (idle && osborn_idle_aware())
				latency = idle->exit_latency;
		}
		scale = arch_scale_cpu_capacity(cpu);
		if (best < 0 || (boost > 0 && scale > cap) ||
		    ((boost <= 0 || scale == cap) &&
		     (latency < best_latency || (latency == best_latency && cpu == prev)))) {
			best = cpu;
			cap = scale;
			best_latency = latency;
		}
	}
out:
	rcu_read_unlock();
	return best;
}

enum st_field { PREFER_IDLE, ENABLED, NO_OVERRIDE, COLOCATE };
static u64 st_read(struct cgroup_subsys_state *css, struct cftype *ft)
{
	struct st_css *st = to_st(css);

	switch (ft->private) {
	case PREFER_IDLE: return READ_ONCE(st->prefer_idle);
	case ENABLED: return READ_ONCE(st->enabled);
	case NO_OVERRIDE: return READ_ONCE(st->no_override);
	default: return READ_ONCE(st->colocate) > 0;
	}
}

static int st_write(struct cgroup_subsys_state *css, struct cftype *ft, u64 val)
{
	struct st_css *st = to_st(css);

	switch (ft->private) {
	case PREFER_IDLE: WRITE_ONCE(st->prefer_idle, (unsigned int)val); break;
	case ENABLED:
		mutex_lock(&st_policy_lock);
		st->enabled_backup = !!val;
		WRITE_ONCE(st->enabled, !!val);
		mutex_unlock(&st_policy_lock);
		break;
	case NO_OVERRIDE:
		mutex_lock(&st_policy_lock);
		WRITE_ONCE(st->no_override, !!val);
		mutex_unlock(&st_policy_lock);
		break;
	case COLOCATE:
		if (cmpxchg(&st->colocate, -1, !!val) != -1)
			return -EPERM;
		break;
	default: return -EINVAL;
	}
	return 0;
}

static s64 st_boost_read(struct cgroup_subsys_state *css, struct cftype *ft)
{
	return READ_ONCE(boosts[to_st(css)->slot]);
}

static int st_boost_write(struct cgroup_subsys_state *css, struct cftype *ft, s64 val)
{
	if (val < -100 || val > 100)
		return -EINVAL;
	WRITE_ONCE(boosts[to_st(css)->slot], (int)val);
	return 0;
}

#define ST_KNOB(n, id) { .name = n, .private = id, .read_u64 = st_read, .write_u64 = st_write }
static struct cftype st_files[] = {
	{ .name = "boost", .read_s64 = st_boost_read, .write_s64 = st_boost_write },
	ST_KNOB("prefer_idle", PREFER_IDLE),
	ST_KNOB("sched_boost_no_override", NO_OVERRIDE),
	ST_KNOB("sched_boost_enabled", ENABLED),
	ST_KNOB("colocate", COLOCATE),
	{}
};

struct cgroup_subsys schedtune_cgrp_subsys = {
	.css_alloc = st_alloc,
	.css_free = st_free,
	.attach = st_attach,
	.legacy_cftypes = st_files,
};
#else
unsigned long osborn_st_util(int cpu, unsigned long util)
{
	return st_spc(util, READ_ONCE(boosts[0]));
}
#endif
