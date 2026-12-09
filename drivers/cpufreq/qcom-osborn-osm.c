// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 SDM660 Operating State Manager firmware handoff. */
#include <linux/bitfield.h>
#include <linux/cpufreq.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/math64.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "qcom-osborn-cprh.h"

#define OSM_DOMAINS		2
#define OSM_ROWS		40
#define OSM_DOMAIN_SIZE		0x2000
#define OSM_ENABLE		0x1004
#define OSM_ROW(n)		(0x1150 + 0x20 * (n))
#define OSM_DESIRED		0x1f10
#define OSM_CORNER		GENMASK(21, 16)
#define OSM_MILLIVOLTS		GENMASK(11, 0)

struct osm_row {
	u32 index, freq, volt, override, spare;
};

struct osm_domain {
	void __iomem *base;
	cpumask_t cpus;
	struct cpufreq_frequency_table table[OSM_ROWS + 1];
	unsigned int khz[OSM_ROWS];
};

struct osborn_osm {
	struct osm_domain domains[OSM_DOMAINS];
	bool registered;
};

static struct osm_row osm_read_row(struct osm_domain *domain, unsigned int i)
{
	void __iomem *row = domain->base + OSM_ROW(i);

	return (struct osm_row) {
		.index = readl_relaxed(row),
		.freq = readl_relaxed(row + 4),
		.volt = readl_relaxed(row + 8),
		.override = readl_relaxed(row + 12),
		.spare = readl_relaxed(row + 20),
	};
}

static ssize_t osm_show_lut(struct osm_domain *domain, char *buf)
{
	ssize_t len;
	int i;

	len = sysfs_emit(buf, "enable=%08x desired=%08x\nindex freq volt override spare\n",
			 readl(domain->base + OSM_ENABLE), readl(domain->base + OSM_DESIRED));
	for (i = 0; i < OSM_ROWS; i++) {
		struct osm_row row = osm_read_row(domain, i);

		len += sysfs_emit_at(buf, len, "%08x %08x %08x %08x %08x\n",
				     row.index, row.freq, row.volt, row.override, row.spare);
	}
	return len;
}

static ssize_t pwr_lut_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct osborn_osm *osm = dev_get_drvdata(dev);

	return osm_show_lut(&osm->domains[0], buf);
}
static DEVICE_ATTR_RO(pwr_lut);

static ssize_t perf_lut_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct osborn_osm *osm = dev_get_drvdata(dev);

	return osm_show_lut(&osm->domains[1], buf);
}
static DEVICE_ATTR_RO(perf_lut);

/* The cold-boot tables can be compared with stock CPR debugfs before
 * admitting a new board initialization sequence. Read only calibrated data.
 */
static ssize_t cprh_calibration_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct nvmem_cell *cell;
	u32 bin, revision;
	u8 *otp;
	size_t bytes;
	ssize_t len;
	int i, j, ret;

	ret = nvmem_cell_read_variable_le_u32(dev, "speed-bin", &bin);
	if (ret)
		return ret;
	cell = nvmem_cell_get(dev, "cprh-calibration");
	if (IS_ERR(cell))
		return PTR_ERR(cell);
	otp = nvmem_cell_read(cell, &bytes);
	nvmem_cell_put(cell);
	if (IS_ERR(otp))
		return PTR_ERR(otp);
	if (bytes != CPRH_OTP_SIZE) {
		kfree(otp);
		return -EINVAL;
	}

	revision = cprh_fuse(otp, (71 - 65) * 64 + 28, 3);
	len = sysfs_emit(buf, "speed_bin=%u fuse_revision=%u\ncluster hz open_uV floor_uV ro quot corner_reg\n",
			 bin, revision);
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct cprh_plan plan = {};

		ret = cprh_make_plan(otp, bin, i, &plan);
		if (ret) {
			len = ret;
			break;
		}
		for (j = 0; j < plan.count; j++) {
			struct cprh_corner *c = &plan.corners[j];

			len += sysfs_emit_at(buf, len, "%s %u %u %u %u %u %08x\n",
					     i ? "perf" : "pwr", c->hz, c->open_uv,
					     c->floor_uv, c->ro, c->quot, c->reg);
		}
	}
	kfree(otp);
	return len;
}
static DEVICE_ATTR_RO(cprh_calibration);

