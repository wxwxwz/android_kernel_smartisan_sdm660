// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm PM660 Gen3 fuel gauge telemetry.
 * Register layout and conversion factors from the Qualcomm downstream driver.
 */
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#define FG_SUBTYPE		0x05
#define FG_SOC_MONOTONIC	0x09
#define FG_INFO_IRQ_STATUS	0x10
#define FG_INFO_MISSING		BIT(3)
#define FG_INFO_TEMP		0x50
#define FG_JEITA_COLD		0x62
#define FG_JEITA_COOL		0x63
#define FG_JEITA_WARM		0x64
#define FG_JEITA_HOT		0x65
#define FG_BATT_MISS_CFG	0x6b
#define FG_BM_FROM_ID		BIT(0)
#define FG_BM_FROM_THERM	BIT(1)
#define FG_INFO_VOLTAGE		0xa0
#define FG_INFO_CURRENT		0xa2

struct pm660_fg {
	struct regmap *map;
	u32 soc_base;
	u32 info_base;
	struct iio_channel *id_channel;
	struct mutex pack_lock;
	bool present;
	const char *model;
	int id_ohms;
};

/* U3ProKernel fg_get_batt_id() takes the comparator off the ID pin. */
static int pm660_fg_read_id(struct pm660_fg *fg, int *ohms)
{
	unsigned int reg = fg->info_base + FG_BATT_MISS_CFG;
	unsigned int mask = FG_BM_FROM_ID | FG_BM_FROM_THERM;
	int ret, restore;

	ret = regmap_update_bits(fg->map, reg, mask, 0);
	if (ret)
		return ret;
	ret = iio_read_channel_processed(fg->id_channel, ohms);
	if (!ret)
		msleep(200);
	restore = regmap_update_bits(fg->map, reg, mask, FG_BM_FROM_ID);
	return restore ?: ret;
}

static const char *pm660_fg_match_pack(struct fwnode_handle *packs, int ohms)
{
	const char *best = NULL;
	unsigned int best_delta = UINT_MAX;
	u32 percent;

	if (ohms < 0 || fwnode_property_read_u32(packs, "qcom,batt-id-range-pct", &percent))
		return NULL;

	fwnode_for_each_available_child_node_scoped(packs, pack) {
		const char *model;
		u32 id, kohms = ohms / 1000;
		u32 delta;

		if (fwnode_property_read_u32(pack, "qcom,batt-id-kohm", &id) ||
		    fwnode_property_read_string(pack, "qcom,battery-type", &model))
			continue;

		delta = id > kohms ? id - kohms : kohms - id;
		if (delta < best_delta && delta <= div_u64((u64)id * percent, 100)) {
			best = model;
			best_delta = delta;
		}
	}
	return best;
}

static void pm660_fg_update_pack(struct power_supply *psy)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);
	struct fwnode_handle *packs;
	unsigned int status;
	bool present;
	int ret, ohms;

	guard(mutex)(&fg->pack_lock);
	ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
	if (ret)
		return;
	present = !(status & FG_INFO_MISSING);
	if (present == fg->present)
		return;
	fg->present = present;
	fg->model = NULL;
	fg->id_ohms = -ENODATA;
	if (present) {
		ret = pm660_fg_read_id(fg, &ohms);
		if (ret) {
			dev_warn(&psy->dev, "Battery ID read failed: %d\n", ret);
		} else {
			fg->id_ohms = ohms;
			packs = fwnode_get_named_child_node(dev_fwnode(psy->dev.parent),
							    "qcom,battery-data");
			fg->model = pm660_fg_match_pack(packs, ohms);
			fwnode_handle_put(packs);
			dev_info(&psy->dev, "Battery ID %d ohms, pack %s\n",
				 ohms, fg->model ?: "unknown");
		}
	}
	power_supply_changed(psy);
}

static irqreturn_t pm660_fg_missing_irq(int irq, void *psy)
{
	pm660_fg_update_pack(psy);
	return IRQ_HANDLED;
}

