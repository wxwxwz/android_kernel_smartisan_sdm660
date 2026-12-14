// SPDX-License-Identifier: GPL-2.0-only
/*
 * Smartisan osborn NQ/NCI character transport.
 * ABI, power states and NCI reset/init derived from the U3ProKernel
 * drivers/nfc/nq-nci.c, Copyright (c) 2016-2017 The Linux Foundation.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/pinctrl/consumer.h>
#include <linux/reboot.h>
#include <linux/nfcinfo.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "nq-nci.h"
#define NQ_MAX 320

struct osborn_nq {
	struct i2c_client *client;
	struct gpio_desc *irq, *ven, *firm, *ese, *clkreq;
	struct clk *clk;
	struct pinctrl *pins;
	struct pinctrl_state *active, *sleep;
	struct miscdevice misc;
	struct notifier_block reboot;
	struct mutex io_lock, read_lock;
	struct kref ref;
	wait_queue_head_t readq;
	atomic_t armed;
	spinlock_t irq_lock;
	bool dead, nfc_on, ese_on, clk_on, irq_wake;
	u32 info;
	/* Stock core_reset_ntf was zero-initialised and never assigned. */
	u32 core_reset_ntf;
};

static void nq_free(struct kref *ref)
{
	struct osborn_nq *nq = container_of(ref, struct osborn_nq, ref);
	kfree(nq);
}

static void nq_put(void *data)
{
	struct osborn_nq *nq = data;
	kref_put(&nq->ref, nq_free);
}

static void nq_disarm(struct osborn_nq *nq)
{
	unsigned long flags;

	spin_lock_irqsave(&nq->irq_lock, flags);
	if (atomic_xchg(&nq->armed, 0))
		disable_irq_nosync(nq->client->irq);
	spin_unlock_irqrestore(&nq->irq_lock, flags);
}

static void nq_arm(struct osborn_nq *nq)
{
	unsigned long flags;

	/* The Osborn TLMM IRQ is an MMIO gpio irqchip. Keep the IRQ's
	 * depth and our armed state atomic with respect to its handler.
	 */
	spin_lock_irqsave(&nq->irq_lock, flags);
	if (!atomic_xchg(&nq->armed, 1))
		enable_irq(nq->client->irq);
	spin_unlock_irqrestore(&nq->irq_lock, flags);
}

static irqreturn_t nq_irq(int irq, void *data)
{
	struct osborn_nq *nq = data;
	nq_disarm(nq);
	pm_wakeup_event(&nq->client->dev, 2000);
	wake_up_interruptible(&nq->readq);
	return IRQ_HANDLED;
}

static int nq_clk(struct osborn_nq *nq, bool on)
{
	int ret;
	if (on == nq->clk_on)
		return 0;
	if (on) {
		ret = clk_prepare_enable(nq->clk);
		if (ret)
			return ret;
	} else {
		clk_disable_unprepare(nq->clk);
	}
	nq->clk_on = on;
	return 0;
}

static int nq_send(struct osborn_nq *nq, const u8 *buf, size_t len)
{
	int ret = i2c_master_send(nq->client, buf, len);
	return ret < 0 ? ret : (ret == len ? 0 : -EIO);
}

/* The factory standby protocol retries failed or short sends up to three
 * times before reporting ENXIO to the eSE power-state ioctl.
 */
static int nq_standby_send(struct osborn_nq *nq, const u8 *buf, size_t len)
{
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		if (!nq_send(nq, buf, len))
			return 0;
		if (attempt < 2)
			usleep_range(1000, 1100);
	}
	return -ENXIO;
}

/* Stock NQ210/NQ220/NQ310/NQ330/PN66T GET_INFO payload. Bounds checked. */
static int nq_identify(struct osborn_nq *nq)
{
	static const u8 reset[] = {0x20, 0x00, 1, 0};
	static const u8 init[] = {0x20, 0x01, 0};
	u8 rsp[28];
	unsigned int end;
	int ret;

	ret = nq_clk(nq, true);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(nq->ven, 0);
	msleep(20);
	gpiod_set_value_cansleep(nq->ven, 1);
	msleep(20);
	ret = nq_send(nq, reset, sizeof(reset));
	if (ret)
		goto off;
	msleep(30);
	ret = i2c_master_recv(nq->client, rsp, 6);
	if (ret != 6) {
		ret = ret < 0 ? ret : -EIO;
		goto off;
	}
	ret = nq_send(nq, init, sizeof(init));
	if (ret)
		goto off;
	msleep(30);
	ret = i2c_master_recv(nq->client, rsp, sizeof(rsp));
	if (ret < 6) {
		ret = ret < 0 ? ret : -EIO;
		goto off;
	}
	end = 2 + rsp[2];
	if (end < 6 || end >= ret) {
		ret = -EPROTO;
		goto off;
	}
	nq->info = (u32)rsp[end - 3] | (u32)rsp[end - 2] << 8 |
		   (u32)rsp[end - 1] << 16 | (u32)rsp[end] << 24;
	switch (nq->info & 0xff) {
	case NFCC_NQ_210: case NFCC_NQ_220: case NFCC_NQ_310:
	case NFCC_NQ_330: case NFCC_PN66T:
		ret = 0;
		break;
	default:
		ret = -ENODEV;
	}
off:
	gpiod_set_value_cansleep(nq->ven, 0);
	nq_clk(nq, false);
	return ret;
}

