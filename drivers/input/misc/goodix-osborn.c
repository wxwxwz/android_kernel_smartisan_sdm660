// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix TEE fingerprint transport for Smartisan osborn.
 * ioctl numbers and netlink event protocol from original Goodix gf_spi
 * (Copyright 2016-2017 Goodix). No sensor samples are read by the kernel.
 */
#include <drm/drm_panel.h>
#include <linux/compat.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeirq.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <net/netlink.h>
#include <net/sock.h>

#define GF_IO(n) _IO('g', n)
#define GF_INIT _IOR('g', 0, u8)
#define GF_INPUT _IOW('g', 9, struct gf_key)
#define GF_NAV _IOW('g', 14, u32)
#define GF_FW _IOR('g', 11, u8)
#define GF_CHIP _IOW('g', 13, struct gf_info)
#define GF_CLK _IOW('g', 5, u32)
#define GF_NETLINK 25
struct gf_key { u32 key, value; };
struct gf_info { u8 data[8]; };
extern bool osborn_goodix_fitted(void);

struct osborn_gf {
	struct device *dev;
	struct gpio_desc *reset, *irq_gpio, *power;
	struct regulator *io;
	struct input_dev *input;
	struct cdev *cdev;
	struct class *class;
	dev_t devt;
	struct drm_panel_follower follower;
	struct mutex lock;
	struct kref ref;
	int irq;
	bool irq_on, powered, dead, available, session_removed;
	unsigned int users;
};
/* The original /sys/class/goodix_fp/goodix_fp (154:0) is a HAL ABI.
 * Publish the single board instance separately from the cdev allocation,
 * so an open racing unbind cannot dereference freed driver memory.
 */
static DEFINE_MUTEX(gf_instance_lock);
static struct osborn_gf *gf_instance;
static bool gf_probe_active;
static DEFINE_SPINLOCK(gf_nl_lock);
static struct sock *gf_nl;
static u32 gf_port;
static kuid_t gf_uid;
static bool gf_uid_valid;

static void gf_free(struct kref *ref)
{
	kfree(container_of(ref, struct osborn_gf, ref));
}
static void gf_put(void *data)
{
	struct osborn_gf *gf = data;
	kref_put(&gf->ref, gf_free);
}
static void gf_nl_receive(struct sk_buff *skb)
{
	unsigned long flags;
	if (!nlmsg_ok(nlmsg_hdr(skb), skb->len))
		return;
	spin_lock_irqsave(&gf_nl_lock, flags);
	if (gf_uid_valid && uid_eq(NETLINK_CB(skb).creds.uid, gf_uid))
		gf_port = NETLINK_CB(skb).portid;
	spin_unlock_irqrestore(&gf_nl_lock, flags);
}
static void gf_event(u8 event)
{
	struct sk_buff *skb;
	struct nlmsghdr *hdr;
	unsigned long flags;
	u32 port;
	spin_lock_irqsave(&gf_nl_lock, flags);
	port = gf_port;
	spin_unlock_irqrestore(&gf_nl_lock, flags);
	if (!port || !gf_nl)
		return;
	skb = nlmsg_new(32, GFP_KERNEL);
	if (!skb)
		return;
	hdr = nlmsg_put(skb, 0, 0, 0, 32, 0);
	if (!hdr) {
		kfree_skb(skb);
		return;
	}
	memset(nlmsg_data(hdr), 0, 32);
	*(u8 *)nlmsg_data(hdr) = event;
	netlink_unicast(gf_nl, skb, port, MSG_DONTWAIT);
}
static irqreturn_t gf_irq(int irq, void *data)
{
	struct osborn_gf *gf = data;
	pm_wakeup_event(gf->dev, 500);
	gf_event(1);
	return IRQ_HANDLED;
}
static void gf_set_irq(struct osborn_gf *gf, bool on)
{
	if (on == gf->irq_on)
		return;
	if (on)
		enable_irq(gf->irq);
	else
		disable_irq(gf->irq);
	gf->irq_on = on;
}
static int gf_supply(struct osborn_gf *gf, bool on)
{
	int ret;
	if (on == gf->powered)
		return 0;
	if (on) {
		ret = regulator_enable(gf->io);
		if (ret)
			return ret;
		gpiod_set_value_cansleep(gf->power, 1);
		gpiod_set_value_cansleep(gf->reset, 0);
		msleep(10);
	} else {
		gf_set_irq(gf, false);
		gpiod_set_value_cansleep(gf->reset, 1);
		gpiod_set_value_cansleep(gf->power, 0);
		ret = regulator_disable(gf->io);
		if (ret)
			return ret;
	}
	gf->powered = on;
	return 0;
}
static void gf_reset(struct osborn_gf *gf)
{
	gpiod_set_value_cansleep(gf->reset, 0);
	gpiod_set_value_cansleep(gf->reset, 1);
	msleep(11);
	gpiod_set_value_cansleep(gf->reset, 0);
	msleep(15);
}

