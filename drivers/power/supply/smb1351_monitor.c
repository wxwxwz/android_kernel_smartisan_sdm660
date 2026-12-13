// SPDX-License-Identifier: GPL-2.0-only
/* Status registers of the SMB1351 parallel charger used on Osborn. */
#include <linux/bitfield.h>
#include <linux/workqueue.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include "osborn-parallel-policy.h"
#include <linux/of.h>
#include <linux/power_supply.h>

#define SMB1351_VERSION		0x2e
#define SMB1350_ID		BIT(1)
#define SMB1351_FLOAT_STATUS	0x38
#define SMB1351_CHARGE_STATUS	0x3a
#define SMB1351_HOLD_OFF		BIT(3)
#define SMB1351_CHARGE_PHASE	GENMASK(2, 1)
#define SMB1351_DONE		BIT(5)

#define SMB1351_CHG_CURRENT	0x00
#define SMB1351_FAST_MASK	GENMASK(7, 4)
#define SMB1351_AC_MASK		GENMASK(3, 0)
#define SMB1351_OTHER_CURRENT	0x01
#define SMB1351_PRE_MASK		GENMASK(7, 5)
#define SMB1351_USB_PIN_MODE	GENMASK(1, 0)
#define SMB1351_APSD_EN		BIT(2)
#define SMB1351_FUNCTION2	0x0e
#define SMB1351_PRE_TO_FAST	BIT(1)
#define SMB1351_CMD_CURRENT	BIT(3)
#define SMB1351_CMD_USB3	BIT(2)
#define SMB1351_CMD_MODE	GENMASK(1, 0)
#define SMB1351_CMD_USB500	2
#define SMB1351_CMD_AC		1
#define SMB1351_CMD_CHG		0x32
#define SMB1351_CMD_OTG		BIT(0)
#define SMB1351_STATUS_OTG	BIT(7)
#define SMB1351_STATUS_FAST	0x04
#define SMB1351_STATUS_TAPER	0x06
#define SMB1351_STATUS_PRE	0x02
#define SMB1351_HARD_TEMP	BIT(6)
#define SMB1351_CFG_FUNCTION	0x02
#define SMB1351_I2C_SUSPEND	BIT(7)
#define SMB1351_VFLOAT		0x03
#define SMB1351_VFLOAT_MASK	GENMASK(5, 0)
#define SMB1351_CHG_CTRL		0x04
#define SMB1351_AUTO_RECHG	BIT(7)
#define SMB1351_RECHG_100MV	BIT(3)
#define SMB1351_CHG_PIN_EN	0x06
#define SMB1351_EN_PIN_CTRL	GENMASK(6, 5)
#define SMB1351_EN_BY_PIN_HIGH	0x40
#define SMB1351_EN_BY_PIN_LOW	0x60
#define SMB1351_USBCS_CTRL	BIT(4)
#define SMB1351_CMD_ACCESS	0x30
#define SMB1351_CFG_WRITABLE	BIT(6)
#define SMB1351_CMD_INPUT	0x31
#define SMB1351_SUSPEND		BIT(6)
#define SMB1351_FLOAT_MAX_CODE	45	/* 4.4 V, fitted ATL/SCUD packs */

struct smb1351_parallel {
	struct i2c_client *client;
	struct power_supply *psy;
	struct delayed_work check;
	struct mutex lock;
	unsigned int requested_icl, requested_fcc, requested_fv;
	bool managed, active;
	int vfloat_mv;
	int recharge_mv;
	u8 parallel_pin_polarity;
	bool external_current_sense;
	bool configured;
	bool monitor_only;
	bool inhibited;
	bool skin_limited;
};

static int smb1351_read(struct i2c_client *client, u8 reg)
{
	int ret = i2c_smbus_read_byte_data(client, reg);

	/* The external parallel-enable input can power down its I2C port. */
	if (ret == -ENXIO || ret == -EREMOTEIO || ret == -ENOTCONN)
		return -ENODATA;
	return ret;
}

