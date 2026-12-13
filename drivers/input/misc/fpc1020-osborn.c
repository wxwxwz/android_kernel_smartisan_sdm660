// SPDX-License-Identifier: GPL-2.0-only
/*
 * FPC1020 board control on Smartisan Osborn. The TEE owns the SPI bus.
 * Power and reset timing follow Fingerprint Cards' fpc1020_platform_tee.
 */
#include <linux/delay.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/gpio/consumer.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/regulator/consumer.h>

struct osborn_fpc {
	struct gpio_desc *reset;
	struct gpio_desc *irq;
	struct regulator *vddio;
	struct pinctrl *pins;
	struct pinctrl_state *irq_active;
	struct mutex lock;
	bool prepared;
	bool manual_vote;
	bool wakeup_enabled;
};

static bool fpc_fitted;
static bool goodix_fitted;

bool osborn_fpc_fitted(void);
bool osborn_fpc_fitted(void) { return fpc_fitted; }
EXPORT_SYMBOL_GPL(osborn_fpc_fitted);

bool osborn_goodix_fitted(void);
bool osborn_goodix_fitted(void)
{
	return goodix_fitted;
}
EXPORT_SYMBOL_GPL(osborn_goodix_fitted);

static int __init osborn_fingerprint_id(char *id)
{
	fpc_fitted = !strcmp(id, "fpc");
	goodix_fitted = !strcmp(id, "goodix");
	return 1;
}
__setup("androidboot.fingerprint.id=", osborn_fingerprint_id);

static int fpc_prepare(struct osborn_fpc *fpc, bool enable)
{
	int ret;

	if (fpc->prepared == enable)
		return 0;

	gpiod_set_value_cansleep(fpc->reset, 1);
	if (enable) {
		ret = regulator_enable(fpc->vddio);
		if (ret)
			return ret;
		usleep_range(100, 1000);
		gpiod_set_value_cansleep(fpc->reset, 0);
	} else {
		usleep_range(100, 1000);
		ret = regulator_disable(fpc->vddio);
		if (ret)
			return ret;
	}
	fpc->prepared = enable;
	return 0;
}

static void fpc_reset(struct osborn_fpc *fpc)
{
	gpiod_set_value_cansleep(fpc->reset, 0);
	usleep_range(100, 200);
	gpiod_set_value_cansleep(fpc->reset, 1);
	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(fpc->reset, 0);
	usleep_range(5000, 5100);
}

static ssize_t irq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);
	int val = gpiod_get_value_cansleep(fpc->irq);

	return val < 0 ? val : sysfs_emit(buf, "%d\n", val);
}

static ssize_t irq_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	/* The stock HAL writes here to acknowledge its read of the GPIO level. */
	return count;
}
static DEVICE_ATTR(irq, 0600, irq_show, irq_store);

static ssize_t hw_reset_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);

	if (!sysfs_streq(buf, "reset"))
		return -EINVAL;
	guard(mutex)(&fpc->lock);
	if (!fpc->prepared)
		return -EHOSTDOWN;
	fpc_reset(fpc);
	return count;
}
static DEVICE_ATTR_WO(hw_reset);

static ssize_t device_prepare_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);
	bool enable = sysfs_streq(buf, "enable");
	int ret;

	if (!enable && !sysfs_streq(buf, "disable"))
		return -EINVAL;
	guard(mutex)(&fpc->lock);
	ret = fpc_prepare(fpc, enable);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(device_prepare);

static ssize_t wakeup_enable_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);
	bool enable = sysfs_streq(buf, "enable");

	if (!enable && !sysfs_streq(buf, "disable"))
		return -EINVAL;
	WRITE_ONCE(fpc->wakeup_enabled, enable);
	return count;
}
static DEVICE_ATTR_WO(wakeup_enable);

static ssize_t pinctl_set_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);

	guard(mutex)(&fpc->lock);
	if (sysfs_streq(buf, "fpc1020_reset_reset"))
		gpiod_set_value_cansleep(fpc->reset, 1);
	else if (sysfs_streq(buf, "fpc1020_reset_active"))
		gpiod_set_value_cansleep(fpc->reset, 0);
	else if (sysfs_streq(buf, "fpc1020_irq_active")) {
		int ret = pinctrl_select_state(fpc->pins, fpc->irq_active);

		if (ret)
			return ret;
	} else
		return -EINVAL;
	return count;
}
static DEVICE_ATTR_WO(pinctl_set);

static ssize_t regulator_enable_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct osborn_fpc *fpc = dev_get_drvdata(dev);
	bool enable = sysfs_streq(buf, "vdd_io,e");
	int ret;

	/* vdd_ana and vcc_spi have no switchable supply on this board. */
	if (sysfs_streq(buf, "vdd_ana,e") || sysfs_streq(buf, "vdd_ana,d") ||
	    sysfs_streq(buf, "vcc_spi,e") || sysfs_streq(buf, "vcc_spi,d"))
		return count;
	if (!enable && !sysfs_streq(buf, "vdd_io,d"))
		return -EINVAL;

	guard(mutex)(&fpc->lock);
	if (enable != fpc->manual_vote) {
		ret = enable ? regulator_enable(fpc->vddio) : regulator_disable(fpc->vddio);
		if (ret)
			return ret;
		fpc->manual_vote = enable;
	}
	return count;
}
static DEVICE_ATTR_WO(regulator_enable);

