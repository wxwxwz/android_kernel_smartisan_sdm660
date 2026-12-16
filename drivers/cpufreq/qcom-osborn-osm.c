// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 SDM660 Operating State Manager firmware handoff. */
#include <linux/bitfield.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpu_cooling.h>
#include <linux/thermal.h>
#include <linux/compat.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <uapi/linux/msm_thermal_ioctl.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/regulator/consumer.h>
#include <linux/module.h>
#include <linux/math64.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/interrupt.h>
#include <linux/arch_topology.h>
#include <linux/workqueue.h>
#include <linux/platform_device.h>
#include <linux/osborn_topology.h>
#include <linux/rcupdate.h>
#include <linux/timekeeping.h>

#include "osborn-boost.h"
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
	unsigned int mv[OSM_ROWS];
	unsigned int plan_len;
	unsigned int cap_khz;
	struct freq_qos_request thermal_cap;
	struct osborn_boost boost;
	struct thermal_cooling_device *lmh_cdev;
	struct delayed_work poll_timer;
	void __iomem *int_clr_reg;
	int irq_num;
	char sensor_name[THERMAL_NAME_LENGTH];
};

struct osborn_osm {
	struct osm_domain domains[OSM_DOMAINS];
	struct {
		u32 max_khz, min_khz;
	} limits[NR_CPUS];
	bool query_registered;
	bool registered;
	bool cold_touched;
#ifdef CONFIG_OSBORN_RAVG
	u32 generation;
	u32 exec_generation;
	u8 exec_masks[OSM_DOMAINS];
	u32 max_khz;
	u32 efficiency[OSM_DOMAINS];
#endif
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

	/* This earlier read-only approximation implements only the SDM660
	 * calibration layout. Never show a fabricated SDM630 calibration.
	 * The cold path instead uses the complete factory CPRh provider.
	 */
	if (of_machine_is_compatible("smartisan,osborn-sdm630"))
		return -EOPNOTSUPP;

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
	len = sysfs_emit(buf, "estimate_only speed_bin=%u fuse_revision=%u\ncluster hz open_uV floor_uV ro quot corner_reg\n",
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

#include "qcom-osborn-osm-cold.h"

static int osm_validate(struct device *dev, struct osm_domain *domain, int id, u32 bin)
{
	const char *cluster = id ? "perfcl" : "pwrcl";
	struct device_node *np = dev->of_node;
	struct osm_expected *lut;
	char prop[40];
	u32 floor[OSM_ROWS], ceiling[OSM_ROWS], prev_uv = 0, desired;
	int count, corners, n, i, ret;
	size_t fields = sizeof(*lut) / sizeof(u32);

	if (!id)
		of_property_read_u32(np, "qcom,pwrcl-fixed-bin", &bin);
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
	snprintf(prop, sizeof(prop), "qcom,%s-voltage-floor%s", cluster,
		 id && bin == 2 && of_property_present(np, "qcom,perfcl-voltage-floor-bin2") ? "-bin2" : "");
	corners = of_property_read_variable_u32_array(np, prop, floor, 1, OSM_ROWS);
	if (corners < 0)
		return corners;
	snprintf(prop, sizeof(prop), "qcom,%s-voltage-ceiling%s", cluster,
		 id && bin == 2 && of_property_present(np, "qcom,perfcl-voltage-ceiling-bin2") ? "-bin2" : "");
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
			domain->mv[i - 1] = uv / 1000;
			domain->table[i - 1].driver_data = i;
			domain->table[i - 1].frequency = domain->khz[i];
		}
	}
	desired = readl(domain->base + OSM_DESIRED);
	if (desired >= n)
		return -ERANGE;
	domain->table[n - 1].frequency = CPUFREQ_TABLE_END;
	domain->plan_len = n - 1;
	domain->cap_khz = FREQ_QOS_MAX_DEFAULT_VALUE;
	return 0;
}

/*
 * The factory thermal daemon addresses clusters by the synchronous-cluster
 * map (power = 0, performance = 1), not by Linux CPU enumeration order.
 * Keep the limits over CPU hotplug, but never retain a dead policy.
 */