static struct attribute *osm_attrs[] = {
	&dev_attr_pwr_lut.attr, &dev_attr_perf_lut.attr, &dev_attr_cprh_calibration.attr, NULL
};
ATTRIBUTE_GROUPS(osm);

/* The stock DT has five cells per speed-bin row: Hz, frequency register,
 * PLL override, MEM-ACC level, and one-based CPR virtual corner.
 */
struct osm_expected {
	u32 hz, freq, override, spare, corner;
};

static int osm_validate(struct device *dev, struct osm_domain *domain, int id, u32 bin)
{
	const char *cluster = id ? "perfcl" : "pwrcl";
	struct device_node *np = dev->of_node;
	struct osm_expected *lut;
	char prop[40];
	u32 floor[OSM_ROWS], ceiling[OSM_ROWS], prev_uv = 0, desired;
	int count, corners, n, i, ret;
	size_t fields = sizeof(*lut) / sizeof(u32);

	snprintf(prop, sizeof(prop), "qcom,%s-speedbin%u-v0", cluster, bin);
	count = of_property_count_u32_elems(np, prop);
	if (count < 0 || count % fields || count / fields < 2 || count / fields > OSM_ROWS)
		return -EINVAL;
	n = count / fields;
	lut = devm_kcalloc(dev, n, sizeof(*lut), GFP_KERNEL);
	if (!lut)
		return -ENOMEM;
	ret = of_property_read_u32_array(np, prop, (u32 *)lut, count);
	if (ret)
		return ret;
	snprintf(prop, sizeof(prop), "qcom,%s-voltage-floor", cluster);
	corners = of_property_read_variable_u32_array(np, prop, floor, 1, OSM_ROWS);
	if (corners < 0)
		return corners;
	snprintf(prop, sizeof(prop), "qcom,%s-voltage-ceiling", cluster);
	if (of_property_count_u32_elems(np, prop) != corners)
		return -EINVAL;
	ret = of_property_read_u32_array(np, prop, ceiling, corners);
	if (ret)
		return ret;

	for (i = 0; i < OSM_ROWS; i++) {
		const struct osm_expected *entry = &lut[min(i, n - 1)];
		struct osm_row row = osm_read_row(domain, i);
		u32 corner = FIELD_GET(OSM_CORNER, row.volt);
		u32 uv = FIELD_GET(OSM_MILLIVOLTS, row.volt) * 1000;

		if (row.index != i || row.freq != entry->freq ||
		    row.override != entry->override || row.spare != entry->spare ||
		    corner + 1 != entry->corner || corner >= corners ||
		    uv < floor[corner] || uv > ceiling[corner] || uv < prev_uv ||
		    (i >= n && uv != prev_uv)) {
			dev_warn(dev, "%s bin %u differs from OS105 LUT at row %d\n",
				 cluster, bin, i);
			return -EINVAL;
		}
		prev_uv = uv;
		domain->khz[i] = entry->hz / 1000;
		/* OSM uses 300 MHz at row zero during handoff. The stock
		 * CPUFreq tables start at the next row for each cluster.
		 */
		if (i > 0 && i < n) {
			domain->table[i - 1].driver_data = i;
			domain->table[i - 1].frequency = domain->khz[i];
		}
	}
	desired = readl(domain->base + OSM_DESIRED);
	if (desired >= n)
		return -ERANGE;
	domain->table[n - 1].frequency = CPUFREQ_TABLE_END;
	return 0;
}

static int osm_policy_init(struct cpufreq_policy *policy)
{
	struct osborn_osm *osm = cpufreq_get_driver_data();
	int i;

	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *domain = &osm->domains[i];

		if (!cpumask_test_cpu(policy->cpu, &domain->cpus))
			continue;
		cpumask_copy(policy->cpus, &domain->cpus);
		policy->freq_table = domain->table;
		policy->driver_data = domain;
		policy->dvfs_possible_from_any_cpu = true;
		return 0;
	}
	return -ENODEV;
}

