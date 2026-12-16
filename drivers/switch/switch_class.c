// SPDX-License-Identifier: GPL-2.0-only
/*
 * Switch class driver
 * Copyright (C) 2008 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 */
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/switch.h>

static atomic_t device_count = ATOMIC_INIT(0);

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct switch_dev *sdev = dev_get_drvdata(dev);
	ssize_t len;

	if (sdev->print_state) {
		len = sdev->print_state(sdev, buf);
		if (len >= 0)
			return len;
	}
	return sysfs_emit(buf, "%d\n", switch_get_state(sdev));
}
static DEVICE_ATTR_RO(state);

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct switch_dev *sdev = dev_get_drvdata(dev);
	ssize_t len;

	if (sdev->print_name) {
		len = sdev->print_name(sdev, buf);
		if (len >= 0)
			return len;
	}
	return sysfs_emit(buf, "%s\n", sdev->name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *switch_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(switch);

static const struct class switch_class = {
	.name = "switch",
	.dev_groups = switch_groups,
};

void switch_set_state(struct switch_dev *sdev, int state)
{
	char name_buf[120], state_buf[120];
	char *envp[3] = {};
	int count = 0;
	ssize_t len;
	char *buf;

	if (xchg(&sdev->state, state) == state)
		return;

	buf = (char *)get_zeroed_page(GFP_KERNEL);
	if (!buf) {
		kobject_uevent(&sdev->dev->kobj, KOBJ_CHANGE);
		return;
	}

	len = name_show(sdev->dev, NULL, buf);
	if (len > 0 && len < PAGE_SIZE) {
		buf[len - (buf[len - 1] == '\n')] = '\0';
		snprintf(name_buf, sizeof(name_buf), "SWITCH_NAME=%s", buf);
		envp[count++] = name_buf;
	}
	len = state_show(sdev->dev, NULL, buf);
	if (len > 0 && len < PAGE_SIZE) {
		buf[len - (buf[len - 1] == '\n')] = '\0';
		snprintf(state_buf, sizeof(state_buf), "SWITCH_STATE=%s", buf);
		envp[count] = state_buf;
	}
	kobject_uevent_env(&sdev->dev->kobj, KOBJ_CHANGE, envp);
	free_page((unsigned long)buf);
}
EXPORT_SYMBOL_GPL(switch_set_state);

int switch_dev_register(struct switch_dev *sdev)
{
	struct device *dev;

	if (!sdev || !sdev->name)
		return -EINVAL;

	sdev->index = atomic_inc_return(&device_count);
	sdev->state = 0;
	dev = device_create(&switch_class, NULL, MKDEV(0, sdev->index),
			    sdev, "%s", sdev->name);
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	sdev->dev = dev;
	return 0;
}
EXPORT_SYMBOL_GPL(switch_dev_register);

void switch_dev_unregister(struct switch_dev *sdev)
{
	device_unregister(sdev->dev);
	sdev->dev = NULL;
}
EXPORT_SYMBOL_GPL(switch_dev_unregister);

static int __init switch_class_init(void)
{
	return class_register(&switch_class);
}
subsys_initcall(switch_class_init);

static void __exit switch_class_exit(void)
{
	class_unregister(&switch_class);
}
module_exit(switch_class_exit);

MODULE_AUTHOR("Mike Lockwood <lockwood@android.com>");
MODULE_DESCRIPTION("Switch class driver");
MODULE_LICENSE("GPL");