static DEFINE_MUTEX(osm_query_lock);
static struct osborn_osm *osm_query_dev;

static int osm_query_plan(struct osm_domain *d, struct msm_thermal_ioctl *q,
			  bool voltage)
{
	unsigned int len = voltage ? q->voltage.voltage_table_len :
				    q->clock_freq.freq_table_len;
	unsigned int page = voltage ? q->voltage.set_idx : q->clock_freq.set_idx;
	unsigned int start, i, n = d->plan_len;

	if (!n)
		return -EAGAIN;
	if (len) {
		if (page >= DIV_ROUND_UP(n, MSM_IOCTL_FREQ_SIZE))
			return -EINVAL;
		start = page * MSM_IOCTL_FREQ_SIZE;
		n = min_t(unsigned int, n - start, MSM_IOCTL_FREQ_SIZE);
		for (i = 0; i < n; i++) {
			if (voltage)
				q->voltage.voltage_table[i] = d->mv[start + i];
			else
				q->clock_freq.freq_table[i] = d->table[start + i].frequency;
		}
	}
	if (voltage)
		q->voltage.voltage_table_len = n;
	else
		q->clock_freq.freq_table_len = n;
	return 0;
}

static int osm_query_limit(struct osborn_osm *osm, struct osm_domain *d,
			   unsigned int cpu, bool cluster, bool maximum, u32 freq)
{
	unsigned int i, cap = FREQ_QOS_MAX_DEFAULT_VALUE;
	int ret;

	/*
	 * msm_thermal.c stores user_min_freq, but its mitigation thread
	 * takes the floor from active_req, never from this ioctl. Do not
	 * introduce a new boost or override another client's floor.
	 */
	if (maximum) {
		for_each_cpu(i, &d->cpus) {
			u32 limit = cluster || i == cpu ? freq : osm->limits[i].max_khz;

			cap = min(cap, limit);
		}
		if (freq_qos_request_active(&d->thermal_cap)) {
			ret = freq_qos_update_request(&d->thermal_cap, cap);
			if (ret < 0)
				return ret;
		}
		d->cap_khz = cap;
	}
	for_each_cpu(i, &d->cpus) {
		if (!cluster && i != cpu)
			continue;
		if (maximum)
			osm->limits[i].max_khz = freq;
		else
			osm->limits[i].min_khz = freq;
	}
	return 0;
}

static int osm_query_dispatch(struct osborn_osm *osm, unsigned int cmd,
			      struct msm_thermal_ioctl *q)
{
	unsigned int id = q->cpu_freq.cpu_num;
	unsigned int i;

	if (q->size != sizeof(*q))
		return -EINVAL;
	if (!osm)
		return -ENODEV;

	switch (cmd) {
	case MSM_THERMAL_SET_CPU_MAX_FREQUENCY:
	case MSM_THERMAL_SET_CPU_MIN_FREQUENCY:
		if (id >= nr_cpu_ids || !cpu_possible(id))
			return -EINVAL;
		for (i = 0; i < OSM_DOMAINS; i++)
			if (cpumask_test_cpu(id, &osm->domains[i].cpus))
				return osm_query_limit(osm, &osm->domains[i], id, false,
						cmd == MSM_THERMAL_SET_CPU_MAX_FREQUENCY,
						q->cpu_freq.freq_req);
		return -EINVAL;
	case MSM_THERMAL_SET_CLUSTER_MAX_FREQUENCY:
	case MSM_THERMAL_SET_CLUSTER_MIN_FREQUENCY:
		if (id >= OSM_DOMAINS)
			return -EINVAL;
		return osm_query_limit(osm, &osm->domains[id], 0, true,
				cmd == MSM_THERMAL_SET_CLUSTER_MAX_FREQUENCY,
				q->cpu_freq.freq_req);
	case MSM_THERMAL_GET_CLUSTER_FREQUENCY_PLAN:
	case MSM_THERMAL_GET_CLUSTER_VOLTAGE_PLAN:
		if (id >= OSM_DOMAINS)
			return -EINVAL;
		return osm_query_plan(&osm->domains[id], q,
				cmd == MSM_THERMAL_GET_CLUSTER_VOLTAGE_PLAN);
	default:
		return -ENOTTY;
	}
}

