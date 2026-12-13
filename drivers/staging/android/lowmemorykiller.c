/* drivers/misc/lowmemorykiller.c
 *
 * The lowmemorykiller driver lets user-space specify a set of memory thresholds
 * where processes with a range of oom_score_adj values will get killed. Specify
 * the minimum oom_score_adj values in
 * /sys/module/lowmemorykiller/parameters/adj and the number of free pages in
 * /sys/module/lowmemorykiller/parameters/minfree. Both files take a comma
 * separated list of numbers in ascending order.
 *
 * For example, write "0,8" to /sys/module/lowmemorykiller/parameters/adj and
 * "1024,4096" to /sys/module/lowmemorykiller/parameters/minfree to kill
 * processes with a oom_score_adj value of 8 or higher when the free memory
 * drops below 4096 pages and kill processes with a oom_score_adj value of 0 or
 * higher when the free memory drops below 1024 pages.
 *
 * The driver considers memory used for caches to be free, but if a large
 * percentage of the cached memory is locked this can be very inaccurate
 * and processes may not get killed until the normal oom killer is triggered.
 *
 * Copyright (C) 2007-2008 Google, Inc.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/lowmemorykiller.h>
#include <linux/moduleparam.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/sched/signal.h>
#include <linux/sched/mm.h>
#include <linux/shrinker.h>
#include <linux/mutex.h>
#include <linux/swap.h>
#include <linux/delay.h>
#include <linux/vmpressure_notifier.h>
#include <linux/math64.h>

#define CREATE_TRACE_POINTS
#include <trace/events/almk.h>
#include "trace/lowmemorykiller.h"

#ifdef CONFIG_HIGHMEM
#define _ZONE ZONE_HIGHMEM
#else
#define _ZONE ZONE_NORMAL
#endif

static uint32_t lowmem_debug_level = 1;
static short lowmem_adj[6] = {
	0,
	1,
	6,
	12,
};
static int lowmem_adj_size = 4;
static unsigned int lowmem_minfree[6] = {
	3 * 512,	/* 6MB */
	2 * 1024,	/* 8MB */
	4 * 1024,	/* 16MB */
	16 * 1024,	/* 64MB */
};
static int lowmem_minfree_size = 4;
static int lmk_fast_run = 1;

static unsigned long lowmem_deathpending_timeout;

#define lowmem_print(level, x...)			\
	do {						\
		if (lowmem_debug_level >= (level))	\
			pr_info(x);			\
	} while (0)

static unsigned long lowmem_count(void)
{
	return global_node_page_state(NR_ACTIVE_ANON) +
		global_node_page_state(NR_ACTIVE_FILE) +
		global_node_page_state(NR_INACTIVE_ANON) +
		global_node_page_state(NR_INACTIVE_FILE);
}

static atomic_t shift_adj = ATOMIC_INIT(0);
static short adj_max_shift = 353;
module_param_named(adj_max_shift, adj_max_shift, short,
                   S_IRUGO | S_IWUSR);

/* User knob to enable/disable adaptive lmk feature */
static int enable_adaptive_lmk;
module_param_named(enable_adaptive_lmk, enable_adaptive_lmk, int,
		   S_IRUGO | S_IWUSR);

static int busy_adj;

static int get_cpu_usage(unsigned long elapsed)
{
	static u64 last_cpu;
	u64 cpu = current->utime + current->stime;
	u64 delta = cpu >= last_cpu ? cpu - last_cpu : 0;

	last_cpu = cpu;
	return min_t(u64, 100, mul_u64_u64_div_u64(delta, 100, jiffies_to_nsecs(elapsed)));
}

static long lmk_file_pages(void)
{
	long file = global_node_page_state(NR_FILE_PAGES);

	file -= global_node_page_state(NR_SHMEM);
	file -= total_swapcache_pages();
	return max(file, 0L);
}

