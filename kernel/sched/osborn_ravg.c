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
#define RAVG_EXEC_CPUS		8
#define RAVG_EXEC_SLOTS		2
#define RAVG_EXEC_MAX		((u64)RAVG_EXEC_CPUS * OSBORN_RAVG_WINDOW)

struct osborn_exec_shards {
	u64 tag;
	u32 total;
	u32 cpu[RAVG_EXEC_CPUS];
};

struct osborn_exec_move {
	u64 tag;
	u32 generation;
	u8 from;
	u8 to;
};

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

	/* Raw, actually executed time, separate from demand and prediction. */
	struct osborn_exec_shards exec[RAVG_EXEC_SLOTS];
	struct osborn_exec_move exec_move;
	struct osborn_ravg_wake remote_wake;
	u64 exec_start;
	u64 trace_exec_curr;
	u64 trace_exec_prev;
	u32 exec_generation;
	u8 exec_cpu;
};

struct osborn_ravg_clock {
	struct osborn_cycle_sample last;
	u64 updated;
	u32 khz;
};

/*
 * Integral of the native runnable task count, not load or CPU execution.
 * A freshly observed lane does not have a complete previous window.
 */
struct osborn_ravg_nr {
	u64 stamp;
	u64 tag;
	u64 area;
	u64 prev_area;
	u32 phase;
	unsigned int nr;
	unsigned int peak;
	unsigned int prev_peak;
	bool started;
	bool complete;
	bool prev_valid;
};

struct osborn_ravg_iowait {
	/* After rq or pi_lock if held; never takes either lock. */
	raw_spinlock_t lock;
	struct osborn_ravg_nr counts;
};

struct osborn_ravg_rq {
	seqcount_t seq;
	u64 demand;
	u64 predicted;
	unsigned int nr;
};

struct osborn_exec_window {
	u64 tag;
	u64 ns;
	bool invalid;
};

struct osborn_exec_debit {
	u64 tag;
	u64 ns;
	u32 generation;
};

struct osborn_exec_rq {
	struct osborn_exec_window windows[RAVG_EXEC_SLOTS];
	struct osborn_exec_debit debit[RAVG_EXEC_SLOTS];
	u64 clock_stamp;
	u32 generation;
};

static DEFINE_PER_CPU(struct osborn_ravg_clock, osborn_ravg_clocks);
static DEFINE_PER_CPU(struct osborn_ravg_rq, osborn_ravg_rqs);
static DEFINE_PER_CPU(struct osborn_ravg_nr, osborn_ravg_nrs);
static DEFINE_PER_CPU(struct osborn_ravg_iowait, osborn_ravg_iowaits);
static DEFINE_PER_CPU(struct osborn_exec_rq, osborn_exec_rqs);
/* Take after the owning rq locks; no path here takes a third rq lock. */
static DEFINE_RAW_SPINLOCK(osborn_exec_debits_lock);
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
	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	for_each_possible_cpu(cpu) {
		seqcount_init(&per_cpu(osborn_ravg_rqs, cpu).seq);
		raw_spin_lock_init(&per_cpu(osborn_ravg_iowaits, cpu).lock);
	}
	ravg_enabled = true;
}

/* Charge the old count up to this boundary, then enter the new count. */
static void ravg_nr_edge(struct osborn_ravg_nr *s, u64 now, unsigned int old, unsigned int nr)
{
	u64 tag;
	u32 phase;

	tag = div_u64_rem(now, OSBORN_RAVG_WINDOW, &phase);

	if (!s->started || now < s->stamp || old != s->nr) {
		*s = (struct osborn_ravg_nr) {
			.stamp = now, .tag = tag, .phase = phase,
			.nr = nr, .peak = nr, .started = true,
		};
		return;
	}

	if (tag == s->tag) {
		s->area += (u64)old * (phase - s->phase);
		s->peak = max(s->peak, nr);
	} else {
		if (tag - s->tag == 1) {
			s->prev_area = s->area + (u64)old * (OSBORN_RAVG_WINDOW - s->phase);
			s->prev_peak = s->peak;
			s->prev_valid = s->complete;
		} else {
			/* With no intervening edges the entire prior window was constant. */
			s->prev_area = (u64)old * OSBORN_RAVG_WINDOW;
			s->prev_peak = old;
			s->prev_valid = true;
		}
		s->area = (u64)old * phase;
		s->peak = phase ? max(old, nr) : nr;
		s->complete = true;
	}
	s->tag = tag;
	s->stamp = now;
	s->phase = phase;
	s->nr = nr;
}