static int nq_open(struct inode *inode, struct file *file)
{
	struct osborn_nq *nq = container_of(file->private_data,
					    struct osborn_nq, misc);
	mutex_lock(&nq->io_lock);
	if (nq->dead) {
		mutex_unlock(&nq->io_lock);
		return -ENODEV;
	}
	kref_get(&nq->ref);
	file->private_data = nq;
	mutex_unlock(&nq->io_lock);
	return nonseekable_open(inode, file);
}

static int nq_release(struct inode *inode, struct file *file)
{
	nq_put(file->private_data);
	return 0;
}

static ssize_t nq_read(struct file *file, char __user *buf, size_t count,
		      loff_t *pos)
{
	struct osborn_nq *nq = file->private_data;
	u8 data[NQ_MAX];
	int ret;

	if (!count)
		return 0;
	count = min(count, sizeof(data));
	ret = mutex_lock_interruptible(&nq->read_lock);
	if (ret)
		return ret;
	for (;;) {
		mutex_lock(&nq->io_lock);
		if (nq->dead || (!nq->nfc_on && !nq->ese_on)) {
			ret = -ENODEV;
			goto unlock;
		}
		ret = gpiod_get_value_cansleep(nq->irq);
		if (ret < 0)
			goto unlock;
		if (ret)
			break;
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto unlock;
		}
		nq_arm(nq);
		/* Check level a second time after arming to close the race. */
		ret = gpiod_get_value_cansleep(nq->irq);
		if (ret < 0) {
			nq_disarm(nq);
			goto unlock;
		}
		if (ret > 0)
			break;
		mutex_unlock(&nq->io_lock);
		ret = wait_event_interruptible(nq->readq,
			READ_ONCE(nq->dead) || !atomic_read(&nq->armed));
		if (ret) {
			mutex_lock(&nq->io_lock);
			if (!nq->dead)
				nq_disarm(nq);
			mutex_unlock(&nq->io_lock);
			goto out;
		}
	}
	nq_disarm(nq);
	ret = i2c_master_recv(nq->client, data, count);
	if (ret > 0 && ret > count)
		ret = -EIO;
	if (ret > 0 && copy_to_user(buf, data, ret))
		ret = -EFAULT;
unlock:
	mutex_unlock(&nq->io_lock);
out:
	mutex_unlock(&nq->read_lock);
	return ret;
}

static ssize_t nq_write(struct file *file, const char __user *buf, size_t count,
		       loff_t *pos)
{
	struct osborn_nq *nq = file->private_data;
	u8 data[NQ_MAX];
	int ret;
	if (!count)
		return 0;
	if (count > sizeof(data))
		return -ENOMEM; /* factory ABI */
	if (copy_from_user(data, buf, count))
		return -EFAULT;
	mutex_lock(&nq->io_lock);
	if (nq->dead || (!nq->nfc_on && !nq->ese_on))
		ret = -ENODEV;
	else {
		ret = nq_send(nq, data, count);
		if (!ret) {
			usleep_range(1000, 1100);
			ret = count;
		} else {
			ret = -EIO; /* factory userspace write ABI */
		}
	}
	mutex_unlock(&nq->io_lock);
	return ret;
}

static int nq_power(struct osborn_nq *nq, unsigned long mode)
{
	int ret;
	if (mode > 2)
		return -ENOIOCTLCMD;
	if (!mode) {
		nq_disarm(nq);
		wake_up_interruptible(&nq->readq);
		gpiod_set_value_cansleep(nq->firm, 0);
		nq->nfc_on = false;
		if (!nq->ese_on) {
			gpiod_set_value_cansleep(nq->ven, 0);
			nq_clk(nq, false);
		}
		msleep(100);
		return 0;
	}
	if (mode == 2 && nq->ese_on)
		return -EBUSY;
	ret = nq_clk(nq, true);
	if (ret)
		return ret;
	if (mode == 2) {
		/* Preserve stock VEN high -> 20ms -> FIRM high -> 20ms ->
		 * VEN low -> 100ms -> VEN high -> 20ms sequence.
		 */
		nq_disarm(nq);
		gpiod_set_value_cansleep(nq->ven, 1);
		msleep(20);
		gpiod_set_value_cansleep(nq->firm, 1);
		msleep(20);
		gpiod_set_value_cansleep(nq->ven, 0);
		msleep(100);
	} else {
		gpiod_set_value_cansleep(nq->firm, 0);
	}
	gpiod_set_value_cansleep(nq->ven, 1);
	nq->nfc_on = true;
	nq_arm(nq);
	msleep(20);
	return 0;
}

