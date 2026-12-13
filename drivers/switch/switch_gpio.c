// SPDX-License-Identifier: GPL-2.0-only
/*
 * GPIO switch driver
 * Copyright (C) 2008 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 */
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/switch.h>

struct gpio_switch_data {
	struct switch_dev sdev;
	struct mutex lock;
	const struct gpio_switch_platform_data *pdata;
};

static ssize_t switch_gpio_print_state(struct switch_dev *sdev, char *buf)
{
	struct gpio_switch_data *data = container_of(sdev, struct gpio_switch_data, sdev);
	const char *state;

	state = switch_get_state(sdev) ? data->pdata->state_on : data->pdata->state_off;
	return state ? sysfs_emit(buf, "%s\n", state) : -EINVAL;
}

static irqreturn_t gpio_irq_handler(int irq, void *arg)
{
	struct gpio_switch_data *data = arg;
	int state;

	guard(mutex)(&data->lock);
	state = gpio_get_value_cansleep(data->pdata->gpio);

	if (state >= 0)
		switch_set_state(&data->sdev, state);
	return IRQ_HANDLED;
}

static void gpio_switch_unregister(void *arg)
{
	switch_dev_unregister(arg);
}

static int gpio_switch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct gpio_switch_platform_data *pdata = dev_get_platdata(dev);
	struct gpio_switch_data *data;
	int ret, irq;

	if (!pdata || !pdata->name)
		return -EINVAL;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	ret = devm_gpio_request_one(dev, pdata->gpio, GPIOF_IN, pdata->name);
	if (ret)
		return ret;

	irq = gpio_to_irq(pdata->gpio);
	if (irq < 0)
		return irq;

	mutex_init(&data->lock);
	data->pdata = pdata;
	data->sdev.name = pdata->name;
	data->sdev.print_state = switch_gpio_print_state;
	ret = switch_dev_register(&data->sdev);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, gpio_switch_unregister, &data->sdev);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, irq, NULL, gpio_irq_handler,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING |
					IRQF_TRIGGER_FALLING,
					pdata->name, data);
	if (ret)
		return ret;

	gpio_irq_handler(irq, data);
	return 0;
}

static struct platform_driver gpio_switch_driver = {
	.probe = gpio_switch_probe,
	.driver = {
		.name = "switch-gpio",
	},
};
module_platform_driver(gpio_switch_driver);

MODULE_ALIAS("platform:switch-gpio");
MODULE_AUTHOR("Mike Lockwood <lockwood@android.com>");
MODULE_DESCRIPTION("GPIO switch driver");
MODULE_LICENSE("GPL");
