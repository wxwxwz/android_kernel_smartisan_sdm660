// SPDX-License-Identifier: GPL-2.0-only
/*
 * Smartisan SDM630 board's alternative SMB1381 PMIC.
 * Identification and live, read-only charger telemetry. The register map
 * and scaling originate in U3ProKernel qcom-i2c-pmic.c, qpnp-revid.c,
 * smb138x-charger.c and smb-reg.h. No writes, no shared "parallel" name.
 */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/qpnp/qpnp-revid.h>
#include <linux/regmap.h>

#define SMB138X_REVID_TYPE	0x0104
#define SMB138X_REVID_SUBTYPE	0x0105
#define SMB138X_PMIC_TYPE	0x51
#define SMB138X_STATUS		0x1006
#define SMB138X_FAULT		0x1007
#define SMB138X_FCC		0x1061
#define SMB138X_FV		0x1070
#define SMB138X_ICL		0x1370
#define SMB138X_CMD		0x1340
#define SMB138X_SUSPEND		BIT(0)
#define SMB138X_PATH		0x160b
#define SMB138X_USBIN		BIT(4)
#define SMB138X_VALID_INPUT	BIT(0)
#define SMB138X_PHASE		GENMASK(2, 0)
#define SMB138X_OV		BIT(5)
#define SMB138X_EXPIRE		BIT(6)
#define SMB138X_MISSING		BIT(4)
#define SMB138X_HOT		BIT(1)
#define SMB138X_COLD		BIT(0)
#define SMB138X_WARM		BIT(3)
#define SMB138X_COOL		BIT(2)

static bool smb138x_no_write(struct device *dev, unsigned int reg)
{
	return false;
}

/* Do not expose IRQ status or other read-to-clear registers via regmap. */
static bool smb138x_readable(struct device *dev, unsigned int reg)
{
	if (reg >= 0x0100 && reg <= SMB138X_REVID_SUBTYPE)
		return true;
	switch (reg) {
	case SMB138X_STATUS:
	case SMB138X_FAULT:
	case SMB138X_FCC:
	case SMB138X_FV:
	case SMB138X_ICL:
	case SMB138X_CMD:
	case SMB138X_PATH:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config smb138x_regmap = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0xffff,
	.writeable_reg = smb138x_no_write,
	.readable_reg = smb138x_readable,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
};

static const enum power_supply_property smb138x_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
};

static int smb138x_get(struct power_supply *psy, enum power_supply_property prop,
		       union power_supply_propval *v)
{
	struct regmap *map = power_supply_get_drvdata(psy);
	unsigned int raw, reg, path;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		ret = regmap_read(map, SMB138X_REVID_SUBTYPE, &raw);
		if (ret || raw != SMB1381_SUBTYPE)
			return ret ?: -ENODEV;
		v->strval = "SMB1381";
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		reg = SMB138X_PATH;
		break;
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		reg = SMB138X_STATUS;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		reg = SMB138X_FAULT;
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		reg = SMB138X_CMD;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		reg = SMB138X_ICL;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		reg = SMB138X_FCC;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		reg = SMB138X_FV;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_read(map, reg, &raw);
	if (ret)
		return ret;
	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		v->intval = !!(raw & SMB138X_USBIN) && !!(raw & SMB138X_VALID_INPUT);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(map, SMB138X_PATH, &path);
		if (ret)
			return ret;
		if (!(path & SMB138X_USBIN) || !(path & SMB138X_VALID_INPUT))
			v->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else if ((raw & SMB138X_PHASE) <= 4)
			v->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if ((raw & SMB138X_PHASE) == 5)
			v->intval = POWER_SUPPLY_STATUS_FULL;
		else
			v->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		switch (raw & SMB138X_PHASE) {
		case 0:
		case 1:
			v->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case 2:
		case 3:
			v->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
			break;
		case 4:
			v->intval = POWER_SUPPLY_CHARGE_TYPE_TAPER_EXT;
			break;
		default:
			v->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		}
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		if (raw & SMB138X_OV)
			v->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if (raw & SMB138X_EXPIRE)
			v->intval = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
		else if (raw & SMB138X_MISSING)
			v->intval = POWER_SUPPLY_HEALTH_UNKNOWN;
		else if (raw & SMB138X_HOT)
			v->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (raw & SMB138X_COLD)
			v->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (raw & SMB138X_WARM)
			v->intval = POWER_SUPPLY_HEALTH_WARM;
		else if (raw & SMB138X_COOL)
			v->intval = POWER_SUPPLY_HEALTH_COOL;
		else
			v->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		v->intval = raw & SMB138X_SUSPEND ? POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE :
						  POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		if (raw > 250)
			return -ERANGE;
		v->intval = 2450000 + raw * 10000;
		break;
	default:
		if (raw > 240)
			return -ERANGE;
		v->intval = raw * 25000;
		break;
	}
	return 0;
}

static const struct power_supply_desc smb138x_desc = {
	.name = "smb138x-observer",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.properties = smb138x_props,
	.num_properties = ARRAY_SIZE(smb138x_props),
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE),
	.get_property = smb138x_get,
};

static int smb138x_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = { .fwnode = dev_fwnode(&client->dev) };
	struct regmap *map;
	struct power_supply *psy;
	unsigned int type, subtype;
	u8 revision[4];
	int ret;

	map = devm_regmap_init_i2c(client, &smb138x_regmap);
	if (IS_ERR(map))
		return PTR_ERR(map);
	ret = regmap_read(map, SMB138X_REVID_TYPE, &type);
	if (ret)
		return dev_err_probe(&client->dev, ret, "REVID type unreadable\n");
	ret = regmap_read(map, SMB138X_REVID_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (type != SMB138X_PMIC_TYPE || subtype != SMB1381_SUBTYPE)
		return dev_err_probe(&client->dev, -ENODEV, "Not SMB1381 (%x/%x)\n", type, subtype);
	ret = regmap_bulk_read(map, 0x100, revision, sizeof(revision));
	if (ret)
		return ret;
	dev_info(&client->dev, "SMB1381 REVID %*ph, read-only\n", (int)sizeof(revision), revision);
	/* Publish the already validated tuple without extending the read whitelist. */
	ret = devm_qpnp_revid_register(&client->dev, &(struct pmic_revid_data) {
		.rev1 = revision[0],
		.rev2 = revision[1],
		.rev3 = revision[2],
		.rev4 = revision[3],
		.pmic_type = type,
		.pmic_subtype = subtype,
		.fab_id = -EINVAL,
	});
	if (ret)
		return dev_err_probe(&client->dev, ret, "Cannot publish SMB1381 revision\n");
	cfg.drv_data = map;
	psy = devm_power_supply_register(&client->dev, &smb138x_desc, &cfg);
	return PTR_ERR_OR_ZERO(psy);
}

static const struct of_device_id smb138x_match[] = {
	{ .compatible = "smartisan,osborn-smb1381-observer" },
	{ }
};
MODULE_DEVICE_TABLE(of, smb138x_match);

static struct i2c_driver smb138x_driver = {
	.driver = { .name = "smb1381-observer", .of_match_table = smb138x_match },
	.probe = smb138x_probe,
};
module_i2c_driver(smb138x_driver);
MODULE_DESCRIPTION("Read-only Osborn SMB1381 alternative charger telemetry");
MODULE_LICENSE("GPL");
