// SPDX-License-Identifier: GPL-2.0-only
/*
 * Osborn CPU limits and hotplug notifications. ABI from msm_performance.c,
 * Copyright (c) 2014-2016, The Linux Foundation.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#ifdef CONFIG_SYSFS
struct perf_limits {
	unsigned int floor;
	unsigned int ceiling;
};

struct perf_policy {
	struct list_head node;
	struct cpufreq_policy *policy;
	struct freq_qos_request floor;
	struct freq_qos_request ceiling;
};

static struct perf_limits perf_votes[NR_CPUS];
static LIST_HEAD(perf_policies);
static DEFINE_MUTEX(perf_lock);
static struct kobject *perf_root;

static int perf_ceiling(unsigned int value)
{
	/* The factory interface uses UINT_MAX to withdraw a ceiling. */
	return value == UINT_MAX ? FREQ_QOS_MAX_DEFAULT_VALUE : value;
}

static int perf_parse_limits(char *text, struct perf_limits *votes, bool floor)
{
	char *pair, *sep;
	bool any = false;
	unsigned int cpu, val;

	while ((pair = strsep(&text, " \t")) != NULL) {
		if (!*pair)
			continue;
		sep = strchr(pair, ':');
		if (!sep)
			return -EINVAL;
		*sep++ = '\0';
		if (kstrtouint(pair, 10, &cpu) || cpu >= nr_cpu_ids ||
		    !cpu_present(cpu) || kstrtouint(sep, 10, &val))
			return -EINVAL;
		if (val > INT_MAX && (floor || val != UINT_MAX))
			return -ERANGE;
		if (floor)
			votes[cpu].floor = val;
		else
			votes[cpu].ceiling = val;
		any = true;
	}
	return any ? 0 : -EINVAL;
}

