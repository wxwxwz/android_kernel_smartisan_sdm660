// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2019 The Linux Foundation. All rights reserved.
 * Copyright (c) 2023, Linaro Ltd.
 * Author: Casey Connolly <casey.connolly@linaro.org>
 *
 * This driver is for the switch-mode battery charger and boost
 * hardware found in pmi8998 and related PMICs.
 */

#include <linux/atomic.h>
#include <linux/backlight.h>
#include <linux/bits.h>
#include <linux/devm-helpers.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/pmic-voter.h>
#include <linux/pm.h>
#include <linux/jiffies.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/qpnp/qpnp-revid.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include "osborn-charge-policy.h"
#include "osborn-parallel-policy.h"
#include "osborn-storm.h"

/* clang-format off */
#define BATTERY_CHARGER_STATUS_1			0x06
#define BVR_INITIAL_RAMP_BIT				BIT(7)
#define CC_SOFT_TERMINATE_BIT				BIT(6)
#define STEP_CHARGING_STATUS_SHIFT			3
#define STEP_CHARGING_STATUS_MASK			GENMASK(5, 3)
#define BATTERY_CHARGER_STATUS_MASK			GENMASK(2, 0)

#define BATTERY_CHARGER_STATUS_2			0x07
#define INPUT_CURRENT_LIMITED_BIT			BIT(7)
#define CHARGER_ERROR_STATUS_SFT_EXPIRE_BIT		BIT(6)
#define CHARGER_ERROR_STATUS_BAT_OV_BIT			BIT(5)
#define CHARGER_ERROR_STATUS_BAT_TERM_MISSING_BIT	BIT(4)
#define BAT_TEMP_STATUS_MASK				GENMASK(3, 0)
#define BAT_TEMP_STATUS_SOFT_LIMIT_MASK			GENMASK(3, 2)
#define BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT		BIT(3)
#define BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT		BIT(2)
#define BAT_TEMP_STATUS_TOO_HOT_BIT			BIT(1)
#define BAT_TEMP_STATUS_TOO_COLD_BIT			BIT(0)

#define BATTERY_CHARGER_STATUS_4			0x0A
#define CHARGE_CURRENT_POST_JEITA_MASK			GENMASK(7, 0)

#define BATTERY_CHARGER_STATUS_7			0x0D
#define ENABLE_TRICKLE_BIT				BIT(7)
#define ENABLE_PRE_CHARGING_BIT				BIT(6)
#define ENABLE_FAST_CHARGING_BIT			BIT(5)
#define ENABLE_FULLON_MODE_BIT				BIT(4)
#define TOO_COLD_ADC_BIT				BIT(3)
#define TOO_HOT_ADC_BIT					BIT(2)
#define HOT_SL_ADC_BIT					BIT(1)
#define COLD_SL_ADC_BIT					BIT(0)

#define CHARGING_ENABLE_CMD				0x42
#define CHARGING_ENABLE_CMD_BIT				BIT(0)

#define CHGR_CFG2					0x51
#define CHG_EN_SRC_BIT					BIT(7)
#define CHG_EN_POLARITY_BIT				BIT(6)
#define PRETOFAST_TRANSITION_CFG_BIT			BIT(5)
#define BAT_OV_ECC_BIT					BIT(4)
#define I_TERM_BIT					BIT(3)
#define AUTO_RECHG_BIT					BIT(2)
#define EN_ANALOG_DROP_IN_VBATT_BIT			BIT(1)
#define CHARGER_INHIBIT_BIT				BIT(0)

#define PRE_CHARGE_CURRENT_CFG				0x60
#define PRE_CHARGE_CURRENT_SETTING_MASK			GENMASK(5, 0)

#define FAST_CHARGE_CURRENT_CFG				0x61
#define FAST_CHARGE_CURRENT_SETTING_MASK		GENMASK(7, 0)

#define FLOAT_VOLTAGE_CFG				0x70
#define FLOAT_VOLTAGE_SETTING_MASK			GENMASK(7, 0)

#define FG_UPDATE_CFG_2_SEL				0x7D
#define SOC_LT_OTG_THRESH_SEL_BIT			BIT(3)
#define SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(2)
#define VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(1)
#define IBT_LT_CHG_TERM_THRESH_SEL_BIT			BIT(0)

#define JEITA_EN_CFG					0x90
#define JEITA_EN_HARDLIMIT_BIT				BIT(4)
#define JEITA_EN_HOT_SL_FCV_BIT				BIT(3)
#define JEITA_EN_COLD_SL_FCV_BIT			BIT(2)
#define JEITA_EN_HOT_SL_CCC_BIT				BIT(1)
#define JEITA_EN_COLD_SL_CCC_BIT			BIT(0)

#define INT_RT_STS					0x310
#define TYPE_C_CHANGE_RT_STS_BIT			BIT(7)
#define USBIN_ICL_CHANGE_RT_STS_BIT			BIT(6)
#define USBIN_SOURCE_CHANGE_RT_STS_BIT			BIT(5)
#define USBIN_PLUGIN_RT_STS_BIT				BIT(4)
#define USBIN_OV_RT_STS_BIT				BIT(3)
#define USBIN_UV_RT_STS_BIT				BIT(2)
#define USBIN_LT_3P6V_RT_STS_BIT			BIT(1)
#define USBIN_COLLAPSE_RT_STS_BIT			BIT(0)

#define OTG_CFG						0x153
#define OTG_RESERVED_MASK				GENMASK(7, 6)
#define DIS_OTG_ON_TLIM_BIT				BIT(5)
#define QUICKSTART_OTG_FASTROLESWAP_BIT			BIT(4)
#define INCREASE_DFP_TIME_BIT				BIT(3)
#define ENABLE_OTG_IN_DEBUG_MODE_BIT			BIT(2)
#define OTG_EN_SRC_CFG_BIT				BIT(1)
#define CONCURRENT_MODE_CFG_BIT				BIT(0)

#define OTG_ENG_OTG_CFG					0x1C0
#define ENG_BUCKBOOST_HALT1_8_MODE_BIT			BIT(0)

#define APSD_STATUS					0x307
#define APSD_STATUS_7_BIT				BIT(7)
#define HVDCP_CHECK_TIMEOUT_BIT				BIT(6)
#define SLOW_PLUGIN_TIMEOUT_BIT				BIT(5)
#define ENUMERATION_DONE_BIT				BIT(4)
#define VADP_CHANGE_DONE_AFTER_AUTH_BIT			BIT(3)
#define QC_AUTH_DONE_STATUS_BIT				BIT(2)
#define QC_CHARGER_BIT					BIT(1)
#define APSD_DTC_STATUS_DONE_BIT			BIT(0)

#define APSD_RESULT_STATUS				0x308
#define ICL_OVERRIDE_LATCH_BIT				BIT(7)
#define APSD_RESULT_STATUS_MASK				GENMASK(6, 0)
#define QC_3P0_BIT					BIT(6)
#define QC_2P0_BIT					BIT(5)
#define FLOAT_CHARGER_BIT				BIT(4)
#define DCP_CHARGER_BIT					BIT(3)
#define CDP_CHARGER_BIT					BIT(2)
#define OCP_CHARGER_BIT					BIT(1)
#define SDP_CHARGER_BIT					BIT(0)

#define TYPE_C_STATUS_1					0x30B
#define UFP_TYPEC_MASK					GENMASK(7, 5)
#define UFP_TYPEC_RDSTD_BIT				BIT(7)
#define UFP_TYPEC_RD1P5_BIT				BIT(6)
#define UFP_TYPEC_RD3P0_BIT				BIT(5)
#define UFP_TYPEC_FMB_255K_BIT				BIT(4)
#define UFP_TYPEC_FMB_301K_BIT				BIT(3)
#define UFP_TYPEC_FMB_523K_BIT				BIT(2)
#define UFP_TYPEC_FMB_619K_BIT				BIT(1)
#define UFP_TYPEC_OPEN_OPEN_BIT				BIT(0)

#define TYPE_C_STATUS_2					0x30C
#define DFP_RA_OPEN_BIT					BIT(7)
#define TIMER_STAGE_BIT					BIT(6)
#define EXIT_UFP_MODE_BIT				BIT(5)
#define EXIT_DFP_MODE_BIT				BIT(4)
#define DFP_TYPEC_MASK					GENMASK(3, 0)
#define DFP_RD_OPEN_BIT					BIT(3)
#define DFP_RD_RA_VCONN_BIT				BIT(2)
#define DFP_RD_RD_BIT					BIT(1)
#define DFP_RA_RA_BIT					BIT(0)

#define TYPE_C_STATUS_3					0x30D
#define ENABLE_BANDGAP_BIT				BIT(7)
#define U_USB_GND_NOVBUS_BIT				BIT(6)
#define U_USB_FLOAT_NOVBUS_BIT				BIT(5)
#define U_USB_GND_BIT					BIT(4)
#define U_USB_FMB1_BIT					BIT(3)
#define U_USB_FLOAT1_BIT				BIT(2)
#define U_USB_FMB2_BIT					BIT(1)
#define U_USB_FLOAT2_BIT				BIT(0)

#define TYPE_C_STATUS_4					0x30E
#define UFP_DFP_MODE_STATUS_BIT				BIT(7)
#define TYPEC_VBUS_STATUS_BIT				BIT(6)
#define TYPEC_VBUS_ERROR_STATUS_BIT			BIT(5)
#define TYPEC_DEBOUNCE_DONE_STATUS_BIT			BIT(4)
#define TYPEC_UFP_AUDIO_ADAPT_STATUS_BIT		BIT(3)
#define TYPEC_VCONN_OVERCURR_STATUS_BIT			BIT(2)
#define CC_ORIENTATION_BIT				BIT(1)
#define CC_ATTACHED_BIT					BIT(0)

#define TYPE_C_STATUS_5					0x30F
#define TRY_SOURCE_FAILED_BIT				BIT(6)
#define TRY_SINK_FAILED_BIT				BIT(5)
#define TIMER_STAGE_2_BIT				BIT(4)
#define TYPEC_LEGACY_CABLE_STATUS_BIT			BIT(3)
#define TYPEC_NONCOMP_LEGACY_CABLE_STATUS_BIT		BIT(2)
#define TYPEC_TRYSOURCE_DETECT_STATUS_BIT		BIT(1)
#define TYPEC_TRYSINK_DETECT_STATUS_BIT			BIT(0)

#define CMD_APSD					0x341
#define ICL_OVERRIDE_BIT				BIT(1)
#define APSD_RERUN_BIT					BIT(0)

#define TYPE_C_CFG					0x358
#define APSD_START_ON_CC_BIT				BIT(7)
#define WAIT_FOR_APSD_BIT				BIT(6)
#define FACTORY_MODE_DETECTION_EN_BIT			BIT(5)
#define FACTORY_MODE_ICL_3A_4A_BIT			BIT(4)
#define FACTORY_MODE_DIS_CHGING_CFG_BIT			BIT(3)
#define SUSPEND_NON_COMPLIANT_CFG_BIT			BIT(2)
#define VCONN_OC_CFG_BIT				BIT(1)
#define TYPE_C_OR_U_USB_BIT				BIT(0)

#define TYPE_C_CFG_2					0x359
#define TYPE_C_DFP_CURRSRC_MODE_BIT			BIT(7)
#define DFP_CC_1P4V_OR_1P6V_BIT				BIT(6)
#define VCONN_SOFTSTART_CFG_MASK			GENMASK(5, 4)
#define EN_TRY_SOURCE_MODE_BIT				BIT(3)
#define USB_FACTORY_MODE_ENABLE_BIT			BIT(2)
#define TYPE_C_UFP_MODE_BIT				BIT(1)
#define EN_80UA_180UA_CUR_SOURCE_BIT			BIT(0)

#define TYPE_C_CFG_3					0x35A
#define TVBUS_DEBOUNCE_BIT				BIT(7)
#define TYPEC_LEGACY_CABLE_INT_EN_BIT			BIT(6)
#define TYPEC_NONCOMPLIANT_LEGACY_CABLE_INT_EN_B	BIT(5)
#define TYPEC_TRYSOURCE_DETECT_INT_EN_BIT		BIT(4)
#define TYPEC_TRYSINK_DETECT_INT_EN_BIT			BIT(3)
#define EN_TRYSINK_MODE_BIT				BIT(2)
#define EN_LEGACY_CABLE_DETECTION_BIT			BIT(1)
#define ALLOW_PD_DRING_UFP_TCCDB_BIT			BIT(0)

