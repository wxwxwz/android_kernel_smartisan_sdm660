// SPDX-License-Identifier: GPL-2.0-only
/* Cable detection and USB2 host power for the PM660 on the Osborn. */
#include <linux/delay.h>
#include <linux/extcon-provider.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>
#include <linux/usb/class-dual-role.h>
#include <linux/gpio/consumer.h>
#include <linux/workqueue.h>

#include "../phy/otg-wakelock.h"

#define APSD_STATUS_REG		0x07
#define APSD_DTC_STATUS_DONE_BIT	BIT(0)
#define APSD_RESULT_STATUS_MASK	GENMASK(6, 0)
#define CDP_CHARGER_BIT		BIT(2)
#define SDP_CHARGER_BIT		BIT(0)

/* USBIN peripheral base + 0x0b is TYPE_C_STATUS_1 in the factory map. */
#define PM660_TYPEC_STATUS_1	0x0b
#define PM660_RP_1P5		BIT(6)
#define PM660_RP_3P0		BIT(5)
#define PM660_DFP_MASK		GENMASK(3, 0)
#define PM660_RD_OPEN		BIT(3)
#define PM660_RD_RD		BIT(1)
#define PM660_RA_RA		BIT(0)
#define PM660_DFP		BIT(7)
#define PM660_VBUS		BIT(6)
#define PM660_VBUS_ERROR	BIT(5)
#define PM660_DEBOUNCED		BIT(4)
#define PM660_FLIPPED		BIT(1)
#define PM660_ATTACHED		BIT(0)

#define OTG_STATUS		0x1109
#define SOFTSTART_DONE		BIT(3)
#define OTG_INT_RT		0x1110
#define OTG_FAULTS		GENMASK(2, 0)
#define OTG_CMD			0x1140
#define OTG_ENABLE		BIT(0)
#define OTG_CL			0x1152
#define OTG_CL_MASK			GENMASK(2, 0)
#define OTG_CL_250MA		0
#define OTG_CL_500MA		1
#define OTG_CFG			0x1153
#define OTG_THERMAL_SHUTDOWN	BIT(5)
#define OTG_HW_ENABLE		BIT(1)
#define OTG_ENG_CFG		0x11c0
#define HALT_1_IN_8		BIT(0)
#define USB_CMD_IL		0x1340
#define USB_SUSPEND		BIT(0)
#define TYPEC_IRQ_CFG		0x1367
#define IRQ_CC_CHANGE		BIT(2)
#define TYPEC_SW_CTRL		0x1368
#define TYPEC_ROLE_MASK		GENMASK(2, 0)
#define TYPEC_SINK_ONLY		BIT(2)
#define VCONN_SW_CONTROL	BIT(4)
#define VCONN_ENABLE		BIT(3)
#define DC_SOFTSTART_CFG	0x14c1
#define OTG_SS_MASK		GENMASK(2, 0)
#define OTG_SS_SLOW		3

static const unsigned int pm660_cables[] = {
	EXTCON_USB, EXTCON_USB_HOST, EXTCON_NONE,
};

static const char * const pm660_fault_names[] = {
	"otg-fail", "otg-overcurrent", "otg-oc-dis",
};

struct pm660_cc {
	struct device *dev;
	struct regmap *map;
	u32 base;
	struct typec_port *port;
	struct typec_partner *partner;
	enum typec_accessory accessory;
	struct delayed_work work;
	struct extcon_dev *extcon;
	atomic_t fault;
	struct gpio_desc *audio_select, *audio_detect;
	bool audio, mux_dirty;
	bool can_source;
	bool pending_off;
	bool resume_input;
	bool host;
	struct otgwl_lock *vbus_lock;
	struct dual_role_phy_instance *dual_role;
	struct dual_role_phy_desc dr_desc;
	unsigned int dual_role_state;
};

/*
 * Keep the role tuple in one word. The cable worker publishes a new
 * snapshot only after host power and the USB data mux have settled.
 */
#define PM660_ROLE_HOST	BIT(0)
#define PM660_ROLE_DEVICE	BIT(1)
#define PM660_ROLE_SOURCE	BIT(2)
#define PM660_ROLE_SINK	BIT(3)

static const enum dual_role_property usbpd_dr_properties[] = {
	DUAL_ROLE_PROP_SUPPORTED_MODES,
	DUAL_ROLE_PROP_MODE,
	DUAL_ROLE_PROP_PR,
	DUAL_ROLE_PROP_DR,
};