/* The factory policy notifier consults policy->cpu, not the largest sibling. */
static int perf_apply_limits(const struct perf_limits *votes)
{
	struct perf_policy *p;
	int ret;

	lockdep_assert_held(&perf_lock);
	list_for_each_entry(p, &perf_policies, node) {
		const struct perf_limits *limit = &votes[READ_ONCE(p->policy->cpu)];

		ret = freq_qos_update_request(&p->ceiling, perf_ceiling(limit->ceiling));
		if (ret < 0)
			return ret;
		ret = freq_qos_update_request(&p->floor, limit->floor);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int perf_policy_notify(struct notifier_block *nb,
			      unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	struct perf_policy *p;
	struct perf_limits *limit;
	int ret;

	guard(mutex)(&perf_lock);
	if (event == CPUFREQ_REMOVE_POLICY) {
		list_for_each_entry(p, &perf_policies, node) {
			if (p->policy != policy)
				continue;
			list_del(&p->node);
			freq_qos_remove_request(&p->floor);
			freq_qos_remove_request(&p->ceiling);
			kfree(p);
			break;
		}
		return NOTIFY_OK;
	}
	if (event != CPUFREQ_CREATE_POLICY)
		return NOTIFY_DONE;

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return NOTIFY_DONE;
	p->policy = policy;
	limit = &perf_votes[policy->cpu];
	ret = freq_qos_add_request(&policy->constraints, &p->ceiling,
				   FREQ_QOS_MAX, perf_ceiling(limit->ceiling));
	if (ret < 0)
		goto free_policy;
	ret = freq_qos_add_request(&policy->constraints, &p->floor,
				   FREQ_QOS_MIN, limit->floor);
	if (ret < 0) {
		freq_qos_remove_request(&p->ceiling);
		goto free_policy;
	}
	list_add_tail(&p->node, &perf_policies);
	return NOTIFY_OK;

free_policy:
	kfree(p);
	pr_warn("msm_performance: CPU%u frequency QoS failed: %d\n", policy->cpu, ret);
	return NOTIFY_DONE;
}

static struct notifier_block perf_nb = {
	.notifier_call = perf_policy_notify,
};

static ssize_t perf_limit_show(struct kobject *kobj, struct kobj_attribute *attr,
			       char *buf)
{
	bool floor = !strcmp(attr->attr.name, "cpu_min_freq");
	int cpu, len = 0;

	guard(mutex)(&perf_lock);
	for_each_present_cpu(cpu)
		len += sysfs_emit_at(buf, len, "%d:%u ", cpu,
				     floor ? perf_votes[cpu].floor : perf_votes[cpu].ceiling);
	return len + sysfs_emit_at(buf, len, "\n");
}

static ssize_t perf_limit_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	bool floor = !strcmp(attr->attr.name, "cpu_min_freq");
	char *text __free(kfree) = kstrndup(buf, count, GFP_KERNEL);
	struct perf_limits *next __free(kfree) = NULL;
	int ret;

	if (!text)
		return -ENOMEM;
	if (strlen(text) != count)
		return -EINVAL;

	guard(cpus_read_lock)();
	guard(mutex)(&perf_lock);
	next = kmemdup(perf_votes, sizeof(perf_votes), GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	ret = perf_parse_limits(strim(text), next, floor);
	if (ret)
		return ret;

	ret = perf_apply_limits(next);
	if (ret) {
		perf_apply_limits(perf_votes);
		return ret;
	}
	memcpy(perf_votes, next, sizeof(perf_votes));
	return count;
}

static struct kobj_attribute perf_min_attr =
	__ATTR(cpu_min_freq, 0644, perf_limit_show, perf_limit_store);
static struct kobj_attribute perf_max_attr =
	__ATTR(cpu_max_freq, 0644, perf_limit_show, perf_limit_store);
static struct attribute *perf_params[] = {
	&perf_min_attr.attr,
	&perf_max_attr.attr,
	NULL,
};
static const struct attribute_group perf_params_group = {
	.name = "parameters",
	.attrs = perf_params,
};

static ssize_t cpu_hotplug_show(struct kobject *kobj, struct kobj_attribute *attr,
				char *buf)
{
	return sysfs_emit(buf, "\n");
}
static struct kobj_attribute perf_hotplug_attr = __ATTR_RO(cpu_hotplug);
static struct attribute *perf_events[] = {
	&perf_hotplug_attr.attr,
	NULL,
};
static const struct attribute_group perf_events_group = {
	.name = "events",
	.attrs = perf_events,
};
static const struct attribute_group *perf_groups[] = {
	&perf_params_group, &perf_events_group, NULL,
};

static void perf_hotplug_work(struct work_struct *work)
{
	/* Wait until cpufreq has selected a new policy representative. */
	cpus_read_lock();
	mutex_lock(&perf_lock);
	perf_apply_limits(perf_votes);
	mutex_unlock(&perf_lock);
	cpus_read_unlock();
	sysfs_notify(perf_root, "events", "cpu_hotplug");
}
static DECLARE_WORK(perf_update, perf_hotplug_work);

static int perf_hotplug(unsigned int cpu)
{
	schedule_work(&perf_update);
	return 0;
}

static int __init osborn_performance_init(void)
{
	int cpu, ret;

	if (!of_machine_is_compatible("smartisan,osborn") || !module_kset)
		return 0;

	for_each_possible_cpu(cpu)
		perf_votes[cpu].ceiling = UINT_MAX;
	perf_root = kobject_create_and_add("msm_performance", &module_kset->kobj);
	if (!perf_root)
		return -ENOMEM;
	ret = sysfs_create_groups(perf_root, perf_groups);
	if (ret)
		goto put_root;
	ret = cpufreq_register_notifier(&perf_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto remove_groups;

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "soc/osborn:performance",
					perf_hotplug, perf_hotplug);
	if (ret < 0)
		pr_warn("msm_performance: hotplug registration failed: %d\n", ret);
	return 0;

remove_groups:
	sysfs_remove_groups(perf_root, perf_groups);
put_root:
	kobject_put(perf_root);
	return ret;
}
/* Register between module_kset setup and the built-in Osborn OSM driver. */
fs_initcall(osborn_performance_init);
#endif
