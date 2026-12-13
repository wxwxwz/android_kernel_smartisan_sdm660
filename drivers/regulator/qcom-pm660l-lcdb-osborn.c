// SPDX-License-Identifier: GPL-2.0-only
/*
 * PM660L coupled LCD boost/bias supply for Smartisan osborn.
 * Register layout and enable workaround derived from U3ProKernel
 * drivers/regulator/qpnp-lcdb-regulator.c, copyright The Linux Foundation.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/of.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define LCDB_INT_STATUS		0x10
#define LCDB_VREG_OK		BIT(0)
#define LCDB_BST_VOLTAGE	0x41
#define LCDB_MODULE_READY	0x45
#define LCDB_ENABLE		0x46
#define LCDB_MISC		0x60
#define LCDB_LDO_VOLTAGE	0x71
#define LCDB_NCP_VOLTAGE	0x81
#define LCDB_ON			BIT(7)
#define LCDB_DIS_SCP		BIT(0)
#define LCDB_VOLTAGE_MASK	GENMASK(4, 0)
#define LCDB_4600MV_SEL		6

struct osborn_lcdb {
	struct regmap *map;
	u32 base;
	u32 poll_us;
	const struct qcom_spmi_pmic *pmic;
};

/* BST, LDO and NCP each contribute soft start plus VREG_OK debounce. */
static int osborn_lcdb_read_timing(struct osborn_lcdb *lcdb)
{
	static const u8 vreg_ok_ctl[] = { 0x55, 0x75, 0x85 };
	static const u8 soft_start_ctl[] = { 0x5f, 0x7f, 0x8f };
	static const u32 soft_start_us[] = { 0, 500, 1000, 2000 };
	static const u32 dbc_us[] = { 2, 4, 16, 32 };
	unsigned int i, value;
	u32 delay = 0;
	int ret;

	for (i = 0; i < ARRAY_SIZE(vreg_ok_ctl); i++) {
		ret = regmap_read(lcdb->map, lcdb->base + vreg_ok_ctl[i], &value);
		if (ret)
			return ret;
		delay += dbc_us[value & GENMASK(1, 0)];

		ret = regmap_read(lcdb->map, lcdb->base + soft_start_ctl[i], &value);
		if (ret)
			return ret;
		value &= GENMASK(1, 0);
		delay += i ? soft_start_us[value] : (value + 1) * 200;
	}
	lcdb->poll_us = delay;
	return 0;
}

static int osborn_lcdb_enabled(struct regulator_dev *rdev)
{
	struct osborn_lcdb *lcdb = rdev_get_drvdata(rdev);
	unsigned int value;
	int ret;

	ret = regmap_read(lcdb->map, lcdb->base + LCDB_ENABLE, &value);
	return ret ? ret : !!(value & LCDB_ON);
}

static int osborn_lcdb_disable(struct regulator_dev *rdev)
{
	struct osborn_lcdb *lcdb = rdev_get_drvdata(rdev);

	return regmap_write(lcdb->map, lcdb->base + LCDB_ENABLE, 0);
}