static long osm_query_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	struct msm_thermal_ioctl q;
	int ret;

	if (_IOC_TYPE(cmd) != MSM_THERMAL_MAGIC_NUM || _IOC_NR(cmd) >= MSM_CMD_MAX_NR ||
	    _IOC_SIZE(cmd) != sizeof(q))
		return -ENOTTY;
	if (copy_from_user(&q, user, sizeof(q)))
		return -EFAULT;
	mutex_lock(&osm_query_lock);
	ret = osm_query_dispatch(osm_query_dev, cmd, &q);
	mutex_unlock(&osm_query_lock);
	if (!ret && (_IOC_DIR(cmd) & _IOC_READ) && copy_to_user(user, &q, sizeof(q)))
		return -EFAULT;
	return ret;
}

static const struct file_operations osm_query_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = osm_query_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice osm_query_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = MSM_THERMAL_IOCTL_NAME,
	.fops = &osm_query_fops,
	.mode = 0600,
};

static void osm_policy_exit(struct cpufreq_policy *policy)
{
	struct osm_domain *domain = policy->driver_data;

	osborn_boost_detach(&domain->boost);
	guard(mutex)(&osm_query_lock);
	if (freq_qos_request_active(&domain->thermal_cap))
		freq_qos_remove_request(&domain->thermal_cap);
}

static int osm_policy_init(struct cpufreq_policy *policy)
{
	struct osborn_osm *osm = cpufreq_get_driver_data();
	int i, ret;

	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *domain = &osm->domains[i];

		if (!cpumask_test_cpu(policy->cpu, &domain->cpus))
			continue;
		cpumask_copy(policy->cpus, &domain->cpus);
		policy->freq_table = domain->table;
		policy->driver_data = domain;
		policy->dvfs_possible_from_any_cpu = true;
		guard(mutex)(&osm_query_lock);
		ret = freq_qos_add_request(&policy->constraints, &domain->thermal_cap,
					   FREQ_QOS_MAX, domain->cap_khz);
		if (ret < 0)
			return ret;
		osborn_boost_attach(&domain->boost, policy);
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
	.exit = osm_policy_exit,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = osm_target,
	.get = osm_get,
};

/* The factory DCVS request registers are in the existing OSM mapping. */
#define OSM_LMH_REQUEST		0x1b04
#define OSM_LMH_GENERAL		0x47454e00
#define OSM_LMH_DOMAIN_MAX	0x444d4158
#define OSM_LMH_NODE_DCVS	0x44435653
#define OSM_LMH_CLUSTER0	0x6370302d
#define OSM_LMH_CLUSTER1	0x6370312d

static int osm_lmh_domain(struct osborn_osm *osm, int cpu)
{
	int i;

	if (!osm || cpu < 0 || cpu >= nr_cpu_ids)
		return -ENODEV;
	for (i = 0; i < OSM_DOMAINS; i++)
		if (cpumask_test_cpu(cpu, &osm->domains[i].cpus))
			return i;
	return -ENODEV;
}

static int osm_lmh_set_limit(int cpu, u32 khz)
{
	struct osborn_osm *osm = cpufreq_get_driver_data();
	int id = osm_lmh_domain(osm, cpu);

	if (id < 0)
		return id;
	return qcom_scm_lmh_dcvsh(OSM_LMH_GENERAL, OSM_LMH_DOMAIN_MAX, khz,
				  OSM_LMH_NODE_DCVS, id ? OSM_LMH_CLUSTER1 : OSM_LMH_CLUSTER0, 0);
}

static int osm_lmh_get_limit(int cpu, unsigned long *khz)
{
	struct osborn_osm *osm = cpufreq_get_driver_data();
	int id = osm_lmh_domain(osm, cpu);
	u32 req;

	if (id < 0)
		return id;
	req = readl_relaxed(osm->domains[id].base + OSM_LMH_REQUEST);
	*khz = FIELD_GET(GENMASK(9, 0), req) * 19200;
	return 0;
}

