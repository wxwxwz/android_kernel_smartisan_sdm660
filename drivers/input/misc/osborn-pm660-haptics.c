// SPDX-License-Identifier: GPL-2.0-only
/* PM660 direct-mode haptics for the LRA on the Smartisan OS105. */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/qpnp-misc.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define HAP_STATUS		0x0a
#define HAP_SHORT		BIT(3)
#define HAP_BUSY		BIT(1)
#define HAP_SC_CLEAR		0x59
#define HAP_MIN_MS		10
#define HAP_PERIOD_US		4255
#define HAP_RATE_CFG1		0x54
#define HAP_RATE_CFG2		0x55
#define HAP_ENABLE		0x46
#define HAP_PLAY		0x70
#define HAP_MAX_MS		15000

struct osborn_haptics {
	struct regmap *map;
	unsigned int base;
	struct mutex lock;
	struct delayed_work stop_work;
	struct hrtimer timer;
	ktime_t expires;
	unsigned int duration_ms;
	bool playing;
	bool fault;
	bool suspended;
	bool shutting_down;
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
	{ 0x4b, BIT(7), 0 },			/* Stock correct-lra-drive-freq removed */
	/* Stock auto_mode long path: PM660 ZXD, OPT1, 256 cycles, EOP.
	 * qpnp_hap_auto_res_enable() returns without enabling auto
	 * resonance because the board deletes correct-lra-drive-freq.
	 */
	{ 0x4f, 0xff, 0x2f },
	{ 0x51, GENMASK(6, 1), (2545 / 116) << 1 }, /* Stock peak, overdrive off */
	{ 0x52, BIT(0), 0 },			/* Lowest PM660 current-limit selector */
	{ 0x53, GENMASK(2, 0), 1 },		/* Eight short-circuit debounce cycles */
	{ HAP_RATE_CFG1, 0xff, 0 },		/* Filled from the PMIC trim below */
	{ HAP_RATE_CFG2, GENMASK(3, 0), 0 },
	{ 0x56, GENMASK(1, 0), 1 },		/* 505 kHz internal PWM */
	{ 0x58, GENMASK(1, 0), 1 },
	{ 0x5c, 0xff, 0x03 },			/* Stock auto-mode long brake [3,0,0,0] */
	{ 0x48, BIT(0), BIT(0) },
};

static int osborn_haptics_stop(struct osborn_haptics *hap)
{
	int ret, disable_ret;
	unsigned int status, wait_us;

	ret = regmap_write(hap->map, hap->base + HAP_PLAY, 0);
	/* In stock direct mode, wait only if BUSY, for the requested
	 * duration when <=20ms, otherwise four LRA cycles.
	 * Fault handling must not postpone electrical shutdown.
	 */
	if (hap->playing && !hap->fault &&
	    !regmap_read(hap->map, hap->base + HAP_STATUS, &status) &&
	    (status & HAP_BUSY)) {
		wait_us = hap->duration_ms <= 20 ? hap->duration_ms * 1000 :
				4 * HAP_PERIOD_US;
		usleep_range(wait_us, wait_us + 100);
	}
	disable_ret = regmap_write(hap->map, hap->base + HAP_ENABLE, 0);
	hap->playing = disable_ret != 0;
	return ret ?: disable_ret;
}

static enum hrtimer_restart osborn_haptics_timer(struct hrtimer *timer)
{
	struct osborn_haptics *hap = container_of(timer, struct osborn_haptics, timer);

	mod_delayed_work(system_wq, &hap->stop_work, 0);
	return HRTIMER_NORESTART;
}

static void osborn_haptics_expire(struct work_struct *work)
{
	struct osborn_haptics *hap = container_of(to_delayed_work(work),
						  struct osborn_haptics, stop_work);

	guard(mutex)(&hap->lock);
	/* Work from an old expiry must not stop a newly armed timer. */
	if (hap->playing && ktime_compare(ktime_get(), hap->expires) >= 0 &&
	    osborn_haptics_stop(hap) && hap->playing)
		mod_delayed_work(system_wq, &hap->stop_work, msecs_to_jiffies(20));
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);
	s64 remaining = 0;

	guard(mutex)(&hap->lock);
	if (hap->playing)
		remaining = max_t(s64, 0, ktime_ms_delta(hap->expires, ktime_get()));
	return sysfs_emit(buf, "%lld\n", remaining);
}

