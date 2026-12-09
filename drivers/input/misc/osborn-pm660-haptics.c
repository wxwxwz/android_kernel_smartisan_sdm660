// SPDX-License-Identifier: GPL-2.0-only
/* PM660 direct-mode haptics for the LRA on the Smartisan OS105. */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define HAP_STATUS		0x0a
#define HAP_SHORT		BIT(3)
#define HAP_ENABLE		0x46
#define HAP_PLAY		0x70
#define HAP_MAX_MS		15000

struct osborn_haptics {
	struct regmap *map;
	unsigned int base;
	struct mutex lock;
	struct delayed_work stop_work;
	unsigned long expires;
	bool playing;
	bool fault;
};

struct haptic_setting {
	u8 offset;
	u8 mask;
	u8 value;
};

/* PM660 register fields used by the stock board's direct-mode configuration. */
static const struct haptic_setting osborn_settings[] = {
	{ 0x4c, BIT(0), 0 },			/* LRA */
	{ 0x4d, BIT(0), 0 },			/* Sine waveform */
	{ 0x4e, GENMASK(5, 4), 0 },		/* Direct drive */
	{ 0x4b, BIT(7), 0 },			/* Start at the fixed resonance frequency */
	{ 0x51, GENMASK(6, 1), (2545 / 116) << 1 }, /* Stock peak, overdrive off */
	{ 0x52, BIT(0), 0 },			/* Lowest PM660 current-limit selector */
	{ 0x53, GENMASK(2, 0), 1 },		/* Eight short-circuit debounce cycles */
	{ 0x54, 0xff, (4255 / 5) & 0xff },	/* LRA period in steps of 5 us */
	{ 0x55, GENMASK(3, 0), (4255 / 5) >> 8 },
	{ 0x56, GENMASK(1, 0), 1 },		/* 505 kHz internal PWM */
	{ 0x58, GENMASK(1, 0), 1 },
	{ 0x5c, 0xff, 0x0f },			/* Stock brake levels 3, 3, 0, 0 */
	{ 0x48, BIT(0), BIT(0) },
};

static int osborn_haptics_stop(struct osborn_haptics *hap)
{
	int ret, disable_ret;

	ret = regmap_write(hap->map, hap->base + HAP_PLAY, 0);
	if (hap->playing)
		usleep_range(4255, 4500);
	disable_ret = regmap_write(hap->map, hap->base + HAP_ENABLE, 0);
	hap->playing = disable_ret != 0;
	return ret ?: disable_ret;
}

static void osborn_haptics_expire(struct work_struct *work)
{
	struct osborn_haptics *hap = container_of(to_delayed_work(work),
						  struct osborn_haptics, stop_work);

	mutex_lock(&hap->lock);
	if (hap->playing) {
		unsigned long now = jiffies;

		if (time_before(now, hap->expires))
			mod_delayed_work(system_wq, &hap->stop_work, hap->expires - now);
		else if (osborn_haptics_stop(hap) && hap->playing)
			mod_delayed_work(system_wq, &hap->stop_work, msecs_to_jiffies(20));
	}
	mutex_unlock(&hap->lock);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);
	unsigned long now, remaining = 0;

	mutex_lock(&hap->lock);
	now = jiffies;
	if (hap->playing && time_before(now, hap->expires))
		remaining = hap->expires - now;
	mutex_unlock(&hap->lock);
	return sysfs_emit(buf, "%u\n", jiffies_to_msecs(remaining));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);
	unsigned int ms, status;
	int ret;

	ret = kstrtouint(buf, 10, &ms);
	if (ret)
		return ret;
	ms = min(ms, (unsigned int)HAP_MAX_MS);
	mutex_lock(&hap->lock);
	if (!ms) {
		hap->expires = jiffies;
		ret = osborn_haptics_stop(hap);
		goto out;
	}
	ret = regmap_read(hap->map, hap->base + HAP_STATUS, &status);
	if (ret)
		goto out;
	if (hap->fault || status & HAP_SHORT) {
		ret = -EIO;
		goto out;
	}
	ret = regmap_write(hap->map, hap->base + HAP_ENABLE, BIT(7));
	if (ret)
		goto out;
	hap->playing = true;
	ret = regmap_write(hap->map, hap->base + HAP_PLAY, BIT(7));
	if (ret) {
		hap->expires = jiffies;
		osborn_haptics_stop(hap);
		goto out;
	}
	hap->expires = jiffies + msecs_to_jiffies(ms);
	mod_delayed_work(system_wq, &hap->stop_work, msecs_to_jiffies(ms));
