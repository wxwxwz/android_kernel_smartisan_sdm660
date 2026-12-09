// SPDX-License-Identifier: GPL-2.0-only
/* AP sleep notification consumed by the SDM660 ADSP sensor processor. */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/soc/qcom/smem_state.h>

struct sleepstate {
	struct qcom_smem_state *state;
	u32 mask;
};

static int sleepstate_update(struct device *dev, bool awake)
{
	struct sleepstate *sl = dev_get_drvdata(dev);

	return qcom_smem_state_update_bits(sl->state, sl->mask,
					   awake ? sl->mask : 0);
}

static int sleepstate_suspend(struct device *dev)
{
	int ret = sleepstate_update(dev, false);

	if (!ret)
		msleep(25); /* Allow the sensor processor to observe the edge. */
	return ret;
}

static int sleepstate_resume(struct device *dev)
{
	int ret = sleepstate_update(dev, true);

	if (!ret)
		msleep(25);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sleepstate_pm, sleepstate_suspend, sleepstate_resume);

static int sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sleepstate *sl;
	unsigned int bit;
	int ret;

	sl = devm_kzalloc(dev, sizeof(*sl), GFP_KERNEL);
	if (!sl)
		return -ENOMEM;
	sl->state = devm_qcom_smem_state_get(dev, "awake", &bit);
	if (IS_ERR(sl->state))
		return dev_err_probe(dev, PTR_ERR(sl->state), "get awake state\n");
	if (bit >= 32)
		return -EINVAL;
	sl->mask = BIT(bit);
	platform_set_drvdata(pdev, sl);
	ret = sleepstate_update(dev, true);
	if (!ret)
		dev_info(dev, "published AP awake on sleepstate bit %u\n", bit);
	return ret;
}

static const struct of_device_id sleepstate_match[] = {
	{ .compatible = "smartisan,osborn-adsp-sleepstate" },
	{}
};
MODULE_DEVICE_TABLE(of, sleepstate_match);

static struct platform_driver sleepstate_driver = {
	.probe = sleepstate_probe,
	.driver = {
		.name = "osborn-adsp-sleepstate",
		.of_match_table = sleepstate_match,
		.pm = pm_sleep_ptr(&sleepstate_pm),
	},
};
module_platform_driver(sleepstate_driver);

MODULE_DESCRIPTION("OS105 sensor processor AP sleep-state notification");
MODULE_LICENSE("GPL");