static ssize_t resistance_id_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct pm660_fg *fg = power_supply_get_drvdata(psy);

	guard(mutex)(&fg->pack_lock);
	if (fg->id_ohms < 0)
		return fg->id_ohms;
	return sysfs_emit(buf, "%d\n", fg->id_ohms);
}
static DEVICE_ATTR_RO(resistance_id);

static struct attribute *pm660_fg_attrs[] = {
	&dev_attr_resistance_id.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pm660_fg);

/* Keep tighter bootloader limits when applying the board's pack profile. */
static int pm660_configure_jeita(struct device *dev, struct pm660_fg *fg)
{
	u32 degrees[4];
	u8 old[4], clamped[4];
	int i, ret;

	if (!device_property_present(dev, "qcom,fg-jeita-thresholds"))
		return 0;
	ret = device_property_read_u32_array(dev, "qcom,fg-jeita-thresholds",
					     degrees, ARRAY_SIZE(degrees));
	if (ret)
		return ret;
	ret = regmap_bulk_read(fg->map, fg->info_base + FG_JEITA_COLD, old, sizeof(old));
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(clamped); i++) {
		if (degrees[i] > 97)
			return -ERANGE;
		clamped[i] = 2 * (degrees[i] + 30);
		if (i < 2)
			clamped[i] = max(clamped[i], old[i]);
		else
			clamped[i] = min(clamped[i], old[i]);
		if (i && clamped[i] <= clamped[i - 1])
			return -ERANGE;
	}
	if (!memcmp(old, clamped, sizeof(old)))
		return 0;
	return regmap_bulk_write(fg->map, fg->info_base + FG_JEITA_COLD,
				 clamped, sizeof(clamped));
}

static int pm660_fg_capacity(struct pm660_fg *fg, int *capacity)
{
	u8 soc[2];
	int ret, i;

	/* Compare the primary and shadow byte to catch a mid-update read. */
	for (i = 0; i < 5; i++) {
		ret = regmap_bulk_read(fg->map, fg->soc_base + FG_SOC_MONOTONIC,
				       soc, sizeof(soc));
		if (ret)
			return ret;
		if (soc[0] == soc[1]) {
			if (!soc[0] || soc[0] == 255)
				*capacity = soc[0] ? 100 : 0;
			else
				*capacity = 1 + DIV_ROUND_CLOSEST((soc[0] - 1) * 98, 253);
			return 0;
		}
	}
	return -EAGAIN;
}

static int pm660_fg_get_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);
	u8 buf[2];
	unsigned int status, offset;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_MODEL_NAME: {
		guard(mutex)(&fg->pack_lock);
		if (!fg->model)
			return -ENODATA;
		val->strval = fg->model;
		return 0;
	}
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_HEALTH:
		return power_supply_get_property_from_supplier(psy, prop, val);
	case POWER_SUPPLY_PROP_PRESENT:
		ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
		if (!ret)
			val->intval = !(status & FG_INFO_MISSING);
		return ret;
	case POWER_SUPPLY_PROP_TEMP_MIN:
		offset = FG_JEITA_COLD;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		offset = FG_JEITA_COOL;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		offset = FG_JEITA_WARM;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_MAX:
		offset = FG_JEITA_HOT;
