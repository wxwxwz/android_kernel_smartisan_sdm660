// SPDX-License-Identifier: GPL-2.0-only
/* Factory sensors_ssc ioctl and class / boot_slpi sysfs ABI. */
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <clocksource/arm_arch_timer.h>

#define DSPS_SLOW64 _IOR('d', 3, unsigned int *)
#define DSPS_SLOW32 _IOR('d', 3, u32)

static long ssc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 ticks, rem;
	u64 cnt = arch_timer_read_counter();

	if (cmd != DSPS_SLOW64 && cmd != DSPS_SLOW32)
		return -EINVAL;
	/* Original 19.2MHz -> 32768Hz. Divide before multiplying so even
	 * a full-width counter cannot overflow the intermediate value.
	 */
	ticks = (u32)(div_u64_rem(cnt, 9375, &rem) * 16);
	ticks += (rem * 16) / 9375;
	return put_user(ticks, (u32 __user *)arg);
}

static const struct file_operations ssc_fops = {
	.owner = THIS_MODULE, .unlocked_ioctl = ssc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static DEFINE_MUTEX(slpi_lock);
static struct platform_device *slpi_pdev;
static struct rproc *slpi_rproc;
static struct kobject *boot_slpi;
static dev_t ssc_devno;
static struct cdev *ssc_cdev;
static DEFINE_MUTEX(ssc_probe_lock);
static bool ssc_bound;
static struct class *ssc_class;

static int ssc_slpi_set(bool enable)
{
#if IS_REACHABLE(CONFIG_REMOTEPROC)
	struct device_node *np;
	struct rproc *rproc;
	const char *firmware;
	u32 phandle;
	int ret;

	if (!slpi_pdev)
		return -ENODEV;
	if (!enable) {
		if (!slpi_rproc)
			return 0;
		ret = rproc_shutdown(slpi_rproc);
		if (ret)
			return ret;
		rproc_put(slpi_rproc);
		slpi_rproc = NULL;
		return 0;
	}
	if (slpi_rproc)
		return 0;
	np = slpi_pdev->dev.of_node;
	/*
	 * The shipping SDM630/660 Osborn DTS has no SLPI remoteproc or
	 * loader firmware property. Do not invent an ADSP/SLPI association.
	 * A future board must explicitly provide both the phandle and name.
	 */
	if (of_property_read_u32(np, "remoteproc", &phandle) ||
	    of_property_read_string(np, "qcom,firmware-name", &firmware))
		return -ENODEV;
	rproc = rproc_get_by_phandle(phandle);
	if (!rproc)
		return -EPROBE_DEFER;
	ret = rproc_set_firmware(rproc, firmware);
	if (!ret)
		ret = rproc_boot(rproc);
	if (ret) {
		rproc_put(rproc);
		return ret;
	}
	slpi_rproc = rproc;
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

static ssize_t slpi_boot_store(struct kobject *kobj,
			       struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	int command, ret;

	ret = kstrtoint(buf, 10, &command);
	if (ret || (command != 0 && command != 1))
		return -EINVAL;
	guard(mutex)(&slpi_lock);
	ret = ssc_slpi_set(command == 1);
	return ret ? ret : count;
}

static struct kobj_attribute boot_attr =
	__ATTR(boot, 0220, NULL, slpi_boot_store);

static int ssc_probe(struct platform_device *pdev)
{
	struct device *dev;
	int ret;

	guard(mutex)(&ssc_probe_lock);
	if (ssc_bound)
		return -EBUSY;
	ret = alloc_chrdev_region(&ssc_devno, 0, 1, "sensors");
	if (ret)
		return ret;
	ssc_class = class_create("ssc");
	if (IS_ERR(ssc_class)) {
		ret = PTR_ERR(ssc_class);
		goto unregister;
	}
	ssc_cdev = cdev_alloc();
	if (!ssc_cdev) {
		ret = -ENOMEM;
		goto destroy_class;
	}
	ssc_cdev->ops = &ssc_fops;
	ssc_cdev->owner = THIS_MODULE;
	ret = cdev_add(ssc_cdev, ssc_devno, 1);
	if (ret) {
		kobject_put(&ssc_cdev->kobj);
		goto destroy_class;
	}
	dev = device_create(ssc_class, &pdev->dev, ssc_devno, NULL, "sensors");
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto del_cdev;
	}
	boot_slpi = kobject_create_and_add("boot_slpi", kernel_kobj);
	if (!boot_slpi) {
		ret = -ENOMEM;
		goto destroy_device;
	}
	scoped_guard(mutex, &slpi_lock)
		slpi_pdev = pdev;
	ret = sysfs_create_file(boot_slpi, &boot_attr.attr);
	if (!ret) {
		ssc_bound = true;
		return 0;
	}
	scoped_guard(mutex, &slpi_lock)
		slpi_pdev = NULL;
	kobject_put(boot_slpi);
destroy_device:
	device_destroy(ssc_class, ssc_devno);
del_cdev:
	cdev_del(ssc_cdev);
destroy_class:
	class_destroy(ssc_class);
unregister:
	unregister_chrdev_region(ssc_devno, 1);
	return ret;
}

static void ssc_remove(struct platform_device *pdev)
{
	guard(mutex)(&ssc_probe_lock);
	sysfs_remove_file(boot_slpi, &boot_attr.attr);
	kobject_put(boot_slpi);
	scoped_guard(mutex, &slpi_lock) {
		int ret = ssc_slpi_set(false);

#if IS_REACHABLE(CONFIG_REMOTEPROC)
		if (ret && slpi_rproc) {
			dev_warn(&pdev->dev, "SLPI shutdown failed: %d\n", ret);
			rproc_put(slpi_rproc);
			slpi_rproc = NULL;
		}
#endif
		slpi_pdev = NULL;
	}
	device_destroy(ssc_class, ssc_devno);
	cdev_del(ssc_cdev);
	class_destroy(ssc_class);
	unregister_chrdev_region(ssc_devno, 1);
	ssc_bound = false;
}

static const struct of_device_id ssc_of[] = {
	{ .compatible = "qcom,msm-ssc-sensors" }, { }
};
MODULE_DEVICE_TABLE(of, ssc_of);
static struct platform_driver ssc_driver = {
	.probe = ssc_probe, .remove = ssc_remove,
	.driver = { .name = "sensors-ssc", .of_match_table = ssc_of },
};
module_platform_driver(ssc_driver);
MODULE_LICENSE("GPL");