static int usbpd_dr_get_property(struct dual_role_phy_instance *dual_role,
				 enum dual_role_property prop, unsigned int *val)
{
	struct pm660_cc *cc = dual_role_get_drvdata(dual_role);
	unsigned int state;

	if (!cc)
		return -ENODEV;
	state = READ_ONCE(cc->dual_role_state);
	switch (prop) {
	case DUAL_ROLE_PROP_MODE:
		*val = state & PM660_ROLE_HOST ? DUAL_ROLE_PROP_MODE_DFP :
		       state & PM660_ROLE_DEVICE ? DUAL_ROLE_PROP_MODE_UFP :
		       DUAL_ROLE_PROP_MODE_NONE;
		break;
	case DUAL_ROLE_PROP_PR:
		*val = state & PM660_ROLE_SOURCE ? DUAL_ROLE_PROP_PR_SRC :
		       state & PM660_ROLE_SINK ? DUAL_ROLE_PROP_PR_SNK :
		       DUAL_ROLE_PROP_PR_NONE;
		break;
	case DUAL_ROLE_PROP_DR:
		*val = state & PM660_ROLE_HOST ? DUAL_ROLE_PROP_DR_HOST :
		       state & PM660_ROLE_DEVICE ? DUAL_ROLE_PROP_DR_DEVICE :
		       DUAL_ROLE_PROP_DR_NONE;
		break;
	default:
		return -ENODATA;
	}
	return 0;
}

/* Do not advertise PD role swaps without a policy engine. */
static const struct dual_role_phy_desc dr_desc = {
	.name = "otg_default",
	.supported_modes = DUAL_ROLE_SUPPORTED_MODES_DFP_AND_UFP,
	.properties = usbpd_dr_properties,
	.num_properties = ARRAY_SIZE(usbpd_dr_properties),
	.get_property = usbpd_dr_get_property,
};

static void pm660_report_usb_role(struct pm660_cc *cc, bool sink)
{
	enum usb_phy_events event = USB_EVENT_NONE;
	unsigned int state = 0;
	u8 apsd[2];

	if (cc->host) {
		state = PM660_ROLE_HOST | PM660_ROLE_SOURCE;
		event = USB_EVENT_ID;
	} else if (sink) {
		/* A wall charger must not leave a permanent data wake lock. */
		state = PM660_ROLE_SINK;
		event = USB_EVENT_CHARGER;
		if (!regmap_bulk_read(cc->map, cc->base + APSD_STATUS_REG, apsd,
				      sizeof(apsd)) && (apsd[0] & APSD_DTC_STATUS_DONE_BIT)) {
			u8 result = apsd[1] & APSD_RESULT_STATUS_MASK;

			if (result == SDP_CHARGER_BIT || result == CDP_CHARGER_BIT) {
				state |= PM660_ROLE_DEVICE;
				event = USB_EVENT_VBUS;
			}
		}
	}

	otgwl_handle_event(cc->vbus_lock, event);
	if (state != READ_ONCE(cc->dual_role_state)) {
		WRITE_ONCE(cc->dual_role_state, state);
		if (cc->dual_role)
			dual_role_instance_changed(cc->dual_role);
	}
}

/* PM660 requires a peripheral unlock immediately before each trim write. */
static int pm660_trim(struct pm660_cc *cc, u16 reg, u8 mask, u8 value)
{
	unsigned int old;
	struct reg_sequence seq[] = {
		{ (reg & 0xff00) | 0xd0, 0xa5 },
		{ reg, 0 },
	};
	int ret;

	ret = regmap_read(cc->map, reg, &old);
	if (ret)
		return ret;
	seq[1].def = (old & ~mask) | (value & mask);
	return regmap_multi_reg_write(cc->map, seq, ARRAY_SIZE(seq));
}

static bool pm660_passive_sink(const u8 *status)
{
	u8 mask = PM660_ATTACHED | PM660_DEBOUNCED | PM660_DFP;

	return (status[3] & (mask | PM660_VBUS_ERROR)) == mask &&
	       (status[1] & PM660_DFP_MASK) == PM660_RD_OPEN;
}

