// SPDX-License-Identifier: GPL-2.0-only
/* Osborn AVCS timer client. The APR core service owns the transport. */
#include <linux/avtimer_kernel.h>
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/of_address.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

static void avt_restore(struct work_struct *work);
static DECLARE_DELAYED_WORK(avt_work, avt_restore);

#define AVT_VOTE	0x00012914
#define AVT_RESPONSE	0x00012915
#define AVT_RELEASE	0x00012916

static DEFINE_MUTEX(avt_lock);
static DEFINE_SPINLOCK(avt_rsp_lock);
static DECLARE_COMPLETION(avt_done);
static struct {
	struct apr_device *adev;
	void __iomem *lo, *hi;
	u32 div, handle, users, token, pending, response;
	unsigned int retries;
} avt;

static void avt_reply(struct apr_resp_pkt *pkt)
{
	unsigned long flags;

	if (!pkt->payload || pkt->payload_size < (int)sizeof(u32))
		return;
	spin_lock_irqsave(&avt_rsp_lock, flags);
	if (avt.pending && pkt->hdr.token == avt.pending) {
		avt.response = get_unaligned_le32(pkt->payload);
		avt.pending = 0;
		complete(&avt_done);
	}
	spin_unlock_irqrestore(&avt_rsp_lock, flags);
}

/* avt_lock serializes callers. A late reply cannot satisfy a later vote. */
static int avt_send(bool enable)
{
	struct {
		struct apr_hdr hdr;
		union {
			char name[8];
			__le32 handle;
		};
	} __packed msg = {};
	unsigned long flags;
	int ret;

	if (!avt.adev)
		return -ENETRESET;
	msg.hdr.pkt_size = sizeof(msg);
	msg.hdr.src_port = 0x101;
	msg.hdr.dest_port = 0x101;
	if (!++avt.token)
		++avt.token;
	msg.hdr.token = avt.token;

	if (enable) {
		msg.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_EVENT,
				APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
		msg.hdr.opcode = AVT_VOTE;
		memcpy(msg.name, "timer", sizeof("timer"));
		spin_lock_irqsave(&avt_rsp_lock, flags);
		reinit_completion(&avt_done);
		avt.pending = avt.token;
		avt.response = 0;
		spin_unlock_irqrestore(&avt_rsp_lock, flags);
	} else {
		msg.hdr.hdr_field = APR_SEQ_CMD_HDR_FIELD;
		msg.hdr.opcode = AVT_RELEASE;
		msg.handle = cpu_to_le32(avt.handle);
	}

	ret = apr_send_pkt(avt.adev, (struct apr_pkt *)&msg);
	if (!enable)
		return ret < 0 ? ret : 0;
	if (ret >= 0)
		ret = wait_for_completion_timeout(&avt_done,
						msecs_to_jiffies(1000));

	spin_lock_irqsave(&avt_rsp_lock, flags);
	if (ret >= 0) {
		if (avt.pending)
			ret = -ETIMEDOUT;
		else if (!avt.response)
			ret = -EIO;
		else {
			avt.handle = avt.response;
			ret = 0;
		}
	}
	avt.pending = 0;
	spin_unlock_irqrestore(&avt_rsp_lock, flags);
	return ret;
}

int avcs_core_open(void)
{
	guard(mutex)(&avt_lock);
	return avt.adev ? 0 : -ENETRESET;
}
EXPORT_SYMBOL(avcs_core_open);

int avcs_core_disable_power_collapse(int disable)
{
	int ret = 0;

	guard(mutex)(&avt_lock);
	if (disable) {
		if (avt.users == U32_MAX)
			return -EOVERFLOW;
		if (!avt.handle)
			ret = avt_send(true);
		if (!ret)
			avt.users++;
	} else if (avt.users && !--avt.users && avt.handle) {
		ret = avt_send(false);
		if (!ret) {
			avt.handle = 0;
		} else {
			/* A failed final put has no remaining caller to retry it. */
			avt.retries = 40;
			mod_delayed_work(system_wq, &avt_work, msecs_to_jiffies(250));
		}
	}
	return ret;
}
EXPORT_SYMBOL(avcs_core_disable_power_collapse);

