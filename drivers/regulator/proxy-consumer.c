// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2014, The Linux Foundation. All rights reserved. */

#include <linux/init.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/driver.h>
#include <linux/slab.h>

#include "internal.h"

struct proxy_consumer {
	struct list_head list;
	struct regulator *reg;
	bool enable;
	u32 min_uV;
	u32 max_uV;
	u32 current_uA;
};

static DEFINE_MUTEX(proxy_consumer_list_mutex);
static LIST_HEAD(proxy_consumer_list);
static bool proxy_consumers_removed;

/* reg_dev is the already registered regulator class device. */
struct proxy_consumer *regulator_proxy_consumer_register(struct device *reg_dev,
							  struct device_node *reg_node)
{
	struct proxy_consumer *consumer;
	struct device_node *supply;
	u32 voltage[2] = {}, load = 0;
	bool enable;
	int ret;

	if (!reg_node)
		return NULL;

	enable = of_property_read_bool(reg_node, "qcom,proxy-consumer-enable");
	if (of_property_present(reg_node, "qcom,proxy-consumer-current")) {
		ret = of_property_read_u32(reg_node, "qcom,proxy-consumer-current", &load);
		if (ret || load > INT_MAX)
			return ERR_PTR(-EINVAL);
	}

	if (of_property_present(reg_node, "qcom,proxy-consumer-voltage")) {
		ret = of_property_read_u32_array(reg_node, "qcom,proxy-consumer-voltage",
						 voltage, 2);
		if (ret || !voltage[1] || voltage[0] > voltage[1] || voltage[1] > INT_MAX)
			return ERR_PTR(-EINVAL);
	}
	if (!enable && !load && !voltage[1])
		return NULL;

	/*
	 * Stock proxy-supply references the same rail. Never fall back to
	 * a dummy regulator or create a device link from a rail to itself.
	 */
	if (reg_dev->class != &regulator_class || reg_node != reg_dev->of_node)
		return ERR_PTR(-EINVAL);
	supply = of_parse_phandle(reg_node, "proxy-supply", 0);
	if (supply != reg_node) {
		of_node_put(supply);
		return ERR_PTR(-EINVAL);
	}
	of_node_put(supply);

	guard(mutex)(&proxy_consumer_list_mutex);
	if (proxy_consumers_removed)
		return NULL;

	consumer = kzalloc(sizeof(*consumer), GFP_KERNEL);
	if (!consumer)
		return ERR_PTR(-ENOMEM);

	/* _regulator_get_common consumes this reference even on failure. */
	get_device(reg_dev);
	consumer->reg = _regulator_get_common(dev_to_rdev(reg_dev), NULL,
					      "proxy", OPTIONAL_GET);
	if (IS_ERR(consumer->reg)) {
		ret = PTR_ERR(consumer->reg);
		goto free_consumer;
	}

	consumer->enable = enable;
	consumer->min_uV = voltage[0];
	consumer->max_uV = voltage[1];
	consumer->current_uA = load;

	if (consumer->max_uV) {
		ret = regulator_set_voltage(consumer->reg, consumer->min_uV, consumer->max_uV);
		if (ret)
			goto put_regulator;
	}
	if (load) {
		ret = regulator_set_load(consumer->reg, load);
		if (ret < 0)
			goto remove_voltage;
	}
	if (enable) {
		ret = regulator_enable(consumer->reg);
		if (ret)
			goto remove_current;
	}

	list_add(&consumer->list, &proxy_consumer_list);
	return consumer;

remove_current:
	if (load)
		regulator_set_load(consumer->reg, 0);
remove_voltage:
	if (consumer->max_uV)
		regulator_set_voltage(consumer->reg, 0, INT_MAX);
put_regulator:
	regulator_put(consumer->reg);
free_consumer:
	kfree(consumer);
	return ERR_PTR(ret);
}

static int regulator_proxy_consumer_remove(struct proxy_consumer *consumer, bool final)
{
	struct regulator *reg = consumer->reg;
	int ret = 0, err;

	lockdep_assert_held(&proxy_consumer_list_mutex);
	if (!reg)
		return 0;

	if (consumer->enable) {
		ret = regulator_disable(reg);
		/* Keep a failed late disable alive to retry during unregister. */
		if (ret && reg->enable_count && !final)
			return ret;
	}
	if (consumer->current_uA) {
		err = regulator_set_load(reg, 0);
		if (err < 0 && !ret)
			ret = err;
	}
	if (consumer->max_uV) {
		err = regulator_set_voltage(reg, 0, INT_MAX);
		if (err && !ret)
			ret = err;
	}

	regulator_put(reg);
	consumer->reg = NULL;
	list_del(&consumer->list);
	return ret;
}

int regulator_proxy_consumer_unregister(struct proxy_consumer *consumer)
{
	int ret;

	if (IS_ERR_OR_NULL(consumer))
		return 0;

	guard(mutex)(&proxy_consumer_list_mutex);
	ret = regulator_proxy_consumer_remove(consumer, true);
	kfree(consumer);
	return ret;
}

static int __init regulator_proxy_consumer_remove_all(void)
{
	struct proxy_consumer *consumer, *tmp;
	int ret;

	guard(mutex)(&proxy_consumer_list_mutex);
	proxy_consumers_removed = true;
	/* Leave only the handle owned by regulator_unregister(). */
	list_for_each_entry_safe(consumer, tmp, &proxy_consumer_list, list) {
		ret = regulator_proxy_consumer_remove(consumer, false);
		if (ret)
			pr_warn("regulator: failed to release boot proxy: %d\n", ret);
	}
	return 0;
}
late_initcall_sync(regulator_proxy_consumer_remove_all);
