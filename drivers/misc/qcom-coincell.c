// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013, The Linux Foundation. All rights reserved.
 * Copyright (c) 2015, Sony Mobile Communications Inc.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/platform_device.h>

struct qcom_coincell {
	struct device	*dev;
	struct regmap	*regmap;
	u32		base_addr;
};

#define QCOM_COINCELL_REG_TYPE		0x04
#define QCOM_COINCELL_REG_RSET		0x44
#define QCOM_COINCELL_REG_VSET		0x45
#define QCOM_COINCELL_REG_ENABLE	0x46

#define QCOM_COINCELL_ENABLE		BIT(7)

static const int qcom_rset_map[] = { 2100, 1700, 1200, 800 };
static const int qcom_vset_map[] = { 2500, 3200, 3100, 3000 };
/* NOTE: for pm8921 and others, voltage of 2500 is 16 (10000b), not 0 */

/* if enable==0, rset and vset are ignored */
static int qcom_coincell_chgr_config(struct qcom_coincell *chgr, int rset,
				     int vset, bool enable)
{
	int i, j, rc;

	/* if disabling, just do that and skip other operations */
	if (!enable)
		return regmap_write(chgr->regmap,
			  chgr->base_addr + QCOM_COINCELL_REG_ENABLE, 0);

	/* find index for current-limiting resistor */
	for (i = 0; i < ARRAY_SIZE(qcom_rset_map); i++)
		if (rset == qcom_rset_map[i])
			break;

	if (i >= ARRAY_SIZE(qcom_rset_map)) {
		dev_err(chgr->dev, "invalid rset-ohms value %d\n", rset);
		return -EINVAL;
	}

	/* find index for charge voltage */
	for (j = 0; j < ARRAY_SIZE(qcom_vset_map); j++)
		if (vset == qcom_vset_map[j])
			break;

	if (j >= ARRAY_SIZE(qcom_vset_map)) {
		dev_err(chgr->dev, "invalid vset-millivolts value %d\n", vset);
		return -EINVAL;
	}

	rc = regmap_write(chgr->regmap,
			  chgr->base_addr + QCOM_COINCELL_REG_RSET, i);
	if (rc) {
		/*
		 * This is mainly to flag a bad base_addr (reg) from dts.
		 * Other failures writing to the registers should be
		 * extremely rare, or indicative of problems that
		 * should be reported elsewhere (eg. spmi failure).
		 */
		dev_err(chgr->dev, "could not write to RSET register\n");
		return rc;
	}

	rc = regmap_write(chgr->regmap,
		chgr->base_addr + QCOM_COINCELL_REG_VSET, j);
	if (rc)
		return rc;

	/* set 'enable' register */
	return regmap_write(chgr->regmap,
			    chgr->base_addr + QCOM_COINCELL_REG_ENABLE,
			    QCOM_COINCELL_ENABLE);
}

/* The QPNP binding allows each setting to be omitted independently. */
static int osborn_coincell_parse(struct qcom_coincell *chgr, const char *prop,
				const int *map, size_t count, int *index)
{
	struct device_node *node = chgr->dev->of_node;
	u32 value;
	size_t i;

	*index = -1;
	if (!of_property_present(node, prop))
		return 0;
	if (of_property_count_u32_elems(node, prop) != 1 ||
	    of_property_read_u32(node, prop, &value))
		return -EINVAL;

	for (i = 0; i < count; i++) {
		if (map[i] == value) {
			*index = i;
			return 0;
		}
	}
	return dev_err_probe(chgr->dev, -EINVAL, "invalid %s: %u\n", prop, value);
}

static int osborn_coincell_set(struct qcom_coincell *chgr, u32 offset, int index)
{
	if (index < 0)
		return 0;
	return regmap_write(chgr->regmap, chgr->base_addr + offset, index);
}