static int pm660_check_source(struct pm660_cc *cc, bool starting)
{
	u8 status[4];
	unsigned int rt;
	int ret;

	ret = regmap_read(cc->map, OTG_INT_RT, &rt);
	if (ret)
		return ret;
	if ((rt & OTG_FAULTS) || atomic_read(&cc->fault))
		return -EIO;
	ret = regmap_bulk_read(cc->map, cc->base + PM660_TYPEC_STATUS_1, status, sizeof(status));
	if (ret)
		return ret;
	if (!pm660_passive_sink(status))
		return -ENOTCONN;
	/* A powered port must never be driven from the battery. */
	if (starting && (status[3] & PM660_VBUS))
		return -EBUSY;
	return 0;
}

static int pm660_source_off(struct pm660_cc *cc)
{
	int ret, rc;

	if (cc->host) {
		extcon_set_state_sync(cc->extcon, EXTCON_USB_HOST, false);
		cc->host = false;
	}
	if (!cc->pending_off)
		return 0;

	/* Cut the output even if its prior current-limit write failed. */
	ret = regmap_clear_bits(cc->map, OTG_CMD, OTG_ENABLE);
	if (ret)
		return ret;
	ret = regmap_update_bits(cc->map, OTG_CL, OTG_CL_MASK, OTG_CL_250MA);
	rc = pm660_trim(cc, OTG_ENG_CFG, HALT_1_IN_8, 0);
	if (!ret)
		ret = rc;
	/* Once the boost is off the input can return to its previous state. */
	if (cc->resume_input) {
		rc = regmap_clear_bits(cc->map, USB_CMD_IL, USB_SUSPEND);
		if (!rc)
			cc->resume_input = false;
		if (!ret)
			ret = rc;
	}
	if (ret)
		return ret;
	cc->pending_off = false;
	return 0;
}

static int pm660_source_on(struct pm660_cc *cc)
{
	unsigned int value;
	int ret, i;

	ret = pm660_check_source(cc, true);
	if (ret)
		return ret;
	ret = regmap_read(cc->map, USB_CMD_IL, &value);
	if (ret)
		return ret;
	cc->pending_off = true;
	cc->resume_input = !(value & USB_SUSPEND);
	ret = regmap_set_bits(cc->map, USB_CMD_IL, USB_SUSPEND);
	if (ret)
		return ret;
	ret = pm660_trim(cc, OTG_ENG_CFG, HALT_1_IN_8, HALT_1_IN_8);
	if (ret)
		return ret;
	ret = regmap_update_bits(cc->map, OTG_CL, OTG_CL_MASK, OTG_CL_250MA);
	if (ret)
		return ret;
	ret = pm660_check_source(cc, true);
	if (ret)
		return ret;
	ret = regmap_set_bits(cc->map, OTG_CMD, OTG_ENABLE);
	if (ret)
		return ret;
	/* PM660 erratum: start at 250 mA, then wait for the boost ramp. */
	for (i = 0; i < 16; i++) {
		if (i < 7)
			usleep_range(2000, 2200);
		else
			usleep_range(9000, 9200);
		ret = pm660_check_source(cc, false);
		if (ret)
			return ret;
		ret = regmap_read(cc->map, OTG_STATUS, &value);
		if (ret)
			return ret;
		if (value & SOFTSTART_DONE)
			break;
	}
	if (!(value & SOFTSTART_DONE))
		return -ETIMEDOUT;
	ret = regmap_update_bits(cc->map, OTG_CL, OTG_CL_MASK, OTG_CL_500MA);
	if (ret)
		return ret;
	ret = pm660_check_source(cc, false);
	if (ret)
		return ret;
	/* Drop the old gadget indication before publishing the host. */
	if (extcon_get_state(cc->extcon, EXTCON_USB))
		extcon_set_state_sync(cc->extcon, EXTCON_USB, false);
	cc->host = true;
	ret = extcon_set_state_sync(cc->extcon, EXTCON_USB_HOST, true);
	if (!ret)
		dev_info(cc->dev, "USB host enabled at 500 mA\n");
	return ret;
}

static int pm660_configure_otg(struct pm660_cc *cc)
{
	int ret;

	/* Switch to software control with the boost command cleared. */
	ret = regmap_clear_bits(cc->map, OTG_CMD, OTG_ENABLE);
	if (ret)
		return ret;
	ret = regmap_update_bits(cc->map, OTG_CFG,
				 OTG_THERMAL_SHUTDOWN | OTG_HW_ENABLE, OTG_THERMAL_SHUTDOWN);
	if (ret)
		return ret;
	ret = pm660_trim(cc, DC_SOFTSTART_CFG, OTG_SS_MASK, OTG_SS_SLOW);
	if (ret)
		return ret;
	ret = regmap_set_bits(cc->map, TYPEC_IRQ_CFG, IRQ_CC_CHANGE);
	if (ret)
		return ret;
	/* DRP, with unpowered VCONN: only ordinary Rd/open cables can source. */
	return regmap_update_bits(cc->map, TYPEC_SW_CTRL,
				  TYPEC_ROLE_MASK | VCONN_SW_CONTROL | VCONN_ENABLE,
				  VCONN_SW_CONTROL);
}