void osborn_ravg_nr_change(struct rq *rq, unsigned int old)
{
	struct osborn_ravg_nr *s;

	if (!ravg_enabled)
		return;
	lockdep_assert_rq_held(rq);
	s = &per_cpu(osborn_ravg_nrs, cpu_of(rq));
	ravg_nr_edge(s, ktime_get_mono_fast_ns(), old, rq->nr_running);
}

static void ravg_nr_prev(const struct osborn_ravg_nr *s, u64 *avg,
			 unsigned int *peak, bool *valid)
{
	*valid = s->prev_valid;
	*peak = s->prev_valid ? s->prev_peak : 0;
	*avg = s->prev_valid ? DIV_ROUND_UP_ULL(s->prev_area * 100, OSBORN_RAVG_WINDOW) : 0;
}

/* The existing sched_nr_running trace runs synchronously under this rq lock. */
void osborn_ravg_nr_trace(int cpu, u64 *avg, unsigned int *peak, bool *valid)
{
	lockdep_assert_rq_held(cpu_rq(cpu));
	ravg_nr_prev(&per_cpu(osborn_ravg_nrs, cpu), avg, peak, valid);
}

static void ravg_iowait_adjust(struct rq *rq, bool inc)
{
	if (inc)
		atomic_inc(&rq->nr_iowait);
	else
		atomic_dec(&rq->nr_iowait);
}

/*
 * Migrated wakeups adjust the old CPU's atomic count without its rq lock.
 * Serialize all native changes with that CPU's separate accounting lane.
 */
