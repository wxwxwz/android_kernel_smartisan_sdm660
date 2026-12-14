// SPDX-License-Identifier: GPL-2.0-only
/* Osborn 10 ms task demand and busy-time prediction. */
#include <linux/of.h>
#include <linux/seqlock.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include "sched.h"
#include "osborn.h"
#include "osborn_tune.h"

#define RAVG_HISTORY	5
#define RAVG_BUCKETS	10
#define RAVG_BIN	(OSBORN_RAVG_WINDOW / RAVG_BUCKETS)
#define RAVG_SHORT_SLEEP_NS	NSEC_PER_MSEC

struct osborn_ravg {
	u64 mark_start;
	u64 last_switch_out;
	u64 curr_burst;
	u64 avg_burst;
	u64 avg_sleep;
	u32 sum;
	u32 curr_window;
	u32 demand;
	u32 pred_demand;
	u32 history[RAVG_HISTORY];
	u16 active_windows;
	u8 buckets[RAVG_BUCKETS];
	bool queued;
	bool starting;
	bool retired;
	bool blocking;
	bool sleeping;
};

struct osborn_ravg_clock {
	struct osborn_cycle_sample last;
	u64 updated;
	u32 khz;
};

struct osborn_ravg_rq {
	seqcount_t seq;
	u64 demand;
	u64 predicted;
	unsigned int nr;
};

static DEFINE_PER_CPU(struct osborn_ravg_clock, osborn_ravg_clocks);
static DEFINE_PER_CPU(struct osborn_ravg_rq, osborn_ravg_rqs);
static bool ravg_enabled __ro_after_init;

static bool ravg_has_bursts(void)
{
	/* Only account sleep where one runnable task owns its CPU context. */
	return !IS_ENABLED(CONFIG_SCHED_PROXY_EXEC) && !IS_ENABLED(CONFIG_SCHED_CLASS_EXT) &&
	       !IS_ENABLED(CONFIG_CFS_BANDWIDTH);
}

void __init osborn_ravg_init(void)
{
	int cpu;

	/* Include early kernel threads created before peripheral initcalls. */
	ravg_enabled = of_machine_is_compatible("smartisan,osborn");
	if (ravg_enabled)
		for_each_possible_cpu(cpu)
			seqcount_init(&per_cpu(osborn_ravg_rqs, cpu).seq);
}

/* The holding rq lock excludes the same task changing class or CPU. */
static void ravg_rq_change(struct rq *rq, s64 demand, s64 predicted, int nr)
{
	struct osborn_ravg_rq *s = &per_cpu(osborn_ravg_rqs, cpu_of(rq));

	lockdep_assert_rq_held(rq);
	if (!(demand || predicted || nr))
		return;
	write_seqcount_begin(&s->seq);
	s->demand += demand;
	s->predicted += predicted;
	s->nr += nr;
	write_seqcount_end(&s->seq);
}

/*
 * Remote readers must never take a second rq lock or wait for a writer.
 * Snapshots during a handoff, or with any untracked task, are optional.
 */
bool osborn_ravg_rq_read(struct rq *rq, u64 *demand)
{
	const struct osborn_ravg_rq *s = &per_cpu(osborn_ravg_rqs, cpu_of(rq));
	unsigned int seq, nr, running;
	u64 window, predicted, limit;

	/* Other queue models need their own runnable-task definitions. */
	if (!ravg_enabled || IS_ENABLED(CONFIG_CFS_BANDWIDTH) ||
	    IS_ENABLED(CONFIG_RT_GROUP_SCHED) || scx_enabled() || sched_proxy_exec())
		return false;
	if (!raw_seqcount_try_begin(&s->seq, seq))
		return false;
	running = READ_ONCE(rq->nr_running);
	nr = READ_ONCE(s->nr);
	window = READ_ONCE(s->demand);
	predicted = READ_ONCE(s->predicted);
	if (read_seqcount_retry(&s->seq, seq) || nr != running)
		return false;
	limit = (u64)nr * OSBORN_RAVG_WINDOW;
	if (window > limit || predicted > limit)
		return false;
	*demand = window;
	return true;
}