static int nq_ese(struct osborn_nq *nq, unsigned long mode)
{
	static const u8 warn[] = {0x2f, 0x31, 1, 1};
	static const u8 done[] = {0x2f, 0x31, 1, 0};
	int ret;
	bool notify;

	if (!nq->ese)
		return -EOPNOTSUPP;
	switch (mode) {
	case 0:
		if (nq->ese_on)
			return 0;
		ret = nq_clk(nq, true);
		if (ret)
			return ret;
		gpiod_set_value_cansleep(nq->ven, 1);
		usleep_range(1000, 1100);
		gpiod_set_value_cansleep(nq->ese, 1);
		nq->ese_on = true;
		return 0;
	case 1:
		notify = nq->nfc_on &&
			((nq->info & 0xff) == NFCC_NQ_220 ||
			 (nq->info & 0xff) == NFCC_PN66T);
		if (notify) {
			ret = nq_standby_send(nq, warn, sizeof(warn));
			if (ret)
				return ret;
		}
		gpiod_set_value_cansleep(nq->ese, 0);
		nq->ese_on = false;
		if (notify) {
			usleep_range(8000, 8100);
			ret = nq_standby_send(nq, done, sizeof(done));
			if (ret)
				return ret;
		}
		if (!nq->nfc_on) {
			usleep_range(1000, 1100);
			nq_disarm(nq);
			wake_up_interruptible(&nq->readq);
			gpiod_set_value_cansleep(nq->ven, 0);
			nq_clk(nq, false);
		}
		return 0;
	case 3:
		return gpiod_get_value_cansleep(nq->ese);
	default:
		return -EINVAL;
	}
}

static long nq_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct osborn_nq *nq = file->private_data;
	long ret = -ENOIOCTLCMD;
	mutex_lock(&nq->io_lock);
	if (nq->dead) {
		ret = -ENODEV;
		goto out;
	}
	switch (cmd) {
	case NFC_SET_PWR: ret = nq_power(nq, arg); break;
	case ESE_SET_PWR: ret = nq_ese(nq, arg); break;
	case ESE_GET_PWR: ret = nq_ese(nq, 3); break;
	case NFCC_GET_INFO: ret = nq->info; break;
	case NFCC_INITIAL_CORE_RESET_NTF: ret = nq->core_reset_ntf; break;
	case SET_RX_BLOCK:
	case SET_EMULATOR_TEST_POINT: ret = 0; break; /* stock no-ops */
	}
out:
	mutex_unlock(&nq->io_lock);
	return ret;
}

static const struct file_operations nq_fops = {
	.owner = THIS_MODULE, .open = nq_open, .release = nq_release,
	.read = nq_read, .write = nq_write, .unlocked_ioctl = nq_ioctl,
	.compat_ioctl = nq_ioctl,
};

extern int get_nfc_support(void);

/* Stock reboot notifier drives VEN high; preserve its actual electrical
 * behaviour without a global, unowned GPIO number.
 */
static int nq_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	struct osborn_nq *nq = container_of(nb, struct osborn_nq, reboot);

	guard(mutex)(&nq->io_lock);
	if (!nq->dead)
		gpiod_set_value_cansleep(nq->ven, 1);
	return NOTIFY_OK;
}

static int nq_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct osborn_nq *nq;
	int support, ret;
	support = get_nfc_support();
	if (support < 0)
		return support;
	if (!support)
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	nq = kzalloc(sizeof(*nq), GFP_KERNEL);
	if (!nq)
		return -ENOMEM;
	kref_init(&nq->ref);
	ret = devm_add_action_or_reset(dev, nq_put, nq);
	if (ret)
		return ret;
	nq->client = client;
	mutex_init(&nq->io_lock);
	mutex_init(&nq->read_lock);
	init_waitqueue_head(&nq->readq);
	spin_lock_init(&nq->irq_lock);
	/* Select after the board-ID gate: unsupported boards must never
	 * claim or configure the NFC pins.
	 */
	nq->pins = devm_pinctrl_get(dev);
	if (IS_ERR(nq->pins))
		return dev_err_probe(dev, PTR_ERR(nq->pins), "NFC pinctrl\n");
	nq->active = pinctrl_lookup_state(nq->pins, "nfc_active");
	if (IS_ERR(nq->active))
		return PTR_ERR(nq->active);
	nq->sleep = pinctrl_lookup_state(nq->pins, "nfc_suspend");
	if (IS_ERR(nq->sleep))
		return PTR_ERR(nq->sleep);
	ret = pinctrl_select_state(nq->pins, nq->active);
	if (ret)
		return ret;