#define MSM_LIMITS_SUB_FN_THERMAL	0x54484d4c
#define MSM_LIMITS_ALGO_MODE_ENABLE	0x454e424c
#define MSM_LIMITS_HI_THRESHOLD		0x48494748
#define MSM_LIMITS_LOW_THRESHOLD	0x4c4f5700
#define MSM_LIMITS_ARM_THRESHOLD	0x41524d00
#define MSM_LIMITS_HIGH_THRESHOLD_VAL	95000
#define MSM_LIMITS_ARM_THRESHOLD_VAL	65000
#define MSM_LIMITS_LOW_THRESHOLD_OFFSET	500
#define MSM_LIMITS_POLLING_DELAY_MS	10

static int msm_lmh_dcvs_write(u32 node_id, u32 fn, u32 setting, u32 val)
{
	return qcom_scm_lmh_dcvsh(fn, setting, val, OSM_LMH_NODE_DCVS, node_id, 0);
}

static int lmh_activate_trip(u32 node_id)
{
	int ret;

	ret = msm_lmh_dcvs_write(node_id, MSM_LIMITS_SUB_FN_THERMAL,
				 MSM_LIMITS_ALGO_MODE_ENABLE, 1);
	if (ret)
		return ret;
	ret = msm_lmh_dcvs_write(node_id, MSM_LIMITS_SUB_FN_THERMAL,
				 MSM_LIMITS_HI_THRESHOLD, MSM_LIMITS_HIGH_THRESHOLD_VAL);
	if (ret)
		return ret;
	ret = msm_lmh_dcvs_write(node_id, MSM_LIMITS_SUB_FN_THERMAL,
				 MSM_LIMITS_LOW_THRESHOLD,
				 MSM_LIMITS_HIGH_THRESHOLD_VAL - MSM_LIMITS_LOW_THRESHOLD_OFFSET);
	if (ret)
		return ret;
	return msm_lmh_dcvs_write(node_id, MSM_LIMITS_SUB_FN_THERMAL,
				  MSM_LIMITS_ARM_THRESHOLD, MSM_LIMITS_ARM_THRESHOLD_VAL);
}

static unsigned int msm_lmh_mitigation_notify(struct osm_domain *hw)
{
	unsigned long req;
	unsigned int i;

	if (osm_lmh_get_limit(cpumask_first(&hw->cpus), &req))
		return 0;

	/* The validated OSM plan omits the handoff row at index zero. */
	for (i = hw->plan_len; i > 1 && hw->khz[i] > req; i--)
		;
	arch_update_hw_pressure(&hw->cpus, hw->khz[i]);
	return hw->khz[i];
}

static void msm_lmh_dcvs_poll(struct work_struct *work)
{
	struct osm_domain *hw = container_of(to_delayed_work(work), struct osm_domain, poll_timer);

	if (msm_lmh_mitigation_notify(hw) >= hw->khz[hw->plan_len]) {
		writel(0xff, hw->int_clr_reg);
		enable_irq(hw->irq_num);
	} else {
		schedule_delayed_work(&hw->poll_timer,
				      msecs_to_jiffies(MSM_LIMITS_POLLING_DELAY_MS));
	}
}

static irqreturn_t lmh_dcvs_handle_isr(int irq, void *data)
{
	struct osm_domain *hw = data;

	disable_irq_nosync(irq);
	msm_lmh_mitigation_notify(hw);
	schedule_delayed_work(&hw->poll_timer, msecs_to_jiffies(MSM_LIMITS_POLLING_DELAY_MS));
	return IRQ_HANDLED;
}

