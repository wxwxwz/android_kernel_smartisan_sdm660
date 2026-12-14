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
static unsigned int sysctl_sched_init_task_load_pct = 15;
static unsigned int sysctl_sched_enable_thread_grouping;

#define DEFAULT_CGROUP_COLOC_ID	1

/* Each runnable member contributes once, protected by its rq lock. */
struct related_thread_group {
	atomic_long_t demand;
	bool prefer_big;
};

static struct related_thread_group related_thread_groups[MAX_NUM_CGROUP_COLOC_ID];

u32 sched_get_init_task_load(struct task_struct *p)
{
	return READ_ONCE(p->init_load_pct);
}

int sched_set_init_task_load(struct task_struct *p, int init_load_pct)
{
	if (!osborn_sched_active())
		return -EOPNOTSUPP;
	if (init_load_pct < 0 || init_load_pct > 100)
		return -EINVAL;
	WRITE_ONCE(p->init_load_pct, init_load_pct);
	return 0;
}

/* The parent's percentage applies only to its immediate children. */
unsigned int osborn_child_load_pct(void)
{
	return sched_get_init_task_load(current) ?: READ_ONCE(sysctl_sched_init_task_load_pct);
}

void init_new_task_load(struct task_struct *p, bool idle_task)
{
	if (idle_task || p->sched_class != &fair_sched_class)
		return;
	p->se.avg.util_avg = osborn_child_load_pct() * SCHED_CAPACITY_SCALE / 100;
}

unsigned int sched_get_group_id(struct task_struct *p)
{
	return READ_ONCE(p->osborn_group_id);
}

static unsigned long osborn_group_task_util(struct task_struct *p)
{
	if (READ_ONCE(p->flags) & PF_EXITING)
		return 0;
#ifdef CONFIG_OSBORN_RAVG
	if (!IS_ENABLED(CONFIG_CFS_BANDWIDTH) && !IS_ENABLED(CONFIG_SCHED_CLASS_EXT) &&
	    !IS_ENABLED(CONFIG_SCHED_PROXY_EXEC)) {
		u32 demand;

		if (osborn_ravg_read(p, &demand, NULL))
			return div_u64((u64)demand * SCHED_CAPACITY_SCALE, OSBORN_RAVG_WINDOW);
	}
#endif
	return min_t(unsigned long, READ_ONCE(p->se.avg.util_avg), SCHED_CAPACITY_SCALE);
}

void osborn_group_account(struct task_struct *p, bool runnable)
{
	unsigned int id = p->osborn_group_id;
	unsigned long util;
	long delta;

	lockdep_assert_rq_held(task_rq(p));
	if (!id)
		return;
	util = runnable ? osborn_group_task_util(p) : 0;
	delta = (long)util - p->osborn_group_util;
	if (delta) {
		atomic_long_add(delta, &related_thread_groups[id].demand);
		WRITE_ONCE(p->osborn_group_util, util);
	}
}

void osborn_group_tick(struct task_struct *p)
{
	if (p->se.on_rq && !p->se.sched_delayed && task_on_rq_queued(p))
		osborn_group_account(p, true);
}

/* Called with both p->pi_lock and rq->lock. A move must pass through 0. */
static void __sched_set_group_id(struct task_struct *p, unsigned int id)
{
	/* An exiting task may clear its own group, but cannot rejoin one. */
	if ((READ_ONCE(p->flags) & PF_EXITING) && (id || current != p))
		return;
	if (!!id == !!p->osborn_group_id)
		return;

	osborn_group_account(p, false);
	WRITE_ONCE(p->osborn_group_id, id);
	if (id && p->sched_class == &fair_sched_class)
		osborn_group_tick(p);
}

int sched_set_group_id(struct task_struct *p, unsigned int group_id)
{
	struct rq_flags rf;
	struct rq *rq;

	if (!osborn_sched_active())
		return -EOPNOTSUPP;
	if (group_id >= MAX_NUM_CGROUP_COLOC_ID || group_id == DEFAULT_CGROUP_COLOC_ID)
		return -EINVAL;

	rq = task_rq_lock(p, &rf);
	__sched_set_group_id(p, group_id);
	task_rq_unlock(rq, p, &rf);
	return 0;
}