/*
 * Odd epochs block MMIO. An early notifier is installed once, before the
 * built-in OSM driver probes. If registration fails the gate stays closed.
 * A new epoch also invalidates cached rates on CPUs that missed every tick
 * between PREPARE and POST (including a failed suspend).
 */
static u32 ravg_epoch = 1;

static int ravg_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	u32 epoch = READ_ONCE(ravg_epoch);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		if (!(epoch & 1))
			WRITE_ONCE(ravg_epoch, epoch + 1);
		/* No counter reader may span a device power transition. */
		synchronize_rcu();
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		if (epoch & 1) {
			/* Publish the epoch after all device-resume operations. */
			smp_store_release(&ravg_epoch, epoch + 1);
		}
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block ravg_pm = {
	.notifier_call = ravg_pm_notify,
};

static int __init ravg_pm_init(void)
{
	if (ravg_enabled && IS_ENABLED(CONFIG_ARM_OSBORN_CPUFREQ) &&
	    !register_pm_notifier(&ravg_pm))
		WRITE_ONCE(ravg_epoch, 2);
	return 0;
}
core_initcall(ravg_pm_init);

void osborn_ravg_sample(unsigned int cpu, struct osborn_cycle_sample *sample)
{
	rcu_read_lock();
	/* Pair with POST before accessing the resumed device. */
	sample->epoch = smp_load_acquire(&ravg_epoch);
	if (!(sample->epoch & 1))
		osborn_osm_sample(cpu, sample);
	rcu_read_unlock();
}

/* Only called while creating a task, never under a runqueue lock. */
struct osborn_ravg *osborn_ravg_alloc(void)
{
	struct osborn_ravg *r;
	int i;

	if (!ravg_enabled)
		return NULL;
	r = kzalloc(sizeof(*r), GFP_KERNEL_ACCOUNT | __GFP_NORETRY | __GFP_NOWARN);
	if (!r)
		return NULL;

	r->demand = osborn_child_load_pct() * OSBORN_RAVG_WINDOW / 100;
	/* The factory short-burst threshold defaults to zero. */
	for (i = 0; i < RAVG_HISTORY; i++)
		r->history[i] = r->demand;
	return r;
}

/* Keep the device sample private to this CPU and bounded to two windows. */
static void ravg_sample(struct osborn_ravg_clock *clock,
			const struct osborn_cycle_sample *sample, u64 now)
{
	const struct osborn_cycle_sample *old = &clock->last;
	u64 elapsed = sample->time - old->time;
	u32 cycles = sample->cycles - old->cycles;
	u64 khz;

	clock->khz = 0;
	/* Unsigned subtraction handles one wrap. Reject stalls and long gaps. */
	if (sample->time && old->time && sample->generation == old->generation &&
	    sample->epoch == old->epoch && sample->epoch == READ_ONCE(ravg_epoch) &&
	    elapsed >= 100 * NSEC_PER_USEC && elapsed <= 2 * OSBORN_RAVG_WINDOW &&
	    cycles && sample->max_khz && sample->limit_khz <= sample->max_khz) {
		khz = div64_u64((u64)cycles * NSEC_PER_MSEC, elapsed);
		if (khz >= sample->floor_khz && khz <= sample->limit_khz)
			clock->khz = khz;
	}
	clock->last = *sample;
	clock->updated = now;
}