#define USBIN_OPTIONS_1_CFG				0x362
#define CABLE_R_SEL_BIT					BIT(7)
#define HVDCP_AUTH_ALG_EN_CFG_BIT			BIT(6)
#define HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT		BIT(5)
#define INPUT_PRIORITY_BIT				BIT(4)
#define AUTO_SRC_DETECT_BIT				BIT(3)
#define HVDCP_EN_BIT					BIT(2)
#define VADP_INCREMENT_VOLTAGE_LIMIT_BIT		BIT(1)
#define VADP_TAPER_TIMER_EN_BIT				BIT(0)

#define USBIN_OPTIONS_2_CFG				0x363
#define WIPWR_RST_EUD_CFG_BIT				BIT(7)
#define SWITCHER_START_CFG_BIT				BIT(6)
#define DCD_TIMEOUT_SEL_BIT				BIT(5)
#define OCD_CURRENT_SEL_BIT				BIT(4)
#define SLOW_PLUGIN_TIMER_EN_CFG_BIT			BIT(3)
#define FLOAT_OPTIONS_MASK				GENMASK(2, 0)
#define FLOAT_DIS_CHGING_CFG_BIT			BIT(2)
#define SUSPEND_FLOAT_CFG_BIT				BIT(1)
#define FORCE_FLOAT_SDP_CFG_BIT				BIT(0)

#define TAPER_TIMER_SEL_CFG				0x364
#define TYPEC_SPARE_CFG_BIT				BIT(7)
#define TYPEC_DRP_DFP_TIME_CFG_BIT			BIT(5)
#define TAPER_TIMER_SEL_MASK				GENMASK(1, 0)

#define USBIN_LOAD_CFG					0x365
#define USBIN_OV_CH_LOAD_OPTION_BIT			BIT(7)
#define ICL_OVERRIDE_AFTER_APSD_BIT			BIT(4)

#define USBIN_ICL_OPTIONS				0x366
#define CFG_USB3P0_SEL_BIT				BIT(2)
#define USB51_MODE_BIT					BIT(1)
#define USBIN_MODE_CHG_BIT				BIT(0)

#define TYPE_C_INTRPT_ENB_SOFTWARE_CTRL			0x368
#define EXIT_SNK_BASED_ON_CC_BIT			BIT(7)
#define VCONN_EN_ORIENTATION_BIT			BIT(6)
#define TYPEC_VCONN_OVERCURR_INT_EN_BIT			BIT(5)
#define VCONN_EN_SRC_BIT				BIT(4)
#define VCONN_EN_VALUE_BIT				BIT(3)
#define TYPEC_POWER_ROLE_CMD_MASK			GENMASK(2, 0)
#define UFP_EN_CMD_BIT					BIT(2)
#define DFP_EN_CMD_BIT					BIT(1)
#define TYPEC_DISABLE_CMD_BIT				BIT(0)

#define USBIN_CURRENT_LIMIT_CFG				0x370
#define USBIN_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define USBIN_AICL_OPTIONS_CFG				0x380
#define SUSPEND_ON_COLLAPSE_USBIN_BIT			BIT(7)
#define USBIN_AICL_HDC_EN_BIT				BIT(6)
#define USBIN_AICL_START_AT_MAX_BIT			BIT(5)
#define USBIN_AICL_RERUN_EN_BIT				BIT(4)
#define USBIN_AICL_ADC_EN_BIT				BIT(3)
#define USBIN_AICL_EN_BIT				BIT(2)
#define USBIN_HV_COLLAPSE_RESPONSE_BIT			BIT(1)
#define USBIN_LV_COLLAPSE_RESPONSE_BIT			BIT(0)

#define USBIN_5V_AICL_THRESHOLD_CFG			0x381
#define USBIN_5V_AICL_THRESHOLD_CFG_MASK		GENMASK(2, 0)

#define USBIN_CONT_AICL_THRESHOLD_CFG			0x384
#define USBIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define DC_ENG_SSUPPLY_CFG2				0x4C1
#define ENG_SSUPPLY_IVREF_OTG_SS_MASK			GENMASK(2, 0)
#define OTG_SS_SLOW					0x3

#define DCIN_AICL_REF_SEL_CFG				0x481
#define DCIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define WI_PWR_OPTIONS					0x495
#define CHG_OK_BIT					BIT(7)
#define WIPWR_UVLO_IRQ_OPT_BIT				BIT(6)
#define BUCK_HOLDOFF_ENABLE_BIT				BIT(5)
#define CHG_OK_HW_SW_SELECT_BIT				BIT(4)
#define WIPWR_RST_ENABLE_BIT				BIT(3)
#define DCIN_WIPWR_IRQ_SELECT_BIT			BIT(2)
#define AICL_SWITCH_ENABLE_BIT				BIT(1)
#define ZIN_ICL_ENABLE_BIT				BIT(0)

#define PM660_AICL_STATUS			0x60A
#define PM660_AICL_DONE				BIT(0)
#define PM660_AICL_FAIL				BIT(1)
#define PM660_AICL_COLLAPSE			BIT(4)
#define PM660_STAT_CFG				0x690
#define PM660_STAT_SW_OVERRIDE			BIT(6)
#define PM660_MISC_CFG				0x652
#define PM660_HW_PARALLEL_BIT			BIT(3)
#define ICL_STATUS					0x607
#define INPUT_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define POWER_PATH_STATUS				0x60B
#define P_PATH_INPUT_SS_DONE_BIT			BIT(7)
#define P_PATH_USBIN_SUSPEND_STS_BIT			BIT(6)
#define P_PATH_DCIN_SUSPEND_STS_BIT			BIT(5)
#define P_PATH_USE_USBIN_BIT				BIT(4)
#define P_PATH_USE_DCIN_BIT				BIT(3)
#define P_PATH_POWER_PATH_MASK				GENMASK(2, 1)
#define P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT		BIT(0)

#define BARK_BITE_WDOG_PET				0x643
#define BARK_BITE_WDOG_PET_BIT				BIT(0)

#define WD_CFG						0x651
#define WATCHDOG_TRIGGER_AFP_EN_BIT			BIT(7)
#define BARK_WDOG_INT_EN_BIT				BIT(6)
#define BITE_WDOG_INT_EN_BIT				BIT(5)
#define SFT_AFTER_WDOG_IRQ_MASK				GENMASK(4, 3)
#define WDOG_IRQ_SFT_BIT				BIT(2)
#define WDOG_TIMER_EN_ON_PLUGIN_BIT			BIT(1)
#define WDOG_TIMER_EN_BIT				BIT(0)

#define SNARL_BARK_BITE_WD_CFG				0x653
#define BITE_WDOG_DISABLE_CHARGING_CFG_BIT		BIT(7)
#define SNARL_WDOG_TIMEOUT_MASK				GENMASK(6, 4)
#define BARK_WDOG_TIMEOUT_MASK				GENMASK(3, 2)
#define BITE_WDOG_TIMEOUT_MASK				GENMASK(1, 0)

#define AICL_RERUN_TIME_CFG				0x661
#define AICL_RERUN_TIME_MASK				GENMASK(1, 0)

#define STAT_CFG					0x690
#define STAT_SW_OVERRIDE_VALUE_BIT			BIT(7)
#define STAT_SW_OVERRIDE_CFG_BIT			BIT(6)
#define STAT_PARALLEL_OFF_DG_CFG_MASK			GENMASK(5, 4)
#define STAT_POLARITY_CFG_BIT				BIT(3)
#define STAT_PARALLEL_CFG_BIT				BIT(2)
#define STAT_FUNCTION_CFG_BIT				BIT(1)
#define STAT_IRQ_PULSING_EN_BIT				BIT(0)

#define SDP_CURRENT_UA					500000
#define CDP_CURRENT_UA					1500000
#define DCP_CURRENT_UA					1500000
#define CURRENT_MAX_UA					DCP_CURRENT_UA

/* pmi8998 registers represent current in increments of 1/40th of an amp */
#define CURRENT_SCALE_FACTOR				25000
/* clang-format on */

enum charger_status {
	TRICKLE_CHARGE = 0,
	PRE_CHARGE,
	FAST_CHARGE,
	FULLON_CHARGE,
	TAPER_CHARGE,
	TERMINATE_CHARGE,
	INHIBIT_CHARGE,
	DISABLE_CHARGE,
};

struct smb_init_register {
	u16 addr;
	u8 mask;
	u8 val;
};

/**
 * struct smb_chip - smb chip structure
 * @dev:		Device reference for power_supply
 * @name:		The platform device name
 * @base:		Base address for smb registers
 * @regmap:		Register map
 * @batt_info:		Battery data from DT
 * @status_change_work: Worker to handle plug/unplug events
 * @cable_irq:		USB plugin IRQ
 * @wakeup_enabled:	If the cable IRQ will cause a wakeup
 * @usb_in_i_chan:	USB_IN current measurement channel
 * @usb_in_v_chan:	USB_IN voltage measurement channel
 * @chg_psy:		Charger power supply instance
 */
/* Only values written by this connection's thermal policy may be restored. */
struct pm660_limit {
	unsigned int before, applied;
	bool owned;
};

struct pm660_parallel {
	struct pm660_limit reserve;
	struct osborn_pl_plan plan;
	unsigned int observation_icl, observation_fcc, observation_fv;
	unsigned long observed_since, started, taper_next;
	unsigned int taper_pct;
	bool enabled, active, reserved, fault, taper_done, tapering;
};

struct pm660_skin {
	struct iio_channel *sensor;
	u32 trips[7], clear[7], fcc[8], icl[5][11];
	unsigned int level, daemon_level;
	bool battery_policy;
	bool warm_pause;
	bool high_ocv;
	struct votable *fcc_votable;
	enum osborn_jeita jeita;
	int source, generation;
	atomic_t plug_events;
	struct pm660_limit fcc_vote, icl_vote, enable_vote, fv_vote;
	struct pm660_parallel parallel;
	struct mutex storm_lock;
	struct osborn_storm storm;
};
struct smb_chip {
	struct device *dev;
	const char *name;
	unsigned int base;
	struct regmap *regmap;
	struct power_supply_battery_info *batt_info;

	struct delayed_work status_change_work;
	int cable_irq;
	bool wakeup_enabled;

	struct iio_channel *usb_in_i_chan;
	struct iio_channel *usb_in_v_chan;

	struct power_supply *chg_psy;
	struct pm660_skin *skin;
};

static enum power_supply_property smb_properties[] = {
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_CHARGE_DONE,
};

static int smb_get_prop_usb_online(struct smb_chip *chip, int *val)
{
	unsigned int stat;
	int rc;

	rc = regmap_read(chip->regmap, chip->base + POWER_PATH_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read power path status: %d\n", rc);
		return rc;
	}

	*val = (stat & P_PATH_USE_USBIN_BIT) &&
	       (stat & P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT);
	return 0;
}

/*
 * Qualcomm "automatic power source detection" aka APSD
 * tells us what type of charger we're connected to.
 */
static int smb_apsd_get_charger_type(struct smb_chip *chip, int *val)
{
	unsigned int apsd_stat, stat;
	int usb_online = 0;
	int rc;

	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		*val = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		return rc;
	}

	rc = regmap_read(chip->regmap, chip->base + APSD_STATUS, &apsd_stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd status, rc = %d", rc);
		return rc;
	}
	if (!(apsd_stat & APSD_DTC_STATUS_DONE_BIT)) {
		dev_dbg(chip->dev, "Apsd not ready");
		return -EAGAIN;
	}

	rc = regmap_read(chip->regmap, chip->base + APSD_RESULT_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd result, rc = %d", rc);
		return rc;
	}

	stat &= APSD_RESULT_STATUS_MASK;

	if (of_device_is_compatible(chip->dev->of_node, "smartisan,osborn-smb2")) {
		switch (stat) {
		case DCP_CHARGER_BIT:
		case DCP_CHARGER_BIT | QC_2P0_BIT:
		case DCP_CHARGER_BIT | QC_3P0_BIT:
			*val = POWER_SUPPLY_USB_TYPE_DCP;
			break;
		case CDP_CHARGER_BIT:
			*val = POWER_SUPPLY_USB_TYPE_CDP;
			break;
		case FLOAT_CHARGER_BIT: /* Board float-option=2, USB SDP fallback. */
		case SDP_CHARGER_BIT:
			*val = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		default:
			*val = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		}
		return 0;
	}
	if (stat & CDP_CHARGER_BIT)
		*val = POWER_SUPPLY_USB_TYPE_CDP;
	else if (stat & (DCP_CHARGER_BIT | OCP_CHARGER_BIT | FLOAT_CHARGER_BIT))
		*val = POWER_SUPPLY_USB_TYPE_DCP;
	else /* SDP_CHARGER_BIT (or others) */
		*val = POWER_SUPPLY_USB_TYPE_SDP;

	return 0;
}