static int smb1351_get(struct power_supply *psy, enum power_supply_property prop,
		       union power_supply_propval *value)
{
	struct smb1351_parallel *pl = power_supply_get_drvdata(psy);
	struct i2c_client *client = pl->client;
	int status, reg, i;

	guard(mutex)(&pl->lock);
	status = smb1351_read(client, SMB1351_VERSION);
	if (status < 0)
		return status;
	if (status & SMB1350_ID)
		return -ENODEV;

	switch (prop) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		value->strval = "SMB1351";
		break;
	case POWER_SUPPLY_PROP_STATUS:
		status = smb1351_read(client, SMB1351_CHARGE_STATUS);
		if (status < 0)
			return status;
		if (status & SMB1351_HOLD_OFF)
			value->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else if (status & SMB1351_CHARGE_PHASE)
			value->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (status & SMB1351_DONE)
			value->intval = POWER_SUPPLY_STATUS_FULL;
		else
			value->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		status = smb1351_read(client, SMB1351_CMD_INPUT);
		if (status < 0)
			return status;
		reg = smb1351_read(client, SMB1351_CFG_FUNCTION);
		if (reg < 0)
			return reg;
		if (!(reg & SMB1351_I2C_SUSPEND))
			return -EIO;
		value->intval = status & SMB1351_SUSPEND ?
			POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE :
			POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		status = smb1351_read(client, SMB1351_CHARGE_STATUS);
		if (status < 0)
			return status;
		if (status & SMB1351_STATUS_OTG)
			return -EIO;
		if (status & SMB1351_HOLD_OFF)
			value->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		else if ((status & SMB1351_CHARGE_PHASE) == SMB1351_STATUS_FAST)
			value->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		else if ((status & SMB1351_CHARGE_PHASE) == SMB1351_STATUS_TAPER)
			value->intval = POWER_SUPPLY_CHARGE_TYPE_TAPER_EXT;
		else if ((status & SMB1351_CHARGE_PHASE) == SMB1351_STATUS_PRE)
			value->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		else
			value->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		status = smb1351_read(client, SMB1351_CMD_INPUT);
		if (status < 0)
			return status;
		if (!(status & SMB1351_CMD_CURRENT))
			return -ENODATA;
		if ((status & (SMB1351_CMD_USB3 | SMB1351_CMD_MODE)) == SMB1351_CMD_USB500) {
			value->intval = 500000;
			break;
		}
		if ((status & (SMB1351_CMD_USB3 | SMB1351_CMD_MODE)) != SMB1351_CMD_AC)
			return -ENODATA;
		reg = smb1351_read(client, SMB1351_CHG_CURRENT);
		if (reg < 0)
			return reg;
		i = FIELD_GET(SMB1351_AC_MASK, reg);
		if (i >= ARRAY_SIZE(osborn_smb1351_icl))
			return -EIO;
		value->intval = osborn_smb1351_icl[i];
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		status = smb1351_read(client, SMB1351_FUNCTION2);
		if (status < 0)
			return status;
		if (status & SMB1351_PRE_TO_FAST) {
			reg = smb1351_read(client, SMB1351_OTHER_CURRENT);
			if (reg < 0)
				return reg;
			i = FIELD_GET(SMB1351_PRE_MASK, reg);
			if (i >= ARRAY_SIZE(osborn_smb1351_fcc_pre))
				return -EIO;
			value->intval = osborn_smb1351_fcc_pre[i];
		} else {
			reg = smb1351_read(client, SMB1351_CHG_CURRENT);
			if (reg < 0)
				return reg;
			value->intval = osborn_smb1351_fcc_fast[FIELD_GET(SMB1351_FAST_MASK, reg)];
		}
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		status = smb1351_read(client, SMB1351_VFLOAT);
		if (status < 0)
			return status;
		value->intval = 3500000 + FIELD_GET(SMB1351_VFLOAT_MASK, status) * 20000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		status = smb1351_read(client, SMB1351_FLOAT_STATUS);
		if (status < 0)
			return status;
		status = FIELD_GET(GENMASK(5, 0), status);
		if (status > 50)
			return -ENODATA;
		value->intval = 3500000 + status * 20000;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const enum power_supply_property smb1351_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
};

