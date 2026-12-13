// SPDX-License-Identifier: GPL-2.0-only
/*
 * Translate the factory CPR system-supply corner votes to ACK RPM genpd
 * performance states. Never send independent raw RPM votes behind rpmpd.
 * The regulator "voltage" unit in this specific legacy ABI is RPM level.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <dt-bindings/power/qcom-rpmpd.h>

struct osborn_cx {
	struct device *dev;
	struct regulator_desc desc;
	unsigned int sel;
	bool enabled;
};

static const unsigned int cx_levels[] = {
	RPM_SMD_LEVEL_RETENTION, RPM_SMD_LEVEL_RETENTION_PLUS,
	RPM_SMD_LEVEL_MIN_SVS, RPM_SMD_LEVEL_LOW_SVS,
	RPM_SMD_LEVEL_SVS, RPM_SMD_LEVEL_SVS_PLUS,
	RPM_SMD_LEVEL_NOM, RPM_SMD_LEVEL_NOM_PLUS, RPM_SMD_LEVEL_TURBO,
};

static int osborn_cx_enable(struct regulator_dev *rdev)
{
	struct osborn_cx *cx = rdev_get_drvdata(rdev);
	int ret;

	if (cx->enabled)
		return 0;
	ret = pm_runtime_resume_and_get(cx->dev);
	if (ret < 0)
		return ret;
	ret = dev_pm_genpd_set_performance_state(cx->dev, cx_levels[cx->sel]);
	if (ret) {
		pm_runtime_put_sync(cx->dev);
		return ret;
	}
	cx->enabled = true;
	return 0;
}

static int osborn_cx_disable(struct regulator_dev *rdev)
{
	struct osborn_cx *cx = rdev_get_drvdata(rdev);
	int ret;

	if (!cx->enabled)
		return 0;
	ret = dev_pm_genpd_set_performance_state(cx->dev, 0);
	if (ret)
		return ret;
	cx->enabled = false;
	pm_runtime_put_sync(cx->dev);
	return 0;
}

static int osborn_cx_is_enabled(struct regulator_dev *rdev)
{
	struct osborn_cx *cx = rdev_get_drvdata(rdev);

	return cx->enabled;
}

static int osborn_cx_get_sel(struct regulator_dev *rdev)
{
	struct osborn_cx *cx = rdev_get_drvdata(rdev);

	return cx->sel;
}

static int osborn_cx_set_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct osborn_cx *cx = rdev_get_drvdata(rdev);
	int ret;

	if (sel >= ARRAY_SIZE(cx_levels))
		return -EINVAL;
	if (cx->enabled) {
		ret = dev_pm_genpd_set_performance_state(cx->dev, cx_levels[sel]);
		if (ret)
			return ret;
	}
	cx->sel = sel;
	return 0;
}

static const struct regulator_ops osborn_cx_ops = {
	.enable = osborn_cx_enable,
	.disable = osborn_cx_disable,
	.is_enabled = osborn_cx_is_enabled,
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.get_voltage_sel = osborn_cx_get_sel,
	.set_voltage_sel = osborn_cx_set_sel,
};

static int osborn_cx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = {};
	struct regulator_dev *rdev;
	struct osborn_cx *cx;
	int ret;

	if (!dev->pm_domain)
		return dev_err_probe(dev, -EPROBE_DEFER, "RPM CX domain not attached\n");
	cx = devm_kzalloc(dev, sizeof(*cx), GFP_KERNEL);
	if (!cx)
		return -ENOMEM;
	cx->dev = dev;
	cx->desc.name = "osborn-cx-level";
	cx->desc.owner = THIS_MODULE;
	cx->desc.type = REGULATOR_VOLTAGE;
	cx->desc.ops = &osborn_cx_ops;
	cx->desc.n_voltages = ARRAY_SIZE(cx_levels);
	cx->desc.volt_table = cx_levels;
	ret = devm_pm_runtime_set_active_enabled(dev);
	if (ret)
		return ret;
	config.dev = dev;
	config.of_node = dev->of_node;
	config.driver_data = cx;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node, &cx->desc);
	if (!config.init_data)
		return -EINVAL;
	rdev = devm_regulator_register(dev, &cx->desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "register CX level vote\n");
	pm_runtime_idle(dev);
	return 0;
}

static const struct of_device_id osborn_cx_of_match[] = {
	{ .compatible = "smartisan,osborn-cx-level" },
	{}
};
MODULE_DEVICE_TABLE(of, osborn_cx_of_match);

static struct platform_driver osborn_cx_driver = {
	.probe = osborn_cx_probe,
	.driver = {
		.name = "osborn-cx-level",
		.of_match_table = osborn_cx_of_match,
	},
};
module_platform_driver(osborn_cx_driver);
MODULE_LICENSE("GPL");