/* APSD detection reports the protocol. USBIN voltage is measured separately. */
static const char *pm660_apsd_protocol(u8 status, u8 result)
{
	if (!(status & APSD_DTC_STATUS_DONE_BIT))
		return "pending";
	switch (result & APSD_RESULT_STATUS_MASK) {
	case DCP_CHARGER_BIT | QC_3P0_BIT:
		return (status & QC_CHARGER_BIT) ? "HVDCP3" : "pending";
	case DCP_CHARGER_BIT | QC_2P0_BIT:
		return (status & QC_CHARGER_BIT) ? "HVDCP2" : "pending";
	case DCP_CHARGER_BIT:
		return "DCP";
	case CDP_CHARGER_BIT:
		return "CDP";
	case SDP_CHARGER_BIT:
		return "SDP";
	case OCP_CHARGER_BIT:
		return "OCP";
	case FLOAT_CHARGER_BIT:
		return "FLOAT";
	default:
		return "unknown";
	}
}

static ssize_t apsd_protocol_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct smb_chip *chip = power_supply_get_drvdata(to_power_supply(dev));
	u8 apsd[2];
	int ret, online;

	ret = smb_get_prop_usb_online(chip, &online);
	if (ret)
		return ret;
	if (!online)
		return sysfs_emit(buf, "offline\n");
	ret = regmap_bulk_read(chip->regmap, chip->base + APSD_STATUS, apsd, sizeof(apsd));
	if (ret)
		return ret;
	return sysfs_emit(buf, "%s\n", pm660_apsd_protocol(apsd[0], apsd[1]));
}
static DEVICE_ATTR_RO(apsd_protocol);

static ssize_t skin_thermal_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct smb_chip *chip = power_supply_get_drvdata(to_power_supply(dev));

	if (!chip->skin)
		return -ENODATA;
	return sysfs_emit(buf, "%u\n", READ_ONCE(chip->skin->level));
}
static DEVICE_ATTR_RO(skin_thermal_level);

/* Original thermal daemon supplies levels 0..7, not a fixed ADC trip table. */
static ssize_t system_temp_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct smb_chip *chip = power_supply_get_drvdata(to_power_supply(dev));

	if (!chip->skin || !chip->skin->battery_policy)
		return -ENODATA;
	return sysfs_emit(buf, "%u\n", READ_ONCE(chip->skin->daemon_level));
}

static ssize_t system_temp_level_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct smb_chip *chip = power_supply_get_drvdata(to_power_supply(dev));
	unsigned int level;
	int ret;

	if (!chip->skin || !chip->skin->battery_policy)
		return -EOPNOTSUPP;
	ret = kstrtouint(buf, 0, &level);
	if (ret)
		return ret;
	WRITE_ONCE(chip->skin->daemon_level, min(level, 7U));
	mod_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	return count;
}
static DEVICE_ATTR_RW(system_temp_level);

static ssize_t parallel_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct smb_chip *chip = power_supply_get_drvdata(to_power_supply(dev));
	struct pm660_parallel *pl;

	if (!chip->skin || !chip->skin->parallel.enabled)
		return sysfs_emit(buf, "disabled\n");
	pl = &chip->skin->parallel;
	return sysfs_emit(buf, "%s main_icl=%u slave_icl=%u slave_fcc=%u budget=%u\n",
			  READ_ONCE(pl->fault) ? "fault" :
			  READ_ONCE(pl->active) ? "active" :
			  READ_ONCE(pl->reserved) ? "reserved" :
			  READ_ONCE(pl->taper_done) ? "taper-complete" : "waiting",
			  READ_ONCE(pl->plan.main_icl_ua), READ_ONCE(pl->plan.slave_icl_ua),
			  READ_ONCE(pl->plan.slave_fcc_ua), READ_ONCE(pl->plan.budget_ua));
}
static DEVICE_ATTR_RO(parallel_status);

static struct attribute *pm660_attrs[] = {
	&dev_attr_apsd_protocol.attr,
	&dev_attr_skin_thermal_level.attr,
	&dev_attr_system_temp_level.attr,
	&dev_attr_parallel_status.attr,
	NULL
};
ATTRIBUTE_GROUPS(pm660);

static int pm660_input(struct smb_chip *chip);

/* The Osborn battery reports a JEITA warm pause as charging in the UI.
 * This state is never used to enable charging or select a charge limit.
 */
static int smb_get_prop_status(struct smb_chip *chip, int *val)
{
	bool stock = chip->skin && chip->skin->battery_policy;
	unsigned int enabled;
	unsigned char stat[2];
	int usb_online = 0;
	int rc;

	if (stock) {
		/* qpnp-smb2: no real_charger_type before source detection. */
		rc = pm660_input(chip);
		if (!rc || rc == -ENOLINK) {
			*val = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
		if (rc < 0)
			return rc;
	}
	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (rc)
		return rc;
	if (!usb_online && !stock) {
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		return rc;
	}

	rc = regmap_bulk_read(chip->regmap,
			      chip->base + BATTERY_CHARGER_STATUS_1, &stat, 2);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read charging status ret=%d\n",
			rc);
		return rc;
	}

	if (stat[1] & CHARGER_ERROR_STATUS_BAT_OV_BIT) {
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	}

	stat[0] = stat[0] & BATTERY_CHARGER_STATUS_MASK;
	if (!usb_online && stat[0] != TERMINATE_CHARGE && stat[0] != INHIBIT_CHARGE) {
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	switch (stat[0]) {
	case TRICKLE_CHARGE:
	case PRE_CHARGE:
	case FAST_CHARGE:
	case FULLON_CHARGE:
	case TAPER_CHARGE:
		if (stock) {
			/* SMB2 can report a phase after all charge paths were gated. */
			rc = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_7,
					 &enabled);
			if (rc)
				return rc;
			if (!(enabled & (ENABLE_TRICKLE_BIT | ENABLE_PRE_CHARGING_BIT |
					 ENABLE_FAST_CHARGING_BIT | ENABLE_FULLON_MODE_BIT)) &&
			    !READ_ONCE(chip->skin->warm_pause)) {
				*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
				return 0;
			}
		}
		*val = POWER_SUPPLY_STATUS_CHARGING;
		return 0;
	case DISABLE_CHARGE:
		*val = stock && READ_ONCE(chip->skin->warm_pause) ?
			POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case TERMINATE_CHARGE:
	case INHIBIT_CHARGE:
		*val = POWER_SUPPLY_STATUS_FULL;
		return rc;
	default:
		*val = POWER_SUPPLY_STATUS_UNKNOWN;
		return rc;
	}
}

/* SmartisanOS exposes charge_done only for the terminated-charge state. */
static int smb_get_prop_charge_done(struct smb_chip *chip, int *val)
{
	unsigned int stat;
	int rc;

	rc = regmap_read(chip->regmap,
			 chip->base + BATTERY_CHARGER_STATUS_1, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read charging status: %d\n", rc);
		return rc;
	}

	*val = (stat & BATTERY_CHARGER_STATUS_MASK) == TERMINATE_CHARGE;
	return 0;
}

static inline int smb_get_current_limit(struct smb_chip *chip,
					 unsigned int *val)
{
	int rc = regmap_read(chip->regmap, chip->base + ICL_STATUS, val);

	if (rc >= 0)
		*val *= CURRENT_SCALE_FACTOR;
	return rc;
}

static int smb_set_current_limit(struct smb_chip *chip, unsigned int val)
{
	unsigned char val_raw;

	if (val > 4800000) {
		dev_err(chip->dev,
			"Can't set current limit higher than 4800000uA");
		return -EINVAL;
	}
	val_raw = val / CURRENT_SCALE_FACTOR;

	return regmap_write(chip->regmap, chip->base + USBIN_CURRENT_LIMIT_CFG,
			    val_raw);
}

static void smb_status_change_work(struct work_struct *work)
{
	unsigned int charger_type, current_ua;
	int usb_online = 0;
	int count, rc;
	struct smb_chip *chip;

	chip = container_of(work, struct smb_chip, status_change_work.work);

	smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online)
		return;

	for (count = 0; count < 3; count++) {
		dev_dbg(chip->dev, "get charger type retry %d\n", count);
		rc = smb_apsd_get_charger_type(chip, &charger_type);
		if (rc != -EAGAIN)
			break;
		msleep(100);
	}

	if (rc < 0 && rc != -EAGAIN) {
		dev_err(chip->dev, "get charger type failed: %d\n", rc);
		return;
	}

	if (rc < 0) {
		rc = regmap_update_bits(chip->regmap, chip->base + CMD_APSD,
					APSD_RERUN_BIT, APSD_RERUN_BIT);
		schedule_delayed_work(&chip->status_change_work,
				      msecs_to_jiffies(1000));
		dev_dbg(chip->dev, "get charger type failed, rerun apsd\n");
		return;
	}

	switch (charger_type) {
	case POWER_SUPPLY_USB_TYPE_CDP:
		current_ua = CDP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_DCP:
		current_ua = DCP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_SDP:
	default:
		current_ua = SDP_CURRENT_UA;
		break;
	}

	smb_set_current_limit(chip, current_ua);
	power_supply_changed(chip->chg_psy);
}

static int smb_get_iio_chan(struct smb_chip *chip, struct iio_channel *chan,
			     int *val)
{
	int rc;
	union power_supply_propval status;

	rc = power_supply_get_property(chip->chg_psy, POWER_SUPPLY_PROP_STATUS,
				       &status);
	if (rc < 0 || status.intval != POWER_SUPPLY_STATUS_CHARGING) {
		*val = 0;
		return 0;
	}

	if (IS_ERR(chan)) {
		dev_err(chip->dev, "Failed to chan, err = %li", PTR_ERR(chan));
		return PTR_ERR(chan);
	}

	return iio_read_channel_processed(chan, val);
}

/* The Osborn fuel gauge supplies cell voltage independently of SMB2. */
static int pm660_check_battery_ov(struct smb_chip *chip, unsigned int *stat)
{
	struct power_supply *battery;
	union power_supply_propval vbat;
	unsigned int code;
	int rc, float_uv;

	rc = regmap_read(chip->regmap, chip->base + FLOAT_VOLTAGE_CFG, &code);
	if (rc)
		return rc;
	/* PM660 FV range is 3.4875..4.920 V in 7.5 mV steps. */
	if (code > 191)
		return -ERANGE;
	float_uv = 3487500 + code * 7500;
	battery = power_supply_get_by_name("battery");
	if (!battery)
		return -ENODATA;
	rc = power_supply_get_property(battery, POWER_SUPPLY_PROP_VOLTAGE_NOW, &vbat);
	power_supply_put(battery);
	if (rc)
		return rc;
	/* Ignore the latched OV bit below the factory 40 mV margin. */
	if (vbat.intval < float_uv + 40000)
		*stat &= ~CHARGER_ERROR_STATUS_BAT_OV_BIT;
	return 0;
}

