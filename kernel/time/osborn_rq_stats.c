// SPDX-License-Identifier: GPL-2.0-only
/* Osborn run-queue ABI. Units and sampling order follow msm_rq_stats. */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/sched/stat.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include "osborn_rq_stats.h"

struct load_sample {
	u64 wall, idle, weight;
	unsigned int load;
	bool valid;
};

static DEFINE_PER_CPU(struct load_sample, samples);
static DEFINE_MUTEX(sample_lock);
static DEFINE_RAW_SPINLOCK(rq_lock);
/* Factory HZ is 100, independent of the ACK tick frequency. */
#define OSBORN_TICK_MS 10
static unsigned long poll_ticks = 1, defer_ticks = 5;
static unsigned long last_poll, last_notify;
static u64 avg_weight, start_ns;
static unsigned int avg_tenths;
static bool suspended;
static struct kobject *stats_dir;

static void notify_timer(struct work_struct *work)
{
	sysfs_notify(stats_dir, NULL, "def_timer_ms");
}
static DECLARE_WORK(notify_work, notify_timer);

/* Keep the original integer rounding without a 32-bit product overflow. */
static unsigned int weighted(unsigned int old, u64 prev, unsigned int new, u64 gap)
{
	if (!prev)
		return new;
	if (new >= old)
		return old + mul_u64_u64_div_u64(new - old, gap, prev + gap);
	return new + mul_u64_u64_div_u64(old - new, prev, prev + gap);
}

void osborn_rq_tick(void)
{
	unsigned long now, gap;
	bool notify;

	if (!smp_load_acquire(&stats_dir))
		return;

	raw_spin_lock(&rq_lock);
	now = div_u64(ktime_get_ns(), OSBORN_TICK_MS * NSEC_PER_MSEC);
	gap = now - last_poll;
	if (gap >= READ_ONCE(poll_ticks)) {
		if (!avg_tenths)
			avg_weight = 0;
		avg_tenths = weighted(avg_tenths, avg_weight, nr_running() * 10, gap);
		avg_weight += gap;
		last_poll = now;
	}
	notify = now - last_notify >= READ_ONCE(defer_ticks);
	if (notify)
		last_notify = now;
	raw_spin_unlock(&rq_lock);
	if (notify)
		schedule_work(&notify_work);
}

static ssize_t run_queue_avg_show(struct kobject *k, struct kobj_attribute *a,
				  char *buf)
{
	unsigned long flags;
	unsigned int val;

	raw_spin_lock_irqsave(&rq_lock, flags);
	val = avg_tenths;
	avg_tenths = 0;
	raw_spin_unlock_irqrestore(&rq_lock, flags);
	return sysfs_emit(buf, "%u.%u\n", val / 10, val % 10);
}

static ssize_t poll_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u\n", (unsigned int)(READ_ONCE(poll_ticks) * OSBORN_TICK_MS));
}

static ssize_t poll_store(struct kobject *k, struct kobj_attribute *a,
			  const char *buf, size_t count)
{
	unsigned int ms;

	if (kstrtouint(buf, 0, &ms))
		return -EINVAL;
	WRITE_ONCE(poll_ticks, DIV_ROUND_UP((unsigned long)ms, OSBORN_TICK_MS));
	return count;
}

static ssize_t defer_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u64 start = READ_ONCE(start_ns);

	return sysfs_emit(buf, "%u\n", (unsigned int)div_u64(ktime_get_ns() - start,
							 NSEC_PER_MSEC));
}

static ssize_t defer_store(struct kobject *k, struct kobj_attribute *a,
			   const char *buf, size_t count)
{
	unsigned int ms;

	if (kstrtouint(buf, 0, &ms))
		return -EINVAL;
	WRITE_ONCE(start_ns, ktime_get_ns());
	WRITE_ONCE(defer_ticks, DIV_ROUND_UP((unsigned long)ms, OSBORN_TICK_MS));
	return count;
}

static ssize_t hotplug_disable_show(struct kobject *k, struct kobj_attribute *a,
				    char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(suspended));
}