#define GET_GPIO(member, name, flag) do { \
	nq->member = devm_gpiod_get(dev, name, flag); \
	if (IS_ERR(nq->member)) return PTR_ERR(nq->member); \
} while (0)
	GET_GPIO(irq, "irq", GPIOD_IN);
	GET_GPIO(ven, "enable", GPIOD_OUT_LOW);
	GET_GPIO(firm, "firmware", GPIOD_OUT_LOW);
	GET_GPIO(ese, "ese-power", GPIOD_OUT_LOW);
	GET_GPIO(clkreq, "clkreq", GPIOD_IN);
#undef GET_GPIO
	nq->clk = devm_clk_get(dev, "ref_clk");
	if (IS_ERR(nq->clk))
		return PTR_ERR(nq->clk);
	ret = nq_identify(nq);
	if (ret)
		return dev_err_probe(dev, ret, "NFC identification\n");
	ret = devm_request_irq(dev, client->irq, nq_irq,
			       IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "nq-nci", nq);
	if (ret)
		return ret;
	nq->reboot.notifier_call = nq_reboot;
	ret = devm_register_reboot_notifier(dev, &nq->reboot);
	if (ret)
		return ret;
	nq->misc.minor = MISC_DYNAMIC_MINOR;
	nq->misc.name = "nq-nci";
	nq->misc.fops = &nq_fops;
	nq->misc.parent = dev;
	ret = device_init_wakeup(dev, true);
	if (ret)
		goto err_disable_wakeup;
	ret = misc_register(&nq->misc);
	if (ret)
		goto err_disable_wakeup;
	i2c_set_clientdata(client, nq);
	return 0;

err_disable_wakeup:
	/* Failed enable may still have set the wakeup-capable bit. */
	device_init_wakeup(dev, false);
	return ret;
}

static void nq_remove(struct i2c_client *client)
{
	struct osborn_nq *nq = i2c_get_clientdata(client);
	misc_deregister(&nq->misc);
	mutex_lock(&nq->io_lock);
	WRITE_ONCE(nq->dead, true);
	nq_disarm(nq);
	wake_up_interruptible(&nq->readq);
	gpiod_set_value_cansleep(nq->ese, 0);
	gpiod_set_value_cansleep(nq->ven, 0);
	nq_clk(nq, false);
	mutex_unlock(&nq->io_lock);
	synchronize_irq(client->irq);
	if (nq->irq_wake) {
		int ret = disable_irq_wake(client->irq);

		if (ret)
			dev_warn(&client->dev, "failed to release IRQ wake: %d\n", ret);
		else
			nq->irq_wake = false;
	}
	device_init_wakeup(&client->dev, false);
}

static int nq_suspend(struct device *dev)
{
	struct osborn_nq *nq = i2c_get_clientdata(to_i2c_client(dev));
	int ret;

	guard(mutex)(&nq->io_lock);
	ret = pinctrl_select_state(nq->pins, nq->sleep);
	if (ret)
		return ret;
	if (!nq->irq_wake && device_may_wakeup(dev) &&
	    atomic_read(&nq->armed) && !enable_irq_wake(nq->client->irq))
		nq->irq_wake = true;
	return 0;
}

static int nq_resume(struct device *dev)
{
	struct osborn_nq *nq = i2c_get_clientdata(to_i2c_client(dev));
	int ret;

	guard(mutex)(&nq->io_lock);
	ret = pinctrl_select_state(nq->pins, nq->active);
	if (nq->irq_wake) {
		int wake_ret = disable_irq_wake(nq->client->irq);

		/* A failed disable leaves the genirq wake reference held. */
		if (!wake_ret)
			nq->irq_wake = false;
		else
			dev_warn_ratelimited(dev, "failed to release IRQ wake: %d\n",
					     wake_ret);
	}
	return ret;
}

static const DEFINE_SIMPLE_DEV_PM_OPS(nq_pm, nq_suspend, nq_resume);
static const struct of_device_id nq_of[] = {
	{ .compatible = "smartisan,osborn-nq-nci" }, { }
};
MODULE_DEVICE_TABLE(of, nq_of);
static struct i2c_driver nq_driver = {
	.probe = nq_probe, .remove = nq_remove,
	.driver = { .name = "osborn-nq-nci", .of_match_table = nq_of,
		    .pm = pm_sleep_ptr(&nq_pm) },
};
module_i2c_driver(nq_driver);
MODULE_DESCRIPTION("Osborn legacy NQ NFC character transport");
MODULE_LICENSE("GPL");