/* OS105 selects the analog wires before triggering MBHC, and releases in reverse. */
static int pm660_audio_mux(struct pm660_cc *cc, bool audio)
{
	int ret;

	if (!cc->audio_select || (audio == cc->audio && !cc->mux_dirty))
		return 0;
	cc->mux_dirty = true;
	if (audio) {
		ret = gpiod_set_value_cansleep(cc->audio_select, 1);
		if (ret)
			return ret;
		ret = gpiod_set_value_cansleep(cc->audio_detect, 1);
	} else {
		ret = gpiod_set_value_cansleep(cc->audio_detect, 0);
		if (ret)
			return ret;
		ret = gpiod_set_value_cansleep(cc->audio_select, 0);
	}
	if (!ret) {
		cc->audio = audio;
		cc->mux_dirty = false;
	}
	return ret;
}

static bool pm660_audio_accessory(const u8 *status)
{
	u8 attached = PM660_ATTACHED | PM660_DEBOUNCED | PM660_DFP;

	return (status[3] & (attached | PM660_VBUS_ERROR | PM660_VBUS)) == attached &&
	       (status[1] & PM660_DFP_MASK) == PM660_RA_RA;
}

static void pm660_cc_cleanup(void *data)
{
	struct pm660_cc *cc = data;

	pm660_audio_mux(cc, false);
	if (pm660_source_off(cc))
		dev_err(cc->dev, "Could not shut down OTG boost\n");
	regmap_update_bits(cc->map, TYPEC_SW_CTRL, TYPEC_ROLE_MASK, TYPEC_SINK_ONLY);
	typec_unregister_partner(cc->partner);
	typec_unregister_port(cc->port);
}

static void pm660_report_cable(struct pm660_cc *cc, const u8 *status)
{
	struct typec_partner_desc desc = {};
	enum typec_pwr_opmode opmode = TYPEC_PWR_MODE_USB;
	bool attached, source;
	attached = (status[3] & PM660_ATTACHED) && (status[3] & PM660_DEBOUNCED);
	source = attached && (status[3] & PM660_DFP);
	if (source) {
		switch (status[1] & PM660_DFP_MASK) {
		case PM660_RD_RD:
			desc.accessory = TYPEC_ACCESSORY_DEBUG;
			break;
		case PM660_RA_RA:
			desc.accessory = TYPEC_ACCESSORY_AUDIO;
			break;
		}
	} else if (attached) {
		if (status[0] & PM660_RP_3P0)
			opmode = TYPEC_PWR_MODE_3_0A;
		else if (status[0] & PM660_RP_1P5)
			opmode = TYPEC_PWR_MODE_1_5A;
	}

	if (cc->partner && (!attached || cc->accessory != desc.accessory)) {
		typec_unregister_partner(cc->partner);
		cc->partner = NULL;
	}
	typec_set_data_role(cc->port, cc->host ? TYPEC_HOST : TYPEC_DEVICE);
	typec_set_pwr_role(cc->port, source ? TYPEC_SOURCE : TYPEC_SINK);
	typec_set_pwr_opmode(cc->port, opmode);
	if (!attached) {
		typec_set_orientation(cc->port, TYPEC_ORIENTATION_NONE);
		return;
	}
	typec_set_orientation(cc->port, status[3] & PM660_FLIPPED ?
			      TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL);
	if (!cc->partner) {
		struct typec_partner *partner = typec_register_partner(cc->port, &desc);

		if (IS_ERR(partner)) {
			dev_err_ratelimited(cc->dev, "Cannot register USB partner: %ld\n",
					    PTR_ERR(partner));
			return;
		}
		cc->partner = partner;
		cc->accessory = desc.accessory;
	}
}