static int osborn_lcdb_enable(struct regulator_dev *rdev)
{
	struct osborn_lcdb *lcdb = rdev_get_drvdata(rdev);
	struct regmap *map = lcdb->map;
	u32 base = lcdb->base;
	unsigned int value;
	int ret;

	/* Stock voltage: LDO/NCP 4.6V and boost 100mV above LDO. */
	ret = regmap_update_bits(map, base + LCDB_BST_VOLTAGE, LCDB_VOLTAGE_MASK, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, base + LCDB_LDO_VOLTAGE, LCDB_VOLTAGE_MASK,
				 LCDB_4600MV_SEL);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, base + LCDB_NCP_VOLTAGE, LCDB_VOLTAGE_MASK,
				 LCDB_4600MV_SEL);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, base + LCDB_MODULE_READY, LCDB_ON, LCDB_ON);
	if (ret)
		return ret;

	/* PM660L requires an enable/disable cycle before final enable. */
	ret = regmap_write(map, base + LCDB_ENABLE, LCDB_ON);
	if (ret)
		goto disable;
	ret = regmap_write(map, base + LCDB_ENABLE, 0);
	if (ret)
		goto disable;
	if (lcdb->pmic->major == 1 && lcdb->pmic->minor == 1) {
		/* Stock v1.1 workaround, with the output disabled. */
		usleep_range(10000, 10100);
		ret = regmap_update_bits(map, base + LCDB_MISC, LCDB_DIS_SCP,
					 LCDB_DIS_SCP);
		if (ret)
			goto restore_scp;
		usleep_range(1000, 1100);
		ret = regmap_update_bits(map, base + LCDB_MISC, LCDB_DIS_SCP, 0);
		if (ret)
			goto restore_scp;
		usleep_range(1000, 1100);
	}

	ret = regmap_write(map, base + LCDB_ENABLE, LCDB_ON);
	if (ret)
		goto disable;

	for (int i = 0; i < 10; i++) {
		ret = regmap_read(map, base + LCDB_INT_STATUS, &value);
		if (ret)
			goto disable;
		if (value & LCDB_VREG_OK)
			return 0;
		if (i != 9)
			usleep_range(lcdb->poll_us, lcdb->poll_us + 100);
	}
	ret = -ETIMEDOUT;
	goto disable;

restore_scp:
	if (regmap_write_bits(map, base + LCDB_MISC, LCDB_DIS_SCP, 0))
		dev_err(&rdev->dev, "failed to restore LCDB short circuit protection\n");
disable:
	if (osborn_lcdb_disable(rdev))
		dev_err(&rdev->dev, "failed to turn off LCDB after startup error\n");
	return ret;
}

static const struct regulator_ops osborn_lcdb_ops = {
	.enable = osborn_lcdb_enable,
	.disable = osborn_lcdb_disable,
	.is_enabled = osborn_lcdb_enabled,
};

static const struct regulator_desc osborn_lcdb_desc = {
	.name = "osborn-lcd-bias",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &osborn_lcdb_ops,
	.n_voltages = 1,
	.fixed_uV = 4600000,
};

static int osborn_lcdb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { };
	struct osborn_lcdb *lcdb;
	struct regulator_dev *rdev;
	int ret;

	lcdb = devm_kzalloc(dev, sizeof(*lcdb), GFP_KERNEL);
	if (!lcdb)
		return -ENOMEM;
	lcdb->map = dev_get_regmap(dev->parent, NULL);
	if (!lcdb->map)
		return -ENODEV;
	lcdb->pmic = qcom_pmic_get(dev);
	if (IS_ERR(lcdb->pmic))
		return PTR_ERR(lcdb->pmic);
	if (lcdb->pmic->subtype != PM660L_SUBTYPE)
		return -ENODEV;
	ret = device_property_read_u32(dev, "reg", &lcdb->base);
	if (ret)
		return ret;

	ret = osborn_lcdb_read_timing(lcdb);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read LCDB timing\n");

	config.dev = dev;
	config.of_node = dev->of_node;
	config.driver_data = lcdb;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node,
						     &osborn_lcdb_desc);
	if (!config.init_data)
		return -EINVAL;
	rdev = devm_regulator_register(dev, &osborn_lcdb_desc, &config);
	return PTR_ERR_OR_ZERO(rdev);
}

static const struct of_device_id osborn_lcdb_of_match[] = {
	{ .compatible = "smartisan,osborn-pm660l-lcdb" },
	{ }
};
MODULE_DEVICE_TABLE(of, osborn_lcdb_of_match);

static struct platform_driver osborn_lcdb_driver = {
	.probe = osborn_lcdb_probe,
	.driver = {
		.name = "osborn-lcdb",
		.of_match_table = osborn_lcdb_of_match,
	},
};
module_platform_driver(osborn_lcdb_driver);

MODULE_DESCRIPTION("PM660L coupled LCD bias supply for osborn");
MODULE_LICENSE("GPL");
