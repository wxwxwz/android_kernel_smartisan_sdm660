// SPDX-License-Identifier: GPL-2.0-only
/* Osborn's Android 4.4 PM QoS file descriptors, separate from CPU latency. */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/plist.h>
#include <linux/pm_qos.h>
#include <linux/sched/isolation.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "osborn_misc_qos.h"

enum osborn_rule { LATENCY_MIN, THROUGHPUT_MAX, BANDWIDTH_SUM };

struct osborn_class {
	struct miscdevice misc;
	struct mutex lock;
	struct plist_head requests;
	enum osborn_rule rule;
	s32 default_value;
	/* Keep board-only state out of generic frequency and device QoS. */
	s32 target_per_cpu[NR_CPUS];
	u32 total;
};

struct osborn_vote {
	struct osborn_class *class;
	struct plist_node node;
};

static s32 vote_value_locked(struct osborn_class *c)
{
	lockdep_assert_held(&c->lock);
	if (plist_head_empty(&c->requests))
		return c->default_value;
	if (c->rule == LATENCY_MIN)
		return plist_first(&c->requests)->prio;
	if (c->rule == THROUGHPUT_MAX)
		return plist_last(&c->requests)->prio;
	return (s32)c->total;
}

static void pm_qos_set_value_for_cpus(struct osborn_class *c)
{
	s32 value = vote_value_locked(c);
	int cpu;

	/*
	 * All misc-device votes cover every possible CPU, including offline
	 * ones. The factory per-CPU fold starts at the class default whereas
	 * read(2) continues to report the raw aggregate.
	 */
	if (c->rule == LATENCY_MIN)
		value = min(value, c->default_value);
	else if (c->rule == THROUGHPUT_MAX)
		value = max(value, c->default_value);

	for_each_possible_cpu(cpu)
		WRITE_ONCE(c->target_per_cpu[cpu], value);
}

/* Serialize updates on shared and duplicated file descriptors. */
static void vote_set(struct osborn_vote *v, s32 value, bool drop)
{
	struct osborn_class *c = v->class;

	if (value == PM_QOS_DEFAULT_VALUE)
		value = c->default_value;
	mutex_lock(&c->lock);
	if (!plist_node_empty(&v->node)) {
		c->total -= (u32)v->node.prio;
		plist_del(&v->node, &c->requests);
	}
	if (!drop) {
		plist_node_init(&v->node, value);
		plist_add(&v->node, &c->requests);
		c->total += (u32)value;
	}
	pm_qos_set_value_for_cpus(c);
	mutex_unlock(&c->lock);
}

static s32 vote_read(struct osborn_class *c)
{
	s32 value;

	mutex_lock(&c->lock);
	value = vote_value_locked(c);
	mutex_unlock(&c->lock);
	return value;
}

static int osborn_pm_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct osborn_vote *v = kzalloc(sizeof(*v), GFP_KERNEL_ACCOUNT);

	if (!v)
		return -ENOMEM;
	v->class = container_of(misc, struct osborn_class, misc);
	plist_node_init(&v->node, 0);
	vote_set(v, PM_QOS_DEFAULT_VALUE, false);
	file->private_data = v;
	return 0;
}

static int osborn_pm_close(struct inode *inode, struct file *file)
{
	struct osborn_vote *v = file->private_data;

	vote_set(v, PM_QOS_DEFAULT_VALUE, true);
	kfree(v);
	return 0;
}

static ssize_t osborn_pm_read(struct file *file, char __user *buf, size_t count,
			      loff_t *pos)
{
	struct osborn_vote *v = file->private_data;
	s32 value = vote_read(v->class);

	return simple_read_from_buffer(buf, count, pos, &value, sizeof(value));
}

static ssize_t osborn_pm_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *pos)
{
	s32 value;
	int ret;

	if (count == sizeof(value)) {
		if (copy_from_user(&value, buf, sizeof(value)))
			return -EFAULT;
	} else {
		ret = kstrtos32_from_user(buf, count, 16, &value);
		if (ret)
			return ret;
	}
	vote_set(file->private_data, value, false);
	return count;
}

static const struct file_operations osborn_pm_ops = {
	.open = osborn_pm_open,
	.release = osborn_pm_close,
	.read = osborn_pm_read,
	.write = osborn_pm_write,
	.llseek = noop_llseek,
};

static struct osborn_class classes[] = {
	{
		.misc.name = "network_latency",
		.rule = LATENCY_MIN,
		.default_value = PM_QOS_NETWORK_LAT_DEFAULT_VALUE,
		.target_per_cpu = { [0 ... NR_CPUS - 1] = PM_QOS_NETWORK_LAT_DEFAULT_VALUE },
	}, {
		.misc.name = "network_throughput",
		.rule = THROUGHPUT_MAX,
		.default_value = PM_QOS_NETWORK_THROUGHPUT_DEFAULT_VALUE,
		.target_per_cpu = { [0 ... NR_CPUS - 1] = PM_QOS_NETWORK_THROUGHPUT_DEFAULT_VALUE },
	}, {
		.misc.name = "memory_bandwidth",
		.rule = BANDWIDTH_SUM,
		.default_value = PM_QOS_MEMORY_BANDWIDTH_DEFAULT_VALUE,
	},
};

static struct osborn_class *osborn_misc_class(int qos_class)
{
	if (qos_class < PM_QOS_NETWORK_LATENCY || qos_class > PM_QOS_MEMORY_BANDWIDTH)
		return NULL;
	return &classes[qos_class - PM_QOS_NETWORK_LATENCY];
}

int osborn_misc_qos_cpu_limit(int qos_class, int cpu)
{
	struct osborn_class *c = osborn_misc_class(qos_class);

	if (!c)
		return -EOPNOTSUPP;
	if (cpu_is_isolated(cpu))
		return S32_MAX;
	return READ_ONCE(c->target_per_cpu[cpu]);
}

int osborn_misc_qos_mask_limit(int qos_class, const struct cpumask *mask)
{
	struct osborn_class *c = osborn_misc_class(qos_class);
	int cpu;

	/* The original mask API defines only MIN and MAX, never SUM. */
	if (!c || c->rule == BANDWIDTH_SUM)
		return -EOPNOTSUPP;

	/* All eligible CPUs share one vote. Read exactly one generation. */
	for_each_cpu_and(cpu, mask, cpu_possible_mask)
		if (!cpu_is_isolated(cpu))
			return READ_ONCE(c->target_per_cpu[cpu]);
	return c->default_value;
}

static int __init osborn_misc_qos_init(void)
{
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	for (i = 0; i < ARRAY_SIZE(classes); i++) {
		struct osborn_class *c = &classes[i];

		mutex_init(&c->lock);
		plist_head_init(&c->requests);
		c->misc.minor = MISC_DYNAMIC_MINOR;
		c->misc.fops = &osborn_pm_ops;
		ret = misc_register(&c->misc);
		if (ret) {
			while (i)
				misc_deregister(&classes[--i].misc);
			return ret;
		}
	}
	return 0;
}
late_initcall(osborn_misc_qos_init);