static int msm_lmh_dcvs_probe(struct device *dev, struct osm_domain *hw, int id)
{
	unsigned int first = cpumask_first(&hw->cpus);
	struct device_node *cpu __free(device_node) = of_cpu_device_node_get(first);
	struct device_node *np __free(device_node) = of_parse_phandle(cpu, "qcom,lmh-dcvs", 0);
	struct resource res;
	int irq, ret;

	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "qcom,msm-hw-limits"))
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;
	if (resource_size(&res) != sizeof(u32) ||
	    res.start != (id ? 0x179cc808 : 0x179ce808))
		return -EINVAL;
	irq = of_irq_get(np, 0);
	if (irq <= 0)
		return irq ?: -EINVAL;
	hw->int_clr_reg = devm_ioremap_resource(dev, &res);
	if (IS_ERR(hw->int_clr_reg))
		return PTR_ERR(hw->int_clr_reg);

	INIT_DELAYED_WORK(&hw->poll_timer, msm_lmh_dcvs_poll);
	snprintf(hw->sensor_name, sizeof(hw->sensor_name), "limits_sensor-%02d", id);
	ret = devm_request_threaded_irq(dev, irq, NULL, lmh_dcvs_handle_isr,
					IRQF_ONESHOT | IRQF_NO_SUSPEND | IRQF_NO_AUTOEN,
					hw->sensor_name, hw);
	if (ret)
		return ret;
	ret = lmh_activate_trip(id ? OSM_LMH_CLUSTER1 : OSM_LMH_CLUSTER0);
	if (ret) {
		devm_free_irq(dev, irq, hw);
		return ret;
	}
	hw->irq_num = irq;
	enable_irq(irq);
	return 0;
}

static void osm_lmh_register(struct device *dev, struct osborn_osm *osm)
{
	struct cpu_cooling_ops ops = {
		.ceil_limit = osm_lmh_set_limit,
		.get_cur_state = osm_lmh_get_limit,
	};
	int i;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_THERMAL) || !qcom_scm_is_available() ||
	    !qcom_scm_lmh_dcvsh_available())
		return;

	/* Keep ordinary CPUFreq cooling and thermal QoS independent of LMH. */
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *domain = &osm->domains[i];
		struct thermal_cooling_device *cdev;

		cdev = cpufreq_platform_cooling_register(&domain->cpus, &ops);
		if (IS_ERR(cdev)) {
			dev_warn(dev, "LMH domain %d unavailable: %ld\n", i, PTR_ERR(cdev));
			continue;
		}
		domain->lmh_cdev = cdev;
		if (cdev) {
			int ret = msm_lmh_dcvs_probe(dev, domain, i);

			if (ret && ret != -ENODEV)
				dev_warn(dev, "LMH domain %d IRQ unavailable: %d\n", i, ret);
		}
	}
}

#ifdef CONFIG_OSBORN_RAVG
#define OSM_SAMPLE_CTRL		0x1f00
#define OSM_SAMPLE_COUNT	0x1f04
#define OSM_SAMPLE_CTRL_FACTORY	0x113

static struct osborn_osm __rcu *osm_sample_device;
static atomic_t osm_sample_generation = ATOMIC_INIT(0);
static struct osborn_osm __rcu *osm_exec_device;
static atomic_t osm_exec_generation = ATOMIC_INIT(0);

/* Probe-only: confirm that both validated domains have live policies. */
static bool osm_exec_policies_match(struct osborn_osm *osm)
{
	unsigned int i;
	bool match = true;

	cpus_read_lock();
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *dom = &osm->domains[i];
		unsigned int cpu = cpumask_first_and(&dom->cpus, cpu_online_mask);
		struct cpufreq_policy *policy;

		if (cpu >= nr_cpu_ids) {
			match = false;
			break;
		}
		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			match = false;
			break;
		}
		match = policy->driver_data == dom &&
			cpumask_equal(policy->related_cpus, &dom->cpus);
		cpufreq_cpu_put(policy);
		if (!match)
			break;
	}
	cpus_read_unlock();
	return match;
}

