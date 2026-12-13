// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */

#include <linux/gpio/consumer.h>
#include <linux/mfd/msm-cdc-pinctrl.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>

struct msm_cdc_pinctrl_info {
	struct pinctrl *pinctrl;
	struct pinctrl_state *pinctrl_active;
	struct pinctrl_state *pinctrl_sleep;
	struct gpio_desc *gpio;
	bool state;
};

enum msm_cdc_operation {
	CDC_GET_GPIO,
	CDC_GET_STATE,
	CDC_SELECT_SLEEP,
	CDC_SELECT_ACTIVE,
};

static struct platform_driver msm_cdc_pinctrl_driver;

/* Serialize state changes with probe and removal, including devres cleanup. */
static int msm_cdc_pinctrl_access(struct device_node *np, enum msm_cdc_operation op)
{
	struct msm_cdc_pinctrl_info *data;
	struct platform_device *pdev;
	struct pinctrl_state *state;
	int ret = -ENODEV;

	if (!np || !of_device_is_compatible(np, "qcom,msm-cdc-pinctrl"))
		return -EINVAL;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;

	device_lock(&pdev->dev);
	if (pdev->dev.driver != &msm_cdc_pinctrl_driver.driver)
		goto out;
	data = platform_get_drvdata(pdev);
	if (!data)
		goto out;

	switch (op) {
	case CDC_GET_GPIO:
		/* Preserve the physical reset line level, even for active-low GPIOs. */
		ret = data->gpio ? gpiod_get_raw_value_cansleep(data->gpio) : -EINVAL;
		break;
	case CDC_GET_STATE:
		ret = data->state;
		break;
	case CDC_SELECT_SLEEP:
	case CDC_SELECT_ACTIVE:
		state = op == CDC_SELECT_ACTIVE ? data->pinctrl_active : data->pinctrl_sleep;
		ret = pinctrl_select_state(data->pinctrl, state);
		if (!ret)
			data->state = op == CDC_SELECT_ACTIVE;
		break;
	}
out:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

int msm_cdc_get_gpio_state(struct device_node *np)
{
	return msm_cdc_pinctrl_access(np, CDC_GET_GPIO);
}
EXPORT_SYMBOL(msm_cdc_get_gpio_state);

int msm_cdc_pinctrl_select_sleep_state(struct device_node *np)
{
	return msm_cdc_pinctrl_access(np, CDC_SELECT_SLEEP);
}
EXPORT_SYMBOL(msm_cdc_pinctrl_select_sleep_state);

int msm_cdc_pinctrl_select_active_state(struct device_node *np)
{
	return msm_cdc_pinctrl_access(np, CDC_SELECT_ACTIVE);
}
EXPORT_SYMBOL(msm_cdc_pinctrl_select_active_state);

bool msm_cdc_pinctrl_get_state(struct device_node *np)
{
	return msm_cdc_pinctrl_access(np, CDC_GET_STATE) > 0;
}
EXPORT_SYMBOL(msm_cdc_pinctrl_get_state);

static int msm_cdc_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct msm_cdc_pinctrl_info *data;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(data->pinctrl))
		return dev_err_probe(dev, PTR_ERR(data->pinctrl), "missing codec pinctrl\n");

	data->pinctrl_active = pinctrl_lookup_state(data->pinctrl, "aud_active");
	if (IS_ERR(data->pinctrl_active))
		return dev_err_probe(dev, PTR_ERR(data->pinctrl_active), "missing aud_active\n");
	data->pinctrl_sleep = pinctrl_lookup_state(data->pinctrl, "aud_sleep");
	if (IS_ERR(data->pinctrl_sleep))
		return dev_err_probe(dev, PTR_ERR(data->pinctrl_sleep), "missing aud_sleep\n");

	if (!of_property_read_bool(dev->of_node, "qcom,lpi-gpios")) {
		ret = pinctrl_select_state(data->pinctrl, data->pinctrl_sleep);
		if (ret)
			return dev_err_probe(dev, ret, "cannot select aud_sleep\n");
	}

	data->gpio = devm_gpiod_get_optional(dev, "qcom,cdc-rst-n", GPIOD_ASIS);
	if (IS_ERR(data->gpio))
		return dev_err_probe(dev, PTR_ERR(data->gpio), "cannot get codec reset GPIO\n");
	platform_set_drvdata(pdev, data);
	return 0;
}

static const struct of_device_id msm_cdc_pinctrl_match[] = {
	{ .compatible = "qcom,msm-cdc-pinctrl" },
	{}
};
MODULE_DEVICE_TABLE(of, msm_cdc_pinctrl_match);

static struct platform_driver msm_cdc_pinctrl_driver = {
	.driver = {
		.name = "msm-cdc-pinctrl",
		.of_match_table = msm_cdc_pinctrl_match,
	},
	.probe = msm_cdc_pinctrl_probe,
};
module_platform_driver(msm_cdc_pinctrl_driver);

MODULE_DESCRIPTION("MSM CODEC pin control platform driver");
MODULE_LICENSE("GPL v2");