/*
 * The external enable pin belongs to the PM660. Suspend an already active
 * second path only. Preload SUSPEND before selecting I2C control so a
 * transition away from pin control cannot briefly enable the input.
 */
static int smb1351_set_bits(struct i2c_client *client, u8 addr, u8 bits)
{
	int v = smb1351_read(client, addr);

	if (v < 0)
		return v;
	if ((v & bits) == bits)
		return 0;
	return i2c_smbus_write_byte_data(client, addr, v | bits);
}

static int smb1351_write_masked(struct i2c_client *client, u8 addr,
				u8 mask, u8 value)
{
	int old, ret;
	u8 next;

	old = smb1351_read(client, addr);
	if (old < 0)
		return old;
	next = (old & ~mask) | (value & mask);
	if (next != old) {
		ret = i2c_smbus_write_byte_data(client, addr, next);
		if (ret < 0)
			return ret;
	}
	ret = smb1351_read(client, addr);
	if (ret < 0)
		return ret;
	return (ret & mask) == (next & mask) ? 0 : -EIO;
}

/* 原厂先预置挂起，再切换到 I2C 控制，避免外部使能脚跳变时误开启辅充。 */
static int smb1351_apply_config(struct smb1351_parallel *pl)
{
	struct i2c_client *client = pl->client;
	u8 value;
	int code, ret;

	ret = smb1351_set_bits(client, SMB1351_CMD_ACCESS,
				       SMB1351_CFG_WRITABLE);
	if (ret)
		return ret;
	ret = smb1351_write_masked(client, SMB1351_CMD_INPUT, SMB1351_SUSPEND, SMB1351_SUSPEND);
	if (ret)
		return ret;
	ret = smb1351_write_masked(client, SMB1351_CFG_FUNCTION,
				   SMB1351_I2C_SUSPEND | (pl->managed ? SMB1351_APSD_EN : 0),
				   SMB1351_I2C_SUSPEND);
	if (ret)
		return ret;
	if (pl->vfloat_mv != -EINVAL) {
		code = (pl->vfloat_mv - 3500) / 20;
		ret = smb1351_write_masked(client, SMB1351_VFLOAT,
					   SMB1351_VFLOAT_MASK, code);
		if (ret)
			return ret;
	}
	if (pl->recharge_mv != -EINVAL) {
		value = pl->recharge_mv > 50 ? SMB1351_RECHG_100MV : 0;
		ret = smb1351_write_masked(client, SMB1351_CHG_CTRL,
					   SMB1351_AUTO_RECHG | SMB1351_RECHG_100MV,
					   value);
		if (ret)
			return ret;
	}
	ret = smb1351_write_masked(client, SMB1351_CHG_PIN_EN,
				   SMB1351_EN_PIN_CTRL | SMB1351_USBCS_CTRL,
				   pl->parallel_pin_polarity);
	if (ret)
		return ret;
	if (pl->managed) {
		ret = smb1351_write_masked(client, SMB1351_OTHER_CURRENT,
					   SMB1351_USB_PIN_MODE, 0);
		if (ret)
			return ret;
	}
	dev_dbg(&client->dev, "configured parallel charger: vfloat=%d recharge=%d external-current-sense=%u\n",
		pl->vfloat_mv, pl->recharge_mv, pl->external_current_sense);
	pl->configured = true;
	return 0;
}