/* A new thread may already have been grouped by a cgroup attach. */
void add_new_task_to_grp(struct task_struct *p)
{
	struct task_struct *leader;
	unsigned int id;

	lockdep_assert_held(&p->pi_lock);
	if (p->osborn_group_id || thread_group_leader(p) || (p->flags & PF_EXITING))
		return;
	rcu_read_lock();
	leader = READ_ONCE(p->group_leader);
	id = sched_get_group_id(leader);
	if (id == DEFAULT_CGROUP_COLOC_ID) {
		if (task_css(p, schedtune_cgrp_id) != task_css(leader, schedtune_cgrp_id))
			id = 0;
	} else if (!READ_ONCE(sysctl_sched_enable_thread_grouping)) {
		id = 0;
	}
	WRITE_ONCE(p->osborn_group_id, id);
	rcu_read_unlock();
}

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
		.procname = "sched_init_task_load",
		.data = &sysctl_sched_init_task_load_pct,
		.maxlen = sizeof(sysctl_sched_init_task_load_pct),
		.mode = 0644,
		.proc_handler = proc_douintvec_minmax,
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE_HUNDRED,
	},
	{
		.procname = "sched_enable_thread_grouping",
		.data = &sysctl_sched_enable_thread_grouping,
		.maxlen = sizeof(sysctl_sched_enable_thread_grouping),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	},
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

static bool osborn_st_exiting(struct task_struct *p)
{
	return osborn_sched_active() && (READ_ONCE(p->flags) & PF_EXITING);
}

void schedtune_exit_task(struct task_struct *p)
{
	struct rq_flags rf;
	struct rq *rq;
	bool tuning = osborn_st_exiting(p);
	bool tracked = false;

#ifdef CONFIG_OSBORN_RAVG
	tracked = p->osborn_ravg && (READ_ONCE(p->flags) & PF_EXITING);
#endif
	if (!tuning && !tracked)
		return;

	/* Release window and SchedTune contributions under the same rq lock. */
	rq = task_rq_lock(p, &rf);
#ifdef CONFIG_OSBORN_RAVG
	if (tracked)
		osborn_ravg_retire(rq, p);
#endif
	if (tuning) {
		__sched_set_group_id(p, 0);
		osborn_st_dequeue(p, cpu_of(rq));
	}
	task_rq_unlock(rq, p, &rf);
}

#ifdef CONFIG_OSBORN_RAVG
void sched_exit(struct task_struct *p)
{
	schedtune_exit_task(p);
}
#endif

void osborn_st_enqueue(struct task_struct *p, int cpu)
{
	if (p->sched_class != &fair_sched_class || p->se.sched_delayed ||
	    osborn_st_exiting(p))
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
		    !p->se.sched_delayed && !osborn_st_exiting(p))
			st_move(p, cpu_of(rq), to_st(css)->slot);
		if (osborn_sched_active())
			__sched_set_group_id(p, READ_ONCE(to_st(css)->colocate) > 0 ?
					     DEFAULT_CGROUP_COLOC_ID : 0);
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

/*
 * The factory two-cluster policy uses a 100% up / 95% down threshold.
 * Compare runnable demand in the same units as the smaller CPUs.
 * This is an idle placement hint; leave busy placement to the fair class.
 */
static unsigned long osborn_group_capacity(struct task_struct *p, int prev)
{
	unsigned int id = sched_get_group_id(p);
	struct related_thread_group *grp;
	unsigned long low = ULONG_MAX, high = 0, demand;
	bool big;
	int cpu;

	if (!id)
		return 0;
	for_each_cpu_and(cpu, p->cpus_ptr, cpu_rq(prev)->rd->span) {
		unsigned long cap = arch_scale_cpu_capacity(cpu);

		if (!cpu_active(cpu) || osborn_sched_isolated(cpu))
			continue;
		low = min(low, cap);
		high = max(high, cap);
	}
	if (low >= high)
		return 0;
	grp = &related_thread_groups[id];
	demand = atomic_long_read(&grp->demand);
	if (!READ_ONCE(p->osborn_group_util))
		demand += osborn_group_task_util(p);
	big = demand * 100 >= low * (READ_ONCE(grp->prefer_big) ? 95 : 100);
	WRITE_ONCE(grp->prefer_big, big);
	return big ? high : low;
}

/* Stay in the scheduling root domain and respect affinity and hotplug. */
int osborn_st_idle(struct task_struct *p, int prev)
{
	struct st_css *st;
	int cpu, best = -1, boost;
	bool boost_big;
	unsigned long cap = 0, preferred = 0;
	unsigned int best_latency = UINT_MAX;

	rcu_read_lock();
	st = to_st(task_css(p, schedtune_cgrp_id));
	boost_big = READ_ONCE(st_policy) && READ_ONCE(st->enabled);
	if (osborn_sched_active() && !boost_big)
		preferred = osborn_group_capacity(p, prev);
	if (!preferred && !READ_ONCE(st->prefer_idle) && !boost_big &&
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
		if (preferred && scale != preferred)
			continue;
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
