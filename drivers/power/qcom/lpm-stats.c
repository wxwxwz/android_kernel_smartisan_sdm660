// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2012-2016, The Linux Foundation. All rights reserved. */

#include <linux/cpuidle.h>
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <trace/events/power.h>

#define BUCKETS CONFIG_MSM_IDLE_STATS_BUCKET_COUNT
#define SHIFT_BITS CONFIG_MSM_IDLE_STATS_BUCKET_SHIFT

struct level_stats {
	u64 bucket[BUCKETS];
	u64 min_time[BUCKETS];
	u64 max_time[BUCKETS];
	u64 count;
	u64 total_time;
};

struct lpm_stats {
	raw_spinlock_t lock;
	u64 enter_time;
	unsigned int index;
	bool active;
	struct level_stats time_stats[CPUIDLE_STATE_MAX];
};

static struct lpm_stats __percpu *cpu_stats;
static struct lpm_stats suspend_time_stats;
static const char lpm_stats_reset[] = "reset";

static void update_level_stats(struct level_stats *stats, u64 t, u32 first)
{
	unsigned int i = DIV_ROUND_UP(fls64(div_u64(t, first)), SHIFT_BITS);

	i = min_t(unsigned int, i, BUCKETS - 1);
	if (!stats->bucket[i] || t < stats->min_time[i])
		stats->min_time[i] = t;
	stats->max_time[i] = max(stats->max_time[i], t);
	stats->bucket[i]++;
	stats->count++;
	stats->total_time += t;
}

/* The tracepoint pairs describe requests, not firmware return codes. */
static void lpm_stats_cpu_enter(struct lpm_stats *stats, unsigned int index, u64 now)
{
	guard(raw_spinlock_irqsave)(&stats->lock);
	stats->active = index < CPUIDLE_STATE_MAX;
	stats->index = index;
	stats->enter_time = now;
}

static void lpm_stats_cpu_exit(struct lpm_stats *stats, u64 now, u32 first)
{
	guard(raw_spinlock_irqsave)(&stats->lock);
	if (stats->active && now >= stats->enter_time)
		update_level_stats(&stats->time_stats[stats->index],
				   now - stats->enter_time, first);
	stats->active = false;
}

static void lpm_stats_cpu_idle(void *unused, unsigned int state, unsigned int cpu)
{
	struct lpm_stats *stats;
	u64 now = ktime_get_mono_fast_ns();

	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return;
	stats = per_cpu_ptr(cpu_stats, cpu);
	if (state == PWR_EVENT_EXIT)
		lpm_stats_cpu_exit(stats, now, CONFIG_MSM_IDLE_STATS_FIRST_BUCKET);
	else
		lpm_stats_cpu_enter(stats, state, now);
}

static void lpm_stats_suspend(void *unused, const char *action, int val, bool start)
{
	u64 now;

	if (strcmp(action, "machine_suspend"))
		return;
	now = ktime_get_boot_fast_ns();
	if (start)
		lpm_stats_cpu_enter(&suspend_time_stats, 0, now);
	else
		lpm_stats_cpu_exit(&suspend_time_stats, now, CONFIG_MSM_SUSPEND_STATS_FIRST_BUCKET);
}

static void level_stats_print(struct seq_file *m, struct lpm_stats *stats, int cpu,
			      unsigned int index, u64 first)
{
	struct level_stats snap;
	unsigned int i;

	scoped_guard(raw_spinlock_irqsave, &stats->lock)
		snap = stats->time_stats[index];
	if (cpu < 0)
		seq_puts(m, "[suspend]\n");
	else if (snap.count)
		seq_printf(m, "[cpu%d] state%u\n", cpu, index);
	else
		return;
	seq_printf(m, "  count: %llu total time (ns): %llu\n", snap.count, snap.total_time);
	for (i = 0; i < BUCKETS; i++) {
		seq_printf(m, "\t%s%llu: %llu (%llu-%llu)\n", i == BUCKETS - 1 ? ">=" : "<",
			   first, snap.bucket[i], snap.min_time[i], snap.max_time[i]);
		if (i < BUCKETS - 2)
			first <<= SHIFT_BITS;
	}
}

static int lpm_stats_file_show(struct seq_file *m, void *v)
{
	unsigned int cpu, i;

	for_each_possible_cpu(cpu)
		for (i = 0; i < CPUIDLE_STATE_MAX; i++)
			level_stats_print(m, per_cpu_ptr(cpu_stats, cpu), cpu, i,
					  CONFIG_MSM_IDLE_STATS_FIRST_BUCKET);
	level_stats_print(m, &suspend_time_stats, -1, 0, CONFIG_MSM_SUSPEND_STATS_FIRST_BUCKET);
	return 0;
}

static void level_stats_reset(struct lpm_stats *stats)
{
	guard(raw_spinlock_irqsave)(&stats->lock);
	stats->active = false;
	memset(stats->time_stats, 0, sizeof(stats->time_stats));
}

static ssize_t lpm_stats_file_write(struct file *file, const char __user *user,
				    size_t len, loff_t *pos)
{
	char buf[sizeof(lpm_stats_reset) + 1] = {};
	unsigned int cpu;

	if (len != sizeof(lpm_stats_reset) - 1 && len != sizeof(lpm_stats_reset))
		return -EINVAL;
	if (copy_from_user(buf, user, len))
		return -EFAULT;
	if (memcmp(buf, lpm_stats_reset, sizeof(lpm_stats_reset) - 1) ||
	    (len == sizeof(lpm_stats_reset) && buf[len - 1] != '\n'))
		return -EINVAL;
	for_each_possible_cpu(cpu)
		level_stats_reset(per_cpu_ptr(cpu_stats, cpu));
	level_stats_reset(&suspend_time_stats);
	return len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(lpm_stats_file);

static int __init lpm_stats_init(void)
{
	struct dentry *dir, *file;
	unsigned int cpu;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	cpu_stats = alloc_percpu(struct lpm_stats);
	if (!cpu_stats)
		return -ENOMEM;
	for_each_possible_cpu(cpu)
		raw_spin_lock_init(&per_cpu_ptr(cpu_stats, cpu)->lock);
	raw_spin_lock_init(&suspend_time_stats.lock);
	ret = register_trace_cpu_idle(lpm_stats_cpu_idle, NULL);
	if (ret)
		goto free;
	ret = register_trace_suspend_resume(lpm_stats_suspend, NULL);
	if (ret)
		goto unregister_idle;
	dir = debugfs_create_dir("lpm_stats", NULL);
	if (IS_ERR(dir)) {
		ret = PTR_ERR(dir);
		goto unregister_suspend;
	}
	file = debugfs_create_file("stats", 0600, dir, NULL, &lpm_stats_file_fops);
	if (!IS_ERR(file))
		return 0;
	ret = PTR_ERR(file);
	debugfs_remove_recursive(dir);
unregister_suspend:
	unregister_trace_suspend_resume(lpm_stats_suspend, NULL);
unregister_idle:
	unregister_trace_cpu_idle(lpm_stats_cpu_idle, NULL);
	tracepoint_synchronize_unregister();
free:
	free_percpu(cpu_stats);
	return ret;
}
late_initcall(lpm_stats_init);
