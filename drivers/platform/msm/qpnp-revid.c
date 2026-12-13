// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2017, The Linux Foundation. All rights reserved. */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/qpnp/qpnp-revid.h>
#include <linux/regmap.h>

#define QPNP_REVID_DEV_NAME "qcom,qpnp-revid"

struct revid_chip {
	struct device_node *dev_node;
	struct pmic_revid_data data;
};

/*
 * get_revid_data() has no matching put operation. Keep the three board
 * snapshots immutable even across unbind, removing only the node mapping.
 * The SMB1381 is an I2C device, not an SPMI child.
 */
static struct revid_chip revid_chips[3];
static DEFINE_MUTEX(revid_chips_lock);

struct pmic_revid_data *get_revid_data(struct device_node *dev_node)
{
	unsigned int i;

	if (!dev_node)
		return ERR_PTR(-EINVAL);

	guard(mutex)(&revid_chips_lock);
	for (i = 0; i < ARRAY_SIZE(revid_chips); i++)
		if (revid_chips[i].dev_node == dev_node)
			return &revid_chips[i].data;
	return ERR_PTR(-EINVAL);
}
EXPORT_SYMBOL(get_revid_data);

static void qpnp_revid_remove(void *data)
{
	struct revid_chip *chip = data;

	guard(mutex)(&revid_chips_lock);
	chip->dev_node = NULL;
}

int devm_qpnp_revid_register(struct device *dev, const struct pmic_revid_data *data)
{
	struct revid_chip *chip;
	const char *name;

	if (!dev->of_node || data->pmic_type != PMIC_TYPE)
		return -EINVAL;
	switch (data->pmic_subtype) {
	case PM660_SUBTYPE:
		chip = &revid_chips[0];
		name = "PM660";
		break;
	case PM660L_SUBTYPE:
		chip = &revid_chips[1];
		name = "PM660L";
		break;
	case SMB1381_SUBTYPE:
		chip = &revid_chips[2];
		name = "SMB1381";
		break;
	default:
		return -ENODEV;
	}

	scoped_guard(mutex, &revid_chips_lock) {
		if (chip->dev_node)
			return -EBUSY;
		if (!chip->data.pmic_name) {
			chip->data = *data;
			chip->data.pmic_name = name;
		} else if (chip->data.rev1 != data->rev1 || chip->data.rev2 != data->rev2 ||
			   chip->data.rev3 != data->rev3 || chip->data.rev4 != data->rev4 ||
			   chip->data.fab_id != data->fab_id) {
			return -ESTALE;
		}
		chip->dev_node = dev->of_node;
	}
	return devm_add_action_or_reset(dev, qpnp_revid_remove, chip);
}
EXPORT_SYMBOL_GPL(devm_qpnp_revid_register);

int qpnp_revid_validate(struct device *dev, u8 subtype)
{
	struct pmic_revid_data *data;
	struct device_node *node;

	/* Older Osborn device trees have no revision phandle. */
	if (!dev->of_node || !of_property_present(dev->of_node, "qcom,pmic-revid"))
		return 0;
	node = of_parse_phandle(dev->of_node, "qcom,pmic-revid", 0);
	if (!node)
		return -EINVAL;
	if (!of_device_is_available(node) || !of_device_is_compatible(node, QPNP_REVID_DEV_NAME) ||
	    !dev->parent || node->parent != dev->parent->of_node) {
		of_node_put(node);
		return -EINVAL;
	}
	data = get_revid_data(node);
	of_node_put(node);
	if (IS_ERR(data))
		return -EPROBE_DEFER;
	return data->pmic_subtype == subtype ? 0 : -ENODEV;
}
EXPORT_SYMBOL_GPL(qpnp_revid_validate);

static int qpnp_revid_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	struct pmic_revid_data data = { .fab_id = -EINVAL };
	struct regmap *map;
	unsigned int rev1;
	u32 base;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	ret = of_property_read_u32(dev->of_node, "reg", &base);
	if (ret || base != 0x100)
		return -EINVAL;
	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return PTR_ERR(pmic);
	if (pmic->type != PMIC_TYPE ||
	    (pmic->subtype != PM660_SUBTYPE && pmic->subtype != PM660L_SUBTYPE))
		return -ENODEV;

	/* qcom-spmi-pmic already reports the four STATUS1 options and SID. */
	map = dev_get_regmap(dev->parent, NULL);
	if (!map)
		return -ENODEV;
	ret = regmap_read(map, base, &rev1);
	if (ret)
		return ret;
	data.rev1 = rev1;
	data.rev2 = pmic->rev2;
	data.rev3 = pmic->minor;
	data.rev4 = pmic->major;
	data.pmic_type = pmic->type;
	data.pmic_subtype = pmic->subtype;
	if (of_property_read_bool(dev->of_node, "qcom,fab-id-valid")) {
		if (pmic->subtype != PM660_SUBTYPE)
			return -EINVAL;
		data.fab_id = pmic->fab_id;
	}
	return devm_qpnp_revid_register(dev, &data);
}

static const struct of_device_id qpnp_revid_match_table[] = {
	{ .compatible = QPNP_REVID_DEV_NAME },
	{}
};
MODULE_DEVICE_TABLE(of, qpnp_revid_match_table);

static struct platform_driver qpnp_revid_driver = {
	.probe = qpnp_revid_probe,
	.driver = {
		.name = QPNP_REVID_DEV_NAME,
		.of_match_table = qpnp_revid_match_table,
	},
};

static int __init qpnp_revid_init(void)
{
	return platform_driver_register(&qpnp_revid_driver);
}
subsys_initcall(qpnp_revid_init);

MODULE_DESCRIPTION("QPNP REVID DRIVER");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" QPNP_REVID_DEV_NAME);
