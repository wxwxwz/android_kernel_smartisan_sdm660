// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sysfs.h>
#include <soc/qcom/irq-helper.h>

static struct kobject *irq_h;
static DEFINE_MUTEX(irq_helper_lock);
static unsigned int requests;

static ssize_t irq_blacklist_on_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", !!READ_ONCE(requests));
}
static struct kobj_attribute irq_helper_irq_blacklist_on = __ATTR_RO(irq_blacklist_on);

int irq_blacklist_on(void)
{
	guard(mutex)(&irq_helper_lock);
	if (!irq_h)
		return -EPERM;
	if (requests == UINT_MAX)
		return -EOVERFLOW;
	WRITE_ONCE(requests, requests + 1);
	if (requests == 1)
		sysfs_notify(irq_h, NULL, "irq_blacklist_on");
	return 0;
}
EXPORT_SYMBOL(irq_blacklist_on);

int irq_blacklist_off(void)
{
	guard(mutex)(&irq_helper_lock);
	if (!irq_h || !requests)
		return -EPERM;
	WRITE_ONCE(requests, requests - 1);
	if (!requests)
		sysfs_notify(irq_h, NULL, "irq_blacklist_on");
	return 0;
}
EXPORT_SYMBOL(irq_blacklist_off);

static int __init irq_helper_init(void)
{
	struct kobject *dir;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	dir = kobject_create_and_add("irq_helper", kernel_kobj);
	if (!dir)
		return -ENOMEM;
	ret = sysfs_create_file(dir, &irq_helper_irq_blacklist_on.attr);
	if (ret) {
		kobject_put(dir);
		return ret;
	}
	guard(mutex)(&irq_helper_lock);
	irq_h = dir;
	return 0;
}
device_initcall(irq_helper_init);