void osborn_ravg_iowait(struct rq *rq, bool inc)
{
	struct osborn_ravg_iowait *s;
	unsigned long flags;
	int old, nr;

	if (!ravg_enabled) {
		ravg_iowait_adjust(rq, inc);
		return;
	}

	s = &per_cpu(osborn_ravg_iowaits, cpu_of(rq));
	raw_spin_lock_irqsave(&s->lock, flags);
	old = atomic_read(&rq->nr_iowait);
	ravg_iowait_adjust(rq, inc);
	nr = atomic_read(&rq->nr_iowait);
	if (old < 0 || nr < 0)
		s->counts = (struct osborn_ravg_nr) { };
	else
		ravg_nr_edge(&s->counts, ktime_get_mono_fast_ns(), old, nr);
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

void osborn_ravg_iowait_trace(int cpu, u64 *avg, unsigned int *peak, bool *valid)
{
	struct osborn_ravg_nr snapshot = { };
	struct rq *rq = cpu_rq(cpu);
	struct osborn_ravg_iowait *s;
	unsigned long flags;
	int nr;

	lockdep_assert_rq_held(rq);
	if (ravg_enabled) {
		s = &per_cpu(osborn_ravg_iowaits, cpu);
		raw_spin_lock_irqsave(&s->lock, flags);
		nr = atomic_read(&rq->nr_iowait);
		if (nr >= 0 && s->counts.started) {
			snapshot = s->counts;
			ravg_nr_edge(&snapshot, ktime_get_mono_fast_ns(), nr, nr);
		}
		raw_spin_unlock_irqrestore(&s->lock, flags);
	}
	ravg_nr_prev(&snapshot, avg, peak, valid);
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
	r->exec_move.generation = 0;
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

static void ravg_exec_task_generation(struct osborn_ravg *r, u32 generation)
{
	if (r->exec_generation == generation)
		return;
	memset(r->exec, 0, sizeof(r->exec));
	r->exec_move.generation = 0;
	r->exec_start = 0;
	r->exec_generation = generation;
}

static void ravg_exec_rq_generation(struct osborn_exec_rq *s, u32 generation)
{
	if (s->generation == generation)
		return;
	memset(s->windows, 0, sizeof(s->windows));
	s->generation = generation;
}

static unsigned int ravg_exec_slot(u64 tag)
{
	return tag % RAVG_EXEC_SLOTS;
}

static bool ravg_exec_live(u64 tag, u64 now)
{
	return tag <= now && now - tag < RAVG_EXEC_SLOTS;
}

static struct osborn_exec_window *
ravg_exec_window(struct osborn_exec_rq *s, u64 tag)
{
	struct osborn_exec_window *w = &s->windows[ravg_exec_slot(tag)];

	if (w->tag > tag)
		return NULL;
	if (w->tag != tag)
		*w = (struct osborn_exec_window) { .tag = tag };
	return w->invalid ? NULL : w;
}

static void ravg_exec_add(struct osborn_exec_rq *s, struct osborn_ravg *r,
			  unsigned int cpu, u64 tag, u32 ns)
{
	struct osborn_exec_shards *p = &r->exec[ravg_exec_slot(tag)];
	struct osborn_exec_window *w;

	if (!ns || p->tag > tag)
		return;
	if (p->tag != tag)
		*p = (struct osborn_exec_shards) { .tag = tag };
	w = ravg_exec_window(s, tag);
	if (!w || ns > OSBORN_RAVG_WINDOW - p->total || ns > RAVG_EXEC_MAX - w->ns)
		return;

	p->cpu[cpu] += ns;
	p->total += ns;
	w->ns += ns;
}

/* Pair the native rq clock sample with a shared monotonic window axis. */
void osborn_ravg_exec_clock(struct rq *rq)
{
	if (ravg_enabled && ravg_has_bursts())
		per_cpu(osborn_exec_rqs, cpu_of(rq)).clock_stamp = ktime_get_mono_fast_ns();
}

/*
 * Native delta_exec excludes wait time, IRQ time and steal time. When a
 * sample straddles a window and its exact distribution is unknown, assign
 * only the runtime guaranteed to be in each window. The ambiguous part
 * stays unassigned rather than being treated as measured history.
 */
void osborn_ravg_exec(struct rq *rq, struct task_struct *p, u64 delta_exec)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int cpu = cpu_of(rq);
	struct osborn_exec_rq *s;
	u64 now, start, span, tag, here, prev;
	u32 tail, generation;
	u8 mask;

	lockdep_assert_rq_held(rq);
	if (!ravg_has_bursts() || !r || r->retired || is_idle_task(p) ||
	    task_cpu(p) != cpu || rq->curr != p || rq->donor != p)
		return;
	guard(rcu)();
	if (!osborn_osm_exec_domain(cpu, &generation, &mask))
		return;

	ravg_exec_task_generation(r, generation);
	r->exec_move.generation = 0;
	s = &per_cpu(osborn_exec_rqs, cpu);
	now = s->clock_stamp;
	start = r->exec_cpu == cpu ? r->exec_start : 0;
	r->exec_start = now;
	r->exec_cpu = cpu;
	if (!start || now <= start)
		return;
	span = now - start;
	if (delta_exec > span)
		return;

	tag = div_u64_rem(now, OSBORN_RAVG_WINDOW, &tail);
	here = min_t(u64, span, tail);
	prev = min_t(u64, span - here, OSBORN_RAVG_WINDOW);
	ravg_exec_rq_generation(s, generation);
	if (tag && delta_exec > span - prev)
		ravg_exec_add(s, r, cpu, tag - 1, delta_exec - (span - prev));
	if (delta_exec > span - here)
		ravg_exec_add(s, r, cpu, tag, delta_exec - (span - here));
}

static void ravg_exec_read_window(struct osborn_exec_rq *s, u64 tag, u64 *ns)
{
	struct osborn_exec_window *w = &s->windows[ravg_exec_slot(tag)];

	*ns = w->tag == tag && !w->invalid ? w->ns : 0;
}

/* Owning rq locked, then debit lock. A remote writer never touches windows. */
static void ravg_exec_drain(struct osborn_exec_rq *s, u32 generation, u64 tag)
{
	int i;

	ravg_exec_rq_generation(s, generation);
	for (i = 0; i < RAVG_EXEC_SLOTS; i++) {
		struct osborn_exec_debit *d = &s->debit[i];
		struct osborn_exec_window *w = &s->windows[i];

		if (!d->ns)
			continue;
		if (d->generation == generation && d->tag > tag)
			continue;
		if (d->generation == generation && ravg_exec_live(d->tag, tag) &&
		    d->tag == w->tag && !w->invalid) {
			if (d->ns <= w->ns)
				w->ns -= d->ns;
			else
				w->invalid = true;
		}
		d->ns = 0;
	}
}

static bool ravg_exec_debit_fits(unsigned int cpu, u32 generation, u64 tag, u32 ns)
{
	struct osborn_exec_rq *s = &per_cpu(osborn_exec_rqs, cpu);
	struct osborn_exec_debit *d = &s->debit[ravg_exec_slot(tag)];

	if (!d->ns || d->generation != generation || d->tag < tag)
		return true;
	return d->tag == tag && ns <= RAVG_EXEC_MAX - d->ns;
}

static void ravg_exec_post_debit(unsigned int cpu, u32 generation, u64 tag, u32 ns)
{
	struct osborn_exec_rq *s = &per_cpu(osborn_exec_rqs, cpu);
	struct osborn_exec_debit *d = &s->debit[ravg_exec_slot(tag)];

	if (d->generation != generation || d->tag != tag) {
		d->generation = generation;
		d->tag = tag;
		d->ns = 0;
	}
	d->ns += ns;
}

/* A split-lock move cannot inspect or write any source rq's windows. */
static void ravg_exec_transfer(struct osborn_ravg *r, unsigned int from, unsigned int to,
			       u32 generation, u8 src_mask, u64 detach_tag, bool src_locked)
{
	struct osborn_exec_window *subtract[RAVG_EXEC_SLOTS] = { };
	struct osborn_exec_window *add[RAVG_EXEC_SLOTS] = { };
	struct osborn_exec_rq *s = &per_cpu(osborn_exec_rqs, from);
	struct osborn_exec_rq *d = &per_cpu(osborn_exec_rqs, to);
	unsigned int i, cpu;
	unsigned long flags;
	u64 tag;

	raw_spin_lock_irqsave(&osborn_exec_debits_lock, flags);
	tag = div_u64(ktime_get_mono_fast_ns(), OSBORN_RAVG_WINDOW);
	if (src_locked) {
		detach_tag = tag;
		ravg_exec_drain(s, generation, tag);
	} else if (!ravg_exec_live(detach_tag, tag)) {
		goto out;
	}
	ravg_exec_drain(d, generation, tag);

	/* Validate both windows before posting any debit or changing ownership. */
	for (i = 0; i < RAVG_EXEC_SLOTS; i++) {
		struct osborn_exec_shards *w = &r->exec[i];

		if (!w->total || !ravg_exec_live(w->tag, tag))
			continue;
		if (w->tag > detach_tag)
			goto out;
		for (cpu = 0; cpu < RAVG_EXEC_CPUS; cpu++) {
			if (!w->cpu[cpu])
				continue;
			if (!(src_mask & BIT(cpu)) ||
			    ((!src_locked || cpu != from) &&
			     !ravg_exec_debit_fits(cpu, generation, w->tag, w->cpu[cpu])))
				goto out;
		}
		add[i] = ravg_exec_window(d, w->tag);
		if (!add[i] || w->total > RAVG_EXEC_MAX - add[i]->ns)
			goto out;
		if (src_locked && w->cpu[from]) {
			subtract[i] = ravg_exec_window(s, w->tag);
			if (!subtract[i] || w->cpu[from] > subtract[i]->ns)
				goto out;
		}
	}
	for (i = 0; i < RAVG_EXEC_SLOTS; i++) {
		struct osborn_exec_shards *w = &r->exec[i];

		if (!add[i])
			continue;
		if (subtract[i])
			subtract[i]->ns -= w->cpu[from];
		for (cpu = 0; cpu < RAVG_EXEC_CPUS; cpu++) {
			if ((!src_locked || cpu != from) && w->cpu[cpu])
				ravg_exec_post_debit(cpu, generation, w->tag, w->cpu[cpu]);
		}
		add[i]->ns += w->total;
		memset(w->cpu, 0, sizeof(w->cpu));
		w->cpu[to] = w->total;
	}
out:
	raw_spin_unlock_irqrestore(&osborn_exec_debits_lock, flags);
}

/* Use actual class membership, not just the generic task queue flag. */
static bool ravg_exec_admitted(struct task_struct *p, struct osborn_ravg *r)
{
	if (!r->queued)
		return false;
	if (p->sched_class == &fair_sched_class)
		return p->se.on_rq && !p->se.sched_delayed;
	if (p->sched_class == &rt_sched_class)
		return p->rt.on_rq;
	if (p->sched_class == &dl_sched_class)
		return !RB_EMPTY_NODE(&p->dl.rb_node) && !p->dl.dl_throttled;
	return false;
}

static bool ravg_exec_source(struct rq *rq, struct task_struct *p,
			     struct osborn_ravg *r)
{
	return ravg_has_bursts() && r && !r->retired && ravg_exec_admitted(p, r) &&
	       task_rq(p) == rq && task_on_rq_queued(p) && !task_on_cpu(rq, p) &&
	       rq->curr != p && rq->donor != p && !p->se.sched_delayed &&
	       READ_ONCE(p->__state) == TASK_RUNNING && !is_migration_disabled(p) &&
	       !(READ_ONCE(p->flags) & PF_EXITING);
}

/* Caller holds RCU through the transfer or until its staged tag is saved. */
static bool ravg_exec_domain_pair(unsigned int from, unsigned int to,
				  struct osborn_ravg *r, u32 *generation, u8 *src_mask)
{
	u32 other;
	u8 dst_mask;

	return from < RAVG_EXEC_CPUS && to < RAVG_EXEC_CPUS && from != to &&
	       cpu_active(from) && cpu_active(to) &&
	       osborn_osm_exec_domain(from, generation, src_mask) &&
	       osborn_osm_exec_domain(to, &other, &dst_mask) &&
	       *generation == other && r->exec_generation == *generation &&
	       !(*src_mask & dst_mask);
}

void osborn_ravg_migrate_exec(struct rq *src, struct rq *dst, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int from = cpu_of(src), to = cpu_of(dst);
	u32 generation;
	u8 src_mask;

	lockdep_assert_rq_held(src);
	lockdep_assert_rq_held(dst);
	if (!ravg_exec_source(src, p, r))
		return;
	/* Removal waits for the entire old-generation transfer to leave. */
	guard(rcu)();
	if (!ravg_exec_domain_pair(from, to, r, &generation, &src_mask))
		return;

	ravg_exec_transfer(r, from, to, generation, src_mask, 0, true);
}

static bool ravg_exec_has_live(struct osborn_ravg *r, u64 tag)
{
	int i;

	for (i = 0; i < RAVG_EXEC_SLOTS; i++)
		if (r->exec[i].total && ravg_exec_live(r->exec[i].tag, tag))
			return true;
	return false;
}

/*
 * fair balance and generic queued migration serialize TASK_ON_RQ_MIGRATING.
 * Stage only a token under the source lock, never debit before acceptance.
 */
void osborn_ravg_stage_migrate(struct rq *src, unsigned int to, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int from = cpu_of(src);
	u32 generation;
	u8 src_mask;
	u64 tag;

	lockdep_assert_rq_held(src);
	if (r)
		r->exec_move.generation = 0;
	if (!ravg_exec_source(src, p, r))
		return;
	guard(rcu)();
	if (!ravg_exec_domain_pair(from, to, r, &generation, &src_mask))
		return;

	tag = div_u64(ktime_get_mono_fast_ns(), OSBORN_RAVG_WINDOW);
	if (!ravg_exec_has_live(r, tag))
		return;
	r->exec_move = (struct osborn_exec_move) {
		.tag = tag, .generation = generation, .from = from, .to = to,
	};
}

void osborn_ravg_finish_migrate(struct rq *rq, struct task_struct *p, bool migrating)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int to = cpu_of(rq);
	struct osborn_exec_move move;
	u32 generation;
	u8 src_mask;

	lockdep_assert_rq_held(rq);
	if (!r || !r->exec_move.generation)
		return;
	move = r->exec_move;
	r->exec_move.generation = 0;
	if (!migrating || !task_on_rq_migrating(p) || task_rq(p) != rq ||
	    move.to != to || r->retired || !ravg_exec_admitted(p, r) ||
	    READ_ONCE(p->__state) != TASK_RUNNING || is_migration_disabled(p) ||
	    (READ_ONCE(p->flags) & PF_EXITING))
		return;

	guard(rcu)();
	if (!ravg_exec_domain_pair(move.from, to, r, &generation, &src_mask) ||
	    move.generation != generation)
		return;

	/* Source and sibling debits are drained only by their owning rq. */
	ravg_exec_transfer(r, move.from, to, generation, src_mask, move.tag, false);
}