static int smb1351_suspend_input(struct i2c_client *client)
{
	int ret;

	ret = smb1351_set_bits(client, SMB1351_CMD_ACCESS, SMB1351_CFG_WRITABLE);
	if (ret)
		return ret;
	ret = smb1351_set_bits(client, SMB1351_CMD_INPUT, SMB1351_SUSPEND);
	if (ret)
		return ret;
	ret = smb1351_write_masked(client, SMB1351_CFG_FUNCTION, SMB1351_I2C_SUSPEND, SMB1351_I2C_SUSPEND);
	if (ret)
		return ret;
	ret = smb1351_read(client, SMB1351_CMD_INPUT);
	if (ret < 0)
		return ret;
	return (ret & SMB1351_SUSPEND) ? 0 : -EIO;
}

static int smb1351_set_icl(struct smb1351_parallel *pl, unsigned int ua)
{
	struct i2c_client *client = pl->client;
	int i, ret;
	u8 mode;

	if (pl->active || ua != osborn_pl_icl_floor(ua) || ua < 500000)
		return -EINVAL;
	i = osborn_pl_floor(osborn_smb1351_icl, ARRAY_SIZE(osborn_smb1351_icl), ua);
	mode = SMB1351_CMD_CURRENT | (ua == 500000 ? SMB1351_CMD_USB500 : SMB1351_CMD_AC);
	ret = smb1351_write_masked(client, SMB1351_CHG_CURRENT, SMB1351_AC_MASK, i);
	if (!ret)
		ret = smb1351_write_masked(client, SMB1351_CMD_INPUT,
					   SMB1351_CMD_CURRENT | SMB1351_CMD_USB3 | SMB1351_CMD_MODE |
					   SMB1351_SUSPEND, mode | SMB1351_SUSPEND);
	if (!ret)
		pl->requested_icl = ua;
	return ret;
}

static int smb1351_set_fcc(struct smb1351_parallel *pl, unsigned int ua)
{
	struct i2c_client *client = pl->client;
	int i, ret;

	if (ua < OSBORN_PL_MIN_FCC || ua > 1700000 ||
	    ua != osborn_pl_fcc_floor(ua) || (pl->active && ua > pl->requested_fcc))
		return -EINVAL;
	if (ua < 1000000) {
		i = osborn_pl_floor(osborn_smb1351_fcc_pre, ARRAY_SIZE(osborn_smb1351_fcc_pre), ua);
		ret = smb1351_write_masked(client, SMB1351_OTHER_CURRENT, SMB1351_PRE_MASK,
					   FIELD_PREP(SMB1351_PRE_MASK, i));
		if (!ret)
			ret = smb1351_write_masked(client, SMB1351_FUNCTION2, SMB1351_PRE_TO_FAST,
						   SMB1351_PRE_TO_FAST);
	} else {
		i = osborn_pl_floor(osborn_smb1351_fcc_fast, ARRAY_SIZE(osborn_smb1351_fcc_fast), ua);
		/* Prepare the fast selector before switching out of precharge. */
		ret = smb1351_write_masked(client, SMB1351_CHG_CURRENT, SMB1351_FAST_MASK,
					   FIELD_PREP(SMB1351_FAST_MASK, i));
		if (!ret)
			ret = smb1351_write_masked(client, SMB1351_FUNCTION2, SMB1351_PRE_TO_FAST, 0);
	}
	if (!ret)
		pl->requested_fcc = ua;
	return ret;
}

static int smb1351_set_fv(struct smb1351_parallel *pl, unsigned int uv)
{
	int ret;

	if (pl->active || pl->vfloat_mv <= 0 || uv < 3500000 ||
	    uv > pl->vfloat_mv * 1000U || uv > 4400000 || (uv - 3500000) % 20000)
		return -EINVAL;
	ret = smb1351_write_masked(pl->client, SMB1351_VFLOAT, SMB1351_VFLOAT_MASK,
				   (uv - 3500000) / 20000);
	if (!ret)
		pl->requested_fv = uv;
	return ret;
}

static int smb1351_managed_suspend(struct smb1351_parallel *pl)
{
	int ret = smb1351_read(pl->client, SMB1351_VERSION);

	if (ret >= 0)
		ret = ret & SMB1350_ID ? -ENODEV : smb1351_suspend_input(pl->client);

	/* An unsuccessful suspend must never be interpreted as confirmed off. */
	pl->active = false;
	pl->requested_icl = 0;
	pl->requested_fcc = 0;
	pl->requested_fv = 0;
	pl->configured = false;
	return ret;
}