/* Publish policy identity independently of the optional cycle sampler. */
static void osm_publish_exec_domains(struct osborn_osm *osm)
{
	u8 masks[OSM_DOMAINS] = {};
	unsigned int cpu, i;

	for (i = 0; i < OSM_DOMAINS; i++) {
		const struct cpumask *cpus = &osm->domains[i].cpus;

		if (cpumask_weight(cpus) != 4)
			return;
		for_each_cpu(cpu, cpus) {
			if (cpu >= 8)
				return;
			masks[i] |= BIT(cpu);
		}
	}
	if ((masks[0] & masks[1]) || (masks[0] | masks[1]) != 0xff ||
	    !osm_exec_policies_match(osm))
		return;

	osm->exec_masks[0] = masks[0];
	osm->exec_masks[1] = masks[1];
	osm->exec_generation = atomic_inc_return(&osm_exec_generation);
	if (!osm->exec_generation)
		osm->exec_generation = atomic_inc_return(&osm_exec_generation);
	rcu_assign_pointer(osm_exec_device, osm);
}

bool osborn_osm_exec_domain(unsigned int cpu, u32 *generation, u8 *mask)
{
	const struct osborn_osm *osm;
	bool found = false;
	unsigned int i;

	if (cpu >= 8 || !generation || !mask)
		return false;

	rcu_read_lock();
	osm = rcu_dereference(osm_exec_device);
	if (osm) {
		for (i = 0; i < OSM_DOMAINS; i++) {
			if (!(osm->exec_masks[i] & BIT(cpu)))
				continue;
			*generation = osm->exec_generation;
			*mask = osm->exec_masks[i];
			found = true;
			break;
		}
	}
	rcu_read_unlock();
	return found;
}


bool osborn_osm_sample_current(u32 generation)
{
	return generation == (u32)atomic_read(&osm_sample_generation);
}

static void osm_publish_samples(struct platform_device *pdev, struct osborn_osm *osm)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	unsigned long peak = 0;
	unsigned int i, cpu;

	if (!res || resource_size(res) < OSM_DOMAINS * OSM_DOMAIN_SIZE)
		return;
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *dom = &osm->domains[i];
		unsigned long eff;
		unsigned int row;

		if (cpumask_empty(&dom->cpus) || !dom->khz[0] ||
		    readl(dom->base + OSM_SAMPLE_CTRL) != OSM_SAMPLE_CTRL_FACTORY)
			return;
		for (row = 1; row <= dom->plan_len; row++)
			if (dom->khz[row] < dom->khz[row - 1])
				return;
		osm->max_khz = max(osm->max_khz, dom->khz[dom->plan_len]);
		eff = arch_get_cpu_efficiency(cpumask_first(&dom->cpus));
		if (!eff)
			return;
		for_each_cpu(cpu, &dom->cpus)
			if (arch_get_cpu_efficiency(cpu) != eff)
				return;
		osm->efficiency[i] = eff;
		peak = max(peak, eff);
	}
	for (i = 0; i < OSM_DOMAINS; i++)
		osm->efficiency[i] = DIV_ROUND_UP((u64)osm->efficiency[i] * 1024, peak);
	osm->generation = atomic_inc_return(&osm_sample_generation);
	rcu_assign_pointer(osm_sample_device, osm);
}

/* Called only by the local scheduler tick, before taking the rq lock. */
void osborn_osm_sample(unsigned int cpu, struct osborn_cycle_sample *sample)
{
	struct osborn_osm *osm;
	unsigned int i;

	sample->time = 0;
	if (unlikely(system_state != SYSTEM_RUNNING || !cpu_online(cpu)))
		return;
	rcu_read_lock();
	osm = rcu_dereference(osm_sample_device);
	if (!osm)
		goto out;

	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *dom = &osm->domains[i];
		u64 time;
		u32 cycles;

		if (!cpumask_test_cpu(cpu, &dom->cpus))
			continue;
		if (readl(dom->base + OSM_ENABLE) != 1 ||
		    readl(dom->base + OSM_SAMPLE_CTRL) != OSM_SAMPLE_CTRL_FACTORY)
			break;
		cycles = readl(dom->base + OSM_SAMPLE_COUNT);
		time = ktime_get_boot_fast_ns();
		if (readl(dom->base + OSM_SAMPLE_CTRL) != OSM_SAMPLE_CTRL_FACTORY ||
		    readl(dom->base + OSM_ENABLE) != 1)
			break;

		sample->cycles = cycles;
		sample->generation = osm->generation;
		sample->floor_khz = dom->khz[0];
		sample->limit_khz = dom->khz[dom->plan_len];
		sample->max_khz = osm->max_khz;
		sample->efficiency = osm->efficiency[i];
		sample->time = time;
		break;
	}