static int osborn_coincell_config(struct qcom_coincell *chgr)
{
	u8 type[2], regs[3];
	static const int enable_map[] = { 0, 1 };
	int ret, rset, vset, enable;

	ret = regmap_bulk_read(chgr->regmap, chgr->base_addr + QCOM_COINCELL_REG_TYPE,
			       type, sizeof(type));
	if (ret)
		return ret;
	if (type[0] != 0x02 || type[1] != 0x20)
		return dev_err_probe(chgr->dev, -ENODEV,
				     "invalid type %#x or subtype %#x\n", type[0], type[1]);

	/* Validate the complete request before changing any charge setting. */
	ret = osborn_coincell_parse(chgr, "qcom,rset-ohms", qcom_rset_map,
				     ARRAY_SIZE(qcom_rset_map), &rset);
	if (ret)
		return ret;
	ret = osborn_coincell_parse(chgr, "qcom,vset-millivolts", qcom_vset_map,
				     ARRAY_SIZE(qcom_vset_map), &vset);
	if (ret)
		return ret;
	ret = osborn_coincell_parse(chgr, "qcom,charge-enable", enable_map,
				     ARRAY_SIZE(enable_map), &enable);
	if (ret)
		return ret;

	/* Neither stock Osborn DT sets these. Preserve the boot values in that case. */
	ret = osborn_coincell_set(chgr, QCOM_COINCELL_REG_RSET, rset);
	if (ret)
		return ret;
	ret = osborn_coincell_set(chgr, QCOM_COINCELL_REG_VSET, vset);
	if (ret)
		return ret;
	if (enable >= 0) {
		ret = osborn_coincell_set(chgr, QCOM_COINCELL_REG_ENABLE,
					   enable ? QCOM_COINCELL_ENABLE : 0);
		if (ret)
			return ret;
	}

	/* Readback diagnostics do not change the probe result. */
	ret = regmap_bulk_read(chgr->regmap, chgr->base_addr + QCOM_COINCELL_REG_RSET,
			       regs, sizeof(regs));
	if (ret) {
		dev_err(chgr->dev, "cannot read back charger settings: %d\n", ret);
		return 0;
	}
	if (regs[0] >= ARRAY_SIZE(qcom_rset_map) || regs[1] >= ARRAY_SIZE(qcom_vset_map)) {
		dev_err(chgr->dev, "invalid RSET %#x or VSET %#x\n", regs[0], regs[1]);
		return 0;
	}

	dev_info(chgr->dev, "enabled=%c, voltage=%d mV, resistance=%d ohm\n",
		 regs[2] & QCOM_COINCELL_ENABLE ? 'Y' : 'N',
		 qcom_vset_map[regs[1]], qcom_rset_map[regs[0]]);
	return 0;
}

static int qcom_coincell_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct qcom_coincell chgr;
	u32 rset = 0;
	u32 vset = 0;
	bool enable;
	int rc;

	chgr.dev = &pdev->dev;

	chgr.regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chgr.regmap) {
		dev_err(chgr.dev, "Unable to get regmap\n");
		return -EINVAL;
	}

	rc = of_property_read_u32(node, "reg", &chgr.base_addr);
	if (rc)
		return rc;

	if (of_device_is_compatible(node, "qcom,qpnp-coincell")) {
		if (!of_machine_is_compatible("smartisan,osborn"))
			return -ENODEV;

		return osborn_coincell_config(&chgr);
	}

	enable = !of_property_read_bool(node, "qcom,charger-disable");

	if (enable) {
		rc = of_property_read_u32(node, "qcom,rset-ohms", &rset);
		if (rc) {
			dev_err(chgr.dev,
				"can't find 'qcom,rset-ohms' in DT block");
			return rc;
		}

		rc = of_property_read_u32(node, "qcom,vset-millivolts", &vset);
		if (rc) {
			dev_err(chgr.dev,
			    "can't find 'qcom,vset-millivolts' in DT block");
			return rc;
		}
	}

	return qcom_coincell_chgr_config(&chgr, rset, vset, enable);
}

static const struct of_device_id qcom_coincell_match_table[] = {
	{ .compatible = "qcom,pm8941-coincell", },
	{ .compatible = "qcom,qpnp-coincell", },
	{}
};

MODULE_DEVICE_TABLE(of, qcom_coincell_match_table);

static struct platform_driver qcom_coincell_driver = {
	.driver	= {
		.name		= "qcom-spmi-coincell",
		.of_match_table	= qcom_coincell_match_table,
	},
	.probe		= qcom_coincell_probe,
};

module_platform_driver(qcom_coincell_driver);

MODULE_DESCRIPTION("Qualcomm PMIC coincell charger driver");
MODULE_LICENSE("GPL v2");