static void pm660_cc_update(struct work_struct *work)
{
	struct pm660_cc *cc = container_of(to_delayed_work(work), struct pm660_cc, work);
	u8 status[4] = {};
	bool sink = false, audio = false;
	int ret;

	ret = regmap_bulk_read(cc->map, cc->base + PM660_TYPEC_STATUS_1, status, sizeof(status));
	if (ret)
		goto stop;
	audio = pm660_audio_accessory(status);
	if (!audio) {
		ret = pm660_audio_mux(cc, false);
		if (ret)
			goto stop;
	}
	if (!(status[3] & PM660_ATTACHED))
		atomic_set(&cc->fault, 0);
	sink = (status[3] & (PM660_ATTACHED | PM660_DEBOUNCED | PM660_DFP |
			     PM660_VBUS | PM660_VBUS_ERROR)) ==
	       (PM660_ATTACHED | PM660_DEBOUNCED | PM660_VBUS);
	if (!cc->host && cc->pending_off)
		goto stop;
	if (cc->can_source && pm660_passive_sink(status) && !atomic_read(&cc->fault))
		ret = cc->host ? pm660_check_source(cc, false) : pm660_source_on(cc);
	else
		goto stop;
	if (!ret)
		goto report;
stop:
	if (ret) {
		atomic_set(&cc->fault, 1);
		dev_err_ratelimited(cc->dev, "CC/OTG interlock: %d\n", ret);
	}
	ret = pm660_source_off(cc);
	if (ret)
		dev_err_ratelimited(cc->dev, "OTG shutdown failed: %d\n", ret);
report:
	sink = sink && !cc->pending_off && !cc->audio && !cc->mux_dirty;
	if (extcon_get_state(cc->extcon, EXTCON_USB) != sink)
		extcon_set_state_sync(cc->extcon, EXTCON_USB, sink);
	if (pm660_audio_mux(cc, audio && !cc->host && !cc->pending_off &&
			    !atomic_read(&cc->fault)))
		dev_err_ratelimited(cc->dev, "Analog headset mux did not settle\n");
	pm660_report_cable(cc, status);
	if (cc->dual_role || cc->vbus_lock)
		pm660_report_usb_role(cc, sink);
	/* Also catch a lost IRQ and retry an incomplete power-down. */
	queue_delayed_work(system_freezable_wq, &cc->work,
			   msecs_to_jiffies(cc->pending_off ? 200 : 2000));
}

static irqreturn_t pm660_fault_irq(int irq, void *data)
{
	struct pm660_cc *cc = data;

	atomic_set(&cc->fault, 1);
	dev_warn_ratelimited(cc->dev, "OTG fault on IRQ %d\n", irq);
	mod_delayed_work(system_freezable_wq, &cc->work, 0);
	return IRQ_HANDLED;
}

static irqreturn_t pm660_cc_irq(int irq, void *data)
{
	struct pm660_cc *cc = data;

	mod_delayed_work(system_freezable_wq, &cc->work, 0);
	return IRQ_HANDLED;
}

static void pm660_cc_disable_work(void *data)
{
	struct pm660_cc *cc = data;

	/* Keep late IRQs from requeuing work while the providers unwind. */
	disable_delayed_work_sync(&cc->work);
}

