// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2014, The Linux Foundation. All rights reserved. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <soc/qcom/boot_stats.h>

struct boot_stats {
	u32 bootloader_start;
	u32 bootloader_end;
	u32 bootloader_display;
	u32 bootloader_load_kernel;
};

static int read_boot_stats(struct boot_stats *stats)
{
	struct device_node *np, *parent;
	struct regmap *map;
	u32 reg[2];
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,msm-imem-boot_stats");
	if (!np)
		return -ENODEV;
	ret = of_property_read_u32_array(np, "reg", reg, ARRAY_SIZE(reg));
	parent = of_get_parent(np);
	of_node_put(np);
	if (!parent)
		return -ENODEV;
	if (ret || !of_device_is_compatible(parent, "qcom,sdm630-imem") ||
	    reg[0] != 0x6b0 || reg[1] < sizeof(*stats)) {
		of_node_put(parent);
		return -EINVAL;
	}
	map = syscon_node_to_regmap(parent);
	of_node_put(parent);
	if (IS_ERR(map))
		return PTR_ERR(map);
	return regmap_bulk_read(map, reg[0], stats, sizeof(*stats) / sizeof(u32));
}

int boot_stats_init(void)
{
	struct device_node *np;
	struct boot_stats stats;
	struct resource res;
	void __iomem *counter;
	u32 freq, timestamp;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	ret = read_boot_stats(&stats);
	if (ret)
		return ret;
	np = of_find_compatible_node(NULL, NULL, "qcom,mpm2-sleep-counter");
	if (!np)
		return -ENODEV;
	ret = of_property_read_u32(np, "clock-frequency", &freq);
	if (!ret)
		ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ret;
	if (!freq || res.start != 0x10a3000 || resource_size(&res) < sizeof(u32))
		return -EINVAL;
	counter = ioremap(res.start, sizeof(u32));
	if (!counter)
		return -ENOMEM;
	timestamp = readl_relaxed(counter);
	iounmap(counter);

	pr_info("KPI: Bootloader start count = %u\n", stats.bootloader_start);
	pr_info("KPI: Bootloader end count = %u\n", stats.bootloader_end);
	pr_info("KPI: Bootloader display count = %u\n", stats.bootloader_display);
	pr_info("KPI: Bootloader load kernel count = %u\n", stats.bootloader_load_kernel);
	pr_info("KPI: Kernel MPM timestamp = %u\n", timestamp);
	pr_info("KPI: Kernel MPM Clock frequency = %u\n", freq);
	return 0;
}
subsys_initcall(boot_stats_init);