static inline void check_run_count(void )
{//run only in kswapd, so needs no concurrent
#define CHECK_COUNT (HZ/2)
#define NR_MAX_ADJUST 2

    static int check_count = CHECK_COUNT, last_count = 0;
    static unsigned long last_jiffies = 0;
    static bool cpu_per_pending = false;

    unsigned long delta_jiffies;
    if ( unlikely(!current_is_kswapd()) ) {
        return;
    }
    delta_jiffies = jiffies - last_jiffies;
    if (unlikely(delta_jiffies > check_count)) {
        const bool last_pending = cpu_per_pending;
        int cpu_per = get_cpu_usage(delta_jiffies);
        cpu_per_pending = true;
        if (35 < cpu_per) {
            busy_adj = NR_MAX_ADJUST;
            check_count = CHECK_COUNT / 3;
        }else if(20 < cpu_per){
            busy_adj = NR_MAX_ADJUST - 1;
            check_count = CHECK_COUNT / 2;
        }else if(8 < cpu_per){
            if(last_pending){
                busy_adj = NR_MAX_ADJUST - 1;
                check_count = CHECK_COUNT;
            }else{
                busy_adj = NR_MAX_ADJUST - 2;
                if (last_count == CHECK_COUNT) {
                    check_count = 2 * CHECK_COUNT;
                }else{
                    check_count = CHECK_COUNT;
                }
            }
        }else{
            cpu_per_pending = false;
            if (last_count == 2 * CHECK_COUNT) {
                check_count = 3 * CHECK_COUNT;
            }else{
                check_count = 2 * CHECK_COUNT;
            }
        }
        if (busy_adj) {
            lowmem_print(1, "self cpu load:%d, kill more:%d, check duration:%d\n"
                    , cpu_per, busy_adj, (int)(delta_jiffies));
        }
        last_jiffies = jiffies;
        last_count   = check_count;
    }
}
/*
 * This parameter controls the behaviour of LMK when vmpressure is in
 * the range of 90-94. Adaptive lmk triggers based on number of file
 * pages wrt vmpressure_file_min, when vmpressure is in the range of
 * 90-94. Usually this is a pseudo minfree value, higher than the
 * highest configured value in minfree array.
 */
static int vmpressure_file_min;
module_param_named(vmpressure_file_min, vmpressure_file_min, int,
		   S_IRUGO | S_IWUSR);

enum {
	VMPRESSURE_NO_ADJUST = 0,
	VMPRESSURE_ADJUST_ENCROACH,
	VMPRESSURE_ADJUST_NORMAL,
};

static inline int adjust_minadj(void )
{
	int ret = VMPRESSURE_NO_ADJUST;
    const int shift = atomic_read(&shift_adj);

    check_run_count();

	if (shift || busy_adj) {
        ret = busy_adj > shift ? busy_adj : shift;
        --busy_adj;
        if (0 > busy_adj)
            busy_adj = 0;
        atomic_set(&shift_adj, 0);
	}

	return ret;
}

static int lmk_vmpressure_notifier(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	long other_free, other_file;
	unsigned long pressure = action;
	int array_size = ARRAY_SIZE(lowmem_adj);

	if (!enable_adaptive_lmk)
		return 0;

	if (pressure >= 95) {
		other_file = lmk_file_pages();
		other_free = global_zone_page_state(NR_FREE_PAGES);

		atomic_set(&shift_adj, 1);
		trace_almk_vmpressure(pressure, other_free, other_file);
	} else if (pressure >= 90) {
		if (lowmem_adj_size < array_size)
			array_size = lowmem_adj_size;
		if (lowmem_minfree_size < array_size)
			array_size = lowmem_minfree_size;

		other_file = lmk_file_pages();

		other_free = global_zone_page_state(NR_FREE_PAGES);

		if (array_size > 0 && (other_free < lowmem_minfree[array_size - 1]) &&
		    (other_file < vmpressure_file_min)) {
			atomic_set(&shift_adj, 1);
			trace_almk_vmpressure(pressure, other_free, other_file);
		}
	} else if (atomic_read(&shift_adj)) {
		other_file = lmk_file_pages();
		other_free = global_zone_page_state(NR_FREE_PAGES);

		/*
		 * shift_adj would have been set by a previous invocation
		 * of notifier, which is not followed by a lowmem_shrink yet.
		 * Since vmpressure has improved, reset shift_adj to avoid
		 * false adaptive LMK trigger.
		 */
		trace_almk_vmpressure(pressure, other_free, other_file);
		atomic_set(&shift_adj, 0);
	}

	return 0;
}

static struct notifier_block lmk_vmpr_nb = {
	.notifier_call = lmk_vmpressure_notifier,
};

