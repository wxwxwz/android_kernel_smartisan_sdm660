// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2014, The Linux Foundation. All rights reserved. */

#include <linux/devfreq.h>
#include <linux/interconnect.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <dt-bindings/interconnect/qcom,rpm-icc.h>

#define CREATE_TRACE_POINTS
#include "devfreq_trace.h"

#define MBYTE		(1ULL << 20)
#define MAX_PATHS	2
#define PROP_PORTS	"qcom,src-dst-ports"
#define PROP_TBL	"qcom,bw-tbl"
#define PROP_AB_PER	"qcom,ab-percent"
#define PROP_ACTIVE	"qcom,active-only"

struct dev_data {
	struct icc_path *paths[MAX_PATHS];
	unsigned int num_paths;
	u32 cur_ab;
	u32 cur_ib;
	bool valid;
	long gov_ab;
	unsigned int ab_percent;
	struct devfreq *df;
	struct devfreq_dev_profile dp;
};

static int set_bw(struct device *dev, unsigned long new_ib, unsigned long new_ab)
{
	struct dev_data *d = dev_get_drvdata(dev);
	u64 avg, peak;
	int ret, i;

	if (new_ib > U32_MAX || new_ab > U32_MAX)
		return -ERANGE;
	/* The factory divides AB in whole MiB/s and duplicates IB per path. */
	avg = Bps_to_icc((new_ab / d->num_paths) * MBYTE);
	peak = Bps_to_icc(new_ib * MBYTE);
	if (avg > U32_MAX || peak > U32_MAX)
		return -ERANGE;
	if (d->valid && d->cur_ib == peak && d->cur_ab == avg)
		return 0;

	for (i = 0; i < d->num_paths; i++) {
		ret = icc_set_bw(d->paths[i], avg, peak);
		if (ret)
			goto rollback;
	}
	d->cur_ib = peak;
	d->cur_ab = avg;
	d->valid = true;
	return 0;

rollback:
	/* Restore the previous vote on every path already processed. */
	while (--i >= 0)
		if (icc_set_bw(d->paths[i], d->cur_ab, d->cur_ib))
			d->valid = false;
	trace_devfreq_msg("devbw: interconnect vote failed");
	return ret;
}

static void find_freq(struct devfreq_dev_profile *p, unsigned long *freq, u32 flags)
{
	unsigned long atmost = p->freq_table[0];
	unsigned long atleast = p->freq_table[p->max_state - 1];
	unsigned int i;

	for (i = 0; i < p->max_state; i++) {
		unsigned long f = p->freq_table[i];

		if (f <= *freq)
			atmost = max(f, atmost);
		if (f >= *freq)
			atleast = min(f, atleast);
	}
	*freq = flags & DEVFREQ_FLAG_LEAST_UPPER_BOUND ? atmost : atleast;
}

static int devbw_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct dev_data *d = dev_get_drvdata(dev);

	find_freq(&d->dp, freq, flags);
	if (d->gov_ab < 0)
		return -EINVAL;
	return set_bw(dev, *freq, d->gov_ab ?: (*freq * d->ab_percent / 100));
}

static int devbw_get_dev_status(struct device *dev, struct devfreq_dev_status *stat)
{
	struct dev_data *d = dev_get_drvdata(dev);

	stat->private_data = &d->gov_ab;
	return 0;
}

static void devbw_put_path(void *path)
{
	icc_put(path);
}

static int devfreq_add_devbw(struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct devfreq_dev_profile *p;
	const char *gov_name;
	struct dev_data *d;
	int n, i, ret;
	u32 value;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	n = of_property_count_u32_elems(np, PROP_PORTS);
	if (n <= 0 || n % 2 || n > 2 * MAX_PATHS)
		return -EINVAL;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	dev_set_drvdata(dev, d);
	d->num_paths = n / 2;
	for (i = 0; i < d->num_paths; i++) {
		/* ICC endpoints replace the old msm_bus numeric port IDs. */
		struct icc_path *path = of_icc_get_by_index(dev, i);

		if (IS_ERR_OR_NULL(path))
			return dev_err_probe(dev, path ? PTR_ERR(path) : -ENODEV,
					     "missing interconnect path %d\n", i);
		ret = devm_add_action_or_reset(dev, devbw_put_path, path);
		if (ret)
			return ret;
		if (of_property_read_bool(np, PROP_ACTIVE))
			icc_set_tag(path, RPM_ACTIVE_TAG);
		d->paths[i] = path;
	}

	p = &d->dp;
	p->polling_ms = 50;
	p->target = devbw_target;
	p->get_dev_status = devbw_get_dev_status;
	n = of_property_count_u32_elems(np, PROP_TBL);
	if (n <= 0)
		return -EINVAL;
	p->freq_table = devm_kcalloc(dev, n, sizeof(*p->freq_table), GFP_KERNEL);
	if (!p->freq_table)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		ret = of_property_read_u32_index(np, PROP_TBL, i, &value);
		if (ret || !value || (i && value <= p->freq_table[i - 1]) ||
		    Bps_to_icc(value * MBYTE) > U32_MAX)
			return -EINVAL;
		p->freq_table[i] = value;
	}
	p->max_state = n;
	if (of_property_present(np, PROP_AB_PER)) {
		ret = of_property_read_u32(np, PROP_AB_PER, &d->ab_percent);
		if (ret || d->ab_percent > 100)
			return -EINVAL;
	}

	if (of_property_read_string(np, "governor", &gov_name))
		gov_name = "performance";
	d->df = devfreq_add_device(dev, p, gov_name, NULL);
	return PTR_ERR_OR_ZERO(d->df);
}

static int devfreq_remove_devbw(struct device *dev)
{
	struct dev_data *d = dev_get_drvdata(dev);

	return devfreq_remove_device(d->df);
}

static int devfreq_suspend_devbw(struct device *dev)
{
	struct dev_data *d = dev_get_drvdata(dev);

	return devfreq_suspend_device(d->df);
}

static int devfreq_resume_devbw(struct device *dev)
{
	struct dev_data *d = dev_get_drvdata(dev);

	return devfreq_resume_device(d->df);
}

static int devfreq_devbw_probe(struct platform_device *pdev)
{
	return devfreq_add_devbw(&pdev->dev);
}

static void devfreq_devbw_remove(struct platform_device *pdev)
{
	devfreq_remove_devbw(&pdev->dev);
}

static DEFINE_SIMPLE_DEV_PM_OPS(devbw_pm_ops, devfreq_suspend_devbw, devfreq_resume_devbw);

static const struct of_device_id match_table[] = {
	{ .compatible = "qcom,devbw" },
	{}
};
MODULE_DEVICE_TABLE(of, match_table);

static struct platform_driver devbw_driver = {
	.probe = devfreq_devbw_probe,
	.remove = devfreq_devbw_remove,
	.driver = {
		.name = "devbw",
		.of_match_table = match_table,
		.pm = pm_sleep_ptr(&devbw_pm_ops),
	},
};
module_platform_driver(devbw_driver);

MODULE_DESCRIPTION("Device DDR bandwidth voting driver MSM SoCs");
MODULE_LICENSE("GPL v2");
