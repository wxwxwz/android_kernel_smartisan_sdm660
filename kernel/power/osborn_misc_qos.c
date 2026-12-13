// SPDX-License-Identifier: GPL-2.0-only
/* Osborn's Android 4.4 PM QoS file descriptors, separate from CPU latency. */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/plist.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

enum osborn_rule { LATENCY_MIN, THROUGHPUT_MAX, BANDWIDTH_SUM };

struct osborn_class {
	struct miscdevice misc;
	struct mutex lock;
	struct plist_head requests;
	enum osborn_rule rule;
	s32 default_value;
	u32 total;
};

struct osborn_vote {
	struct osborn_class *class;
	struct plist_node node;
};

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
	mutex_unlock(&c->lock);
}

static s32 vote_read(struct osborn_class *c)
{
	s32 value;

	mutex_lock(&c->lock);
	if (plist_head_empty(&c->requests))
		value = c->default_value;
	else if (c->rule == LATENCY_MIN)
		value = plist_first(&c->requests)->prio;
	else if (c->rule == THROUGHPUT_MAX)
		value = plist_last(&c->requests)->prio;
	else
		value = (s32)c->total;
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
		.default_value = 2000 * USEC_PER_SEC,
	}, {
		.misc.name = "network_throughput",
		.rule = THROUGHPUT_MAX,
	}, {
		.misc.name = "memory_bandwidth",
		.rule = BANDWIDTH_SUM,
	},
};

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