static DEFINE_MUTEX(scan_mutex);
static struct pid *pending_pid;
static bool lmk_ready;
static int lowmem_cost = DEFAULT_SEEKS * 16;

static int set_cost(const char *val, const struct kernel_param *kp)
{
	int cost, ret = kstrtoint(val, 0, &cost);

	if (ret || cost < 1)
		return -EINVAL;
	WRITE_ONCE(lowmem_cost, cost);
	return 0;
}

static const struct kernel_param_ops cost_ops = {
	.set = set_cost,
	.get = param_get_int,
};
module_param_cb(cost, &cost_ops, &lowmem_cost, 0644);

static void tune_lmk_param(long *free, long *file, gfp_t mask)
{
	struct zonelist *list = node_zonelist(numa_node_id(), mask);
	struct zoneref *ref = first_zones_zonelist(list, gfp_zone(mask), NULL);
	struct zone *zone, *preferred = zonelist_zone(ref);
	bool cma = gfp_migratetype(mask) == MIGRATE_MOVABLE;
	unsigned long gap;
	bool fast;
	int idx;

	if (!preferred)
		return;
	idx = zone_idx(preferred);
	gap = min(low_wmark_pages(preferred),
		  DIV_ROUND_UP(preferred->present_pages, 100UL));
	fast = current_is_kswapd() &&
		zone_watermark_ok(preferred, 0, high_wmark_pages(preferred) +
				  SWAP_CLUSTER_MAX + gap, 0, 0);
	for_each_zone_zonelist(zone, ref, list, MAX_NR_ZONES - 1) {
		unsigned long pages = zone_page_state(zone, NR_FREE_PAGES);
		unsigned long reserve = cma ? 0 : zone_page_state(zone, NR_FREE_CMA_PAGES);
		int z = zone_idx(zone);

		if (z == ZONE_MOVABLE) {
			*free -= reserve;
			continue;
		}
		if (z > idx) {
			*free -= pages;
			if (!fast || READ_ONCE(lmk_fast_run))
				*file -= zone_page_state(zone, NR_ZONE_ACTIVE_FILE) +
					 zone_page_state(zone, NR_ZONE_INACTIVE_FILE);
			continue;
		}
		if (z < idx || (zone == preferred && fast)) {
			int limit = z < idx ? idx : _ZONE;

			if (!zone_watermark_ok(zone, 0, 0, limit, 0))
				reserve = pages;
			else
				reserve += zone->lowmem_reserve[limit];
		}
		*free -= min(pages, reserve);
	}
}

static int lowmem_threshold(long free, long file, int size, int *limit)
{
	int i;

	for (i = 0; i < size; i++) {
		long threshold = READ_ONCE(lowmem_minfree[i]);

		if (free < threshold && file < threshold) {
			*limit = threshold;
			return READ_ONCE(lowmem_adj[i]);
		}
	}
	return OOM_SCORE_ADJ_MAX + 1;
}

static bool better_candidate(int adj, unsigned long rss, int best_adj,
			     unsigned long best_rss)
{
	return rss && (adj > best_adj || (adj == best_adj && rss > best_rss));
}