static int pm660_cc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_capability cap = {
		.type = TYPEC_PORT_DRP,
		.data = TYPEC_PORT_DRD,
		.revision = USB_TYPEC_REV_1_2,
		.prefer_role = TYPEC_NO_PREFERRED_ROLE,
		.orientation_aware = 1,
		.no_mode_control = true,
		.fwnode = dev_fwnode(dev),
	};
	struct pm660_cc *cc;
	int ret, irq, i;

	cc = devm_kzalloc(dev, sizeof(*cc), GFP_KERNEL);
	if (!cc)
		return -ENOMEM;
	cc->dev = dev;
	cc->map = dev_get_regmap(dev->parent, NULL);
	if (!cc->map)
		return -ENODEV;
	ret = device_property_read_u32(dev, "reg", &cc->base);
	if (ret)
		return ret;
	/* Deassert detection before assigning D+/D- to the USB controller. */
	cc->audio_detect = devm_gpiod_get_optional(dev, "audio-detect", GPIOD_OUT_LOW);
	if (IS_ERR(cc->audio_detect))
		return dev_err_probe(dev, PTR_ERR(cc->audio_detect), "Audio detect GPIO unavailable\n");
	cc->audio_select = devm_gpiod_get_optional(dev, "audio-select", GPIOD_OUT_LOW);
	if (IS_ERR(cc->audio_select))
		return dev_err_probe(dev, PTR_ERR(cc->audio_select), "Audio select GPIO unavailable\n");
	if (!!cc->audio_select != !!cc->audio_detect)
		return -EINVAL;
	cc->extcon = devm_extcon_dev_allocate(dev, pm660_cables);
	if (IS_ERR(cc->extcon))
		return PTR_ERR(cc->extcon);
	ret = devm_extcon_dev_register(dev, cc->extcon);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, cc);

	cc->port = typec_register_port(dev, &cap);
	if (IS_ERR(cc->port))
		return dev_err_probe(dev, PTR_ERR(cc->port), "Cannot register USB Type-C port\n");
	ret = devm_add_action_or_reset(dev, pm660_cc_cleanup, cc);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&cc->work, pm660_cc_update);
	disable_delayed_work_sync(&cc->work);
	for (i = 0; i < ARRAY_SIZE(pm660_fault_names); i++) {
		irq = platform_get_irq_byname(pdev, pm660_fault_names[i]);
		if (irq < 0) {
			ret = irq;
			break;
		}
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fault_irq,
						IRQF_ONESHOT, pm660_fault_names[i], cc);
		if (ret)
			break;
	}

	if (!ret)
		ret = pm660_configure_otg(cc);
	cc->can_source = !ret;
	if (ret) {
		dev_warn(dev, "USB source unavailable (%d), using peripheral mode\n", ret);
		regmap_update_bits(cc->map, TYPEC_SW_CTRL, TYPEC_ROLE_MASK, TYPEC_SINK_ONLY);
	}
	irq = platform_get_irq_byname(pdev, "typec-change");
	if (irq >= 0) {
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_cc_irq,
						IRQF_ONESHOT, dev_name(dev), cc);
		if (ret)
			dev_warn(dev, "CC interrupt unavailable (%d), polling\n", ret);
	}
	cc->vbus_lock = otg_wakelock_init(dev);
	if (IS_ENABLED(CONFIG_DUAL_ROLE_USB_INTF)) {
		cc->dr_desc = dr_desc;
		if (!cc->can_source)
			cc->dr_desc.supported_modes = DUAL_ROLE_SUPPORTED_MODES_UFP;
		cc->dual_role = devm_dual_role_instance_register(dev, &cc->dr_desc);
		if (IS_ERR(cc->dual_role)) {
			dev_warn(dev, "dual_role_usb unavailable: %ld\n", PTR_ERR(cc->dual_role));
			cc->dual_role = NULL;
		}
	}
	ret = devm_add_action_or_reset(dev, pm660_cc_disable_work, cc);
	if (ret)
		return ret;
	enable_delayed_work(&cc->work);
	mod_delayed_work(system_freezable_wq, &cc->work, 0);
	return 0;
}

static int pm660_cc_suspend(struct device *dev)
{
	struct pm660_cc *cc = dev_get_drvdata(dev);
	int ret;

	disable_delayed_work_sync(&cc->work);
	ret = pm660_source_off(cc);
	if (ret) {
		enable_delayed_work(&cc->work);
		mod_delayed_work(system_freezable_wq, &cc->work, 0);
	}
	return ret;
}

static int pm660_cc_resume(struct device *dev)
{
	struct pm660_cc *cc = dev_get_drvdata(dev);

	enable_delayed_work(&cc->work);
	mod_delayed_work(system_freezable_wq, &cc->work, 0);
	return 0;
}

static void pm660_cc_shutdown(struct platform_device *pdev)
{
	struct pm660_cc *cc = platform_get_drvdata(pdev);

	disable_delayed_work_sync(&cc->work);
	if (pm660_source_off(cc))
		dev_err(cc->dev, "Could not shut down OTG boost\n");
	regmap_update_bits(cc->map, TYPEC_SW_CTRL, TYPEC_ROLE_MASK, TYPEC_SINK_ONLY);
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm660_cc_pm_ops, pm660_cc_suspend, pm660_cc_resume);

static const struct of_device_id pm660_cc_match[] = {
	{ .compatible = "smartisan,osborn-pm660-cc" },
	{}
};
MODULE_DEVICE_TABLE(of, pm660_cc_match);

static struct platform_driver pm660_cc_driver = {
	.probe = pm660_cc_probe,
	.shutdown = pm660_cc_shutdown,
	.driver = {
		.name = "pm660-cc",
		.of_match_table = pm660_cc_match,
		.pm = pm_sleep_ptr(&pm660_cc_pm_ops),
	},
};
module_platform_driver(pm660_cc_driver);

MODULE_DESCRIPTION("PM660 USB Type-C cable detection");
MODULE_LICENSE("GPL");
