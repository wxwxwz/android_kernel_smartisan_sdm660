// SPDX-License-Identifier: GPL-2.0-only
/* Original osborn rf_cable_misc read ABI; both-edge GPIO notifications. */
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/poll.h>

struct rf_cable {
	struct miscdevice misc;
	struct gpio_desc *detect;
	struct kref ref;
	wait_queue_head_t wait;
	int state;
	bool dead;
};
struct rf_file {
	struct mutex read_lock;
	struct rf_cable *cable;
	int last;
};
static void rf_free(struct kref *ref)
{
	kfree(container_of(ref, struct rf_cable, ref));
}
static void rf_put(void *data)
{
	struct rf_cable *c = data;
	kref_put(&c->ref, rf_free);
}
static irqreturn_t rf_irq(int irq, void *data)
{
	struct rf_cable *c = data;
	int v = gpiod_get_value_cansleep(c->detect);
	if (v >= 0) {
		WRITE_ONCE(c->state, v ? 1 : 2);
		wake_up_interruptible(&c->wait);
	}
	return IRQ_HANDLED;
}
static int rf_open(struct inode *inode, struct file *file)
{
	struct rf_cable *c = container_of(file->private_data, struct rf_cable, misc);
	struct rf_file *ctx;
	if (READ_ONCE(c->dead))
		return -ENODEV;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	kref_get(&c->ref);
	ctx->cable = c;
	mutex_init(&ctx->read_lock);
	file->private_data = ctx;
	return nonseekable_open(inode, file);
}
static int rf_release(struct inode *inode, struct file *file)
{
	struct rf_file *ctx = file->private_data;
	rf_put(ctx->cable);
	kfree(ctx);
	return 0;
}
static ssize_t rf_read(struct file *file, char __user *buf, size_t count, loff_t *off)
{
	struct rf_file *ctx = file->private_data;
	struct rf_cable *c = ctx->cable;
	const char *status;
	ssize_t ret;
	int v;

	if (!count)
		return 0;
	/* Serialize readers sharing a file without blocking O_NONBLOCK. */
	if (file->f_flags & O_NONBLOCK) {
		if (!mutex_trylock(&ctx->read_lock))
			return -EAGAIN;
	} else {
		ret = mutex_lock_interruptible(&ctx->read_lock);
		if (ret)
			return ret;
	}
	ret = -ENODEV;
	if (READ_ONCE(c->dead))
		goto out;
	if (READ_ONCE(c->state) == READ_ONCE(ctx->last) &&
	    file->f_flags & O_NONBLOCK) {
		ret = -EAGAIN;
		goto out;
	}
	ret = wait_event_interruptible(c->wait,
		READ_ONCE(c->dead) || READ_ONCE(c->state) != READ_ONCE(ctx->last));
	if (ret)
		goto out;
	ret = -ENODEV;
	if (READ_ONCE(c->dead))
		goto out;
	v = READ_ONCE(c->state);
	status = v == 1 ? "plug_in" : "plug_out";
	count = min(count, strlen(status));
	ret = -EFAULT;
	if (copy_to_user(buf, status, count))
		goto out;
	WRITE_ONCE(ctx->last, v);
	ret = count;
out:
	mutex_unlock(&ctx->read_lock);
	return ret;
}
static __poll_t rf_poll(struct file *file, poll_table *wait)
{
	struct rf_file *ctx = file->private_data;
	struct rf_cable *c = ctx->cable;
	poll_wait(file, &c->wait, wait);
	if (READ_ONCE(c->dead)) return EPOLLHUP;
	return READ_ONCE(c->state) != READ_ONCE(ctx->last) ? EPOLLIN | EPOLLRDNORM : 0;
}
static const struct file_operations rf_fops = {
	.owner = THIS_MODULE, .open = rf_open, .release = rf_release,
	.read = rf_read, .poll = rf_poll,
};
static int rf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rf_cable *c;
	int ret, irq;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) return -ENOMEM;
	kref_init(&c->ref);
	ret = devm_add_action_or_reset(dev, rf_put, c);
	if (ret) return ret;
	init_waitqueue_head(&c->wait);
	c->detect = devm_gpiod_get(dev, "detect", GPIOD_IN);
	if (IS_ERR(c->detect)) return PTR_ERR(c->detect);
	ret = gpiod_get_value_cansleep(c->detect);
	if (ret < 0) return ret;
	c->state = ret ? 1 : 2;
	irq = gpiod_to_irq(c->detect);
	if (irq < 0) return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, rf_irq,
		IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
		"rf-cable", c);
	if (ret) return ret;
	c->misc.minor = MISC_DYNAMIC_MINOR;
	c->misc.name = "rf_cable_misc";
	c->misc.parent = dev;
	c->misc.fops = &rf_fops;
	ret = misc_register(&c->misc);
	if (!ret) platform_set_drvdata(pdev, c);
	return ret;
}
static void rf_remove(struct platform_device *pdev)
{
	struct rf_cable *c = platform_get_drvdata(pdev);
	misc_deregister(&c->misc);
	WRITE_ONCE(c->dead, true);
	wake_up_interruptible(&c->wait);
}
static const struct of_device_id rf_of[] = {
	{ .compatible = "smartisan,osborn-rf-cable" }, { }
};
MODULE_DEVICE_TABLE(of, rf_of);
static struct platform_driver rf_driver = {
	.probe = rf_probe, .remove = rf_remove,
	.driver = { .name = "osborn-rf-cable", .of_match_table = rf_of },
};
module_platform_driver(rf_driver);
MODULE_LICENSE("GPL");