static unsigned long lowmem_scan(gfp_t mask)
{
	struct task_struct *tsk, *selected = NULL;
	int size, min_adj, limit = 0, shift, best_adj = OOM_SCORE_ADJ_MIN;
	unsigned long best_rss = 0, freed = 0;
	long free, file;

	if (!mutex_trylock(&scan_mutex))
		return SHRINK_STOP;
	free = global_zone_page_state(NR_FREE_PAGES);
	file = lmk_file_pages();
	tune_lmk_param(&free, &file, mask);
	size = min(READ_ONCE(lowmem_adj_size), READ_ONCE(lowmem_minfree_size));
	min_adj = lowmem_threshold(free, file, size, &limit);
	if (min_adj > OOM_SCORE_ADJ_MAX) {
		trace_almk_shrink(0, 0, free, file, 0);
		goto out;
	}
	shift = adjust_minadj();
	if (shift && size > 3)
		min_adj = min_t(int, min_adj, READ_ONCE(lowmem_adj[3]));

	rcu_read_lock();
	if (pending_pid) {
		tsk = pid_task(pending_pid, PIDTYPE_PID);
		if (time_before_eq(jiffies, lowmem_deathpending_timeout) &&
		    tsk && READ_ONCE(tsk->mm))
			goto unlock;
		put_pid(pending_pid);
		pending_pid = NULL;
	}

	for_each_process(tsk) {
		struct task_struct *p;
		unsigned long rss;
		int adj;

		if (tsk->flags & PF_KTHREAD || is_global_init(tsk))
			continue;
		if (tsk_is_oom_victim(tsk)) {
			if (time_before_eq(jiffies, lowmem_deathpending_timeout))
				goto unlock;
			continue;
		}
		p = find_lock_task_mm(tsk);
		if (!p)
			continue;
		/* A dying task may retain its mm beyond the pending timeout. */
		if (fatal_signal_pending(p)) {
			task_unlock(p);
			continue;
		}
		adj = READ_ONCE(p->signal->oom_score_adj);
		rss = get_mm_rss(p->mm);
		task_unlock(p);
		if (adj < min_adj || !better_candidate(adj, rss, best_adj, best_rss))
			continue;
		selected = p;
		best_rss = rss;
		best_adj = adj;
		lowmem_print(3, "select '%s' (%d), adj %d, size %lu, to kill\n",
			     p->comm, p->pid, adj, rss);
	}

	if (!selected) {
		trace_almk_shrink(1, shift, free, file, 0);
		goto unlock;
	}
	task_lock(selected);
	/* The OOM killer may have selected this process during the scan. */
	if (selected->mm && !tsk_is_oom_victim(selected) &&
	    !fatal_signal_pending(selected) &&
	    READ_ONCE(selected->signal->oom_score_adj) >= min_adj &&
	    !send_sig(SIGKILL, selected, 0)) {
		pending_pid = get_pid(task_pid(selected));
		lowmem_deathpending_timeout = jiffies + HZ;
		freed = best_rss;
	}
	task_unlock(selected);
	if (freed) {
		const long kb = PAGE_SIZE / 1024;

		trace_lowmemory_kill(selected, file * kb, limit * kb, free * kb);
		lowmem_print(1, "Killing '%s' (%d), adj %d, to free %lukB on behalf of '%s' (%d)\n"
			     "   cache %ldkB, limit %ldkB for oom_score_adj %d\n"
			     "   Free above reserve %ldkB, free CMA %lukB, reserve %lukB\n"
			     "   Total free %lukB, file cache %lukB, GFP mask 0x%x\n",
			     selected->comm, selected->pid, best_adj, freed * kb,
			     current->comm, current->pid, file * kb, limit * kb,
			     min_adj, free * kb,
			     global_zone_page_state(NR_FREE_CMA_PAGES) * kb,
			     totalreserve_pages * kb,
			     global_zone_page_state(NR_FREE_PAGES) * kb,
			     global_node_page_state(NR_FILE_PAGES) * kb,
			     (unsigned int)mask);
	}
	trace_almk_shrink(freed, shift, free, file, best_adj);
unlock:
	rcu_read_unlock();
	if (freed)
		msleep_interruptible(20);
out:
	mutex_unlock(&scan_mutex);
	return freed;
}

/* Keep LMK out of ordinary slab scans, including drop_caches. */
static atomic_long_t deferred = ATOMIC_LONG_INIT(0);

void android_lmk_reclaim(gfp_t mask, unsigned long scanned, unsigned long eligible)
{
	unsigned long freeable, delta, budget;

	if (!READ_ONCE(lmk_ready))
		return;
	freeable = lowmem_count();
	if (!freeable)
		return;
	if (!scanned)
		scanned = SWAP_CLUSTER_MAX;
	delta = mul_u64_u64_div_u64(4 * scanned, 1, READ_ONCE(lowmem_cost));
	delta = mul_u64_u64_div_u64(delta, freeable, eligible + 1);
	budget = delta + atomic_long_xchg(&deferred, 0);
	if (delta < freeable / 4)
		budget = min(budget, freeable / 2);
	budget = min(budget, 2 * freeable);
	while (budget >= 128 || budget >= freeable) {
		unsigned long ret = lowmem_scan(mask);

		if (ret == SHRINK_STOP)
			break;
		budget -= min(budget, 128UL);
		if (ret) {
			/* Wait for the victim to exit before another selection. */
			budget %= 128;
			break;
		}
		cond_resched();
	}
	if (budget)
		atomic_long_add(budget, &deferred);
}