/* The input is a single window or part of one, never an unbounded gap. */
static u32 ravg_scale(int cpu, u32 ns, u64 now)
{
	struct osborn_ravg_clock *clock = &per_cpu(osborn_ravg_clocks, cpu);
	const struct osborn_cycle_sample *s = &clock->last;
	u64 scaled;

	if (clock->khz && s->epoch == READ_ONCE(ravg_epoch) &&
	    now - clock->updated <= 2 * OSBORN_RAVG_WINDOW &&
	    osborn_osm_sample_current(s->generation)) {
		/* Factory ordering: round frequency up, then truncate efficiency. */
		scaled = DIV_ROUND_UP_ULL((u64)ns * clock->khz, s->max_khz);
		return scaled * s->efficiency >> SCHED_CAPACITY_SHIFT;
	}

	/* ACK capacity includes maximum frequency: do not apply it twice. */
	scaled = cap_scale((u64)ns, arch_scale_cpu_capacity(cpu));
	return min_t(u64, ns, cap_scale(scaled, arch_scale_freq_capacity(cpu)));
}

static int ravg_bin(u32 runtime)
{
	/* The factory merges the two lowest buckets. */
	return clamp_t(int, runtime / RAVG_BIN, 1, RAVG_BUCKETS - 1);
}

static u32 ravg_predict(struct osborn_ravg *r, u32 runtime)
{
	int i, bin;
	u32 low, high;

	if (r->active_windows < RAVG_HISTORY)
		return runtime;
	for (bin = ravg_bin(runtime); bin < RAVG_BUCKETS; bin++)
		if (r->buckets[bin])
			break;
	if (bin == RAVG_BUCKETS)
		return runtime;
	low = bin == 1 ? 0 : bin * RAVG_BIN;
	high = (bin + 1) * RAVG_BIN;
	for (i = 0; i < RAVG_HISTORY; i++)
		if (r->history[i] >= low && r->history[i] < high)
			return max(runtime, r->history[i]);
	return runtime < low ? (low + high) / 2 : runtime;
}

static void ravg_history(struct osborn_ravg *r, u32 runtime, unsigned int samples)
{
	u32 sum = 0;
	int i, bin;

	if (!runtime || !samples)
		return;

	for (i = RAVG_HISTORY - 1; i >= 0; i--) {
		r->history[i] = i < samples ? runtime : r->history[i - samples];
		sum += r->history[i];
	}
	r->sum = 0;
	WRITE_ONCE(r->demand, max(runtime, sum / RAVG_HISTORY));
	/* Predict from the new history but the previous bucket population. */
	WRITE_ONCE(r->pred_demand, ravg_predict(r, runtime));
	bin = ravg_bin(runtime);
	for (i = 0; i < RAVG_BUCKETS; i++) {
		int count = r->buckets[i];

		if (i == bin)
			r->buckets[i] = min(255, count + (count >= 16 ? 16 : 8));
		else
			r->buckets[i] = max(0, count - 2);
	}
}

/*
 * Demand includes runnable wait time; the mid-window busy prediction
 * includes only execution. Entirely sleeping windows do not age history.
 * The owning rq lock serializes updates and queue handoff at migration.
 */
static void ravg_update(struct rq *rq, struct task_struct *p, u64 now, bool running)
{
	struct osborn_ravg *r = p->osborn_ravg;
	int cpu = cpu_of(rq);
	u64 start, full, busy = 0;
	u32 tail, first, scaled, old_demand, old_predicted;

	lockdep_assert_rq_held(rq);
	if (!r || r->retired || is_idle_task(p) || (READ_ONCE(p->flags) & PF_EXITING) ||
	    now <= r->mark_start)
		return;
	old_demand = r->demand;
	old_predicted = r->pred_demand;
	if (!r->mark_start)
		goto mark;

	div_u64_rem(now, OSBORN_RAVG_WINDOW, &tail);
	start = now - tail;
	if (r->mark_start < start) {
		if (r->queued) {
			full = div_u64_rem(start - r->mark_start, OSBORN_RAVG_WINDOW, &first);
			scaled = ravg_scale(cpu, first, now);
			r->sum += scaled;
			busy = scaled;
			ravg_history(r, min_t(u32, r->sum, OSBORN_RAVG_WINDOW), 1);
			if (full) {
				scaled = ravg_scale(cpu, OSBORN_RAVG_WINDOW, now);
				ravg_history(r, scaled, min_t(u64, full, RAVG_HISTORY));
				busy += full * scaled;
			}
		} else {
			ravg_history(r, r->sum, 1);
		}
		r->curr_window = 0;
		if (r->active_windows < U16_MAX)
			r->active_windows++;
	} else {
		tail = now - r->mark_start;
	}
	if (r->queued) {
		scaled = ravg_scale(cpu, tail, now);
		r->sum = min_t(u32, OSBORN_RAVG_WINDOW, r->sum + scaled);
		if (running) {
			if (ravg_has_bursts())
				r->curr_burst += min_t(u64, S64_MAX - r->curr_burst, busy + scaled);
			r->curr_window = min_t(u32, OSBORN_RAVG_WINDOW,
					       r->curr_window + scaled);
			if (r->curr_window > r->pred_demand)
				WRITE_ONCE(r->pred_demand, ravg_predict(r, r->curr_window));
		}
	}
mark:
	if (r->queued) {
		ravg_rq_change(rq, (s64)r->demand - old_demand,
			       (s64)r->pred_demand - old_predicted, 0);
		if (r->demand != old_demand && p->sched_class == &fair_sched_class)
			osborn_group_account(p, true);
	}
	r->mark_start = now;
}