static int smb_get_prop_health(struct smb_chip *chip, int *val)
{
	int rc;
	unsigned int stat;

	rc = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_2,
			 &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read charger status rc=%d\n", rc);
		return rc;
	}

	if ((stat & CHARGER_ERROR_STATUS_BAT_OV_BIT) &&
	    of_device_is_compatible(chip->dev->of_node, "smartisan,osborn-smb2")) {
		rc = pm660_check_battery_ov(chip, &stat);
		if (rc)
			return rc;
	}
	/* STATUS_2 contains independent flags, including input current limiting. */
	if (stat & CHARGER_ERROR_STATUS_BAT_OV_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (stat & BAT_TEMP_STATUS_TOO_COLD_BIT)
		*val = POWER_SUPPLY_HEALTH_COLD;
	else if (stat & BAT_TEMP_STATUS_TOO_HOT_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (stat & BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT)
		*val = POWER_SUPPLY_HEALTH_COOL;
	else if (stat & BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT)
		*val = POWER_SUPPLY_HEALTH_WARM;
	else
		*val = POWER_SUPPLY_HEALTH_GOOD;
	return 0;
}

static int smb_get_property(struct power_supply *psy,
			     enum power_supply_property psp,
			     union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Qualcomm";
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = chip->name;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		if (!chip->skin || !chip->skin->battery_policy)
			return -EOPNOTSUPP;
		val->intval = READ_ONCE(chip->skin->daemon_level);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_get_current_limit(chip, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_i_chan,
					 &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_v_chan,
					 &val->intval);
	case POWER_SUPPLY_PROP_ONLINE:
		return smb_get_prop_usb_online(chip, &val->intval);
	case POWER_SUPPLY_PROP_STATUS:
		return smb_get_prop_status(chip, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		return smb_get_prop_health(chip, &val->intval);
	case POWER_SUPPLY_PROP_USB_TYPE:
		return smb_apsd_get_charger_type(chip, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_DONE:
		return smb_get_prop_charge_done(chip, &val->intval);
	default:
		dev_err(chip->dev, "invalid property: %d\n", psp);
		return -EINVAL;
	}
}

static int smb_set_property(struct power_supply *psy,
			     enum power_supply_property psp,
			     const union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_set_current_limit(chip, val->intval);
	default:
		dev_err(chip->dev, "No setter for property: %d\n", psp);
		return -EINVAL;
	}
}

/* Expose only the thermal-level vote to the factory battery sysfs bridge. */
static int pm660_set_thermal_level(struct power_supply *psy,
				   enum power_supply_property psp,
				   const union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	if (psp != POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT ||
	    !chip->skin || !chip->skin->battery_policy || val->intval < 0)
		return -EINVAL;
	WRITE_ONCE(chip->skin->daemon_level, min(val->intval, 7));
	mod_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	return 0;
}

static int smb_property_is_writable(struct power_supply *psy,
				     enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return 1;
	default:
		return 0;
	}
}

static irqreturn_t smb_handle_batt_overvoltage(int irq, void *data)
{
	struct smb_chip *chip = data;
	unsigned int status;

	regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_2,
		    &status);

	if (status & CHARGER_ERROR_STATUS_BAT_OV_BIT) {
		/* The hardware stops charging automatically */
		dev_err(chip->dev, "battery overvoltage detected\n");
		power_supply_changed(chip->chg_psy);
	}

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_plugin(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	schedule_delayed_work(&chip->status_change_work,
			      msecs_to_jiffies(1500));

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_icl_change(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_wdog_bark(int irq, void *data)
{
	struct smb_chip *chip = data;
	int rc;

	power_supply_changed(chip->chg_psy);

	rc = regmap_write(chip->regmap, chip->base + BARK_BITE_WDOG_PET,
			  BARK_BITE_WDOG_PET_BIT);
	if (rc < 0)
		dev_err(chip->dev, "Couldn't pet the dog rc=%d\n", rc);

	return IRQ_HANDLED;
}

static const struct power_supply_desc smb_psy_desc = {
	.name = "pmi8998_charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN),
	.properties = smb_properties,
	.num_properties = ARRAY_SIZE(smb_properties),
	.get_property = smb_get_property,
	.set_property = smb_set_property,
	.property_is_writeable = smb_property_is_writable,
};

/* Init sequence derived from vendor downstream driver */
static const struct smb_init_register smb_init_seq[] = {
	{ .addr = AICL_RERUN_TIME_CFG, .mask = AICL_RERUN_TIME_MASK, .val = 0 },
	/*
	 * By default configure us as an upstream facing port
	 * FIXME: This will be handled by the type-c driver
	 */
	{ .addr = TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
	  .mask = TYPEC_POWER_ROLE_CMD_MASK | VCONN_EN_SRC_BIT |
		  VCONN_EN_VALUE_BIT,
	  .val = VCONN_EN_SRC_BIT },
	/*
	 * Disable Type-C factory mode and stay in Attached.SRC state when VCONN
	 * over-current happens
	 */
	{ .addr = TYPE_C_CFG,
	  .mask = FACTORY_MODE_DETECTION_EN_BIT | VCONN_OC_CFG_BIT,
	  .val = 0 },
	/* Configure VBUS for software control */
	{ .addr = OTG_CFG, .mask = OTG_EN_SRC_CFG_BIT, .val = 0 },
	/*
	 * Use VBAT to determine the recharge threshold when battery is full
	 * rather than the state of charge.
	 */
	{ .addr = FG_UPDATE_CFG_2_SEL,
	  .mask = SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT |
		  VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT,
	  .val = VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT },
	/* Enable charging */
	{ .addr = USBIN_OPTIONS_1_CFG, .mask = HVDCP_EN_BIT, .val = 0 },
	{ .addr = CHARGING_ENABLE_CMD,
	  .mask = CHARGING_ENABLE_CMD_BIT,
	  .val = CHARGING_ENABLE_CMD_BIT },
	/*
	 * Match downstream defaults
	 * CHG_EN_SRC_BIT - charger enable is controlled by software
	 * CHG_EN_POLARITY_BIT - polarity of charge enable pin when in HW control
	 *                       pulled low on OnePlus 6 and SHIFT6mq
	 * PRETOFAST_TRANSITION_CFG_BIT -
	 * BAT_OV_ECC_BIT -
	 * I_TERM_BIT - Current termination ?? 0 = enabled
	 * AUTO_RECHG_BIT - Enable automatic recharge when battery is full
	 *                  0 = enabled
	 * EN_ANALOG_DROP_IN_VBATT_BIT
	 * CHARGER_INHIBIT_BIT - Inhibit charging based on battery voltage
	 *                       instead of ??
	 */
	{ .addr = CHGR_CFG2,
	  .mask = CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT |
		  PRETOFAST_TRANSITION_CFG_BIT | BAT_OV_ECC_BIT | I_TERM_BIT |
		  AUTO_RECHG_BIT | EN_ANALOG_DROP_IN_VBATT_BIT |
		  CHARGER_INHIBIT_BIT,
	  .val = CHARGER_INHIBIT_BIT },
	/* STAT pin software override, match downstream. Parallel charging? */
	{ .addr = STAT_CFG,
	  .mask = STAT_SW_OVERRIDE_CFG_BIT,
	  .val = STAT_SW_OVERRIDE_CFG_BIT },
	/* Set the default SDP charger type to a 500ma USB 2.0 port */
	{ .addr = USBIN_ICL_OPTIONS,
	  .mask = USB51_MODE_BIT | USBIN_MODE_CHG_BIT,
	  .val = USB51_MODE_BIT },
	/* Disable watchdog */
	{ .addr = SNARL_BARK_BITE_WD_CFG, .mask = 0xff, .val = 0 },
	{ .addr = WD_CFG,
	  .mask = WATCHDOG_TRIGGER_AFP_EN_BIT | WDOG_TIMER_EN_ON_PLUGIN_BIT |
		  BARK_WDOG_INT_EN_BIT,
	  .val = 0 },
	/* These bits aren't documented anywhere */
	{ .addr = USBIN_5V_AICL_THRESHOLD_CFG,
	  .mask = USBIN_5V_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	{ .addr = USBIN_CONT_AICL_THRESHOLD_CFG,
	  .mask = USBIN_CONT_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	/*
	 * Enable Automatic Input Current Limit, this will slowly ramp up the current
	 * When connected to a wall charger, and automatically stop when it detects
	 * the charger current limit (voltage drop?) or it reaches the programmed limit.
	 */
	{ .addr = USBIN_AICL_OPTIONS_CFG,
	  .mask = USBIN_AICL_START_AT_MAX_BIT | USBIN_AICL_ADC_EN_BIT |
		  USBIN_AICL_EN_BIT | SUSPEND_ON_COLLAPSE_USBIN_BIT |
		  USBIN_HV_COLLAPSE_RESPONSE_BIT |
		  USBIN_LV_COLLAPSE_RESPONSE_BIT,
	  .val = USBIN_HV_COLLAPSE_RESPONSE_BIT |
		 USBIN_LV_COLLAPSE_RESPONSE_BIT | USBIN_AICL_EN_BIT },
	/*
	 * Set pre charge current to default, the OnePlus 6 bootloader
	 * sets this very conservatively.
	 */
	{ .addr = PRE_CHARGE_CURRENT_CFG,
	  .mask = PRE_CHARGE_CURRENT_SETTING_MASK,
	  .val = 500000 / CURRENT_SCALE_FACTOR },
	/*
	 * This overrides all of the current limit options exposed to userspace
	 * and prevents the device from pulling more than ~1A. This is done
	 * to minimise potential fire hazard risks.
	 */
	{ .addr = FAST_CHARGE_CURRENT_CFG,
	  .mask = FAST_CHARGE_CURRENT_SETTING_MASK,
	  .val = 1000000 / CURRENT_SCALE_FACTOR },
};

static int smb_init_hw(struct smb_chip *chip)
{
	int rc, i;

	for (i = 0; i < ARRAY_SIZE(smb_init_seq); i++) {
		dev_dbg(chip->dev, "%d: Writing 0x%02x to 0x%02x\n", i,
			smb_init_seq[i].val, smb_init_seq[i].addr);
		rc = regmap_update_bits(chip->regmap,
					chip->base + smb_init_seq[i].addr,
					smb_init_seq[i].mask,
					smb_init_seq[i].val);
		if (rc < 0)
			return dev_err_probe(chip->dev, rc,
					     "%s: init command %d failed\n",
					     __func__, i);
	}

	return 0;
}

static int smb_init_irq(struct smb_chip *chip, int *irq, const char *name,
			 irqreturn_t (*handler)(int irq, void *data))
{
	int irqnum;
	int rc;

	irqnum = platform_get_irq_byname(to_platform_device(chip->dev), name);
	if (irqnum < 0)
		return irqnum;

	rc = devm_request_threaded_irq(chip->dev, irqnum, NULL, handler,
				       IRQF_ONESHOT, name, chip);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't request irq %s\n",
				     name);

	if (irq)
		*irq = irqnum;

	return 0;
}

static unsigned int pm660_heat_level(struct pm660_skin *skin, int mc)
{
	unsigned int level = skin->level;

	while (level < ARRAY_SIZE(skin->trips) && mc >= (int)skin->trips[level])
		level++;
	while (level && mc <= (int)skin->clear[level - 1])
		level--;
	return level;
}

/* Return the detected sink type, zero while pending, or -ENOLINK offline. */
static int pm660_input(struct smb_chip *chip)
{
	unsigned int plugin, cc;
	u8 apsd[2];
	int ret;

	ret = regmap_read(chip->regmap, chip->base + INT_RT_STS, &plugin);
	if (ret)
		return ret;
	if (!(plugin & USBIN_PLUGIN_RT_STS_BIT))
		return -ENOLINK;
	ret = regmap_read(chip->regmap, chip->base + TYPE_C_STATUS_4, &cc);
	if (ret)
		return ret;
	if (cc & UFP_DFP_MODE_STATUS_BIT)
		return -ENOLINK;
	ret = regmap_bulk_read(chip->regmap, chip->base + APSD_STATUS, apsd, sizeof(apsd));
	if (ret)
		return ret;
	if (!(apsd[0] & APSD_DTC_STATUS_DONE_BIT))
		return 0;
	switch (apsd[1] & APSD_RESULT_STATUS_MASK) {
	case DCP_CHARGER_BIT | QC_3P0_BIT:
	case DCP_CHARGER_BIT | QC_2P0_BIT:
		if (!(apsd[0] & QC_CHARGER_BIT))
			return 0;
		fallthrough;
	case DCP_CHARGER_BIT:
	case CDP_CHARGER_BIT:
	case SDP_CHARGER_BIT:
	case OCP_CHARGER_BIT:
	case FLOAT_CHARGER_BIT:
		return apsd[1] & APSD_RESULT_STATUS_MASK;
	default:
		return 0;
	}
}

static bool pm660_programmable_source(unsigned int source)
{
	return source == DCP_CHARGER_BIT ||
	       source == (DCP_CHARGER_BIT | QC_2P0_BIT) ||
	       source == (DCP_CHARGER_BIT | QC_3P0_BIT);
}

static int pm660_icl_row(unsigned int source, int uv)
{
	if (!source)
		return 4;
	if (source == (DCP_CHARGER_BIT | QC_3P0_BIT)) {
		if (uv < 3600000)
			return 4;
		return clamp((uv - 4500000) / 1000000, 0, 4);
	}
	if (source == (DCP_CHARGER_BIT | QC_2P0_BIT))
		return uv < 3600000 || uv / 1000 > 8000 ? 4 : 0;
	return 0;
}

/* A register changed by another owner becomes the new, possibly lower ceiling. */
static int pm660_thermal_vote(struct smb_chip *chip, struct pm660_limit *vote,
			     unsigned int reg, unsigned int mask, unsigned int cap,
			     unsigned int restore_cap)
{
	struct pm660_skin *skin = chip->skin;
	unsigned int val, goal, before;
	int ret;

	if (!vote->owned && cap == mask)
		return 0;
	ret = regmap_read(chip->regmap, chip->base + reg, &val);
	if (ret)
		return ret;
	val &= mask;
	if (vote->owned && val != vote->applied)
		vote->owned = false;
	before = vote->owned ? vote->before : val;
	if (!vote->owned && cap >= val)
		return 0;
	before = min(before, restore_cap);
	goal = min(cap, before);
	if (goal > val) {
		/* A plug edge may precede (or race) an APSD result for the same type. */
		ret = pm660_input(chip);
		if (ret <= 0 || ret != skin->source ||
		    atomic_read(&skin->plug_events) != skin->generation)
			return ret < 0 ? ret : -EAGAIN;
	}
	if (goal != val) {
		ret = regmap_update_bits(chip->regmap, chip->base + reg, mask, goal);
		if (ret)
			return ret;
		ret = regmap_read(chip->regmap, chip->base + reg, &val);
		if (ret || (val & mask) != goal)
			return ret ?: -EIO;
	}
	vote->applied = goal;
	vote->before = before;
	vote->owned = goal < before;
	return 0;
}

static int pm660_charge_gate(struct smb_chip *chip, bool inhibit)
{
	struct pm660_limit *vote = &chip->skin->enable_vote;
	struct power_supply *battery;
	union power_supply_propval present, temp, cold, hot;
	unsigned int cfg;
	int health, ret;

	if (inhibit) {
		ret = regmap_read(chip->regmap, chip->base + CHGR_CFG2, &cfg);
		if (ret || cfg & (CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT))
			return ret ?: -EAGAIN;
		return pm660_thermal_vote(chip, vote, CHARGING_ENABLE_CMD,
					  CHARGING_ENABLE_CMD_BIT, 0, CHARGING_ENABLE_CMD_BIT);
	}
	if (!vote->owned)
		return 0;
	ret = regmap_read(chip->regmap, chip->base + CHGR_CFG2, &cfg);
	if (ret || (cfg & (CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT)))
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + JEITA_EN_CFG, &cfg);
	if (ret || !(cfg & JEITA_EN_HARDLIMIT_BIT))
		return ret ?: -EAGAIN;
	ret = smb_get_prop_health(chip, &health);
	if (ret || (health != POWER_SUPPLY_HEALTH_GOOD && health != POWER_SUPPLY_HEALTH_COOL &&
		    health != POWER_SUPPLY_HEALTH_WARM))
		return ret ?: -EAGAIN;
	battery = power_supply_get_by_name("battery");
	if (!battery)
		return -ENODATA;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_PRESENT, &present);
	if (!ret && !present.intval)
		ret = -ENODATA;
	if (!ret)
		ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP, &temp);
	if (!ret)
		ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP_MIN, &cold);
	if (!ret)
		ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP_MAX, &hot);
	power_supply_put(battery);
	if (ret)
		return ret;
	if (temp.intval <= cold.intval || temp.intval >= hot.intval)
		return -EAGAIN;
	return pm660_thermal_vote(chip, vote, CHARGING_ENABLE_CMD, CHARGING_ENABLE_CMD_BIT,
				  CHARGING_ENABLE_CMD_BIT, CHARGING_ENABLE_CMD_BIT);
}