static int __init lowmem_init(void)
{
	int ret = vmpressure_notifier_register(&lmk_vmpr_nb);

	if (!ret)
		WRITE_ONCE(lmk_ready, true);
	return ret;
}
device_initcall(lowmem_init);

#ifdef CONFIG_ANDROID_LOW_MEMORY_KILLER_AUTODETECT_OOM_ADJ_VALUES
static short lowmem_oom_adj_to_oom_score_adj(short oom_adj)
{
	if (oom_adj == OOM_ADJUST_MAX)
		return OOM_SCORE_ADJ_MAX;
	else
		return (oom_adj * OOM_SCORE_ADJ_MAX) / -OOM_DISABLE;
}

static void lowmem_autodetect_oom_adj_values(void)
{
	int i;
	short oom_adj;
	short oom_score_adj;
	int array_size = ARRAY_SIZE(lowmem_adj);

	if (lowmem_adj_size < array_size)
		array_size = lowmem_adj_size;

	if (array_size <= 0)
		return;

	oom_adj = lowmem_adj[array_size - 1];
	if (oom_adj > OOM_ADJUST_MAX)
		return;

	oom_score_adj = lowmem_oom_adj_to_oom_score_adj(oom_adj);
	if (oom_score_adj <= OOM_ADJUST_MAX)
		return;

	lowmem_print(1, "lowmem_shrink: convert oom_adj to oom_score_adj:\n");
	for (i = 0; i < array_size; i++) {
		oom_adj = lowmem_adj[i];
		oom_score_adj = lowmem_oom_adj_to_oom_score_adj(oom_adj);
		lowmem_adj[i] = oom_score_adj;
		lowmem_print(1, "oom_adj %d => oom_score_adj %d\n",
			     oom_adj, oom_score_adj);
	}
}

static int lowmem_adj_array_set(const char *val, const struct kernel_param *kp)
{
	int ret;

	short backup[ARRAY_SIZE(lowmem_adj)];
	int size;

	mutex_lock(&scan_mutex);
	size = lowmem_adj_size;
	memcpy(backup, lowmem_adj, sizeof(backup));
	ret = param_array_ops.set(val, kp);

	/* HACK: Autodetect oom_adj values in lowmem_adj array */
	if (!ret)
		lowmem_autodetect_oom_adj_values();
	else {
		memcpy(lowmem_adj, backup, sizeof(backup));
		lowmem_adj_size = size;
	}
	mutex_unlock(&scan_mutex);

	return ret;
}

static int lowmem_adj_array_get(char *buffer, const struct kernel_param *kp)
{
	return param_array_ops.get(buffer, kp);
}

static void lowmem_adj_array_free(void *arg)
{
	param_array_ops.free(arg);
}

static struct kernel_param_ops lowmem_adj_array_ops = {
	.set = lowmem_adj_array_set,
	.get = lowmem_adj_array_get,
	.free = lowmem_adj_array_free,
};

static const struct kparam_array __param_arr_adj = {
	.max = ARRAY_SIZE(lowmem_adj),
	.num = &lowmem_adj_size,
	.ops = &param_ops_short,
	.elemsize = sizeof(lowmem_adj[0]),
	.elem = lowmem_adj,
};
#endif

/*
 * not really modular, but the easiest way to keep compat with existing
 * bootargs behaviour is to continue using module_param here.
 */

#ifdef CONFIG_ANDROID_LOW_MEMORY_KILLER_AUTODETECT_OOM_ADJ_VALUES
module_param_cb(adj, &lowmem_adj_array_ops,
		.arr = &__param_arr_adj,
		S_IRUGO | S_IWUSR);
__MODULE_PARM_TYPE(adj, "array of short");
#else
module_param_array_named(adj, lowmem_adj, short, &lowmem_adj_size,
			 S_IRUGO | S_IWUSR);
#endif
module_param_array_named(minfree, lowmem_minfree, uint, &lowmem_minfree_size,
			 S_IRUGO | S_IWUSR);
module_param_named(debug_level, lowmem_debug_level, uint, S_IRUGO | S_IWUSR);
module_param_named(lmk_fast_run, lmk_fast_run, int, S_IRUGO | S_IWUSR);