void osborn_ravg_start(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	lockdep_assert_rq_held(rq);
	if (!r || r->mark_start || r->queued || r->retired)
		return;
	r->mark_start = ktime_get_mono_fast_ns();
	r->starting = true;
}

/* Some classes can accept task activation without inserting the entity. */
void osborn_ravg_cancel_start(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	lockdep_assert_rq_held(rq);
	if (r && r->starting) {
		r->mark_start = 0;
		r->starting = false;
	}
}

void osborn_ravg_retire(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	lockdep_assert_rq_held(rq);
	if (!r || r->retired)
		return;

	/*
	 * The task remains on its native queue until the normal detach.
	 * Its contribution is zero from here; keep the occupancy until then.
	 */
	if (r->queued)
		ravg_rq_change(rq, -(s64)r->demand, -(s64)r->pred_demand, 0);
	WRITE_ONCE(r->retired, true);
	r->starting = false;
	r->blocking = false;
	r->sleeping = false;
	r->curr_burst = 0;
	WRITE_ONCE(r->avg_burst, 0);
	WRITE_ONCE(r->avg_sleep, 0);
	r->sum = 0;
	r->curr_window = 0;
	r->active_windows = 0;
	memset(r->history, 0, sizeof(r->history));
	memset(r->buckets, 0, sizeof(r->buckets));
	WRITE_ONCE(r->demand, 0);
	WRITE_ONCE(r->pred_demand, 0);
}

void osborn_ravg_enqueue(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	if (!r || r->queued)
		return;
	if (r->starting)
		r->starting = false;
	else
		ravg_update(rq, p, ktime_get_mono_fast_ns(), false);
	ravg_rq_change(rq, r->demand, r->pred_demand, 1);
	r->queued = true;
	if (p->sched_class == &fair_sched_class)
		osborn_group_account(p, true);
}

void osborn_ravg_dequeue(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	if (!r || !r->queued)
		return;
	ravg_update(rq, p, ktime_get_mono_fast_ns(), rq->curr == p);
	ravg_rq_change(rq, -(s64)r->demand, -(s64)r->pred_demand, -1);
	r->queued = false;
}

/*
 * Logical dequeue has already accounted through mark_start. Account only
 * the final running tail up to the real switch, not more runnable demand.
 */
static u64 ravg_burst_tail(int cpu, u64 from, u64 now)
{
	u32 first, tail;
	u64 start, full;

	if (!from || from >= now)
		return 0;
	div_u64_rem(now, OSBORN_RAVG_WINDOW, &tail);
	start = now - tail;
	if (from >= start)
		return ravg_scale(cpu, now - from, now);

	full = div_u64_rem(start - from, OSBORN_RAVG_WINDOW, &first);
	return ravg_scale(cpu, first, now) + full * ravg_scale(cpu, OSBORN_RAVG_WINDOW, now) +
	       ravg_scale(cpu, tail, now);
}

