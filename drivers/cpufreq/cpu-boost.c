// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2015, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define pr_fmt(fmt) "cpu-boost: " fmt

#include <linux/init.h>
#include <linux/input.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "osborn-boost.h"

static DEFINE_MUTEX(boost_lock);
static LIST_HEAD(boost_domains);
static unsigned int input_boost_ms = 40;
module_param(input_boost_ms, uint, 0644);
static unsigned int boost_freq[NR_CPUS];
static bool input_boost_enabled;
static atomic64_t last_input_time = ATOMIC64_INIT(0);

#define MIN_INPUT_INTERVAL (150 * USEC_PER_MSEC)

static int parse_boost_freq(char *text, unsigned int *freq)
{
	char *token, *sep;
	unsigned int cpu, val;
	bool found = false;

	if (!strchr(text, ':')) {
		if (kstrtouint(text, 10, &val) || val > S32_MAX)
			return -EINVAL;
		for_each_possible_cpu(cpu)
			freq[cpu] = val;
		return 0;
	}
	while ((token = strsep(&text, " \t"))) {
		if (!*token)
			continue;
		sep = strchr(token, ':');
		if (!sep)
			return -EINVAL;
		*sep++ = '\0';
		if (kstrtouint(token, 10, &cpu) || cpu >= nr_cpu_ids || !cpu_possible(cpu) ||
		    kstrtouint(sep, 10, &val) || val > S32_MAX)
			return -EINVAL;
		freq[cpu] = val;
		found = true;
	}
	return found ? 0 : -EINVAL;
}

static int set_input_boost_freq(const char *buf, const struct kernel_param *kp)
{
	unsigned int *freq __free(kfree) = NULL;
	char *text __free(kfree) = kstrdup(buf, GFP_KERNEL);
	unsigned int cpu;
	bool enabled = false;
	int ret;

	if (!text)
		return -ENOMEM;
	guard(mutex)(&boost_lock);
	freq = kmemdup(boost_freq, sizeof(boost_freq), GFP_KERNEL);
	if (!freq)
		return -ENOMEM;
	ret = parse_boost_freq(strim(text), freq);
	if (ret)
		return ret;
	for_each_possible_cpu(cpu) {
		boost_freq[cpu] = freq[cpu];
		enabled |= !!freq[cpu];
	}
	WRITE_ONCE(input_boost_enabled, enabled);
	return 0;
}

static int get_input_boost_freq(char *buf, const struct kernel_param *kp)
{
	unsigned int cpu;
	int len = 0;

	guard(mutex)(&boost_lock);
	for_each_possible_cpu(cpu)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u:%u ", cpu, boost_freq[cpu]);
	return len + scnprintf(buf + len, PAGE_SIZE - len, "\n");
}

static const struct kernel_param_ops param_ops_input_boost_freq = {
	.set = set_input_boost_freq,
	.get = get_input_boost_freq,
};
module_param_cb(input_boost_freq, &param_ops_input_boost_freq, NULL, 0644);

void osborn_boost_attach(struct osborn_boost *b, struct cpufreq_policy *policy)
{
	int ret;

	guard(mutex)(&boost_lock);
	ret = freq_qos_add_request(&policy->constraints, &b->floor, FREQ_QOS_MIN, 0);
	if (ret < 0) {
		pr_warn("input boost unavailable on CPU%u: %d\n", policy->cpu, ret);
		return;
	}
	b->policy = policy;
	list_add_tail(&b->node, &boost_domains);
}

void osborn_boost_detach(struct osborn_boost *b)
{
	guard(mutex)(&boost_lock);
	if (!b->policy)
		return;
	list_del_init(&b->node);
	freq_qos_remove_request(&b->floor);
	b->policy = NULL;
}

static void boost_update(bool on)
{
	struct osborn_boost *b;

	guard(mutex)(&boost_lock);
	list_for_each_entry(b, &boost_domains, node) {
		unsigned int cpu = READ_ONCE(b->policy->cpu);

		freq_qos_update_request(&b->floor, on ? boost_freq[cpu] : 0);
	}
}

static void do_input_boost_rem(struct work_struct *work)
{
	boost_update(false);
}
static DECLARE_DELAYED_WORK(input_boost_rem, do_input_boost_rem);

static void do_input_boost(struct work_struct *work)
{
	cancel_delayed_work_sync(&input_boost_rem);
	boost_update(true);
	queue_delayed_work(system_highpri_wq, &input_boost_rem,
			   msecs_to_jiffies(READ_ONCE(input_boost_ms)));
}
static DECLARE_WORK(input_boost_work, do_input_boost);

static void cpuboost_input_event(struct input_handle *handle,
				 unsigned int type, unsigned int code, int value)
{
	s64 now, last;

	if (!READ_ONCE(input_boost_enabled))
		return;
	last = atomic64_read(&last_input_time);
	now = ktime_to_us(ktime_get());
	if (now - last < MIN_INPUT_INTERVAL || work_pending(&input_boost_work))
		return;
	if (atomic64_cmpxchg(&last_input_time, last, now) == last)
		queue_work(system_highpri_wq, &input_boost_work);
}

static int cpuboost_input_connect(struct input_handler *handler,
		struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int error;

	handle = kzalloc(sizeof(struct input_handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "cpufreq";

	error = input_register_handle(handle);
	if (error)
		goto err2;

	error = input_open_device(handle);
	if (error)
		goto err1;

	return 0;
err1:
	input_unregister_handle(handle);
err2:
	kfree(handle);
	return error;
}

static void cpuboost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id cpuboost_ids[] = {
	/* multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y) },
	},
	/* touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) },
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler cpuboost_input_handler = {
	.event          = cpuboost_input_event,
	.connect        = cpuboost_input_connect,
	.disconnect     = cpuboost_input_disconnect,
	.name           = "cpu-boost",
	.id_table       = cpuboost_ids,
};

static int __init cpu_boost_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	return input_register_handler(&cpuboost_input_handler);
}
late_initcall(cpu_boost_init);
