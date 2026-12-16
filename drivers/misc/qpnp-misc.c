// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2014, 2016-2017, The Linux Foundation. All rights reserved.
 * QPNP MISC revision lookup and clock calibration provider.
 */
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/qpnp-misc.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#define QPNP_MISC_DEV_NAME	"qcom,qpnp-misc"
#define REG_DIG_MAJOR_REV	0x01
#define REG_SUBTYPE		0x05
#define REG_PWM_SEL		0x49
#define REG_GP_DRIVER_EN	0x4c
#define PWM_SEL_MAX		0x03
#define GP_DRIVER_EN_BIT	BIT(0)
#define PMDCALIFORNIUM		0x16

struct qpnp_misc_dev {
	struct list_head list;
	struct device *dev;
	struct regmap *regmap;
	u32 base;
	unsigned int subtype;
	unsigned int dig_major_rev;
};

static const struct {
	u8 subtype;
	u8 dig_major_rev;
} irq_support_version[] = {
	{ 0x01, 0x02 },		/* PM8941 */
	{ 0x07, 0x00 },		/* PM8226 */
	{ 0x09, 0x00 },		/* PMA8084 */
	{ PMDCALIFORNIUM, 0x00 },
};

/* Keep the provider pinned until the entire regmap transaction is done. */
static DEFINE_MUTEX(qpnp_misc_dev_list_mutex);
static LIST_HEAD(qpnp_misc_dev_list);

static struct qpnp_misc_dev *qpnp_misc_find(struct device_node *node)
{
	struct qpnp_misc_dev *mdev;

	lockdep_assert_held(&qpnp_misc_dev_list_mutex);
	list_for_each_entry(mdev, &qpnp_misc_dev_list, list)
		if (mdev->dev->of_node == node)
			return mdev;

	return NULL;
}

int qpnp_misc_read_reg(struct device_node *node, u16 addr, u8 *val)
{
	struct qpnp_misc_dev *mdev;
	unsigned int tmp;
	int ret;

	if (IS_ERR_OR_NULL(node) || !val || addr > U8_MAX)
		return -EINVAL;

	guard(mutex)(&qpnp_misc_dev_list_mutex);
	mdev = qpnp_misc_find(node);
	if (!mdev)
		return -EPROBE_DEFER;

	ret = regmap_read(mdev->regmap, mdev->base + addr, &tmp);
	if (!ret)
		*val = tmp;
	return ret;
}
EXPORT_SYMBOL_GPL(qpnp_misc_read_reg);

int qpnp_misc_irqs_available(struct device *consumer_dev)
{
	struct device_node *node;
	struct qpnp_misc_dev *mdev;
	unsigned int i;

	if (IS_ERR_OR_NULL(consumer_dev))
		return -EINVAL;
	node = of_parse_phandle(consumer_dev->of_node, "qcom,misc-ref", 0);
	if (!node)
		return 0;

	guard(mutex)(&qpnp_misc_dev_list_mutex);
	mdev = qpnp_misc_find(node);
	of_node_put(node);
	if (!mdev)
		return -EPROBE_DEFER;

	for (i = 0; i < ARRAY_SIZE(irq_support_version); i++)
		if (mdev->subtype == irq_support_version[i].subtype &&
		    mdev->dig_major_rev >= irq_support_version[i].dig_major_rev)
			return 1;

	return 0;
}
EXPORT_SYMBOL_GPL(qpnp_misc_irqs_available);

static int qpnp_misc_config(struct qpnp_misc_dev *mdev)
{
	struct device_node *node = mdev->dev->of_node;
	bool enable = of_property_read_bool(node, "qcom,enable-gp-driver");
	u32 pwm_sel = 0;
	int ret;

	if (of_property_present(node, "qcom,pwm-sel")) {
		ret = of_property_read_u32(node, "qcom,pwm-sel", &pwm_sel);
		if (ret || pwm_sel > PWM_SEL_MAX)
			return -EINVAL;
	}
	if (!!pwm_sel != enable)
		dev_warn(mdev->dev, "Ignoring incomplete GP driver configuration\n");
	if (mdev->subtype != PMDCALIFORNIUM || !pwm_sel || !enable)
		return 0;

	ret = regmap_write(mdev->regmap, mdev->base + REG_PWM_SEL, pwm_sel);
	if (ret)
		return ret;
	return regmap_write(mdev->regmap, mdev->base + REG_GP_DRIVER_EN, GP_DRIVER_EN_BIT);
}

static int qpnp_misc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qpnp_misc_dev *mdev;
	int ret;

	mdev = devm_kzalloc(dev, sizeof(*mdev), GFP_KERNEL);
	if (!mdev)
		return -ENOMEM;
	mdev->dev = dev;
	mdev->regmap = dev_get_regmap(dev->parent, NULL);
	if (!mdev->regmap)
		return -ENXIO;

	ret = of_property_read_u32(dev->of_node, "reg", &mdev->base);
	if (ret || !mdev->base || mdev->base > U16_MAX - U8_MAX)
		return -EINVAL;

	ret = regmap_read(mdev->regmap, mdev->base + REG_SUBTYPE, &mdev->subtype);
	if (ret)
		return ret;
	ret = regmap_read(mdev->regmap, mdev->base + REG_DIG_MAJOR_REV, &mdev->dig_major_rev);
	if (ret)
		return ret;
	ret = qpnp_misc_config(mdev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, mdev);
	guard(mutex)(&qpnp_misc_dev_list_mutex);
	list_add_tail(&mdev->list, &qpnp_misc_dev_list);
	return 0;
}

static void qpnp_misc_remove(struct platform_device *pdev)
{
	struct qpnp_misc_dev *mdev = platform_get_drvdata(pdev);

	guard(mutex)(&qpnp_misc_dev_list_mutex);
	list_del(&mdev->list);
}

static const struct of_device_id qpnp_misc_match_table[] = {
	{ .compatible = QPNP_MISC_DEV_NAME },
	{}
};
MODULE_DEVICE_TABLE(of, qpnp_misc_match_table);

static struct platform_driver qpnp_misc_driver = {
	.probe = qpnp_misc_probe,
	.remove = qpnp_misc_remove,
	.driver = {
		.name = QPNP_MISC_DEV_NAME,
		.of_match_table = qpnp_misc_match_table,
	},
};

static int __init qpnp_misc_init(void)
{
	return platform_driver_register(&qpnp_misc_driver);
}
subsys_initcall(qpnp_misc_init);

static void __exit qpnp_misc_exit(void)
{
	platform_driver_unregister(&qpnp_misc_driver);
}
module_exit(qpnp_misc_exit);

MODULE_DESCRIPTION("QPNP MISC calibration and interrupt availability");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" QPNP_MISC_DEV_NAME);