read_threshold:
		ret = regmap_read(fg->map, fg->info_base + offset, &status);
		if (!ret)
			val->intval = (int)status * 5 - 300;
		return ret;
	case POWER_SUPPLY_PROP_CAPACITY:
		return pm660_fg_capacity(fg, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		offset = FG_INFO_TEMP;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		offset = FG_INFO_VOLTAGE;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		offset = FG_INFO_CURRENT;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_bulk_read(fg->map, fg->info_base + offset, buf, sizeof(buf));
	if (ret)
		return ret;
	switch (prop) {
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = (DIV_ROUND_CLOSEST(get_unaligned_le16(buf) & 0x7ff, 4) - 273) * 10;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = div_u64((u64)get_unaligned_le16(buf) * 122070, 1000);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* The PMIC reports current leaving the battery as positive. */
		val->intval = div_s64(-(s64)(s16)get_unaligned_le16(buf) * 488281, 1000);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const enum power_supply_property pm660_fg_properties[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_TEMP_MIN, POWER_SUPPLY_PROP_TEMP_MAX,
	POWER_SUPPLY_PROP_TEMP_ALERT_MIN, POWER_SUPPLY_PROP_TEMP_ALERT_MAX,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static const struct power_supply_desc pm660_fg_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm660_fg_properties,
	.num_properties = ARRAY_SIZE(pm660_fg_properties),
	.get_property = pm660_fg_get_property,
	.external_power_changed = power_supply_changed,
};

static irqreturn_t pm660_fg_irq(int irq, void *psy)
{
	power_supply_changed(psy);
	return IRQ_HANDLED;
}

static int pm660_fg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	struct power_supply *psy;
	struct pm660_fg *fg;
	unsigned int subtype;
	u32 base[2];
	int ret, irq;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;
	fg->map = dev_get_regmap(dev->parent, NULL);
	if (!fg->map)
		return -ENODEV;
	ret = device_property_read_u32_array(dev, "reg", base, ARRAY_SIZE(base));
	if (ret)
		return ret;
	fg->soc_base = base[0];
	fg->info_base = base[1];
	ret = regmap_read(fg->map, fg->soc_base + FG_SUBTYPE, &subtype);
	if (ret || subtype != 0x10)
		return dev_err_probe(dev, ret ?: -ENODEV, "Invalid SOC peripheral\n");
	ret = regmap_read(fg->map, fg->info_base + FG_SUBTYPE, &subtype);
	if (ret || subtype != 0x11)
		return dev_err_probe(dev, ret ?: -ENODEV, "Invalid BATT_INFO peripheral\n");

	mutex_init(&fg->pack_lock);
	fg->id_ohms = -ENODATA;
	if (device_property_present(dev, "io-channels")) {
		fg->id_channel = devm_iio_channel_get(dev, "batt_id");
		if (IS_ERR(fg->id_channel))
			return dev_err_probe(dev, PTR_ERR(fg->id_channel), "Battery ID ADC\n");
		cfg.attr_grp = pm660_fg_groups;
	}

	ret = pm660_configure_jeita(dev, fg);
	if (ret)
		dev_err(dev, "JEITA profile not applied: %d\n", ret);
	cfg.drv_data = fg;
	psy = devm_power_supply_register(dev, &pm660_fg_desc, &cfg);
	if (IS_ERR(psy))
		return dev_err_probe(dev, PTR_ERR(psy), "Cannot register fuel gauge\n");

	if (fg->id_channel) {
		irq = platform_get_irq_byname(pdev, "batt-missing");
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_missing_irq,
						IRQF_ONESHOT, "batt-missing", psy);
		if (ret)
			return ret;
		pm660_fg_update_pack(psy);
	}

	irq = platform_get_irq_byname(pdev, "msoc-delta");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_irq, IRQF_ONESHOT,
					"msoc-delta", psy);
	if (ret)
		return ret;
	irq = platform_get_irq_byname_optional(pdev, "batt-temp-delta");
	if (irq == -ENXIO)
		return 0;
	if (irq < 0)
		return irq;
	return devm_request_threaded_irq(dev, irq, NULL, pm660_fg_irq, IRQF_ONESHOT,
					 "batt-temp-delta", psy);
}

static const struct of_device_id pm660_fg_of_match[] = {
	{ .compatible = "qcom,pm660-fg" },
	{}
};
MODULE_DEVICE_TABLE(of, pm660_fg_of_match);

static struct platform_driver pm660_fg_driver = {
	.probe = pm660_fg_probe,
	.driver = {
		.name = "pm660-fg",
		.of_match_table = pm660_fg_of_match,
	},
};
module_platform_driver(pm660_fg_driver);

MODULE_DESCRIPTION("Qualcomm PM660 fuel gauge telemetry");
MODULE_LICENSE("GPL");