/* Factory gf_power_on/off only changed logical availability after probe;
 * actual PM660L GPIO6 and shared PM660 L13 remain enabled.
 */
static void gf_logical_power(struct osborn_gf *gf, bool on)
{
	if (on && !gf->available)
		msleep(10);
	WRITE_ONCE(gf->available, on);
}

static void gf_clear_listener(void)
{
	unsigned long flags;

	spin_lock_irqsave(&gf_nl_lock, flags);
	gf_uid_valid = false;
	gf_port = 0;
	spin_unlock_irqrestore(&gf_nl_lock, flags);
}

static int gf_open(struct inode *inode, struct file *f)
{
	struct osborn_gf *gf;
	unsigned long flags;
	int ret = 0;

	mutex_lock(&gf_instance_lock);
	gf = gf_instance;
	if (!gf || inode->i_cdev != gf->cdev) {
		mutex_unlock(&gf_instance_lock);
		return -ENXIO;
	}
	kref_get(&gf->ref);
	mutex_unlock(&gf_instance_lock);

	mutex_lock(&gf->lock);
	if (gf->dead || gf->session_removed) {
		ret = -ENODEV;
		goto out;
	}
	if (!gf->users) {
		spin_lock_irqsave(&gf_nl_lock, flags);
		gf_uid = current_uid();
		gf_uid_valid = true;
		gf_port = 0;
		spin_unlock_irqrestore(&gf_nl_lock, flags);
		gf_set_irq(gf, true);
	}
	gf_reset(gf);
	WRITE_ONCE(gf->available, true);
	gf->users++;
	f->private_data = gf;
out:
	mutex_unlock(&gf->lock);
	if (ret)
		gf_put(gf);
	return ret ? ret : nonseekable_open(inode, f);
}

static int gf_release(struct inode *inode, struct file *f)
{
	struct osborn_gf *gf = f->private_data;

	mutex_lock(&gf->lock);
	if (--gf->users == 0 && !gf->dead) {
		gf_set_irq(gf, false);
		gf_logical_power(gf, false);
		gf_clear_listener();
		gf->session_removed = false;
	}
	mutex_unlock(&gf->lock);
	gf_put(gf);
	return 0;
}

static void gf_click(struct osborn_gf *gf, unsigned int key)
{
	input_report_key(gf->input, key, 1);
	input_sync(gf->input);
	input_report_key(gf->input, key, 0);
	input_sync(gf->input);
}
/* Original HOME is level-reporting; POWER and BACK are click events
 * only on value==1. MENU/CAMERA do not emit events in the factory code.
 * The old BACK branch used raw enum 4 instead of KEY_BACK; use the
 * declared supported key, not an unregistered keycode.
 */
static void gf_key_event(struct osborn_gf *gf, const struct gf_key *key)
{
	switch (key->key) {
	case 1:
		input_report_key(gf->input, KEY_HOME, key->value);
		input_sync(gf->input);
		break;
	case 2:
		if (key->value == 1)
			gf_click(gf, KEY_POWER);
		break;
	case 4:
		if (key->value == 1)
			gf_click(gf, KEY_BACK);
		break;
	}
}