static void sample_load(unsigned int cpu, unsigned int freq, unsigned int max_khz)
{
	struct load_sample *s = &per_cpu(samples, cpu);
	u64 wall, idle = get_cpu_idle_time(cpu, &wall, 0);
	u64 dt = wall - s->wall, rest = idle - s->idle;
	unsigned int load;

	lockdep_assert_held(&sample_lock);
	if (s->valid && max_khz && dt && dt >= rest && wall > s->wall) {
		load = mul_u64_u64_div_u64(dt - rest, 100, dt);
		load = mult_frac(load, freq, max_khz);
		if (!s->load)
			s->weight = 0;
		s->load = weighted(s->load, s->weight, load, dt);
		s->weight += dt;
	}
	s->idle = idle;
	s->wall = wall;
	s->valid = true;
}

static int sample_start(unsigned int cpu)
{
	struct load_sample *s = &per_cpu(samples, cpu);

	mutex_lock(&sample_lock);
	*s = (struct load_sample){};
	sample_load(cpu, 0, 0);
	mutex_unlock(&sample_lock);
	return 0;
}

static int freq_change(struct notifier_block *n, unsigned long event, void *data)
{
	struct cpufreq_freqs *f = data;
	unsigned int cpu;

	if (event != CPUFREQ_POSTCHANGE)
		return NOTIFY_DONE;
	mutex_lock(&sample_lock);
	for_each_cpu(cpu, f->policy->cpus)
		sample_load(cpu, f->old, f->policy->cpuinfo.max_freq);
	mutex_unlock(&sample_lock);
	return NOTIFY_OK;
}
static struct notifier_block freq_nb = { .notifier_call = freq_change };

static ssize_t load_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	unsigned int cpu, load = 0;

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *p = cpufreq_cpu_get(cpu);
		struct load_sample *s = &per_cpu(samples, cpu);

		if (!p)
			continue;
		mutex_lock(&sample_lock);
		sample_load(cpu, READ_ONCE(p->cur), p->cpuinfo.max_freq);
		load += s->load;
		s->load = 0;
		mutex_unlock(&sample_lock);
		cpufreq_cpu_put(p);
	}
	cpus_read_unlock();
	return sysfs_emit(buf, "%u\n", load);
}

static int pm_event(struct notifier_block *n, unsigned long event, void *data)
{
	switch (event) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
		WRITE_ONCE(suspended, true);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		WRITE_ONCE(suspended, false);
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}
static struct notifier_block pm_nb = { .notifier_call = pm_event };
static struct kobj_attribute run_avg = __ATTR_RO(run_queue_avg);
static struct kobj_attribute hotplug = __ATTR_RO(hotplug_disable);
static struct kobj_attribute poll_ms = __ATTR(run_queue_poll_ms, 0600, poll_show, poll_store);
static struct kobj_attribute defer_ms = __ATTR(def_timer_ms, 0600, defer_show, defer_store);
static struct kobj_attribute normalized = __ATTR(cpu_normalized_load, 0600, load_show, NULL);
static struct attribute *attrs[] = {
	&run_avg.attr, &hotplug.attr, &poll_ms.attr, &defer_ms.attr,
	&normalized.attr, NULL,
};
static const struct attribute_group group = { .attrs = attrs };

static int __init osborn_stats_init(void)
{
	struct device *cpu;
	struct kobject *dir;
	bool freq_registered;
	int state, ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	cpu = get_cpu_device(0);
	if (!cpu)
		return -ENODEV;
	state = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "osborn/rq:online",
				  sample_start, NULL);
	if (state < 0)
		return state;
	ret = cpufreq_register_notifier(&freq_nb, CPUFREQ_TRANSITION_NOTIFIER);
	/*
	 * Fast-switch policies reject transition notifiers. Keep the tick
	 * and suspend counters available and use the policy frequency at
	 * read time for the load estimate on those systems.
	 */
	freq_registered = !ret;
	if (ret && ret != -EBUSY)
		goto remove_state;
	ret = register_pm_notifier(&pm_nb);
	if (ret)
		goto remove_freq;
	dir = kobject_create_and_add("rq-stats", &cpu->kobj);
	if (!dir) {
		ret = -ENOMEM;
		goto remove_pm;
	}
	ret = sysfs_create_group(dir, &group);
	if (ret) {
		kobject_put(dir);
		goto remove_pm;
	}
	smp_store_release(&stats_dir, dir);
	kobject_uevent(dir, KOBJ_ADD);
	return 0;

remove_pm:
	unregister_pm_notifier(&pm_nb);
remove_freq:
	if (freq_registered)
		cpufreq_unregister_notifier(&freq_nb, CPUFREQ_TRANSITION_NOTIFIER);
remove_state:
	cpuhp_remove_state(state);
	return ret;
}
late_initcall(osborn_stats_init);