static ssize_t clk_enable_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	/* Secure firmware manages the SPI clock. */
	return count;
}
static DEVICE_ATTR_WO(clk_enable);

static struct attribute *fpc_attrs[] = {
	&dev_attr_irq.attr, &dev_attr_hw_reset.attr, &dev_attr_device_prepare.attr,
	&dev_attr_wakeup_enable.attr, &dev_attr_pinctl_set.attr,
	&dev_attr_regulator_enable.attr, &dev_attr_clk_enable.attr, NULL,
};
ATTRIBUTE_GROUPS(fpc);

static irqreturn_t fpc_irq_thread(int irq, void *cookie)
{
	struct device *dev = cookie;
	struct osborn_fpc *fpc = dev_get_drvdata(dev);

	if (READ_ONCE(fpc->wakeup_enabled))
		pm_wakeup_event(dev, 1000);
	sysfs_notify(&dev->kobj, NULL, "irq");
	return IRQ_HANDLED;
}

static void fpc_power_off(void *cookie)
{
	struct osborn_fpc *fpc = cookie;

	fpc_prepare(fpc, false);
	if (fpc->manual_vote)
		regulator_disable(fpc->vddio);
}

static void fpc_query_tee(struct device *dev)
{
	u32 app_id;
	int ret;

	if (!IS_ENABLED(CONFIG_QCOM_QSEECOM))
		return;
	if (!qcom_scm_qseecom_app_lookup_available()) {
		dev_info(dev, "QSEE APP_LOOKUP unavailable\n");
		return;
	}

	/* Stock QSEEComAPI queries the resident TA before attempting a load. */
	ret = qcom_scm_qseecom_app_get_id("fpctzapp", &app_id);
	if (ret == -ENOENT)
		dev_info(dev, "QSEE fpctzapp is not resident\n");
	else if (ret)
		dev_warn(dev, "QSEE fpctzapp lookup failed: %d\n", ret);
	else
		dev_info(dev, "QSEE fpctzapp is resident, app ID %u\n", app_id);
}

static int fpc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct osborn_fpc *fpc;
	struct pinctrl *pins;
	int irq, ret;

	if (!fpc_fitted)
		return -ENODEV;
	if (IS_ENABLED(CONFIG_QCOM_QSEECOM) && !qcom_scm_is_available())
		return -EPROBE_DEFER;

	fpc = devm_kzalloc(dev, sizeof(*fpc), GFP_KERNEL);
	if (!fpc)
		return -ENOMEM;
	mutex_init(&fpc->lock);
	platform_set_drvdata(pdev, fpc);
	fpc->vddio = devm_regulator_get(dev, "vddio");
	if (IS_ERR(fpc->vddio))
		return dev_err_probe(dev, PTR_ERR(fpc->vddio), "VDD IO\n");

	pins = devm_pinctrl_get_select(dev, "fpc-active");
	if (IS_ERR(pins))
		return dev_err_probe(dev, PTR_ERR(pins), "FPC pin control\n");
	fpc->pins = pins;
	fpc->irq_active = pinctrl_lookup_state(pins, "fpc1020_irq_active");
	if (IS_ERR(fpc->irq_active))
		return dev_err_probe(dev, PTR_ERR(fpc->irq_active), "IRQ pin state\n");
	fpc->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fpc->reset))
		return dev_err_probe(dev, PTR_ERR(fpc->reset), "reset GPIO\n");
	fpc->irq = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(fpc->irq))
		return dev_err_probe(dev, PTR_ERR(fpc->irq), "IRQ GPIO\n");

	irq = gpiod_to_irq(fpc->irq);
	if (irq < 0)
		return irq;
	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	/* The fitted reader shares its always-powered IO rail with LPDDR4. */
	ret = regulator_set_load(fpc->vddio, 6000);
	if (ret)
		return dev_err_probe(dev, ret, "FPC IO load\n");
	ret = regulator_set_voltage(fpc->vddio, 1800000, 1800000);
	if (ret)
		return dev_err_probe(dev, ret, "FPC IO voltage\n");
	if (of_property_read_bool(dev->of_node, "fpc,enable-on-boot")) {
		ret = fpc_prepare(fpc, true);
		if (ret)
			return dev_err_probe(dev, ret, "FPC IO power\n");
	}
	ret = devm_add_action_or_reset(dev, fpc_power_off, fpc);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, irq, NULL, fpc_irq_thread,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT, dev_name(dev), dev);
	if (ret)
		return dev_err_probe(dev, ret, "IRQ request\n");
	ret = devm_pm_set_wake_irq(dev, irq);
	if (ret)
		return dev_err_probe(dev, ret, "wake IRQ\n");
	if (fpc->prepared) {
		fpc_reset(fpc);
		dev_info(dev, "IRQ after reset %d\n", gpiod_get_value_cansleep(fpc->irq));
	}
	fpc_query_tee(dev);
	return 0;
}

static const struct of_device_id fpc_of_match[] = {
	{ .compatible = "fpc,fpc1020" },
	{}
};
MODULE_DEVICE_TABLE(of, fpc_of_match);

static struct platform_driver fpc_driver = {
	.probe = fpc_probe,
	.driver = {
		.name = "fpc1020",
		.of_match_table = fpc_of_match,
		.dev_groups = fpc_groups,
	},
};
builtin_platform_driver(fpc_driver);

MODULE_DESCRIPTION("Smartisan Osborn FPC1020 TEE board control");
MODULE_LICENSE("GPL");
