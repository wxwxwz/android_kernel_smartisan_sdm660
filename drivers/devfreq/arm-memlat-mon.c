// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2014-2016, The Linux Foundation. All rights reserved. */

#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/perf_event.h>
#include <linux/osborn_idle.h>
#include <linux/sched.h>
#include <linux/sched/isolation.h>
#include <linux/platform_device.h>

#include "governor_memlat.h"

enum ev_index {
	INST_IDX,
	L2DM_IDX,
	CYC_IDX,
	NUM_EVENTS
};

#define INST_EV		0x08
#define L2DM_EV		0x17
#define CYC_EV		0x11

struct event_data {
	struct perf_event *pevent;
	u64 prev_count;
};

struct memlat_hwmon_data {
	struct event_data events[NUM_EVENTS];
	ktime_t prev_ts;
	int error;
};

struct cpu_grp_info {
	cpumask_t cpus;
	struct memlat_hwmon hw;
	struct memlat_hwmon_data *pm_data;
	struct hlist_node hp_node;
};

static int arm_memlat_hp_state;

static unsigned long compute_freq(struct memlat_hwmon_data *hw_data, u64 cyc_cnt)
{
	ktime_t ts = ktime_get();
	s64 diff = ktime_us_delta(ts, hw_data->prev_ts);

	hw_data->prev_ts = ts;
	return div64_u64(cyc_cnt, max_t(s64, diff, 1));
}

static u64 read_event(struct event_data *event)
{
	u64 total, enabled, running;
	u64 prev = event->prev_count;

	total = perf_event_read_value(event->pevent, &enabled, &running);
	event->prev_count = total;
	return total - prev;
}

/*
 * ARM PMUv3 rejects attr.exclude_idle. Avoid the read IPI for a sleeping
 * CPU instead and keep its counter and timestamp baselines paired until
 * the next active sample. Do not reuse the last active bandwidth vote.
 */
static bool memlat_skip_cpu(int cpu)
{
#ifdef CONFIG_OSBORN_CPU_QOS
	if (osborn_track_idle && osborn_idle_depth(cpu) >= 0)
		return true;
#endif
	return cpu_is_isolated(cpu) || idle_cpu(cpu);
}

static void read_perf_counters(struct memlat_hwmon_data *data, struct dev_stats *stats)
{
	if (!data->events[CYC_IDX].pevent || memlat_skip_cpu(stats->id)) {
		stats->inst_count = 0;
		stats->mem_count = 0;
		stats->freq = 0;
		return;
	}

	stats->inst_count = read_event(&data->events[INST_IDX]);
	stats->mem_count = read_event(&data->events[L2DM_IDX]);
	stats->freq = compute_freq(data, read_event(&data->events[CYC_IDX]));
}

static unsigned long get_cnt(struct memlat_hwmon *hw)
{
	struct cpu_grp_info *grp = container_of(hw, struct cpu_grp_info, hw);
	unsigned int i;

	/* No CPUHP event can release a counter while it is being read. */
	cpus_read_lock();
	for (i = 0; i < hw->num_cores; i++)
		read_perf_counters(&grp->pm_data[i], &hw->core_stats[i]);
	cpus_read_unlock();
	return 0;
}

static void delete_events(struct memlat_hwmon_data *data)
{
	int i;

	for (i = 0; i < NUM_EVENTS; i++) {
		if (data->events[i].pevent)
			perf_event_release_kernel(data->events[i].pevent);
	}
	memset(data, 0, sizeof(*data));
}

static int set_events(struct memlat_hwmon_data *data, int cpu)
{
	static const u64 events[NUM_EVENTS] = { INST_EV, L2DM_EV, CYC_EV };
	struct perf_event_attr attr = {
		.type = PERF_TYPE_RAW,
		.size = sizeof(attr),
		.pinned = 1,
		.disabled = 1,
	};
	struct perf_event *event;
	int i;

	for (i = 0; i < NUM_EVENTS; i++) {
		attr.config = events[i];
		event = perf_event_create_kernel_counter(&attr, cpu, NULL, NULL, NULL);
		if (IS_ERR(event)) {
			delete_events(data);
			return PTR_ERR(event);
		}
		data->events[i].pevent = event;
	}

	data->prev_ts = ktime_get();
	for (i = 0; i < NUM_EVENTS; i++) {
		event = data->events[i].pevent;
		perf_event_enable(event);
		if (READ_ONCE(event->state) == PERF_EVENT_STATE_ERROR) {
			delete_events(data);
			return -EBUSY;
		}
	}
	return 0;
}

static struct memlat_hwmon_data *cpu_data_for(struct cpu_grp_info *grp, unsigned int cpu)
{
	unsigned int i;

	for (i = 0; i < grp->hw.num_cores; i++)
		if (grp->hw.core_stats[i].id == cpu)
			return &grp->pm_data[i];
	return NULL;
}