static void pm660_limit_parallel(bool active)
{
	struct power_supply *parallel = power_supply_get_by_name("parallel");
	union power_supply_propval val = {
		.intval = active ? POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE :
				   POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO,
	};

	if (parallel) {
		power_supply_set_property(parallel, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &val);
		power_supply_put(parallel);
	}
}

/*
 * The FG only reports OCV once the current pack's SRAM initialization
 * completed. Require the exact board profile as well; an unknown pack or
 * missing sample must not permit restoration of an earlier charge vote.
 */
static struct osborn_charge_caps pm660_battery_caps(struct smb_chip *chip)
{
	struct pm660_skin *skin = chip->skin;
	struct power_supply *battery = power_supply_get_by_name("battery");
	union power_supply_propval v;
	int temp = 0, ocv = 0, ret;
	bool valid = false;
	struct osborn_charge_caps caps;

	if (!battery)
		goto done;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_PRESENT, &v);
	if (ret || !v.intval)
		goto put;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_MODEL_NAME, &v);
	if (ret || (strcmp(v.strval, "smartisan_oscar_atl") &&
		    strcmp(v.strval, "smartisan_oscar_scud")))
		goto put;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP, &v);
	if (ret || v.intval < -400 || v.intval > 1000)
		goto put;
	temp = v.intval;
	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_VOLTAGE_OCV, &v);
	if (ret || v.intval < 2000000 || v.intval > 4600000)
		goto put;
	ocv = v.intval;
	valid = true;
put:
	power_supply_put(battery);
done:
	caps = osborn_charge_caps(skin->jeita, temp, ocv, valid);
	skin->high_ocv = valid && ocv >= 4095000;
	WRITE_ONCE(skin->warm_pause, valid && caps.state == OSBORN_WARM && caps.inhibit);
	if (valid)
		skin->jeita = caps.state;
	return caps;
}

/* The parallel DT selects one actual auxiliary path, not a global name. */
static struct power_supply *pm660_pl_supply(struct smb_chip *chip)
{
	struct power_supply *psy;

	psy = power_supply_get_by_reference(dev_fwnode(chip->dev),
					    "smartisan,parallel-supply");
	if (IS_ERR_OR_NULL(psy))
		return NULL;
	return psy;
}

static int pm660_pl_set(struct power_supply *psy, enum power_supply_property prop, int value)
{
	union power_supply_propval v = { .intval = value };

	return power_supply_set_property(psy, prop, &v);
}

static int pm660_pl_verify(struct power_supply *psy, enum power_supply_property prop, int expected)
{
	union power_supply_propval v;
	int ret = power_supply_get_property(psy, prop, &v);

	if (ret)
		return ret;
	return v.intval == expected ? 0 : -EIO;
}

static int pm660_pl_suspend_aux(struct power_supply *psy)
{
	int ret;

	ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
			   POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE);
	if (!ret)
		ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
				      POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE);
	return ret;
}

/*
 * Stop the slave before releasing the master's reserved headroom. Never
 * increase ICL after a new plug generation, an AICL fault or an unconfirmed
 * slave stop. The previous single-charger policy remains sole thermal owner.
 */
static int pm660_pl_stop(struct smb_chip *chip, bool restore)
{
	struct pm660_skin *skin = chip->skin;
	struct pm660_parallel *pl = &skin->parallel;
	struct power_supply *psy;
	unsigned int value;
	int ret;

	pl->observed_since = 0;
	if (!pl->active && !pl->reserved)
		return 0;
	psy = pm660_pl_supply(chip);
	ret = psy ? pm660_pl_suspend_aux(psy) : -ENODEV;
	if (psy)
		power_supply_put(psy);
	pl->active = false;
	pl->tapering = false;
	if (ret) {
		pl->fault = true;
		/* Slave state unknown: main must not reclaim any of its budget. */
		pl->reserve.owned = false;
		pm660_charge_gate(chip, true);
		dev_err_ratelimited(chip->dev, "Parallel stop not confirmed: %d\n", ret);
		return ret;
	}

	if (restore && pl->reserve.owned &&
	    atomic_read(&skin->plug_events) == skin->generation &&
	    pm660_input(chip) == DCP_CHARGER_BIT) {
		ret = regmap_read(chip->regmap, chip->base + PM660_AICL_STATUS, &value);
		if (!ret && osborn_pl_restore_allowed(true, pl->reserve.owned,
					atomic_read(&skin->plug_events) == skin->generation,
					pm660_input(chip) == DCP_CHARGER_BIT,
					value & PM660_AICL_DONE,
					value & (PM660_AICL_FAIL | PM660_AICL_COLLAPSE)))
			ret = pm660_thermal_vote(chip, &pl->reserve, USBIN_CURRENT_LIMIT_CFG,
						 U8_MAX, U8_MAX, pl->plan.budget_ua / 25000);
		else if (!ret)
			ret = -EAGAIN;
	}
	pl->reserve.owned = false;
	pl->reserved = false;
	if (ret && ret != -EAGAIN)
		pl->fault = true;
	return ret;
}

struct pm660_pl_sample {
	unsigned int configured, settled, fcc, fv, phase;
	bool limited, aicl_done;
};

static bool pm660_pl_fast_phase(unsigned int phase)
{
	return phase == FAST_CHARGE || phase == FULLON_CHARGE;
}

static int pm660_pl_sample(struct smb_chip *chip, struct pm660_pl_sample *sample)
{
	unsigned int value, mode, load, gate, cfg, jeita, fault, aicl;
	int ret, uv;

	/* This implementation deliberately limits activation to stable 5V DCP.
	 * QC/PD and Type-C role switching require their own coordination.
	 */
	if (pm660_input(chip) != DCP_CHARGER_BIT)
		return -ENOLINK;
	ret = iio_read_channel_processed(chip->usb_in_v_chan, &uv);
	if (ret || uv < 4500000 || uv > 5500000)
		return ret ?: -ERANGE;
	ret = regmap_read(chip->regmap, chip->base + INT_RT_STS, &value);
	if (ret || value & (USBIN_OV_RT_STS_BIT | USBIN_UV_RT_STS_BIT | USBIN_COLLAPSE_RT_STS_BIT))
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + POWER_PATH_STATUS, &value);
	if (ret || !(value & P_PATH_USE_USBIN_BIT) ||
	    !(value & P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT) || value & P_PATH_USBIN_SUSPEND_STS_BIT)
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + CHGR_CFG2, &cfg);
	if (ret || cfg & (CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT))
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + CHARGING_ENABLE_CMD, &gate);
	if (ret || !(gate & CHARGING_ENABLE_CMD_BIT))
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + JEITA_EN_CFG, &jeita);
	if (ret || !(jeita & JEITA_EN_HARDLIMIT_BIT))
		return ret ?: -EAGAIN;
	ret = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_2, &fault);
	if (ret || fault & (BAT_TEMP_STATUS_MASK | CHARGER_ERROR_STATUS_BAT_OV_BIT |
			     CHARGER_ERROR_STATUS_SFT_EXPIRE_BIT | CHARGER_ERROR_STATUS_BAT_TERM_MISSING_BIT))
		return ret ?: -EAGAIN;
	sample->limited = fault & INPUT_CURRENT_LIMITED_BIT;
	ret = regmap_read(chip->regmap, chip->base + USBIN_ICL_OPTIONS, &mode);
	if (ret)
		return ret;
	ret = regmap_read(chip->regmap, chip->base + USBIN_LOAD_CFG, &load);
	if (ret || !(mode & USBIN_MODE_CHG_BIT) || !(load & ICL_OVERRIDE_AFTER_APSD_BIT))
		return ret ?: -EAGAIN;
	if (chip->skin->parallel.active) {
		ret = regmap_read(chip->regmap, chip->base + USBIN_OPTIONS_1_CFG, &value);
		if (ret || value & HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT)
			return ret ?: -EAGAIN;
	}
	ret = regmap_read(chip->regmap, chip->base + PM660_AICL_STATUS, &aicl);
	if (ret || aicl & (PM660_AICL_FAIL | PM660_AICL_COLLAPSE))
		return ret ?: -EAGAIN;
	sample->aicl_done = aicl & PM660_AICL_DONE;
	ret = regmap_read(chip->regmap, chip->base + BATTERY_CHARGER_STATUS_1, &value);
	if (ret)
		return ret;
	sample->phase = value & BATTERY_CHARGER_STATUS_MASK;
	ret = regmap_read(chip->regmap, chip->base + USBIN_CURRENT_LIMIT_CFG, &value);
	if (ret)
		return ret;
	sample->configured = value * 25000;
	ret = regmap_read(chip->regmap, chip->base + ICL_STATUS, &value);
	if (ret)
		return ret;
	sample->settled = value * 25000;
	ret = regmap_read(chip->regmap, chip->base + FAST_CHARGE_CURRENT_CFG, &value);
	if (ret)
		return ret;
	sample->fcc = value * 25000;
	ret = regmap_read(chip->regmap, chip->base + FLOAT_VOLTAGE_CFG, &value);
	if (ret)
		return ret;
	sample->fv = 3487500 + value * 7500;
	return 0;
}

