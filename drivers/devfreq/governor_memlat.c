// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015-2016, The Linux Foundation. All rights reserved. */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "governor.h"
#include "governor_memlat.h"

#define CREATE_TRACE_POINTS
#include "memlat_trace.h"

#define MIN_MS	10U
#define MAX_MS	500U

struct memlat_node {
	unsigned int ratio_ceil;
	bool mon_started;
	struct list_head list;
	struct memlat_hwmon *hw;
};

static LIST_HEAD(memlat_list);
static DEFINE_MUTEX(list_lock);
static struct devfreq_governor devfreq_gov_memlat;

/* No monitor-owned pointer escapes the lock into the devfreq object. */
static struct memlat_node *find_memlat_node(struct devfreq *df)
{
	struct memlat_node *node;

	lockdep_assert_held(&list_lock);
	list_for_each_entry(node, &memlat_list, list) {
		struct memlat_hwmon *hw = node->hw;

		if (hw->dev == df->dev.parent ||
		    (hw->of_node && hw->of_node == df->dev.parent->of_node))
			return node;
	}
	return NULL;
}

static ssize_t ratio_ceil_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct memlat_node *node;

	guard(mutex)(&list_lock);
	node = find_memlat_node(to_devfreq(dev));
	if (!node)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", node->ratio_ceil);
}

static ssize_t ratio_ceil_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct memlat_node *node;
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret)
		return ret;
	guard(mutex)(&list_lock);
	node = find_memlat_node(to_devfreq(dev));
	if (!node)
		return -ENODEV;
	node->ratio_ceil = clamp(val, 1U, 10000U);
	return count;
}
static DEVICE_ATTR_RW(ratio_ceil);

static ssize_t show_map(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct memlat_node *node;
	struct core_dev_map *map;
	int cnt;

	guard(mutex)(&list_lock);
	node = find_memlat_node(to_devfreq(dev));
	if (!node)
		return -ENODEV;
	cnt = sysfs_emit(buf, "Core freq (MHz)\tDevice BW\n");
	for (map = node->hw->freq_map; map->core_mhz && cnt < PAGE_SIZE - 1; map++)
		cnt += sysfs_emit_at(buf, cnt, "%15u\t%9u\n", map->core_mhz, map->target_freq);
	return cnt + sysfs_emit_at(buf, cnt, "\n");
}
static DEVICE_ATTR(freq_map, 0444, show_map, NULL);

static struct attribute *dev_attr[] = {
	&dev_attr_ratio_ceil.attr,
	&dev_attr_freq_map.attr,
	NULL,
};

static const struct attribute_group dev_attr_group = {
	.name = "mem_latency",
	.attrs = dev_attr,
};

static unsigned long core_to_dev_freq(struct memlat_node *node, unsigned long coref)
{
	struct core_dev_map *map = node->hw->freq_map;

	while (map[1].core_mhz && map->core_mhz < coref)
		map++;
	return map->target_freq;
}

static int start_monitor(struct devfreq *df)
{
	struct memlat_node *node;
	int ret;

	guard(mutex)(&list_lock);
	node = find_memlat_node(df);
	if (!node)
		return -ENODEV;
	if (node->hw->df && node->hw->df != df)
		return -EBUSY;
	if (node->mon_started)
		return 0;
	node->hw->df = df;
	ret = node->hw->start_hwmon(node->hw);
	if (ret) {
		node->hw->df = NULL;
		return ret;
	}
	node->mon_started = true;
	return 0;
}

static void stop_monitor(struct memlat_node *node)
{
	lockdep_assert_held(&list_lock);
	if (node->mon_started)
		node->hw->stop_hwmon(node->hw);
	node->mon_started = false;
	node->hw->df = NULL;
}

static void gov_stop(struct devfreq *df)
{
	struct memlat_node *node;

	if (df->governor_data != &devfreq_gov_memlat)
		return;
	sysfs_remove_group(&df->dev.kobj, &dev_attr_group);
	devfreq_monitor_stop(df);
	guard(mutex)(&df->lock);
	guard(mutex)(&list_lock);
	node = find_memlat_node(df);
	if (node && node->hw->df == df)
		stop_monitor(node);
	df->governor_data = NULL;
}

static int gov_start(struct devfreq *df)
{
	struct memlat_node *node;
	int ret;

	ret = start_monitor(df);
	if (ret)
		return ret;
	ret = sysfs_create_group(&df->dev.kobj, &dev_attr_group);
	if (ret) {
		guard(mutex)(&list_lock);
		node = find_memlat_node(df);
		if (node && node->hw->df == df)
			stop_monitor(node);
		return ret;
	}
	df->profile->polling_ms = clamp(df->profile->polling_ms, MIN_MS, MAX_MS);
	df->governor_data = &devfreq_gov_memlat;
	devfreq_monitor_start(df);
	return 0;
}

