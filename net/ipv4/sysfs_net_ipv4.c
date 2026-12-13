// SPDX-License-Identifier: GPL-2.0-only
/* Osborn userspace reads and tunes TCP buffer sizes through /sys/kernel/ipv4. */
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/sysfs.h>
#include <net/net_namespace.h>

struct osborn_tcp_attr {
	struct kobj_attribute attr;
	int *value;
};

static ssize_t tcp_mem_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct osborn_tcp_attr *entry = container_of(attr, struct osborn_tcp_attr, attr);

	return sysfs_emit(buf, "%d\n", READ_ONCE(*entry->value));
}

static ssize_t tcp_mem_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	struct osborn_tcp_attr *entry = container_of(attr, struct osborn_tcp_attr, attr);
	int value, ret;

	ret = kstrtoint(buf, 10, &value);
	if (ret)
		return ret;
	/* Match the SYSCTL_ONE lower bound on both 6.18 vectors. */
	if (value < 1)
		return -EINVAL;

	WRITE_ONCE(*entry->value, value);
	return count;
}

/* These legacy attributes are global, so only use the initial netns. */
#define TCP_MEM_ATTR(_name, _array, _index)				\
	static struct osborn_tcp_attr _name = {				\
		.attr = __ATTR(_name, 0644, tcp_mem_show, tcp_mem_store),	\
		.value = &init_net.ipv4._array[_index],			\
	}

TCP_MEM_ATTR(tcp_wmem_min, sysctl_tcp_wmem, 0);
TCP_MEM_ATTR(tcp_wmem_def, sysctl_tcp_wmem, 1);
TCP_MEM_ATTR(tcp_wmem_max, sysctl_tcp_wmem, 2);
TCP_MEM_ATTR(tcp_rmem_min, sysctl_tcp_rmem, 0);
TCP_MEM_ATTR(tcp_rmem_def, sysctl_tcp_rmem, 1);
TCP_MEM_ATTR(tcp_rmem_max, sysctl_tcp_rmem, 2);

static struct attribute *osborn_ipv4_attrs[] = {
	&tcp_wmem_min.attr.attr,
	&tcp_wmem_def.attr.attr,
	&tcp_wmem_max.attr.attr,
	&tcp_rmem_min.attr.attr,
	&tcp_rmem_def.attr.attr,
	&tcp_rmem_max.attr.attr,
	NULL
};

static const struct attribute_group osborn_ipv4_group = {
	.name = "ipv4",
	.attrs = osborn_ipv4_attrs,
};

static int __init osborn_ipv4_sysfs_init(void)
{
	return sysfs_create_group(kernel_kobj, &osborn_ipv4_group);
}
late_initcall(osborn_ipv4_sysfs_init);