struct pm660_pl_transaction {
	struct smb_chip *chip;
	struct power_supply *psy;
	const struct osborn_pl_plan *plan;
};

static int pm660_pl_stage(void *context, enum osborn_pl_stage stage)
{
	struct pm660_pl_transaction *txn = context;
	struct smb_chip *chip = txn->chip;
	struct power_supply *psy = txn->psy;
	const struct osborn_pl_plan *plan = txn->plan;
	struct pm660_skin *skin = chip->skin;
	struct pm660_parallel *pl = &skin->parallel;
	struct pm660_pl_sample sample;
	struct osborn_charge_caps caps;
	unsigned int value;
	int ret;

	switch (stage) {
	case OSBORN_PL_PREPARE:
		/* Prepare all slave limits while its USB input remains suspended. */
		ret = pm660_pl_suspend_aux(psy);
		if (ret)
			return ret;
		ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, plan->slave_icl_ua);
		if (!ret)
			ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, plan->slave_fcc_ua);
		if (!ret)
			ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX, plan->slave_fv_uv);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, plan->slave_icl_ua);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, plan->slave_fcc_ua);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX, plan->slave_fv_uv);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
					      POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE);
		return ret;
	case OSBORN_PL_RESERVE:
		/* Recheck the actual negotiated contract before any master write. */
		ret = pm660_pl_sample(chip, &sample);
		if (ret || !sample.aicl_done || !pm660_pl_fast_phase(sample.phase) ||
		    sample.configured < plan->budget_ua || sample.settled < plan->budget_ua ||
		    sample.fcc != plan->main_fcc_ua || sample.fv < plan->slave_fv_uv ||
		    atomic_read(&skin->plug_events) != skin->generation) {
			ret = ret ?: -EAGAIN;
			return ret;
		}

		/* Stock USBIN_USBIN path disables autonomous voltage increments.
		 * This experiment never requests QC steps; leave the vote disabled.
		 */
		ret = regmap_update_bits(chip->regmap, chip->base + USBIN_OPTIONS_1_CFG,
					 HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT, 0);
		if (!ret)
			ret = regmap_read(chip->regmap, chip->base + USBIN_OPTIONS_1_CFG, &value);
		if (ret || value & HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT) {
			ret = ret ?: -EIO;
			return ret;
		}
		pl->plan = *plan;
		pl->reserved = true;
		ret = pm660_thermal_vote(chip, &pl->reserve, USBIN_CURRENT_LIMIT_CFG,
					 U8_MAX, plan->main_icl_ua / 25000, plan->budget_ua / 25000);
		if (ret || !pl->reserve.owned) {
			ret = ret ?: -EAGAIN;
			return ret;
		}
		return 0;
	case OSBORN_PL_ENABLE:
		ret = pm660_pl_sample(chip, &sample);
		if (ret || sample.configured != plan->main_icl_ua ||
		    !pm660_pl_fast_phase(sample.phase) || sample.fcc != plan->main_fcc_ua ||
		    READ_ONCE(skin->daemon_level) || atomic_read(&skin->plug_events) != skin->generation) {
			ret = ret ?: -EAGAIN;
			return ret;
		}
		caps = pm660_battery_caps(chip);
		mutex_lock(&skin->storm_lock);
		caps.inhibit |= skin->storm.weak;
		mutex_unlock(&skin->storm_lock);
		if (caps.inhibit || caps.fcc_ua < plan->main_fcc_ua ||
		    skin->jeita != OSBORN_NORMAL || pm660_input(chip) != DCP_CHARGER_BIT ||
		    atomic_read(&skin->plug_events) != skin->generation) {
			ret = -EAGAIN;
			return ret;
		}
		ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
				   POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
					      POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO);
		if (ret)
			return ret;
		pl->active = true;
		pl->started = jiffies;
		pl->taper_next = jiffies;
		pl->taper_pct = 100;
		dev_info(chip->dev, "Parallel reserved: main %u, slave %u, FCC %u uA\n",
			 plan->main_icl_ua, plan->slave_icl_ua, plan->slave_fcc_ua);
		return 0;
	case OSBORN_PL_ABORT:
		/* Even if a write's return status was lost, never reclaim headroom. */
		if (pl->reserved)
			return pm660_pl_stop(chip, false);
		ret = pm660_pl_suspend_aux(psy);
		if (ret)
			pl->fault = true;
		return ret;
	}
	return -EINVAL;
}

static int pm660_pl_start(struct smb_chip *chip, struct power_supply *psy,
			  const struct osborn_pl_plan *plan)
{
	struct pm660_pl_transaction txn = { chip, psy, plan };

	return osborn_pl_start_transaction(&txn, pm660_pl_stage);
}

static int pm660_pl_tick(struct smb_chip *chip, struct osborn_charge_caps caps)
{
	struct pm660_skin *skin = chip->skin;
	struct pm660_parallel *pl = &skin->parallel;
	struct osborn_pl_plan plan;
	struct pm660_pl_sample sample;
	struct power_supply *psy;
	union power_supply_propval v;
	unsigned int observed, fcc, error;
	int ret;

	if (!pl->enabled || pl->fault || pl->taper_done || skin->icl_vote.owned)
		return 0;
	ret = pm660_pl_sample(chip, &sample);
	if (ret || !sample.settled || sample.fcc > caps.fcc_ua ||
	    (!pm660_pl_fast_phase(sample.phase) && sample.phase != TAPER_CHARGE) ||
	    atomic_read(&skin->plug_events) != skin->generation) {
		ret = pm660_pl_stop(chip, false);
		return ret;
	}
	psy = pm660_pl_supply(chip);
	if (!psy) {
		pl->observed_since = 0;
		return pl->reserved ? pm660_pl_stop(chip, false) : 0;
	}
	if (!pl->active) {
		observed = min(sample.configured, sample.settled);
		if (!sample.aicl_done || !pm660_pl_fast_phase(sample.phase) ||
		    !osborn_pl_calculate(sample.configured, sample.settled, sample.fcc, sample.fv, 100, &plan)) {
			pl->observed_since = 0;
			goto done;
		}
		if (!pl->observed_since || pl->observation_icl != observed ||
		    pl->observation_fcc != sample.fcc || pl->observation_fv != sample.fv) {
			pl->observation_icl = observed;
			pl->observation_fcc = sample.fcc;
			pl->observation_fv = sample.fv;
			pl->observed_since = jiffies ?: 1;
			goto done;
		}
		if (time_before(jiffies, pl->observed_since + msecs_to_jiffies(OSBORN_PL_DELAY_MS)))
			goto done;
		ret = pm660_pl_start(chip, psy, &plan);
		pl->observed_since = 0;
		if (ret)
			dev_dbg_ratelimited(chip->dev, "Parallel start deferred: %d\n", ret);
		goto done;
	}

	/* Once split, the measured main settled value excludes the slave. */
	observed = min(sample.settled, sample.configured) + pl->plan.slave_icl_ua;
	error = observed > pl->plan.budget_ua ? observed - pl->plan.budget_ua :
		pl->plan.budget_ua - observed;
	if (sample.configured != pl->plan.main_icl_ua ||
	    sample.fcc != pl->plan.main_fcc_ua || sample.fv < pl->plan.slave_fv_uv ||
	    (sample.limited && observed < OSBORN_PL_MIN_ICL) ||
	    error > OSBORN_PL_ICL_DELTA ||
	    (!sample.aicl_done && time_after_eq(jiffies, pl->started + msecs_to_jiffies(1000))))
		goto stop;
	ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
			      POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO);
	if (!ret)
		ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, pl->plan.slave_icl_ua);
	if (!ret)
		ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, pl->plan.slave_fcc_ua);
	if (!ret)
		ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX, pl->plan.slave_fv_uv);
	if (!ret)
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CHARGE_TYPE, &v);
	if (ret)
		goto stop;
	if (v.intval == POWER_SUPPLY_CHARGE_TYPE_TAPER_EXT) {
		pl->taper_done = true;
		power_supply_put(psy);
		return pm660_pl_stop(chip, true);
	}
	if (time_after_eq(jiffies, pl->started + msecs_to_jiffies(1000)) &&
	    v.intval != POWER_SUPPLY_CHARGE_TYPE_FAST &&
	    !(v.intval == POWER_SUPPLY_CHARGE_TYPE_TRICKLE && pl->plan.slave_fcc_ua < 1000000))
		goto stop;
	pl->tapering = sample.phase == TAPER_CHARGE;
	if (pl->tapering && time_after_eq(jiffies, pl->taper_next)) {
		pl->taper_pct = osborn_pl_taper_next(pl->taper_pct);
		fcc = osborn_pl_fcc_floor(pl->plan.main_fcc_ua * 50 / 100 * pl->taper_pct / 100);
		if (fcc < OSBORN_PL_MIN_FCC) {
			pl->taper_done = true;
			power_supply_put(psy);
			return pm660_pl_stop(chip, true);
		}
		ret = pm660_pl_set(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, fcc);
		if (!ret)
			ret = pm660_pl_verify(psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, fcc);
		if (ret)
			goto stop;
		pl->plan.slave_fcc_ua = fcc;
		pl->taper_next = jiffies + msecs_to_jiffies(OSBORN_PL_TAPER_MS);
	}
done:
	power_supply_put(psy);
	return 0;
stop:
	power_supply_put(psy);
	return pm660_pl_stop(chip, false);
}

static int pm660_apply_heat(struct smb_chip *chip, unsigned int level,
			   bool lit, int uv, unsigned int source,
			   struct osborn_charge_caps caps, bool weak)
{
	static const u8 icl_index[] = { 0, 1, 2, 3, 5, 8, 9, 10 };
	struct pm660_skin *skin = chip->skin;
	unsigned int fcc = U8_MAX, icl = U8_MAX, settled, mode, load;
	bool inhibit = caps.inhibit;
	unsigned int icl_restore = U8_MAX;
	int ret;