static bool smb1351_valid_input(struct smb1351_parallel *pl)
{
	struct power_supply *battery;
	union power_supply_propval value;
	int ret;

	ret = power_supply_get_property_from_supplier(pl->psy, POWER_SUPPLY_PROP_USB_TYPE, &value);
	if (ret || value.intval != POWER_SUPPLY_USB_TYPE_DCP)
		return false;
	ret = power_supply_get_property_from_supplier(pl->psy, POWER_SUPPLY_PROP_STATUS, &value);
	if (ret || value.intval != POWER_SUPPLY_STATUS_CHARGING)
		return false;
	/* This driver never adds a slave share to the PM660 settled budget. */
	ret = power_supply_get_property_from_supplier(pl->psy, POWER_SUPPLY_PROP_CURRENT_MAX, &value);
	if (!pl->managed && (ret || value.intval <= 1400000))
		return false;
	ret = power_supply_get_property_from_supplier(pl->psy, POWER_SUPPLY_PROP_HEALTH, &value);
	if (ret || value.intval != POWER_SUPPLY_HEALTH_GOOD)
		return false;
	battery = power_supply_get_by_name("battery");
	if (!battery)
		return false;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_PRESENT, &value);
	if (!ret && value.intval)
		ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP, &value);
	else
		ret = -ENODATA;
	power_supply_put(battery);
	return !ret && value.intval > 150 && value.intval < 450;
}

static void smb1351_guard_work(struct work_struct *work)
{
	struct smb1351_parallel *pl = container_of(to_delayed_work(work),
						  struct smb1351_parallel, check);
	struct i2c_client *client = pl->client;
	union power_supply_propval online;
	int phase, fv, ret;

	guard(mutex)(&pl->lock);
	ret = smb1351_read(client, SMB1351_VERSION);
	if (ret < 0 || (ret & SMB1350_ID)) {
		pl->configured = false;
		goto again;
	}
	if (pl->managed) {
		/* Never enable from a notification, even if the primary is charging. */
		if (pl->active) {
			phase = smb1351_read(client, SMB1351_CHARGE_STATUS);
			fv = smb1351_read(client, SMB1351_FLOAT_STATUS);
			if (phase < 0 || fv < 0 || (phase & SMB1351_STATUS_OTG) ||
			    (fv & SMB1351_HARD_TEMP) ||
			    FIELD_GET(SMB1351_VFLOAT_MASK, fv) > SMB1351_FLOAT_MAX_CODE ||
			    !smb1351_valid_input(pl)) {
				ret = smb1351_managed_suspend(pl);
				if (ret)
					dev_err_ratelimited(&client->dev, "Managed guard suspend failed: %d\n", ret);
			}
		} else if (!pl->configured) {
			ret = smb1351_suspend_input(client);
			if (ret)
				dev_err_ratelimited(&client->dev, "Initial managed suspend failed: %d\n", ret);
		}
		goto again;
	}
	if (!READ_ONCE(pl->configured)) {
		ret = smb1351_apply_config(pl);
		if (ret) {
			dev_err_ratelimited(&client->dev,
					    "Parallel charger configuration failed: %d\n", ret);
			goto again;
		}
	}
	if (pl->monitor_only) {
		ret = smb1351_suspend_input(client);
		if (ret)
			dev_err_ratelimited(&client->dev, "Cannot verify auxiliary input suspend: %d\n", ret);
		goto again;
	}
	phase = smb1351_read(client, SMB1351_CHARGE_STATUS);
	if (phase >= 0 && ((phase & SMB1351_HOLD_OFF) || !(phase & SMB1351_CHARGE_PHASE)))
		goto again;
	fv = smb1351_read(client, SMB1351_FLOAT_STATUS);
	if (!READ_ONCE(pl->skin_limited) && phase >= 0 && fv >= 0 && (fv & GENMASK(5, 0)) <= SMB1351_FLOAT_MAX_CODE &&
	    smb1351_valid_input(pl))
		goto again;

	ret = smb1351_suspend_input(client);
	if (ret) {
		dev_err_ratelimited(&client->dev, "Parallel input suspend failed: %d\n", ret);
	} else if (!pl->inhibited) {
		pl->inhibited = true;
		dev_info(&client->dev, "Parallel input suspended (phase=%d fv=%d)\n", phase, fv);
		power_supply_changed(pl->psy);
	}
again:
	/* The primary's plug IRQ restarts sampling on the next connection. */
	ret = power_supply_get_property_from_supplier(pl->psy, POWER_SUPPLY_PROP_ONLINE, &online);
	if (!ret && !online.intval)
		return;
	queue_delayed_work(system_freezable_wq, &pl->check, msecs_to_jiffies(2000));
}