/*
 * Only the synchronous wake reaches here, after the old CPU released
 * on_cpu and with pi_lock held throughout. An off-queue task cannot update
 * its execution history. No source rq lock or asynchronous token is needed.
 */
void osborn_ravg_wake_prepare(struct rq *rq, struct task_struct *p, unsigned int from,
			     struct osborn_ravg_wake *move)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int to = cpu_of(rq);
	u32 generation;
	u8 src_mask;
	u64 tag;

	lockdep_assert_rq_held(rq);
	lockdep_assert_held(&p->pi_lock);
	if (!ravg_has_bursts() || !r || r->retired || !r->sleeping || r->queued ||
	    READ_ONCE(p->on_rq) || READ_ONCE(p->on_cpu) || p->se.sched_delayed ||
	    READ_ONCE(p->__state) != TASK_WAKING || task_rq(p) != rq ||
	    is_migration_disabled(p) || (READ_ONCE(p->flags) & PF_EXITING) ||
	    !cpumask_test_cpu(to, p->cpus_ptr))
		return;
	guard(rcu)();
	if (!ravg_exec_domain_pair(from, to, r, &generation, &src_mask))
		return;

	tag = div_u64(ktime_get_mono_fast_ns(), OSBORN_RAVG_WINDOW);
	if (!ravg_exec_has_live(r, tag))
		return;
	*move = (struct osborn_ravg_wake) {
		.tag = tag, .generation = generation, .from = from,
	};
}