	if (level && lit) {
		if (level == ARRAY_SIZE(skin->trips))
			inhibit = true;
		icl = skin->icl[pm660_icl_row(source, uv)][icl_index[level]] / 25;
	} else if (level) {
		fcc = skin->fcc[level] / 25;
	}
	if (skin->battery_policy) {
		fcc = min(fcc, caps.fcc_ua / 25000);
		/* Factory maximum FV 4.4025 V; do not raise firmware settings. */
		ret = pm660_thermal_vote(chip, &skin->fv_vote, FLOAT_VOLTAGE_CFG,
					U8_MAX, (4402500 - 3487500) / 7500,
					(4402500 - 3487500) / 7500);
		if (ret)
			return ret;
		if (inhibit || weak)
			icl = min(icl, OSBORN_WEAK_ICL_UA / CURRENT_SCALE_FACTOR);
	}
	if (icl != U8_MAX || skin->icl_vote.owned) {
		ret = regmap_read(chip->regmap, chip->base + ICL_STATUS, &settled);
		if (ret || !settled)
			return ret ?: -EAGAIN;
		/* Do not restore more than AICL allowed before our first vote. */
		if (!skin->icl_vote.owned || settled < skin->icl_vote.applied)
			icl_restore = settled;
		if (!skin->icl_vote.owned && icl >= settled)
			icl = U8_MAX;
		if (icl < settled || skin->icl_vote.owned) {
			ret = regmap_read(chip->regmap, chip->base + USBIN_ICL_OPTIONS, &mode);
			if (ret)
				return ret;
			ret = regmap_read(chip->regmap, chip->base + USBIN_LOAD_CFG, &load);
			if (ret)
				return ret;
			if (!pm660_programmable_source(source) || !(mode & USBIN_MODE_CHG_BIT) ||
			    !(load & ICL_OVERRIDE_AFTER_APSD_BIT)) {
				/* Enumeration or the hardware owns the live input ceiling. */
				skin->icl_vote.owned = false;
				if (icl < settled)
					return pm660_charge_gate(chip, true);
				icl = U8_MAX;
			}
		}
	}
	if (fcc != U8_MAX) {
		ret = pm660_thermal_vote(chip, &skin->fcc_vote, FAST_CHARGE_CURRENT_CFG,
					U8_MAX, fcc, U8_MAX);
		if (ret)
			return ret;
	}
	ret = pm660_thermal_vote(chip, &skin->icl_vote, USBIN_CURRENT_LIMIT_CFG,
				U8_MAX, icl, icl_restore);
	if (ret)
		return ret;
	if (fcc == U8_MAX) {
		ret = pm660_thermal_vote(chip, &skin->fcc_vote, FAST_CHARGE_CURRENT_CFG,
					U8_MAX, U8_MAX, U8_MAX);
		if (ret)
			return ret;
	}
	if (inhibit && skin->battery_policy)
		msleep(50);
	return pm660_charge_gate(chip, inhibit);
}

/*
 * Elect in microamps before checking parallel eligibility. Keep the
 * hardware writes in pm660_apply_heat(), after its safety checks, so a
 * transient election while updating several clients cannot raise FCC.
 */
static int pm660_fcc_votes(struct pm660_skin *skin, struct osborn_charge_caps *caps,
			   unsigned int level, bool lit)
{
	struct votable *fcc = skin->fcc_votable;
	bool jeita = caps->state == OSBORN_COOL || caps->state == OSBORN_WARM;
	int ret, result;

	ret = vote(fcc, "HIGH_OCV_VOTER", true, skin->high_ocv ? 2400000 : 3400000);
	if (ret)
		return ret;
	ret = vote(fcc, "JEITA_VOTER", jeita, jeita ? caps->fcc_ua : 0);
	if (ret)
		return ret;
	ret = vote(fcc, "THERMAL_DAEMON_VOTER", level && !lit,
		   level && !lit ? skin->fcc[level] * 1000 : 0);
	if (ret)
		return ret;

	result = get_effective_result(fcc);
	if (result < 0)
		return result;

	/* Never relax the existing JEITA, OCV or hardware ceilings. */
	caps->fcc_ua = min_t(unsigned int, caps->fcc_ua, result);
	return 0;
}

static void pm660_skin_work(struct work_struct *work)
{
	struct smb_chip *chip = container_of(to_delayed_work(work), struct smb_chip,
					    status_change_work);
	struct pm660_skin *skin = chip->skin;
	struct backlight_device *bl;
	struct device_node *np;
	unsigned int level;
	struct osborn_charge_caps caps = { .fcc_ua = 3400000 };
	bool lit = true, eligible = false, weak;
	unsigned int hold_ms, delay_ms;
	int source, generation, ret, temp, uv = 0;

	mutex_lock(&skin->storm_lock);
	generation = atomic_read(&skin->plug_events);
	weak = skin->storm.weak;
	hold_ms = osborn_storm_remaining(&skin->storm, ktime_get_boottime_ns());
	mutex_unlock(&skin->storm_lock);
	source = pm660_input(chip);
	if (((source >= 0 || source == -ENOLINK) && source != skin->source) ||
	    generation != skin->generation) {
		/* No increase on detach or a new contract. */
		if (skin->parallel.enabled) {
			pm660_pl_stop(chip, false);
			skin->parallel.observed_since = 0;
			skin->parallel.taper_done = false;
		}
		/* Fresh limits belong to APSD/AICL. */
		WRITE_ONCE(skin->warm_pause, false);
		skin->icl_vote.owned = false;
		if (skin->battery_policy) {
			skin->fcc_vote.owned = false;
			skin->enable_vote.owned = false;
			skin->fv_vote.owned = false;
		}
		skin->source = source;
		skin->generation = generation;
	}
	if (source == -ENOLINK) {
		if (!skin->parallel.enabled)
			pm660_limit_parallel(skin->battery_policy);
		return;
	}

	ret = 0;
	level = READ_ONCE(skin->daemon_level);
	if (skin->sensor)
		ret = iio_read_channel_processed(skin->sensor, &temp);
	else
		temp = 0;
	if (ret || temp < -40000 || temp > 125000) {
		level = ARRAY_SIZE(skin->trips);
		ret = ret ?: -ERANGE;
	} else {
		if (skin->sensor)
			level = max(level, pm660_heat_level(skin, temp));
		if (IS_REACHABLE(CONFIG_BACKLIGHT_CLASS_DEVICE)) {
			np = of_parse_phandle(chip->dev->of_node, "backlight", 0);
			bl = np ? of_find_backlight_by_node(np) : NULL;
			of_node_put(np);
			if (bl) {
				lit = backlight_get_brightness(bl) > 0;
				put_device(&bl->dev);
			}
		}
	}
	if (level != skin->level) {
		dev_info(chip->dev, "skin thermal level %u -> %u\n", skin->level, level);
		WRITE_ONCE(skin->level, level);
	}
	if (skin->battery_policy) {
		caps = pm660_battery_caps(chip);
		if (!ret)
			ret = pm660_fcc_votes(skin, &caps, level, lit);
		/* Pause through the existing, health-checked charge gate. */
		if (hold_ms)
			caps.inhibit = true;
		if (!source) {
			if (!skin->parallel.enabled)
				pm660_limit_parallel(true);
			goto again;
		}
	}
	if (skin->parallel.enabled) {
		eligible = !weak && !ret && !level && !caps.inhibit && caps.state == OSBORN_NORMAL &&
			   source == DCP_CHARGER_BIT && !skin->parallel.fault &&
			   (!skin->parallel.active || caps.fcc_ua >= skin->parallel.plan.main_fcc_ua);
		if (!eligible) {
			int stop = pm660_pl_stop(chip, false);

			if (stop || skin->parallel.fault) {
				pm660_charge_gate(chip, true);
				goto again;
			}
		}
	} else {
		pm660_limit_parallel(level != 0 || skin->battery_policy);
	}
	if (!ret && source < 0)
		ret = source;
	if (!ret) {
		if (lit && level && pm660_programmable_source(source) &&
		    iio_read_channel_processed(chip->usb_in_v_chan, &uv))
			uv = 0;
		ret = pm660_apply_heat(chip, level, lit, uv, source, caps, weak);
	}
	if (!ret && eligible)
		ret = pm660_pl_tick(chip, caps);
	else if (ret && skin->parallel.enabled)
		pm660_pl_stop(chip, false);
	if (ret) {
		/* A missing hot sample or failed limiter cannot leave active charging unrestricted. */
		if ((level || skin->battery_policy) && pm660_charge_gate(chip, true))
			dev_err_ratelimited(chip->dev, "Unable to inhibit charging\n");
		dev_warn_ratelimited(chip->dev, "Skin charging policy pending: %d\n", ret);
	}
again:
	delay_ms = skin->parallel.active && skin->parallel.tapering ? OSBORN_PL_TAPER_MS :
		   ret || skin->battery_policy ? 1000 : 10000;
	if (hold_ms) {
		mutex_lock(&skin->storm_lock);
		hold_ms = osborn_storm_remaining(&skin->storm, ktime_get_boottime_ns());
		mutex_unlock(&skin->storm_lock);
		delay_ms = min(delay_ms, hold_ms);
	}
	queue_delayed_work(system_freezable_wq, &chip->status_change_work,
			   msecs_to_jiffies(delay_ms));
}

static void pm660_skin_stop(void *data)
{
	struct smb_chip *chip = data;

	disable_delayed_work_sync(&chip->status_change_work);
	if (chip->skin->parallel.enabled)
		pm660_pl_stop(chip, false);
}

static void pm660_destroy_fcc(void *data)
{
	destroy_votable(data);
}

static int pm660_skin_init(struct smb_chip *chip)
{
	static const char * const rows[] = {
		"qcom,thermal-mitigation-usb-5v", "qcom,thermal-mitigation-usb-6v",
		"qcom,thermal-mitigation-usb-7v", "qcom,thermal-mitigation-usb-8v",
		"qcom,thermal-mitigation-usb-9v",
	};
	struct device *dev = chip->dev;
	struct pm660_skin *s;
	int ret, i, j;

	if (!device_property_present(dev, "smartisan,skin-trips") &&
	    !device_property_present(dev, "smartisan,stock-charge-policy"))
		return 0;
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	mutex_init(&s->storm_lock);
	s->battery_policy = device_property_present(dev, "smartisan,stock-charge-policy");
	s->parallel.enabled = device_property_present(dev, "smartisan,parallel-supply");
	if (s->parallel.enabled && !s->battery_policy)
		return -EINVAL;
	s->jeita = OSBORN_NORMAL;
	if (device_property_present(dev, "smartisan,skin-trips")) {
		s->sensor = devm_iio_channel_get(dev, "quiet_therm");
		if (IS_ERR(s->sensor))
			return PTR_ERR(s->sensor);
		ret = device_property_read_u32_array(dev, "smartisan,skin-trips", s->trips, 7);
		if (ret)
			return ret;
		ret = device_property_read_u32_array(dev, "smartisan,skin-clear", s->clear, 7);
		if (ret)
			return ret;
		for (i = 0; i < 7; i++)
			if (s->clear[i] >= s->trips[i] || s->trips[i] > 125000 ||
			    (i && (s->trips[i] <= s->trips[i - 1] || s->clear[i] <= s->clear[i - 1])))
				return -EINVAL;
	}
	ret = device_property_read_u32_array(dev, "qcom,thermal-mitigation", s->fcc, 8);
	if (ret)
		return ret;
	for (i = 0; i < 8; i++)
		if (s->fcc[i] > 3400 || (i && s->fcc[i] > s->fcc[i - 1]))
			return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		ret = device_property_read_u32_array(dev, rows[i], s->icl[i], 11);
		if (ret)
			return ret;
		for (j = 0; j < 11; j++)
			if (s->icl[i][j] > 3000 || (j && s->icl[i][j] > s->icl[i][j - 1]))
				return -EINVAL;
		if (s->icl[i][10])
			return -EINVAL;
	}
	if (s->battery_policy) {
		s->fcc_votable = create_votable("FCC", VOTE_MIN, NULL, NULL);
		if (IS_ERR(s->fcc_votable))
			return PTR_ERR(s->fcc_votable);

		/* The later pm660_skin_stop action drains work before teardown. */
		ret = devm_add_action_or_reset(dev, pm660_destroy_fcc, s->fcc_votable);
		if (ret)
			return ret;
		ret = vote(s->fcc_votable, "BATT_PROFILE_VOTER", true, 3400000);
		if (ret)
			return ret;
	}
	chip->skin = s;
	INIT_DELAYED_WORK(&chip->status_change_work, pm660_skin_work);
	disable_delayed_work_sync(&chip->status_change_work);
	return 0;
}

static irqreturn_t pm660_thermal_irq(int irq, void *data)
{
	struct smb_chip *chip = data;

	if (chip->skin) {
		if (irq == chip->cable_irq) {
			mutex_lock(&chip->skin->storm_lock);
			atomic_inc(&chip->skin->plug_events);
			chip->skin->storm = (struct osborn_storm){};
			mutex_unlock(&chip->skin->storm_lock);
		}
		mod_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	}
	power_supply_changed(chip->chg_psy);
	return IRQ_HANDLED;
}

static irqreturn_t pm660_uv_irq(int irq, void *data)
{
	struct smb_chip *chip = data;

	mutex_lock(&chip->skin->storm_lock);
	chip->skin->storm.count = 0;
	mutex_unlock(&chip->skin->storm_lock);
	return pm660_thermal_irq(irq, data);
}