static void smb1351_supplier_changed(struct power_supply *psy)
{
	struct smb1351_parallel *pl = power_supply_get_drvdata(psy);

	mod_delayed_work(system_freezable_wq, &pl->check, 0);
}

/* Internal PM660 vote; clearing it never enables the external charger. */
static int smb1351_set(struct power_supply *psy, enum power_supply_property prop,
		       const union power_supply_propval *val)
{
	struct smb1351_parallel *pl = power_supply_get_drvdata(psy);
	int ret, status, fv, cmd;
	bool inhibit;

	guard(mutex)(&pl->lock);
	if (!pl->managed) {
		if (prop != POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR)
			return -EINVAL;
		inhibit = val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		if (!inhibit && val->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO)
			return -EINVAL;
		if (READ_ONCE(pl->skin_limited) != inhibit) {
			WRITE_ONCE(pl->skin_limited, inhibit);
			mod_delayed_work(system_freezable_wq, &pl->check, 0);
		}
		return 0;
	}
	if (prop == POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR &&
	    val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE)
		return smb1351_managed_suspend(pl);

	status = smb1351_read(pl->client, SMB1351_VERSION);
	if (status < 0 || status & SMB1350_ID)
		return status < 0 ? status : -ENODEV;
	if (!pl->configured) {
		if (pl->active)
			return -EIO;
		ret = smb1351_apply_config(pl);
		if (ret)
			return ret;
	}
	ret = smb1351_set_bits(pl->client, SMB1351_CMD_ACCESS, SMB1351_CFG_WRITABLE);
	if (ret)
		return ret;
	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return val->intval < 0 ? -EINVAL : smb1351_set_icl(pl, val->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		ret = val->intval < 0 ? -EINVAL : smb1351_set_fcc(pl, val->intval);
		if (ret && pl->active)
			smb1351_managed_suspend(pl);
		return ret;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		return val->intval < 0 ? -EINVAL : smb1351_set_fv(pl, val->intval);
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		if (val->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO || pl->active ||
		    !pl->requested_icl || !pl->requested_fcc || !pl->requested_fv ||
		    !smb1351_valid_input(pl))
			return -EINVAL;
		cmd = smb1351_read(pl->client, SMB1351_CMD_CHG);
		fv = smb1351_read(pl->client, SMB1351_FLOAT_STATUS);
		status = smb1351_read(pl->client, SMB1351_CHARGE_STATUS);
		if (cmd < 0 || fv < 0 || status < 0 ||
		    cmd & SMB1351_CMD_OTG || status & SMB1351_STATUS_OTG ||
		    fv & SMB1351_HARD_TEMP)
			return -EIO;
		ret = smb1351_write_masked(pl->client, SMB1351_CMD_INPUT, SMB1351_SUSPEND, 0);
		if (ret) {
			smb1351_managed_suspend(pl);
			return ret;
		}
		pl->active = true;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc smb1351_desc = {
	.name = "parallel",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE),
	.properties = smb1351_props,
	.num_properties = ARRAY_SIZE(smb1351_props),
	.get_property = smb1351_get,
	.set_property = smb1351_set,
	.external_power_changed = smb1351_supplier_changed,
};

static void smb1351_stop_work(void *data)
{
	struct smb1351_parallel *pl = data;

	disable_delayed_work_sync(&pl->check);
	guard(mutex)(&pl->lock);
	if (pl->managed)
		smb1351_managed_suspend(pl);
}

static int smb1351_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = { .fwnode = dev_fwnode(&client->dev) };
	struct smb1351_parallel *pl;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;
	pl = devm_kzalloc(&client->dev, sizeof(*pl), GFP_KERNEL);
	if (!pl)
		return -ENOMEM;
	pl->client = client;
	mutex_init(&pl->lock);
	pl->managed = of_property_read_bool(client->dev.of_node, "smartisan,parallel-controlled");
	pl->monitor_only = of_property_read_bool(client->dev.of_node, "smartisan,monitor-only");
	pl->vfloat_mv = -EINVAL;
	pl->recharge_mv = -EINVAL;
	pl->parallel_pin_polarity = SMB1351_EN_BY_PIN_LOW;
	if (client->dev.of_node) {
		of_property_read_u32(client->dev.of_node, "qcom,float-voltage-mv",
				     (u32 *)&pl->vfloat_mv);
		of_property_read_u32(client->dev.of_node, "qcom,recharge-mv",
				     (u32 *)&pl->recharge_mv);
		if (pl->vfloat_mv != -EINVAL &&
		    (pl->vfloat_mv < 3500 || pl->vfloat_mv > 4500 ||
		     (pl->vfloat_mv - 3500) % 20))
			return -EINVAL;
		if (pl->recharge_mv != -EINVAL && pl->recharge_mv < 0)
			return -EINVAL;
		if (!of_property_read_u32(client->dev.of_node,
					  "qcom,parallel-en-pin-polarity", &ret))
			pl->parallel_pin_polarity = ret ? SMB1351_EN_BY_PIN_HIGH :
								 SMB1351_EN_BY_PIN_LOW;
		pl->external_current_sense = of_property_read_bool(client->dev.of_node,
								"qcom,parallel-external-current-sense");
	}
	if (pl->managed && (pl->monitor_only || pl->external_current_sense ||
			    pl->parallel_pin_polarity != SMB1351_EN_BY_PIN_HIGH ||
			    pl->vfloat_mv != 4400 || pl->recharge_mv != 100))
		return -EINVAL;
	i2c_set_clientdata(client, pl);
	cfg.drv_data = pl;
	INIT_DELAYED_WORK(&pl->check, smb1351_guard_work);
	/* Power-supply notifications may arrive as soon as registration begins. */
	disable_delayed_work_sync(&pl->check);
	pl->psy = devm_power_supply_register(&client->dev, &smb1351_desc, &cfg);
	if (IS_ERR(pl->psy))
		return PTR_ERR(pl->psy);
	ret = devm_add_action_or_reset(&client->dev, smb1351_stop_work, pl);
	if (ret)
		return ret;
	enable_delayed_work(&pl->check);
	queue_delayed_work(system_freezable_wq, &pl->check, 0);
	return 0;
}

static void smb1351_shutdown(struct i2c_client *client)
{
	struct smb1351_parallel *pl = i2c_get_clientdata(client);

	if (pl && pl->managed)
		smb1351_stop_work(pl);
}

static const struct of_device_id smb1351_match[] = {
	{ .compatible = "smartisan,osborn-smb1351" },
	{}
};
MODULE_DEVICE_TABLE(of, smb1351_match);

static struct i2c_driver smb1351_driver = {
	.driver = {
		.name = "smb1351-monitor",
		.of_match_table = smb1351_match,
	},
	.probe = smb1351_probe,
	.shutdown = smb1351_shutdown,
};
module_i2c_driver(smb1351_driver);

MODULE_DESCRIPTION("SMB1351 parallel charger status");
MODULE_LICENSE("GPL");