/*
 * Fill a native wakelist token before its llist node is published. The
 * receiver may run before the publisher exits, so the producer must not
 * touch it after publication. A negative source explicitly invalidates the
 * early on_cpu and vendor-queued paths without inspecting task history.
 */
void osborn_ravg_wakelist_publish(struct task_struct *p, unsigned int to, int from)
{
	struct osborn_ravg *r = p->osborn_ravg;
	u32 epoch, generation;
	u8 src_mask;
	u64 tag;

	lockdep_assert_held(&p->pi_lock);
	if (!r)
		return;
	r->remote_wake.generation = 0;
	if (from < 0 || !ravg_has_bursts() || r->retired || !r->sleeping ||
	    r->queued || READ_ONCE(p->on_rq) || READ_ONCE(p->on_cpu) ||
	    p->se.sched_delayed || READ_ONCE(p->__state) != TASK_WAKING ||
	    task_cpu(p) != to || is_migration_disabled(p) ||
	    (READ_ONCE(p->flags) & PF_EXITING))
		return;

	guard(rcu)();
	/* Pair with PM_POST's publication after device resume. */
	epoch = smp_load_acquire(&ravg_epoch);
	if (!epoch || (epoch & 1) ||
	    !ravg_exec_domain_pair(from, to, r, &generation, &src_mask))
		return;

	tag = div_u64(ktime_get_mono_fast_ns(), OSBORN_RAVG_WINDOW);
	if (!ravg_exec_has_live(r, tag))
		return;
	r->remote_wake = (struct osborn_ravg_wake) {
		.tag = tag, .generation = generation, .from = from,
		.to = to, .epoch = epoch,
	};
}