static long gf_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct osborn_gf *gf = f->private_data;
	static const unsigned int nav[] = {0, 0, 0, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_BACK, KEY_CHAT, KEY_SEARCH, BTN_1};
	struct gf_key key;
	struct gf_info info;
	u32 n;
	u8 value;
	int ret = 0;
	if (_IOC_TYPE(cmd) != 'g')
		return -ENODEV;
	if (_IOC_DIR(cmd) && !access_ok((void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	mutex_lock(&gf->lock);
	if (gf->dead || gf->session_removed) {
		ret = -ENODEV;
		goto out;
	}
	if (!gf->available && cmd != GF_IO(7) && cmd != GF_IO(8)) {
		ret = -ENODEV;
		goto out;
	}
	switch (cmd) {
	case GF_INIT:
		value = GF_NETLINK;
		if (copy_to_user((void __user *)arg, &value, sizeof(value)))
			ret = -EFAULT;
		break;
	case GF_IO(1): break;
	case GF_IO(2):
		gf_reset(gf);
		break;
	case GF_IO(3): gf_set_irq(gf, true); break;
	case GF_IO(4): gf_set_irq(gf, false); break;
	case GF_CLK: case GF_IO(6): break; /* TEE controls SPI clocks */
	case GF_IO(7): gf_logical_power(gf, true); break;
	case GF_IO(8): gf_logical_power(gf, false); break;
	case GF_INPUT:
		if (copy_from_user(&key, (void __user *)arg, sizeof(key))) {
			ret = -EFAULT; break;
		}
		if (key.key > 5 || key.value > 1) {
			ret = -EINVAL; break;
		}
		gf_key_event(gf, &key);
		break;
	case GF_IO(10): break;
	case GF_FW: /* stock command is a no-op; do not invent FW revision */ break;
	case GF_IO(12):
		/* Retire this session without freeing devm GPIO/IRQ while
		 * other file descriptors still reference the device.
		 */
		gf_set_irq(gf, false);
		gf_logical_power(gf, false);
		gf_clear_listener();
		gf->session_removed = true;
		break;
	case GF_CHIP:
		if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
			ret = -EFAULT;
		break;
	case GF_NAV:
		if (copy_from_user(&n, (void __user *)arg, sizeof(n))) {
			ret = -EFAULT; break;
		}
		if (n >= ARRAY_SIZE(nav)) {
			ret = -EINVAL; break;
		}
		if (nav[n])
			gf_click(gf, nav[n]);
		break;
	default: ret = -ENOTTY;
	}
out:
	mutex_unlock(&gf->lock);
	return ret;
}
static const struct file_operations gf_fops = {
	.owner = THIS_MODULE, .open = gf_open, .release = gf_release,
	.unlocked_ioctl = gf_ioctl, .compat_ioctl = compat_ptr_ioctl,
};
static int gf_panel_enabled(struct drm_panel_follower *follower)
{
	struct osborn_gf *gf = container_of(follower, struct osborn_gf, follower);

	if (READ_ONCE(gf->available))
		gf_event(3);
	return 0;
}
static int gf_panel_disabling(struct drm_panel_follower *follower)
{
	struct osborn_gf *gf = container_of(follower, struct osborn_gf, follower);

	if (READ_ONCE(gf->available))
		gf_event(2);
	return 0;
}
static const struct drm_panel_follower_funcs gf_panel_funcs = {
	.panel_enabled = gf_panel_enabled, .panel_disabling = gf_panel_disabling,
};
static void gf_nl_cleanup(void *data)
{
	unsigned long flags;
	spin_lock_irqsave(&gf_nl_lock, flags);
	gf_uid_valid = false;
	gf_port = 0;
	spin_unlock_irqrestore(&gf_nl_lock, flags);
	netlink_kernel_release(gf_nl);
	gf_nl = NULL;
}
static void gf_power_cleanup(void *data)
{
	struct osborn_gf *gf = data;
	gf_supply(gf, false);
}
static int gf_chr_register(struct osborn_gf *gf)
{
	struct device *node;
	int ret;

	guard(mutex)(&gf_instance_lock);
	if (gf_instance)
		return -EBUSY;
	gf->devt = MKDEV(154, 0);
	ret = register_chrdev_region(gf->devt, 1, "goodix_fp_spi");
	if (ret)
		return ret;
	gf->class = class_create("goodix_fp");
	if (IS_ERR(gf->class)) {
		ret = PTR_ERR(gf->class);
		goto region;
	}
	gf->cdev = cdev_alloc();
	if (!gf->cdev) {
		ret = -ENOMEM;
		goto class;
	}
	gf->cdev->owner = THIS_MODULE;
	gf->cdev->ops = &gf_fops;
	ret = cdev_add(gf->cdev, gf->devt, 1);
	if (ret) {
		kobject_put(&gf->cdev->kobj);
		goto class;
	}
	node = device_create(gf->class, gf->dev, gf->devt, gf, "goodix_fp");
	if (IS_ERR(node)) {
		ret = PTR_ERR(node);
		cdev_del(gf->cdev);
		goto class;
	}
	gf_instance = gf;
	return 0;
class:
	class_destroy(gf->class);
region:
	unregister_chrdev_region(gf->devt, 1);
	return ret;
}

static void gf_chr_unregister(struct osborn_gf *gf)
{
	mutex_lock(&gf_instance_lock);
	gf_instance = NULL;
	mutex_unlock(&gf_instance_lock);
	device_destroy(gf->class, gf->devt);
	cdev_del(gf->cdev);
	class_destroy(gf->class);
	unregister_chrdev_region(gf->devt, 1);
}

static void gf_probe_release(void *data)
{
	guard(mutex)(&gf_instance_lock);
	gf_probe_active = false;
}

static int gf_probe(struct platform_device *pdev)
{
	static const unsigned int codes[] = {KEY_HOME, KEY_POWER, KEY_MENU, KEY_BACK,
		KEY_CAMERA, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_CHAT, KEY_SEARCH, BTN_1};
	struct netlink_kernel_cfg cfg = { .input = gf_nl_receive };
	struct device *dev = &pdev->dev;
	struct osborn_gf *gf;
	struct pinctrl *pins;
	int ret, i;
	if (!osborn_goodix_fitted())
		return -ENODEV;
	scoped_guard(mutex, &gf_instance_lock) {
		if (gf_probe_active)
			return -EBUSY;
		gf_probe_active = true;
	}
	ret = devm_add_action_or_reset(dev, gf_probe_release, NULL);
	if (ret)
		return ret;
	gf = kzalloc(sizeof(*gf), GFP_KERNEL);
	if (!gf)
		return -ENOMEM;
	kref_init(&gf->ref);
	ret = devm_add_action_or_reset(dev, gf_put, gf);
	if (ret)
		return ret;
	gf->dev = dev;
	mutex_init(&gf->lock);
	pins = devm_pinctrl_get_select(dev, "goodix-active");
	if (IS_ERR(pins))
		return dev_err_probe(dev, PTR_ERR(pins), "Goodix pin control\n");
	gf->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(gf->reset))
		return PTR_ERR(gf->reset);
	gf->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(gf->power))
		return PTR_ERR(gf->power);
	gf->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gf->irq_gpio))
		return PTR_ERR(gf->irq_gpio);
	gf->irq = gpiod_to_irq(gf->irq_gpio);
	if (gf->irq < 0)
		return gf->irq;
	gf->io = devm_regulator_get(dev, "vddio");
	if (IS_ERR(gf->io))
		return PTR_ERR(gf->io);
	ret = regulator_set_load(gf->io, 6000);
	if (ret)
		return ret;
	ret = regulator_set_voltage(gf->io, 1800000, 1800000);
	if (ret)
		return ret;
	gf->input = devm_input_allocate_device(dev);
	if (!gf->input)
		return -ENOMEM;
	gf->input->name = "qwerty"; /* legacy HAL input name */
	for (i = 0; i < ARRAY_SIZE(codes); i++)
		input_set_capability(gf->input, EV_KEY, codes[i]);
	ret = input_register_device(gf->input);
	if (ret)
		return ret;
	gf_nl = netlink_kernel_create(&init_net, GF_NETLINK, &cfg);
	if (!gf_nl)
		return -EADDRINUSE;
	ret = devm_add_action_or_reset(dev, gf_nl_cleanup, gf);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, gf->irq, NULL, gf_irq,
		IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_AUTOEN, "goodix-fp", gf);
	if (ret)
		return ret;
	ret = gf_supply(gf, true);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, gf_power_cleanup, gf);
	if (ret)
		return ret;
	gf->follower.funcs = &gf_panel_funcs;
	ret = devm_drm_panel_add_follower(dev, &gf->follower);
	if (ret)
		return ret;
	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	ret = devm_pm_set_wake_irq(dev, gf->irq);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, gf);
	ret = gf_chr_register(gf);
	if (ret)
		return dev_err_probe(dev, ret, "Goodix char device\n");
	return 0;
}
static void gf_remove(struct platform_device *pdev)
{
	struct osborn_gf *gf = platform_get_drvdata(pdev);
	gf_chr_unregister(gf);
	mutex_lock(&gf->lock);
	gf->dead = true;
	gf_logical_power(gf, false);
	gf_clear_listener();
	gf_supply(gf, false);
	mutex_unlock(&gf->lock);
}
static const struct of_device_id gf_of[] = {
	{ .compatible = "goodix,fingerprint" }, { }
};
MODULE_DEVICE_TABLE(of, gf_of);
static struct platform_driver gf_driver = {
	.probe = gf_probe, .remove = gf_remove,
	.driver = { .name = "osborn-goodix", .of_match_table = gf_of },
};
module_platform_driver(gf_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Osborn Goodix TEE fingerprint transport");