static int devfreq_memlat_get_freq(struct devfreq *df, unsigned long *freq, u32 *flag)
{
	const char *name = dev_name(df->dev.parent);
	struct dev_stats *lat_dev = NULL;
	struct memlat_node *node;
	struct memlat_hwmon *hw;
	unsigned int i;

	*freq = 0;
	guard(mutex)(&list_lock);
	node = find_memlat_node(df);
	if (!node || !node->mon_started || node->hw->df != df)
		return 0;

	hw = node->hw;
	hw->get_cnt(hw);
	for (i = 0; i < hw->num_cores; i++) {
		struct dev_stats *s = &hw->core_stats[i];
		unsigned long ratio = s->inst_count;

		if (s->mem_count)
			ratio /= s->mem_count;
		trace_memlat_dev_meas(name, s->id, s->inst_count, s->mem_count,
				      s->freq, min_t(unsigned long, ratio, UINT_MAX));
		if (ratio && ratio <= node->ratio_ceil && s->freq &&
		    (!lat_dev || s->freq > lat_dev->freq))
			lat_dev = s;
	}
	if (lat_dev) {
		*freq = core_to_dev_freq(node, lat_dev->freq);
		trace_memlat_dev_update(name, lat_dev->id, lat_dev->inst_count,
					lat_dev->mem_count, lat_dev->freq, *freq);
	}
	return 0;
}

int update_memlat(struct memlat_hwmon *hw)
{
	struct devfreq *df = NULL;
	int ret;

	/* A normal update takes df->lock before list_lock. Never wait in reverse. */
	scoped_guard(mutex, &list_lock) {
		df = hw->df;
		if (!df)
			return -ENODEV;
		if (!mutex_trylock(&df->lock))
			return -EBUSY;
	}
	ret = df->governor_data == &devfreq_gov_memlat && !df->stop_polling ?
		update_devfreq(df) : -EAGAIN;
	mutex_unlock(&df->lock);
	return ret;
}

static int devfreq_memlat_ev_handler(struct devfreq *df, unsigned int event, void *data)
{
	unsigned int sample_ms;

	switch (event) {
	case DEVFREQ_GOV_START:
		return gov_start(df);
	case DEVFREQ_GOV_STOP:
		gov_stop(df);
		break;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		sample_ms = clamp(*(unsigned int *)data, MIN_MS, MAX_MS);
		devfreq_update_interval(df, &sample_ms);
		break;
	case DEVFREQ_GOV_SUSPEND:
		devfreq_monitor_suspend(df);
		break;
	case DEVFREQ_GOV_RESUME:
		devfreq_monitor_resume(df);
		break;
	}
	return 0;
}

static struct devfreq_governor devfreq_gov_memlat = {
	.name = "mem_latency",
	.attrs = DEVFREQ_GOV_ATTR_POLLING_INTERVAL,
	.get_target_freq_flags = devfreq_memlat_get_freq,
	.event_handler = devfreq_memlat_ev_handler,
};

static struct core_dev_map *init_core_dev_map(struct device *dev, const char *prop_name)
{
	struct core_dev_map *tbl;
	int len, i;
	u32 khz;

	len = of_property_count_u32_elems(dev->of_node, prop_name);
	if (len <= 0 || len % 2)
		return ERR_PTR(-EINVAL);
	tbl = devm_kcalloc(dev, len / 2 + 1, sizeof(*tbl), GFP_KERNEL);
	if (!tbl)
		return ERR_PTR(-ENOMEM);
	for (i = 0; i < len / 2; i++) {
		if (of_property_read_u32_index(dev->of_node, prop_name, 2 * i, &khz) ||
		    of_property_read_u32_index(dev->of_node, prop_name, 2 * i + 1,
					       &tbl[i].target_freq))
			return ERR_PTR(-EINVAL);
		tbl[i].core_mhz = khz / 1000;
		if (!tbl[i].core_mhz || (i && tbl[i].core_mhz <= tbl[i - 1].core_mhz))
			return ERR_PTR(-EINVAL);
	}
	return tbl;
}

static void unregister_memlat(void *data)
{
	struct memlat_node *node = data;

	guard(mutex)(&list_lock);
	list_del(&node->list);
	stop_monitor(node);
}

int register_memlat(struct device *dev, struct memlat_hwmon *hw)
{
	struct memlat_node *node, *other;

	if ((!hw->dev && !hw->of_node) || !hw->num_cores || !hw->core_stats ||
	    !hw->start_hwmon || !hw->stop_hwmon || !hw->get_cnt)
		return -EINVAL;
	node = devm_kzalloc(dev, sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	hw->freq_map = init_core_dev_map(dev, "qcom,core-dev-table");
	if (IS_ERR(hw->freq_map))
		return PTR_ERR(hw->freq_map);
	node->ratio_ceil = 10;
	node->hw = hw;
	scoped_guard(mutex, &list_lock) {
		list_for_each_entry(other, &memlat_list, list)
			if ((hw->dev && hw->dev == other->hw->dev) ||
			    (hw->of_node && hw->of_node == other->hw->of_node))
				return -EEXIST;
		list_add_tail(&node->list, &memlat_list);
	}
	return devm_add_action_or_reset(dev, unregister_memlat, node);
}

static int __init devfreq_memlat_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	return devfreq_add_governor(&devfreq_gov_memlat);
}
subsys_initcall(devfreq_memlat_init);

MODULE_DESCRIPTION("HW monitor based dev DDR bandwidth voting driver");
MODULE_LICENSE("GPL v2");