static int osborn_haptics_duration(int ms)
{
	if (ms <= 0)
		return ms;
	return clamp(ms, HAP_MIN_MS, HAP_MAX_MS);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);
	unsigned int status;
	int ms, ret;

	ret = kstrtoint(buf, 0, &ms);
	if (ret)
		return ret;
	/* Factory timed_output ignored negative requests. */
	if (ms < 0)
		return count;
	ms = osborn_haptics_duration(ms);
	mutex_lock(&hap->lock);
	if (ms && (hap->suspended || hap->shutting_down)) {
		mutex_unlock(&hap->lock);
		return -EBUSY;
	}
	if (!ms) {
		hrtimer_cancel(&hap->timer);
		hap->expires = ktime_get();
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
	hap->duration_ms = ms;
	ret = regmap_write(hap->map, hap->base + HAP_PLAY, BIT(7));
	if (ret) {
		hrtimer_cancel(&hap->timer);
		hap->expires = ktime_get();
		osborn_haptics_stop(hap);
		goto out;
	}
	hap->expires = ktime_add_ms(ktime_get(), ms);
	hrtimer_start(&hap->timer, hap->expires, HRTIMER_MODE_ABS);
out:
	if (ret && hap->playing && ktime_compare(ktime_get(), hap->expires) >= 0)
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
		hrtimer_cancel(&hap->timer);
		hap->expires = ktime_get();
		if (osborn_haptics_stop(hap) && hap->playing)
			mod_delayed_work(system_wq, &hap->stop_work, msecs_to_jiffies(20));
		/* Clear the hardware latch as the original IRQ worker did,
		 * but retain our software fault latch (no automatic restart).
		 */
		if (!ret && (status & HAP_SHORT))
			regmap_write(hap->map, hap->base + HAP_SC_CLEAR, 1);
	}
	mutex_unlock(&hap->lock);
	return IRQ_HANDLED;
}

static void osborn_haptics_quiesce(void *data)
{
	struct osborn_haptics *hap = data;

	hrtimer_cancel(&hap->timer);
	cancel_delayed_work_sync(&hap->stop_work);
	mutex_lock(&hap->lock);
	hrtimer_cancel(&hap->timer);
	hap->expires = ktime_get();
	osborn_haptics_stop(hap);
	mutex_unlock(&hap->lock);
}

static int osborn_haptics_suspend(struct device *dev)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);

	mutex_lock(&hap->lock);
	hap->suspended = true;
	mutex_unlock(&hap->lock);
	osborn_haptics_quiesce(hap);
	return 0;
}

static int osborn_haptics_resume(struct device *dev)
{
	struct osborn_haptics *hap = dev_get_drvdata(dev);

	guard(mutex)(&hap->lock);
	hap->suspended = false;
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(osborn_haptics_pm, osborn_haptics_suspend,
			       osborn_haptics_resume);

static void osborn_haptics_unregister(void *data)
{
	device_unregister(data);
}

static void osborn_haptics_destroy_class(void *data)
{
	class_destroy(data);
}

static int osborn_haptics_rate(struct device *dev, unsigned int *rate)
{
	struct device_node *node;
	u32 offset;
	u8 trim;
	int error, ret;

	*rate = HAP_PERIOD_US / 5;
	if (!of_property_present(dev->of_node, "qcom,pmic-misc"))
		return 0;

	node = of_parse_phandle(dev->of_node, "qcom,pmic-misc", 0);
	if (!node)
		return -EINVAL;
	ret = of_property_read_u32(dev->of_node, "qcom,misc-clk-trim-error-reg", &offset);
	if (!ret && (!offset || offset > U8_MAX))
		ret = -EINVAL;
	if (!ret)
		ret = qpnp_misc_read_reg(node, offset, &trim);
	of_node_put(node);
	if (ret)
		return ret;

	/* The stock board overlay removes this flag, retaining 4255 us. */
	if (of_property_read_bool(dev->of_node, "qcom,correct-lra-drive-freq")) {
		error = (trim & 0x0f) * 7;
		if (trim & BIT(7))
			error = -error;
		*rate = *rate * (1000 + error) / 1000;
	}
	return 0;
}

static int osborn_haptics_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct osborn_haptics *hap;
	struct device *vibrator;
	struct class *class;
	unsigned int rate;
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
	ret = osborn_haptics_rate(dev, &rate);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read PMIC clock trim\n");
	mutex_init(&hap->lock);
	INIT_DELAYED_WORK(&hap->stop_work, osborn_haptics_expire);
	hrtimer_setup(&hap->timer, osborn_haptics_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	ret = osborn_haptics_stop(hap);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(osborn_settings); i++) {
		const struct haptic_setting *cfg = &osborn_settings[i];
		u8 value = cfg->value;

		if (cfg->offset == HAP_RATE_CFG1)
			value = rate & 0xff;
		else if (cfg->offset == HAP_RATE_CFG2)
			value = rate >> 8;
		ret = regmap_update_bits(hap->map, hap->base + cfg->offset,
					 cfg->mask, value);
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
	struct osborn_haptics *hap = platform_get_drvdata(pdev);

	mutex_lock(&hap->lock);
	hap->shutting_down = true;
	mutex_unlock(&hap->lock);
	osborn_haptics_quiesce(hap);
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