static irqreturn_t pm660_switcher_irq(int irq, void *data)
{
	struct smb_chip *chip = data;
	struct pm660_skin *skin = chip->skin;
	int generation = atomic_read(&skin->plug_events);
	enum osborn_storm_event event;
	unsigned int path, limit;

	if (regmap_read(chip->regmap, chip->base + POWER_PATH_STATUS, &path) ||
	    (path & (P_PATH_USE_DCIN_BIT | P_PATH_USBIN_SUSPEND_STS_BIT)) ||
	    !(path & P_PATH_USE_USBIN_BIT))
		return IRQ_HANDLED;
	if (regmap_read(chip->regmap, chip->base + USBIN_CURRENT_LIMIT_CFG, &limit) ||
	    !(limit & USBIN_CURRENT_LIMIT_MASK))
		return IRQ_HANDLED;

	mutex_lock(&skin->storm_lock);
	if (generation != atomic_read(&skin->plug_events)) {
		mutex_unlock(&skin->storm_lock);
		return IRQ_HANDLED;
	}
	event = osborn_storm_sample(&skin->storm, ktime_get_boottime_ns());
	mutex_unlock(&skin->storm_lock);
	if (event != OSBORN_STABLE) {
		if (event == OSBORN_BOOST)
			pm_wakeup_event(chip->dev, OSBORN_BOOST_HOLD_MS);
		dev_warn_ratelimited(chip->dev, "%s detected on USB input\n",
				     event == OSBORN_WEAK ? "Weak charger" : "Reverse boost");
		mod_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	}
	return IRQ_HANDLED;
}

static int smb_monitor_irqs(struct platform_device *pdev, struct smb_chip *chip)
{
	static const char * const monitor_irqs[] = {
		"chg-state-change", "bat-temp", "usbin-src-change", "usbin-icl-change",
		"chg-error", "bat-ov", "usbin-collapse", "usbin-ov",
		"aicl-done", "aicl-fail",
	};
	int irq, ret, i;

	ret = smb_init_irq(chip, &chip->cable_irq, "usb-plugin", pm660_thermal_irq);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(monitor_irqs); i++) {
		if (i >= 4 && (!chip->skin || !chip->skin->parallel.enabled))
			continue;
		if (of_property_match_string(chip->dev->of_node, "interrupt-names", monitor_irqs[i]) < 0)
			continue;
		ret = smb_init_irq(chip, &irq, monitor_irqs[i], pm660_thermal_irq);
		if (ret)
			return ret;
	}
	if (chip->skin && chip->skin->battery_policy) {
		if (of_property_match_string(chip->dev->of_node, "interrupt-names",
					     "usbin-uv") >= 0) {
			ret = smb_init_irq(chip, NULL, "usbin-uv", pm660_uv_irq);
			if (ret)
				return ret;
		}
		if (of_property_match_string(chip->dev->of_node, "interrupt-names",
					     "switcher-power-ok") >= 0) {
			ret = smb_init_irq(chip, NULL, "switcher-power-ok", pm660_switcher_irq);
			if (ret)
				return ret;
		}
	}
	if (chip->skin && chip->skin->parallel.enabled) {
		ret = smb_init_irq(chip, &irq, "wdog-bark", smb_handle_wdog_bark);
		if (ret)
			return ret;
	}
	devm_device_init_wakeup(&pdev->dev);
	return devm_pm_set_wake_irq(&pdev->dev, chip->cable_irq);
}

static int smb_probe(struct platform_device *pdev)
{
	struct power_supply_config supply_config = {};
	struct power_supply_desc *desc;
	enum power_supply_property *props;
	struct smb_chip *chip;
	bool monitor = of_device_is_compatible(pdev->dev.of_node, "smartisan,osborn-smb2");
	int rc, irq;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->name = pdev->name;

	if (monitor) {
		rc = qpnp_revid_validate(chip->dev, PM660_SUBTYPE);
		if (rc)
			return dev_err_probe(chip->dev, rc, "Invalid SMB2 PMIC revision source\n");
	}

	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(chip->dev, -ENODEV,
				     "failed to locate the regmap\n");

	rc = device_property_read_u32(chip->dev, "reg", &chip->base);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc,
				     "Couldn't read base address\n");

	chip->usb_in_v_chan = devm_iio_channel_get(chip->dev, "usbin_v");
	if (IS_ERR(chip->usb_in_v_chan))
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_v_chan),
				     "Couldn't get usbin_v IIO channel\n");

	chip->usb_in_i_chan = devm_iio_channel_get(chip->dev, "usbin_i");
	if (IS_ERR(chip->usb_in_i_chan)) {
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_i_chan),
				     "Couldn't get usbin_i IIO channel\n");
	}

	/* Preserve the negotiated input, FCC and FV inherited from firmware. */
	if (monitor) {
		rc = pm660_skin_init(chip);
		if (rc)
			return dev_err_probe(chip->dev, rc, "Skin thermal profile unavailable\n");
		rc = regmap_set_bits(chip->regmap, chip->base + JEITA_EN_CFG,
				     JEITA_EN_HARDLIMIT_BIT);
		if (rc && chip->skin && chip->skin->battery_policy)
			return dev_err_probe(chip->dev, rc, "Hardware JEITA cutoff unavailable\n");
		if (rc)
			dev_err(chip->dev, "Could not arm hardware JEITA cutoff: %d\n", rc);
		if (chip->skin && chip->skin->battery_policy) {
			unsigned int option, value;

			rc = regmap_read(chip->regmap, chip->base + JEITA_EN_CFG, &value);
			if (rc || !(value & JEITA_EN_HARDLIMIT_BIT))
				return rc ?: -EIO;
			rc = device_property_read_u32(chip->dev, "qcom,float-option", &option);
			if (rc || option != 2)
				return dev_err_probe(chip->dev, rc ?: -EINVAL,
						     "Factory FLOAT-as-SDP policy required\n");
			rc = regmap_update_bits(chip->regmap, chip->base + USBIN_OPTIONS_2_CFG,
						FLOAT_OPTIONS_MASK, FORCE_FLOAT_SDP_CFG_BIT);
			if (rc)
				return rc;
			if (chip->skin->parallel.enabled) {
				rc = regmap_update_bits(chip->regmap, chip->base + PM660_STAT_CFG,
							PM660_STAT_SW_OVERRIDE, 0);
				if (rc)
					return rc;
			}
			rc = regmap_update_bits(chip->regmap, chip->base + PM660_MISC_CFG,
						PM660_HW_PARALLEL_BIT, 0);
			if (rc)
				return rc;
			rc = regmap_read(chip->regmap, chip->base + PM660_MISC_CFG, &value);
			if (rc || value & PM660_HW_PARALLEL_BIT)
				return dev_err_probe(chip->dev, rc ?: -EIO,
						     "Autonomous parallel control not disabled\n");
		}
		supply_config.attr_grp = pm660_groups;
	} else {
		rc = smb_init_hw(chip);
		if (rc < 0)
			return rc;
	}

	supply_config.drv_data = chip;
	supply_config.fwnode = dev_fwnode(&pdev->dev);

	desc = devm_kzalloc(chip->dev, sizeof(smb_psy_desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	memcpy(desc, &smb_psy_desc, sizeof(smb_psy_desc));
	if (monitor) {
		desc->set_property = pm660_set_thermal_level;
		desc->property_is_writeable = NULL;
		if (chip->skin && chip->skin->battery_policy) {
			props = devm_kcalloc(chip->dev, ARRAY_SIZE(smb_properties) + 1,
					     sizeof(*props), GFP_KERNEL);
			if (!props)
				return -ENOMEM;
			memcpy(props, smb_properties, sizeof(smb_properties));
			props[ARRAY_SIZE(smb_properties)] = POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT;
			desc->properties = props;
			desc->num_properties = ARRAY_SIZE(smb_properties) + 1;
		}
	}
	desc->name =
		devm_kasprintf(chip->dev, GFP_KERNEL, "%s-charger",
			       (const char *)device_get_match_data(chip->dev));
	if (!desc->name)
		return -ENOMEM;

	chip->chg_psy =
		devm_power_supply_register(chip->dev, desc, &supply_config);
	if (IS_ERR(chip->chg_psy))
		return dev_err_probe(chip->dev, PTR_ERR(chip->chg_psy),
				     "failed to register power supply\n");

	if (monitor) {
		platform_set_drvdata(pdev, chip);
		if (chip->skin) {
			rc = devm_add_action_or_reset(chip->dev, pm660_skin_stop, chip);
			if (rc)
				return rc;
			enable_delayed_work(&chip->status_change_work);
		}
		rc = smb_monitor_irqs(pdev, chip);
		if (!rc && chip->skin)
			queue_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
		return rc;
	}

	rc = power_supply_get_battery_info(chip->chg_psy, &chip->batt_info);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to get battery info\n");

	rc = devm_delayed_work_autocancel(chip->dev, &chip->status_change_work,
					  smb_status_change_work);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to init status change work\n");

	rc = (chip->batt_info->voltage_max_design_uv - 3487500) / 7500;
	/* PM660 selector zero represents 3.4875 V. */
	if (!of_device_is_compatible(pdev->dev.of_node, "qcom,pm660-charger"))
		rc++;
	rc = regmap_update_bits(chip->regmap, chip->base + FLOAT_VOLTAGE_CFG,
				FLOAT_VOLTAGE_SETTING_MASK, rc);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set vbat max\n");

	rc = smb_init_irq(chip, &irq, "bat-ov", smb_handle_batt_overvoltage);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &chip->cable_irq, "usb-plugin",
			   smb_handle_usb_plugin);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &irq, "usbin-icl-change",
			   smb_handle_usb_icl_change);
	if (rc < 0)
		return rc;
	rc = smb_init_irq(chip, &irq, "wdog-bark", smb_handle_wdog_bark);
	if (rc < 0)
		return rc;

	devm_device_init_wakeup(chip->dev);

	rc = devm_pm_set_wake_irq(chip->dev, chip->cable_irq);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set wake irq\n");

	platform_set_drvdata(pdev, chip);

	/* Initialise charger state */
	schedule_delayed_work(&chip->status_change_work, 0);

	return 0;
}

static const struct of_device_id smb_match_id_table[] = {
	{ .compatible = "smartisan,osborn-smb2", .data = "pm660" },
	{ .compatible = "qcom,pmi8998-charger", .data = "pmi8998" },
	{ .compatible = "qcom,pm660-charger", .data = "pm660" },
	{ /* sentinal */ }
};
MODULE_DEVICE_TABLE(of, smb_match_id_table);

static int pm660_parallel_suspend(struct device *dev)
{
	struct smb_chip *chip = dev_get_drvdata(dev);
	int ret;

	if (!chip || !chip->skin || !chip->skin->parallel.enabled)
		return 0;
	disable_delayed_work_sync(&chip->status_change_work);
	ret = pm660_pl_stop(chip, false);
	if (ret) {
		enable_delayed_work(&chip->status_change_work);
		queue_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	}
	return ret;
}

static int pm660_parallel_resume(struct device *dev)
{
	struct smb_chip *chip = dev_get_drvdata(dev);

	if (chip && chip->skin && chip->skin->parallel.enabled) {
		enable_delayed_work(&chip->status_change_work);
		queue_delayed_work(system_freezable_wq, &chip->status_change_work, 0);
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm660_parallel_pm, pm660_parallel_suspend,
				 pm660_parallel_resume);

static void pm660_parallel_shutdown(struct platform_device *pdev)
{
	struct smb_chip *chip = platform_get_drvdata(pdev);

	if (chip && chip->skin && chip->skin->parallel.enabled)
		pm660_skin_stop(chip);
}

static struct platform_driver qcom_spmi_smb = {
	.probe = smb_probe,
	.shutdown = pm660_parallel_shutdown,
	.driver = {
		.name = "qcom-smbx-charger",
		.pm = pm_sleep_ptr(&pm660_parallel_pm),
		.of_match_table = smb_match_id_table,
		},
};

module_platform_driver(qcom_spmi_smb);

MODULE_AUTHOR("Casey Connolly <casey.connolly@linaro.org>");
MODULE_DESCRIPTION("Qualcomm SMB2 Charger Driver");
MODULE_LICENSE("GPL");