static unsigned int osm_get(unsigned int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	struct osm_domain *domain;
	u32 row;

	if (!policy)
		return 0;
	domain = policy->driver_data;
	row = readl(domain->base + OSM_DESIRED);
	return row < OSM_ROWS ? domain->khz[row] : 0;
}

static int osm_target(struct cpufreq_policy *policy, unsigned int index)
{
	struct osm_domain *domain = policy->driver_data;
	u32 row = domain->table[index].driver_data;

	writel(row, domain->base + OSM_DESIRED);
	return readl(domain->base + OSM_DESIRED) == row ? 0 : -EIO;
}

static struct cpufreq_driver osm_driver = {
	.name = "osborn-osm",
	.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_IS_COOLING_DEV,
	.init = osm_policy_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = osm_target,
	.get = osm_get,
};

static int osm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct osborn_osm *osm;
	void __iomem *base;
	bool enabled = true;
	unsigned int cpu;
	u32 bin;
	int i, ret;

	osm = devm_kzalloc(dev, sizeof(*osm), GFP_KERNEL);
	if (!osm)
		return -ENOMEM;
	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);
	platform_set_drvdata(pdev, osm);
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *domain = &osm->domains[i];
		u32 enable;

		domain->base = base + i * OSM_DOMAIN_SIZE;
		enable = readl(domain->base + OSM_ENABLE);
		dev_info(dev, "domain %d enable=%#x desired=%#x LUT0 freq=%#x volt=%#x\n",
			 i, enable, readl(domain->base + OSM_DESIRED),
			 readl(domain->base + OSM_ROW(0) + 4),
			 readl(domain->base + OSM_ROW(0) + 8));
		enabled &= enable == 1;
	}
	if (!enabled) {
		dev_info(dev, "OSM disabled at handoff; cold initialization requires CPRh\n");
		return 0;
	}
	ret = nvmem_cell_read_variable_le_u32(dev, "speed-bin", &bin);
	if (ret)
		return dev_err_probe(dev, ret, "reading OSM speed bin\n");
	for (i = 0; i < OSM_DOMAINS; i++) {
		ret = osm_validate(dev, &osm->domains[i], i, bin);
		if (ret == -ENOMEM)
			return ret;
		if (ret) {
			dev_warn(dev, "domain %d bin %u has no usable firmware LUT (%d)\n",
				 i, bin, ret);
			return 0;
		}
	}
	for_each_present_cpu(cpu) {
		struct device_node *np = of_cpu_device_node_get(cpu);
		struct of_phandle_args args;

		ret = of_parse_phandle_with_args(np, "qcom,freq-domain",
						"#freq-domain-cells", 0, &args);
		of_node_put(np);
		if (ret)
			return ret;
		ret = args.np == dev->of_node && args.args_count == 1 &&
		      args.args[0] < OSM_DOMAINS ? 0 : -EINVAL;
		of_node_put(args.np);
		if (ret)
			return ret;
		cpumask_set_cpu(cpu, &osm->domains[args.args[0]].cpus);
	}
	osm_driver.driver_data = osm;
	ret = cpufreq_register_driver(&osm_driver);
	if (ret)
		return dev_err_probe(dev, ret, "registering CPUFreq\n");
	osm->registered = true;
	dev_info(dev, "OS105 speed bin %u verified on both clusters\n", bin);
	return 0;
}

static void osm_remove(struct platform_device *pdev)
{
	struct osborn_osm *osm = platform_get_drvdata(pdev);

	if (osm->registered)
		cpufreq_unregister_driver(&osm_driver);
}

static const struct of_device_id osm_of_match[] = {
	{ .compatible = "smartisan,osborn-cpu-osm" },
	{}
};
MODULE_DEVICE_TABLE(of, osm_of_match);

static struct platform_driver osborn_osm_driver = {
	.probe = osm_probe,
	.remove = osm_remove,
	.driver = {
		.name = "osborn-osm",
		.of_match_table = osm_of_match,
		.dev_groups = osm_groups,
	},
};
module_platform_driver(osborn_osm_driver);
MODULE_DESCRIPTION("OS105 SDM660 CPU frequency handoff");
MODULE_LICENSE("GPL");