int avcs_core_query_timer(u64 *tick)
{
	u32 hi, lo;
	int i;

	if (!tick)
		return -EINVAL;
	guard(mutex)(&avt_lock);
	if (!avt.adev || !avt.users || !avt.handle)
		return -ENETRESET;
	/* Re-sample across low-word rollover rather than returning a torn tick. */
	for (i = 0; i < 3; i++) {
		hi = readl(avt.hi);
		lo = readl(avt.lo);
		if (hi == readl(avt.hi)) {
			*tick = div_u64(((u64)hi << 32) | lo, avt.div);
			return 0;
		}
	}
	return -EAGAIN;
}
EXPORT_SYMBOL(avcs_core_query_timer);

static int avt_open(struct inode *inode, struct file *file)
{
	return avcs_core_disable_power_collapse(1);
}

static int avt_release(struct inode *inode, struct file *file)
{
	return avcs_core_disable_power_collapse(0);
}

static long avt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u64 tick;
	int ret;

	if (cmd != IOCTL_GET_AVTIMER_TICK)
		return -EINVAL;
	ret = avcs_core_query_timer(&tick);
	if (ret)
		return ret;
	return copy_to_user((void __user *)arg, &tick, sizeof(tick)) ? -EFAULT : 0;
}

static const struct file_operations avt_fops = {
	.owner = THIS_MODULE,
	.open = avt_open,
	.release = avt_release,
	.unlocked_ioctl = avt_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice avt_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "avtimer",
	.fops = &avt_fops,
};

static void avt_restore(struct work_struct *work)
{
	int ret;

	guard(mutex)(&avt_lock);
	if (!avt.adev || !avt.retries)
		return;
	/* A new opener may have claimed the retained handle. */
	if (avt.users && !avt.handle) {
		ret = avt_send(true);
	} else if (!avt.users && avt.handle) {
		ret = avt_send(false);
		if (!ret)
			avt.handle = 0;
	} else {
		return;
	}
	if (ret && --avt.retries)
		schedule_delayed_work(&avt_work, msecs_to_jiffies(250));
}

static void avt_attach(struct apr_device *adev)
{
	struct device *dev = &adev->dev;
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "qcom,avtimer");
	void __iomem *reg[2];
	u32 div;
	int i, ret;

	if (!np || !of_device_is_available(np) ||
	    !of_machine_is_compatible("smartisan,osborn"))
		return;
	if (of_property_read_u32(np, "qcom,clk-div", &div) || !div)
		return;
	for (i = 0; i < ARRAY_SIZE(reg); i++) {
		struct resource r;

		if (of_address_to_resource(np, i, &r) || resource_size(&r) != 4)
			return;
		reg[i] = devm_ioremap_resource(dev, &r);
		if (IS_ERR(reg[i]))
			return;
	}
	guard(mutex)(&avt_lock);
	avt.lo = reg[0];
	avt.hi = reg[1];
	avt.div = div;
	avt.adev = adev;
	ret = misc_register(&avt_misc);
	if (ret) {
		avt.adev = NULL;
		dev_warn(dev, "AVTimer registration failed (%d)\n", ret);
		return;
	}
	if (avt.users) {
		avt.retries = 40;
		schedule_delayed_work(&avt_work, msecs_to_jiffies(1000));
	}
}

static void avt_detach(struct apr_device *adev)
{
	/* Do not hold avt_lock across misc_deregister: open takes misc_mtx. */
	mutex_lock(&avt_lock);
	if (avt.adev != adev) {
		mutex_unlock(&avt_lock);
		return;
	}
	avt.adev = NULL;
	avt.handle = 0;
	mutex_unlock(&avt_lock);
	cancel_delayed_work_sync(&avt_work);
	misc_deregister(&avt_misc);
}
