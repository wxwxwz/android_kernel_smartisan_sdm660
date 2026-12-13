// SPDX-License-Identifier: GPL-2.0-only
/*
 *  linux/drivers/devfreq/governor_performance.c
 *
 *  Copyright (C) 2011 Samsung Electronics
 *	MyungJoo Ham <myungjoo.ham@samsung.com>
 */

#include <linux/devfreq.h>
#include <linux/module.h>
#include <linux/of.h>
#include "governor.h"

static int devfreq_performance_func(struct devfreq *df,
				    unsigned long *freq)
{
	/*
	 * target callback should be able to get floor value as
	 * said in devfreq.h
	 */
	*freq = DEVFREQ_MAX_FREQ;
	return 0;
}

static int devfreq_performance_handler(struct devfreq *devfreq,
				unsigned int event, void *data)
{
	struct device *dev = devfreq->dev.parent;
	bool osborn = of_machine_is_compatible("smartisan,osborn");
	bool adreno = osborn && of_device_is_compatible(dev->of_node, "qcom,adreno");
	unsigned long freq;
	int ret = 0;

	if (event != DEVFREQ_GOV_START && !(osborn && event == DEVFREQ_GOV_RESUME) &&
	    !(adreno && event == DEVFREQ_GOV_SUSPEND))
		return 0;

	mutex_lock(&devfreq->lock);
	if (adreno && event != DEVFREQ_GOV_RESUME) {
		/* Only KGSL's counterpart understands this as a hint, not a rate. */
		freq = devfreq->previous_freq;
		ret = devfreq->profile->target(dev, &freq, DEVFREQ_FLAG_WAKEUP_MAXFREQ);
		if (ret || event == DEVFREQ_GOV_SUSPEND ||
		    atomic_read(&devfreq->suspend_count))
			goto out;
	}
	ret = update_devfreq(devfreq);
out:
	mutex_unlock(&devfreq->lock);
	return ret;
}

static struct devfreq_governor devfreq_performance = {
	.name = DEVFREQ_GOV_PERFORMANCE,
	.get_target_freq = devfreq_performance_func,
	.event_handler = devfreq_performance_handler,
};

static int __init devfreq_performance_init(void)
{
	return devfreq_add_governor(&devfreq_performance);
}
subsys_initcall(devfreq_performance_init);

static void __exit devfreq_performance_exit(void)
{
	int ret;

	ret = devfreq_remove_governor(&devfreq_performance);
	if (ret)
		pr_err("%s: failed remove governor %d\n", __func__, ret);

	return;
}
module_exit(devfreq_performance_exit);
MODULE_DESCRIPTION("DEVFREQ Performance governor");
MODULE_LICENSE("GPL");