out:
	if (ret && hap->playing && time_after_eq(jiffies, hap->expires))
		mod_delayed_work(system_wq, &hap->stop_work, msecs_to_jiffies(20));
	mutex_unlock(&hap->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(enable);
static struct attribute *osborn_haptics_attrs[] = { &dev_attr_enable.attr, NULL };
ATTRIBUTE_GROUPS(osborn_haptics);

static irqreturn_t osborn_haptics_short(int irq, void *data)
{
	struct osborn_haptics *hap = data;
	unsigned int status;
	int ret;

	mutex_lock(&hap->lock);
	ret = regmap_read(hap->map, hap->base + HAP_STATUS, &status);
	if (ret || status & HAP_SHORT) {
		hap->fault = true;
		hap->expires = jiffies;
		osborn_haptics_stop(hap);
	}
	mutex_unlock(&hap->lock);
	return IRQ_HANDLED;
}

static void osborn_haptics_quiesce(void *data)
{
	struct osborn_haptics *hap = data;

	cancel_delayed_work_sync(&hap->stop_work);
	mutex_lock(&hap->lock);
	hap->expires = jiffies;
	osborn_haptics_stop(hap);
	mutex_unlock(&hap->lock);
}

static int osborn_haptics_suspend(struct device *dev)
{
	osborn_haptics_quiesce(dev_get_drvdata(dev));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(osborn_haptics_pm, osborn_haptics_suspend, NULL);

static void osborn_haptics_unregister(void *data)
{
	device_unregister(data);
}

static void osborn_haptics_destroy_class(void *data)
{
	class_destroy(data);
}

static int osborn_haptics_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct osborn_haptics *hap;
	struct device *vibrator;
	struct class *class;
	int i, ret, irq;

	hap = devm_kzalloc(dev, sizeof(*hap), GFP_KERNEL);
	if (!hap)
		return -ENOMEM;
	hap->map = dev_get_regmap(dev->parent, NULL);
	if (!hap->map)
		return -ENODEV;
	ret = device_property_read_u32(dev, "reg", &hap->base);
	if (ret)
		return ret;
	mutex_init(&hap->lock);
	INIT_DELAYED_WORK(&hap->stop_work, osborn_haptics_expire);
	ret = osborn_haptics_stop(hap);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(osborn_settings); i++) {
		const struct haptic_setting *cfg = &osborn_settings[i];

		ret = regmap_update_bits(hap->map, hap->base + cfg->offset,
					 cfg->mask, cfg->value);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to set register %#x\n", cfg->offset);
	}
	ret = devm_add_action_or_reset(dev, osborn_haptics_quiesce, hap);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "short");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, osborn_haptics_short,
					IRQF_ONESHOT, dev_name(dev), hap);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, hap);
	class = class_create("timed_output");
	if (IS_ERR(class))
		return PTR_ERR(class);
	ret = devm_add_action_or_reset(dev, osborn_haptics_destroy_class, class);
	if (ret)
		return ret;
	vibrator = device_create_with_groups(class, dev, 0, hap, osborn_haptics_groups, "vibrator");
	if (IS_ERR(vibrator))
		return PTR_ERR(vibrator);
	return devm_add_action_or_reset(dev, osborn_haptics_unregister, vibrator);
}

static void osborn_haptics_shutdown(struct platform_device *pdev)
{
	osborn_haptics_quiesce(platform_get_drvdata(pdev));
}

static const struct of_device_id osborn_haptics_match[] = {
	{ .compatible = "smartisan,osborn-pm660-haptics" },
	{}
};
MODULE_DEVICE_TABLE(of, osborn_haptics_match);

static struct platform_driver osborn_haptics_driver = {
	.probe = osborn_haptics_probe,
	.shutdown = osborn_haptics_shutdown,
	.driver = {
		.name = "osborn-pm660-haptics",
		.of_match_table = osborn_haptics_match,
		.pm = pm_sleep_ptr(&osborn_haptics_pm),
	},
};
module_platform_driver(osborn_haptics_driver);

MODULE_DESCRIPTION("Smartisan OS105 PM660 timed vibrator");
MODULE_LICENSE("GPL");