/* Owning the dequeued llist node transfers the token to this rq. */
void osborn_ravg_wakelist_take(struct rq *rq, struct task_struct *p,
			      struct osborn_ravg_wake *move)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int to = cpu_of(rq);
	struct osborn_ravg_wake saved;

	lockdep_assert_rq_held(rq);
	if (!r || !r->remote_wake.generation)
		return;

	saved = r->remote_wake;
	r->remote_wake.generation = 0;
	if (saved.to != to || task_rq(p) != rq || !cpu_active(to) ||
	    !cpumask_test_cpu(to, p->cpus_ptr) || !p->sched_remote_wakeup ||
	    READ_ONCE(p->on_rq) || READ_ONCE(p->on_cpu) || r->queued ||
	    r->retired || !r->sleeping || p->se.sched_delayed ||
	    READ_ONCE(p->__state) != TASK_WAKING)
		return;

	*move = saved;
}

void osborn_ravg_wake_finish(struct rq *rq, struct task_struct *p,
			    const struct osborn_ravg_wake *move)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int to = cpu_of(rq);
	u32 generation;
	u8 src_mask;

	if (!move->generation)
		return;
	lockdep_assert_rq_held(rq);
	if (!move->epoch)
		lockdep_assert_held(&p->pi_lock);
	if (!r || r->retired || !task_on_rq_queued(p) || !ravg_exec_admitted(p, r) ||
	    READ_ONCE(p->__state) != TASK_WAKING || task_rq(p) != rq ||
	    is_migration_disabled(p) || (READ_ONCE(p->flags) & PF_EXITING) ||
	    !cpumask_test_cpu(to, p->cpus_ptr))
		return;

	guard(rcu)();
	if (move->epoch) {
		u32 epoch;

		/* Pair with PM_POST before reusing an asynchronous history tag. */
		epoch = smp_load_acquire(&ravg_epoch);
		if (move->to != to || move->epoch != epoch)
			return;
	}
	if (!ravg_exec_domain_pair(move->from, to, r, &generation, &src_mask) ||
	    move->generation != generation)
		return;
	ravg_exec_transfer(r, move->from, to, generation, src_mask, move->tag, false);
}