static int arm_memlat_cpu_callback(unsigned int cpu, struct hlist_node *node)
{
	struct cpu_grp_info *grp = hlist_entry(node, struct cpu_grp_info, hp_node);
	struct memlat_hwmon_data *data = cpu_data_for(grp, cpu);

	if (data) {
		data->error = set_events(data, cpu);
		if (data->error)
			dev_warn_ratelimited(grp->hw.dev, "CPU%u perf init failed: %d\n",
					     cpu, data->error);
	}
	/* A missing counter must never prevent a CPU from coming online. */
	return 0;
}

static int arm_memlat_cpu_offline(unsigned int cpu, struct hlist_node *node)
{
	struct cpu_grp_info *grp = hlist_entry(node, struct cpu_grp_info, hp_node);
	struct memlat_hwmon_data *data = cpu_data_for(grp, cpu);

	if (data)
		delete_events(data);
	return 0;
}

static int start_hwmon(struct memlat_hwmon *hw)
{
	struct cpu_grp_info *grp = container_of(hw, struct cpu_grp_info, hw);
	unsigned int i;
	int ret;

	ret = cpuhp_state_add_instance(arm_memlat_hp_state, &grp->hp_node);
	if (ret)
		return ret;

	cpus_read_lock();
	for (i = 0; i < hw->num_cores; i++) {
		ret = grp->pm_data[i].error;
		if (ret)
			break;
	}
	cpus_read_unlock();
	if (ret)
		cpuhp_state_remove_instance(arm_memlat_hp_state, &grp->hp_node);
	return ret;
}

static void stop_hwmon(struct memlat_hwmon *hw)
{
	struct cpu_grp_info *grp = container_of(hw, struct cpu_grp_info, hw);
	unsigned int i;

	cpuhp_state_remove_instance(arm_memlat_hp_state, &grp->hp_node);
	for (i = 0; i < hw->num_cores; i++)
		read_perf_counters(&grp->pm_data[i], &hw->core_stats[i]);
}

static int get_mask_from_dev_handle(struct platform_device *pdev, cpumask_t *mask)
{
	struct device_node *np = pdev->dev.of_node;
	int i, count;

	count = of_count_phandle_with_args(np, "qcom,cpulist", NULL);
	if (count <= 0 || count > num_possible_cpus())
		return -EINVAL;
	for (i = 0; i < count; i++) {
		struct device_node *ref = of_parse_phandle(np, "qcom,cpulist", i);
		int cpu;

		if (!ref)
			return -EINVAL;
		cpu = of_cpu_node_to_id(ref);
		of_node_put(ref);
		if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_possible(cpu) ||
		    cpumask_test_and_set_cpu(cpu, mask))
			return -EINVAL;
	}
	return 0;
}

static void put_target_dev(void *node)
{
	of_node_put(node);
}

static int arm_memlat_mon_driver_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cpu_grp_info *grp;
	struct memlat_hwmon *hw;
	int cpu, ret, i = 0;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	grp = devm_kzalloc(dev, sizeof(*grp), GFP_KERNEL);
	if (!grp)
		return -ENOMEM;
	hw = &grp->hw;
	hw->dev = dev;
	hw->of_node = of_parse_phandle(dev->of_node, "qcom,target-dev", 0);
	if (!hw->of_node)
		return -EINVAL;
	ret = devm_add_action_or_reset(dev, put_target_dev, hw->of_node);
	if (ret)
		return ret;
	ret = get_mask_from_dev_handle(pdev, &grp->cpus);
	if (ret)
		return ret;

	hw->num_cores = cpumask_weight(&grp->cpus);
	hw->core_stats = devm_kcalloc(dev, hw->num_cores, sizeof(*hw->core_stats), GFP_KERNEL);
	grp->pm_data = devm_kcalloc(dev, hw->num_cores, sizeof(*grp->pm_data), GFP_KERNEL);
	if (!hw->core_stats || !grp->pm_data)
		return -ENOMEM;

	/* Firmware CPU lists need not be contiguous in Linux CPU order. */
	for_each_cpu(cpu, &grp->cpus)
		hw->core_stats[i++].id = cpu;
	hw->start_hwmon = start_hwmon;
	hw->stop_hwmon = stop_hwmon;
	hw->get_cnt = get_cnt;
	return register_memlat(dev, hw);
}

static const struct of_device_id match_table[] = {
	{ .compatible = "qcom,arm-memlat-mon" },
	{}
};
MODULE_DEVICE_TABLE(of, match_table);

static struct platform_driver arm_memlat_mon_driver = {
	.probe = arm_memlat_mon_driver_probe,
	.driver = {
		.name = "arm-memlat-mon",
		.of_match_table = match_table,
	},
};

static int __init arm_memlat_mon_init(void)
{
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	ret = cpuhp_setup_state_multi(CPUHP_AP_ONLINE_DYN, "devfreq/memlat:online",
				      arm_memlat_cpu_callback, arm_memlat_cpu_offline);
	if (ret < 0)
		return ret;
	arm_memlat_hp_state = ret;
	ret = platform_driver_register(&arm_memlat_mon_driver);
	if (ret)
		cpuhp_remove_multi_state(arm_memlat_hp_state);
	return ret;
}
device_initcall(arm_memlat_mon_init);

MODULE_DESCRIPTION("ARM memory latency monitor");
MODULE_LICENSE("GPL v2");