/* Preserve 4.4's signed right-shift rounding for decaying samples. */
static u64 ravg_average(u64 avg, u64 sample)
{
	s64 diff = (s64)sample - (s64)avg;

	return avg + (diff >> 3);
}

void osborn_ravg_block(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;

	lockdep_assert_rq_held(rq);
	if (ravg_has_bursts() && r && !r->retired && !(READ_ONCE(p->flags) & PF_EXITING) &&
	    rq->curr == p && !r->queued)
		r->blocking = true;
}

void osborn_ravg_waking(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;
	u64 now, duration, cap;

	lockdep_assert_rq_held(rq);
	if (!ravg_has_bursts() || !r || !r->sleeping || r->retired || r->queued)
		return;

	r->sleeping = false;
	now = ktime_get_mono_fast_ns();
	if (rq->curr != p && rq->curr->osborn_ravg && rq->curr->osborn_ravg->queued)
		ravg_update(rq, rq->curr, now, true);
	ravg_update(rq, p, now, false);
	if (now < r->last_switch_out)
		return;

	cap = 2 * (u64)RAVG_SHORT_SLEEP_NS;
	duration = min(now - r->last_switch_out, cap);
	WRITE_ONCE(r->avg_sleep, ravg_average(r->avg_sleep, duration));
}

void osborn_ravg_burst_read(struct task_struct *p, u64 *burst, u64 *sleep)
{
	const struct osborn_ravg *r = p->osborn_ravg;

	*burst = r ? READ_ONCE(r->avg_burst) : 0;
	*sleep = r ? READ_ONCE(r->avg_sleep) : 0;
}

void osborn_ravg_switch(struct rq *rq, struct task_struct *prev,
			struct task_struct *next, u64 wallclock)
{
	int cpu = cpu_of(rq);
	struct osborn_ravg_clock *clock = &per_cpu(osborn_ravg_clocks, cpu);
	struct osborn_ravg *r = prev->osborn_ravg;

	if (r && task_cpu(prev) == cpu && r->queued)
		ravg_update(rq, prev, wallclock, true);
	if (prev != next && task_cpu(next) == cpu && next->osborn_ravg && next->osborn_ravg->queued)
		ravg_update(rq, next, wallclock, false);

	if (ravg_has_bursts() && r && !r->retired && task_cpu(prev) == cpu) {
		if (prev != next) {
			r->last_switch_out = wallclock;
			if (r->blocking && !r->queued) {
				u64 tail = ravg_burst_tail(cpu, r->mark_start, wallclock);
				u64 burst = min_t(u64, S64_MAX - r->curr_burst, tail);

				burst += r->curr_burst;

				WRITE_ONCE(r->avg_burst, ravg_average(r->avg_burst, burst));
				r->curr_burst = 0;
				r->sleeping = true;
			}
		}
		r->blocking = false;
	}
	if (is_idle_task(next)) {
		clock->last.time = 0;
		clock->khz = 0;
	}
}

void osborn_ravg_tick(struct rq *rq, const struct osborn_cycle_sample *sample)
{
	struct osborn_ravg_clock *clock = &per_cpu(osborn_ravg_clocks, cpu_of(rq));
	struct task_struct *p = rq->curr;
	u64 now = ktime_get_mono_fast_ns();

	lockdep_assert_rq_held(rq);
	ravg_sample(clock, sample, now);
	if (p->osborn_ravg && p->osborn_ravg->queued)
		ravg_update(rq, p, now, true);
}

/* This allocation follows the lifetime of the referenced task. */
bool osborn_ravg_read(struct task_struct *p, u32 *demand, u32 *predicted)
{
	const struct osborn_ravg *r = p->osborn_ravg;

	*demand = r ? READ_ONCE(r->demand) : 0;
	if (predicted)
		*predicted = r ? READ_ONCE(r->pred_demand) : 0;
	return !!r;
}