/* Called only for the already-enabled Osborn queue trace. */
void osborn_ravg_trace_exec(struct rq *rq, struct task_struct *p)
{
	struct osborn_ravg *r = p->osborn_ravg;
	unsigned int cpu = cpu_of(rq);
	struct osborn_exec_rq *s;
	unsigned long flags;
	u64 tag, curr = 0, prev = 0;
	u32 generation;
	u8 mask;

	lockdep_assert_rq_held(rq);
	if (!r)
		return;
	guard(rcu)();
	if (ravg_has_bursts() && osborn_osm_exec_domain(cpu, &generation, &mask)) {
		s = &per_cpu(osborn_exec_rqs, cpu);
		raw_spin_lock_irqsave(&osborn_exec_debits_lock, flags);
		tag = div_u64(ktime_get_mono_fast_ns(), OSBORN_RAVG_WINDOW);
		ravg_exec_drain(s, generation, tag);
		ravg_exec_read_window(s, tag, &curr);
		if (tag)
			ravg_exec_read_window(s, tag - 1, &prev);
		raw_spin_unlock_irqrestore(&osborn_exec_debits_lock, flags);
	}
	WRITE_ONCE(r->trace_exec_curr, curr);
	WRITE_ONCE(r->trace_exec_prev, prev);
}

void osborn_ravg_exec_trace_read(struct task_struct *p, u64 *curr, u64 *prev)
{
	const struct osborn_ravg *r = p->osborn_ravg;

	*curr = r ? READ_ONCE(r->trace_exec_curr) : 0;
	*prev = r ? READ_ONCE(r->trace_exec_prev) : 0;
}

static void ravg_exec_start(struct rq *rq, struct task_struct *next)
{
	struct osborn_ravg *r = next->osborn_ravg;
	unsigned int cpu = cpu_of(rq);
	u32 generation;
	u8 mask;

	if (!ravg_has_bursts() || !r || r->retired || task_cpu(next) != cpu)
		return;
	guard(rcu)();
	if (!osborn_osm_exec_domain(cpu, &generation, &mask))
		return;
	ravg_exec_task_generation(r, generation);
	r->exec_move.generation = 0;
	r->exec_start = per_cpu(osborn_exec_rqs, cpu).clock_stamp;
	r->exec_cpu = cpu;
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
	if (prev != next)
		ravg_exec_start(rq, next);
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