out:
	rcu_read_unlock();
}
#endif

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
	if (!enabled && !of_property_read_bool(dev->of_node, "smartisan,allow-cold-osm")) {
		dev_info(dev, "OSM disabled at handoff; use verified cold-init candidate only\n");
		return 0;
	}
	ret = nvmem_cell_read_variable_le_u32(dev, "speed-bin", &bin);
	if (ret)
		return dev_err_probe(dev, ret, "reading OSM speed bin\n");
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
		osm->limits[cpu].max_khz = U32_MAX;
	}
	if (!enabled) {
		if (cpumask_weight(&osm->domains[0].cpus) != 4 ||
		    cpumask_weight(&osm->domains[1].cpus) != 4)
			return -EINVAL;
		ret = osm_cold_start(pdev, osm, bin);
		if (ret) {
			if (osm->cold_touched)
				return 0; /* retain mapped diagnostic state, never retry */
			return dev_err_probe(dev, ret, "OSM cold-init preflight failed\n");
		}
		dev_info(dev, "OSM cold-init completed, validating both LUTs\n");
	}
	for (i = 0; i < OSM_DOMAINS; i++) {
		ret = osm_validate(dev, &osm->domains[i], i, bin);
		if (ret == -ENOMEM && !osm->cold_touched)
			return ret;
		if (ret) {
			dev_warn(dev, "domain %d bin %u has no usable firmware LUT (%d)\n",
				 i, bin, ret);
			return 0;
		}
	}

	osm_driver.driver_data = osm;
	ret = cpufreq_register_driver(&osm_driver);
	if (ret) {
		dev_err_probe(dev, ret, "registering CPUFreq\n");
		return osm->cold_touched ? 0 : ret;
	}
	osm->registered = true;
#ifdef CONFIG_OSBORN_RAVG
	osm_publish_exec_domains(osm);
	osm_publish_samples(pdev, osm);
#endif
	osm_lmh_register(dev, osm);
	ret = misc_register(&osm_query_misc);
	if (ret) {
		dev_warn(dev, "thermal query unavailable: %d\n", ret);
	} else {
		mutex_lock(&osm_query_lock);
		osm_query_dev = osm;
		osm->query_registered = true;
		mutex_unlock(&osm_query_lock);
	}
	dev_info(dev, "OS105 speed bin %u verified on both clusters\n", bin);
	return 0;
}

static void osm_remove(struct platform_device *pdev)
{
	struct osborn_osm *osm = platform_get_drvdata(pdev);
	int i;

#ifdef CONFIG_OSBORN_RAVG
	if (osm->registered) {
		rcu_assign_pointer(osm_exec_device, NULL);
		rcu_assign_pointer(osm_sample_device, NULL);
		atomic_inc(&osm_sample_generation);
		synchronize_rcu();
	}
#endif
	for (i = 0; i < OSM_DOMAINS; i++) {
		struct osm_domain *hw = &osm->domains[i];

		if (hw->irq_num > 0) {
			disable_irq(hw->irq_num);
			disable_delayed_work_sync(&hw->poll_timer);
			devm_free_irq(&pdev->dev, hw->irq_num, hw);
			arch_update_hw_pressure(&hw->cpus, hw->khz[hw->plan_len]);
		}
		cpufreq_cooling_unregister(hw->lmh_cdev);
	}

	if (osm->query_registered) {
		misc_deregister(&osm_query_misc);
		mutex_lock(&osm_query_lock);
		osm_query_dev = NULL;
		mutex_unlock(&osm_query_lock);
	}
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
		.suppress_bind_attrs = true,
		.of_match_table = osm_of_match,
		.dev_groups = osm_groups,
	},
};
module_platform_driver(osborn_osm_driver);
MODULE_DESCRIPTION("OS105 SDM630/660 CPU frequency handoff and candidate cold start");
MODULE_LICENSE("GPL");
