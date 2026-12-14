/*
 * Gadget Function Driver for MTP
 *
 * Copyright (C) 2010 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

/* #define DEBUG */
/* #define VERBOSE_DEBUG */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/err.h>
#include <linux/interrupt.h>

#include <linux/seq_file.h>
#include <linux/debugfs.h>
#include <linux/types.h>
#include <linux/file.h>
#include <linux/device.h>
#include <linux/miscdevice.h>

#include <linux/usb.h>
#include <linux/usb_usual.h>
#include <linux/usb/ch9.h>
#include <linux/usb/f_mtp.h>
#include <linux/configfs.h>
#include <linux/usb/composite.h>

#include "../configfs.h"

#define MTP_RX_BUFFER_INIT_SIZE    1048576
#define MTP_TX_BUFFER_INIT_SIZE    1048576
#define MTP_BULK_BUFFER_SIZE       16384
#define INTR_BUFFER_SIZE           28
#define MAX_INST_NAME_LEN          40

/* String IDs */
#define INTERFACE_STRING_INDEX	0

/* ID for Microsoft MTP OS String */
#define MTP_OS_STRING_ID   0xEE

/* MTP class reqeusts */
#define MTP_REQ_CANCEL              0x64
#define MTP_REQ_GET_EXT_EVENT_DATA  0x65
#define MTP_REQ_RESET               0x66
#define MTP_REQ_GET_DEVICE_STATUS   0x67

/* constants for device status */
#define MTP_RESPONSE_OK             0x2001
#define MTP_RESPONSE_DEVICE_BUSY    0x2019
#define DRIVER_NAME "mtp"

#include "f_mtp.h"

static const char mtp_shortname[] = DRIVER_NAME "_usb";

struct mtp_dev {
	struct usb_function function;
	struct usb_composite_dev *cdev;
	spinlock_t lock;

	struct usb_ep *ep_in;
	struct usb_ep *ep_out;
	struct usb_ep *ep_intr;

	struct rw_semaphore io;
	wait_queue_head_t wait;
	atomic_t opened;
	unsigned int generation;
	bool online, linked, cancelled, busy, is_ptp;
	bool rx_abort;
};

static struct usb_interface_descriptor mtp_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 3,
	.bInterfaceClass        = USB_CLASS_VENDOR_SPEC,
	.bInterfaceSubClass     = USB_SUBCLASS_VENDOR_SPEC,
	.bInterfaceProtocol     = 0,
};

static struct usb_interface_descriptor ptp_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 3,
	.bInterfaceClass        = USB_CLASS_STILL_IMAGE,
	.bInterfaceSubClass     = 1,
	.bInterfaceProtocol     = 1,
};

static struct usb_endpoint_descriptor mtp_ss_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor mtp_ss_in_comp_desc = {
	.bLength =		sizeof(mtp_ss_in_comp_desc),
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst =		2,
	/* .bmAttributes =	0, */
};


static struct usb_endpoint_descriptor mtp_ss_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor mtp_ss_out_comp_desc = {
	.bLength =		sizeof(mtp_ss_out_comp_desc),
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	 .bMaxBurst =		2,
	/* .bmAttributes =	0, */
};

static struct usb_endpoint_descriptor mtp_highspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = __constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor mtp_highspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = __constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor mtp_fullspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor mtp_fullspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor mtp_intr_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize         = __constant_cpu_to_le16(INTR_BUFFER_SIZE),
	.bInterval              = 6,
};

static struct usb_ss_ep_comp_descriptor mtp_intr_ss_comp_desc = {
	.bLength =		sizeof(mtp_intr_ss_comp_desc),
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 3 values can be tweaked if necessary */
	/* .bMaxBurst =		0, */
	/* .bmAttributes =	0, */
	.wBytesPerInterval =	cpu_to_le16(INTR_BUFFER_SIZE),
};

static struct usb_descriptor_header *fs_mtp_descs[] = {
	(struct usb_descriptor_header *) &mtp_interface_desc,
	(struct usb_descriptor_header *) &mtp_fullspeed_in_desc,
	(struct usb_descriptor_header *) &mtp_fullspeed_out_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	NULL,
};

static struct usb_descriptor_header *hs_mtp_descs[] = {
	(struct usb_descriptor_header *) &mtp_interface_desc,
	(struct usb_descriptor_header *) &mtp_highspeed_in_desc,
	(struct usb_descriptor_header *) &mtp_highspeed_out_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	NULL,
};

static struct usb_descriptor_header *ss_mtp_descs[] = {
	(struct usb_descriptor_header *) &mtp_interface_desc,
	(struct usb_descriptor_header *) &mtp_ss_in_desc,
	(struct usb_descriptor_header *) &mtp_ss_in_comp_desc,
	(struct usb_descriptor_header *) &mtp_ss_out_desc,
	(struct usb_descriptor_header *) &mtp_ss_out_comp_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	(struct usb_descriptor_header *) &mtp_intr_ss_comp_desc,
	NULL,
};

static struct usb_descriptor_header *fs_ptp_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &mtp_fullspeed_in_desc,
	(struct usb_descriptor_header *) &mtp_fullspeed_out_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	NULL,
};

static struct usb_descriptor_header *hs_ptp_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &mtp_highspeed_in_desc,
	(struct usb_descriptor_header *) &mtp_highspeed_out_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	NULL,
};

static struct usb_descriptor_header *ss_ptp_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &mtp_ss_in_desc,
	(struct usb_descriptor_header *) &mtp_ss_in_comp_desc,
	(struct usb_descriptor_header *) &mtp_ss_out_desc,
	(struct usb_descriptor_header *) &mtp_ss_out_comp_desc,
	(struct usb_descriptor_header *) &mtp_intr_desc,
	(struct usb_descriptor_header *) &mtp_intr_ss_comp_desc,
	NULL,
};

static struct usb_string mtp_string_defs[] = {
	/* Naming interface "MTP" so libmtp will recognize us */
	[INTERFACE_STRING_INDEX].s	= "MTP",
	{  },	/* end of list */
};

static struct usb_gadget_strings mtp_string_table = {
	.language		= 0x0409,	/* en-US */
	.strings		= mtp_string_defs,
};

static struct usb_gadget_strings *mtp_strings[] = {
	&mtp_string_table,
	NULL,
};

/* Microsoft MTP OS String */
static u8 mtp_os_string[] = {
	18, /* sizeof(mtp_os_string) */
	USB_DT_STRING,
	/* Signature field: "MSFT100" */
	'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0,
	/* vendor code */
	1,
	/* padding */
	0
};

/* Microsoft Extended Configuration Descriptor Header Section */
struct mtp_ext_config_desc_header {
	__le32	dwLength;
	__u16	bcdVersion;
	__le16	wIndex;
	__u8	bCount;
	__u8	reserved[7];
};

/* Microsoft Extended Configuration Descriptor Function Section */
struct mtp_ext_config_desc_function {
	__u8	bFirstInterfaceNumber;
	__u8	bInterfaceCount;
	__u8	compatibleID[8];
	__u8	subCompatibleID[8];
	__u8	reserved[6];
};

/* MTP Extended Configuration Descriptor */
struct ext_mtp_desc {
	struct mtp_ext_config_desc_header	header;
	struct mtp_ext_config_desc_function    function;
};

struct ext_mtp_desc  mtp_ext_config_desc = {
	.header = {
		.dwLength = __constant_cpu_to_le32(sizeof(mtp_ext_config_desc)),
		.bcdVersion = __constant_cpu_to_le16(0x0100),
		.wIndex = __constant_cpu_to_le16(4),
		.bCount = 1,
	},
	.function = {
		.bFirstInterfaceNumber = 0,
		.bInterfaceCount = 1,
		.compatibleID = { 'M', 'T', 'P' },
	},
};

static struct ext_mtp_desc ptp_ext_config_desc = {
	.header = {
		.dwLength = cpu_to_le32(sizeof(mtp_ext_config_desc)),
		.bcdVersion = cpu_to_le16(0x0100),
		.wIndex = cpu_to_le16(4),
		.bCount = cpu_to_le16(1),
	},
	.function = {
		.bFirstInterfaceNumber = 0,
		.bInterfaceCount = 1,
		.compatibleID = { 'P', 'T', 'P' },
	},
};

struct mtp_device_status {
	__le16	wLength;
	__le16	wCode;
};

struct mtp_data_header {
	/* length of packet, including this header */
	__le32	length;
	/* container type (2 for data packet) */
	__le16	type;
	/* MTP command code */
	__le16	command;
	/* MTP transaction ID */
	__le32	transaction_id;
};

struct mtp_instance {
	struct usb_function_instance func_inst;
	const char *name;
	char mtp_ext_compat_id[16];
	struct usb_os_desc mtp_os_desc;
	struct config_group *os_group;
};

static inline struct mtp_dev *func_to_mtp(struct usb_function *f)
{
	return container_of(f, struct mtp_dev, function);
}

/* The factory ABI exposes one shared /dev/mtp_usb transport. */
static DEFINE_MUTEX(mtp_instances);
static unsigned int mtp_users;
static struct mtp_dev transport = {
	.lock = __SPIN_LOCK_UNLOCKED(transport.lock),
	.io = __RWSEM_INITIALIZER(transport.io),
	.wait = __WAIT_QUEUE_HEAD_INITIALIZER(transport.wait),
};

#define MTP_HISTORY 100
#define MTP_TX_REQ_MAX 8

static unsigned int mtp_tx_reqs = MTP_TX_REQ_MAX;
module_param(mtp_tx_reqs, uint, 0644);
MODULE_PARM_DESC(mtp_tx_reqs, "Maximum queued file sends (clamped to 1..8)");

struct mtp_samples {
	struct {
		u32 bytes;
		u64 us;
	} entry[MTP_HISTORY];
	unsigned int next, count;
};

static struct mtp_samples mtp_stats[2];
static struct dentry *mtp_debug_dir;

static void mtp_record(bool write, unsigned int bytes, u64 start)
{
	struct mtp_samples *s = &mtp_stats[write];
	u64 elapsed = div_u64(ktime_get_ns() - start, NSEC_PER_USEC);
	unsigned long flags;

	spin_lock_irqsave(&transport.lock, flags);
	s->entry[s->next].bytes = bytes;
	s->entry[s->next].us = elapsed;
	s->next = (s->next + 1) % MTP_HISTORY;
	if (s->count < MTP_HISTORY)
		s->count++;
	spin_unlock_irqrestore(&transport.lock, flags);
}

static int mtp_stats_show(struct seq_file *seq, void *unused)
{
	struct mtp_samples *copy;
	unsigned long flags;
	int dir, i;

	copy = kmalloc(sizeof(mtp_stats), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	spin_lock_irqsave(&transport.lock, flags);
	memcpy(copy, mtp_stats, sizeof(mtp_stats));
	spin_unlock_irqrestore(&transport.lock, flags);
	for (dir = 1; dir >= 0; dir--) {
		struct mtp_samples *s = &copy[dir];
		const char *op = dir ? "write" : "read";
		u64 total = 0, low = U64_MAX, high = 0;
		unsigned int full = 0;

		seq_printf(seq, "MTP %s Stats:\n", dir ? "Write" : "Read");
		for (i = 0; i < s->count; i++) {
			unsigned int idx = (s->next + MTP_HISTORY - s->count + i) % MTP_HISTORY;
			u64 us = s->entry[idx].us;
			u32 bytes = s->entry[idx].bytes;

			seq_printf(seq, "vfs %s: bytes:%u\t\t time:%llu\n", op, bytes, us);
			if (bytes == MTP_BULK_BUFFER_SIZE) {
				total += us;
				low = min(low, us);
				high = max(high, us);
				full++;
			}
		}
		seq_printf(seq, "vfs_%s(time in usec) min:%llu\t max:%llu\t avg:%llu\n",
			   op, full ? low : 0, high, full ? div_u64(total, full) : 0);
	}
	kfree(copy);
	return 0;
}

static ssize_t mtp_stats_write(struct file *fp, const char __user *data,
			       size_t count, loff_t *pos)
{
	unsigned long flags;
	int value, ret;

	ret = kstrtoint_from_user(data, count, 0, &value);
	if (ret || value)
		return ret ?: -EINVAL;
	spin_lock_irqsave(&transport.lock, flags);
	memset(mtp_stats, 0, sizeof(mtp_stats));
	spin_unlock_irqrestore(&transport.lock, flags);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(mtp_stats);

struct mtp_io {
	struct completion finished;
};

static void mtp_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct mtp_io *io = req->context;

	complete(&io->finished);
	wake_up_all(&transport.wait);
}

static int mtp_status(struct mtp_dev *dev, unsigned int generation)
{
	if (!READ_ONCE(dev->online) || generation != READ_ONCE(dev->generation))
		return -ENODEV;
	return READ_ONCE(dev->cancelled) ? -ECANCELED : 0;
}

enum mtp_pipe { MTP_IN, MTP_OUT, MTP_INTR };

/* Only hold the endpoint lifetime lock over USB I/O, never over file I/O. */
static int mtp_transfer(struct mtp_dev *dev, unsigned int gen, enum mtp_pipe pipe,
			void *buf, unsigned int len, bool last)
{
	struct mtp_io io = {};
	struct usb_request *req;
	struct usb_ep *ep;
	unsigned long flags;
	int ret;

	init_completion(&io.finished);
	if (down_read_interruptible(&dev->io))
		return -EINTR;
	ret = mtp_status(dev, gen);
	if (ret)
		goto out;
	ep = pipe == MTP_OUT ? dev->ep_out :
		pipe == MTP_IN ? dev->ep_in : dev->ep_intr;
	req = usb_ep_alloc_request(ep, GFP_KERNEL);
	if (!req) {
		ret = -ENOMEM;
		goto out;
	}
	req->context = &io;
	req->buf = buf;
	req->length = len;
	req->complete = mtp_complete;
	req->zero = last && pipe == MTP_IN;
	spin_lock_irqsave(&dev->lock, flags);
	ret = mtp_status(dev, gen);
	if (!ret) {
		if (pipe == MTP_OUT)
			req->length = ALIGN(len, ep->maxpacket);
		ret = usb_ep_queue(ep, req, GFP_ATOMIC);
	}
	spin_unlock_irqrestore(&dev->lock, flags);
	if (!ret) {
		ret = wait_event_interruptible(dev->wait,
				completion_done(&io.finished) || mtp_status(dev, gen) ||
				(pipe == MTP_OUT && READ_ONCE(dev->rx_abort)));
		if (!ret && pipe == MTP_OUT && READ_ONCE(dev->rx_abort))
			ret = -ECANCELED;
		if (!ret)
			ret = mtp_status(dev, gen);
		if (!completion_done(&io.finished))
			usb_ep_dequeue(ep, req);
		wait_for_completion(&io.finished);
		if (!ret)
			ret = req->status ?: (int)min(req->actual, len);
	}
	usb_ep_free_request(ep, req);
out:
	up_read(&dev->io);
	return ret;
}

static int mtp_begin(struct mtp_dev *dev, unsigned int *gen)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&dev->lock, flags);
	if (!dev->online)
		ret = -ENODEV;
	else if (dev->busy)
		ret = -EBUSY;
	else {
		dev->busy = true;
		*gen = dev->generation;
	}
	spin_unlock_irqrestore(&dev->lock, flags);
	return ret;
}

static ssize_t mtp_end(struct mtp_dev *dev, ssize_t ret)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cancelled)
		ret = -ECANCELED;
	dev->cancelled = false;
	dev->busy = false;
	spin_unlock_irqrestore(&dev->lock, flags);
	return ret;
}

static ssize_t mtp_read(struct file *fp, char __user *data, size_t len, loff_t *pos)
{
	struct mtp_dev *dev = &transport;
	unsigned int gen;
	void *buf;
	int ret;

	if (!len)
		return 0;
	if (len > MTP_RX_BUFFER_INIT_SIZE)
		return -EINVAL;
	ret = wait_event_interruptible(dev->wait, READ_ONCE(dev->online) ||
				       !READ_ONCE(dev->linked));
	if (ret)
		return ret;
	ret = mtp_begin(dev, &gen);
	if (ret)
		return ret;
	buf = kmalloc(ALIGN(len, 1024), GFP_KERNEL);
	if (!buf)
		return mtp_end(dev, -ENOMEM);
	do {
		ret = mtp_transfer(dev, gen, MTP_OUT, buf, len, false);
	} while (!ret);
	if (ret > 0 && copy_to_user(data, buf, ret))
		ret = -EFAULT;
	kfree(buf);
	return mtp_end(dev, ret);
}

static ssize_t mtp_write(struct file *fp, const char __user *data, size_t len, loff_t *pos)
{
	struct mtp_dev *dev = &transport;
	unsigned int gen;
	size_t done = 0;
	void *buf;
	int ret = mtp_begin(dev, &gen);

	if (ret)
		return ret;
	buf = kmalloc(MTP_BULK_BUFFER_SIZE, GFP_KERNEL);
	if (!buf)
		return mtp_end(dev, -ENOMEM);
	do {
		size_t n = min_t(size_t, len - done, MTP_BULK_BUFFER_SIZE);

		if (copy_from_user(buf, data + done, n)) {
			ret = -EFAULT;
			break;
		}
		ret = mtp_transfer(dev, gen, MTP_IN, buf, n, done + n == len);
		if (ret < 0)
			break;
		if (ret != n) {
			ret = -EIO;
			break;
		}
		done += n;
	} while (done < len);
	kfree(buf);
	return mtp_end(dev, ret < 0 ? ret : (ssize_t)done);
}

struct mtp_chunk {
	void *buf;
	unsigned int len;
	struct mtp_io io;
	struct usb_request *req;
};

/* All buffers are filled before taking the endpoint lifetime lock. */
static int mtp_send_batch(struct mtp_dev *dev, unsigned int gen,
			  struct mtp_chunk *chunks, unsigned int count, bool last)
{
	struct usb_ep *ep;
	unsigned long flags;
	unsigned int i, queued = 0;
	int ret;

	if (down_read_interruptible(&dev->io))
		return -EINTR;
	ret = mtp_status(dev, gen);
	if (ret)
		goto out;
	ep = dev->ep_in;
	for (i = 0; i < count; i++) {
		struct mtp_chunk *c = &chunks[i];
		struct usb_request *req = usb_ep_alloc_request(ep, GFP_KERNEL);

		if (!req) {
			ret = -ENOMEM;
			break;
		}
		init_completion(&c->io.finished);
		c->req = req;
		req->buf = c->buf;
		req->length = c->len;
		req->complete = mtp_complete;
		req->context = &c->io;
		req->zero = last && i + 1 == count;
		spin_lock_irqsave(&dev->lock, flags);
		ret = mtp_status(dev, gen);
		if (!ret)
			ret = usb_ep_queue(ep, req, GFP_ATOMIC);
		spin_unlock_irqrestore(&dev->lock, flags);
		if (ret) {
			usb_ep_free_request(ep, req);
			break;
		}
		queued++;
	}

	/* Drain every accepted request even after failure or cancellation. */
	for (i = 0; i < queued; i++) {
		struct mtp_chunk *c = &chunks[i];
		struct usb_request *req = c->req;

		if (!ret)
			ret = wait_event_interruptible(dev->wait,
					completion_done(&c->io.finished) || mtp_status(dev, gen));
		if (!ret)
			ret = mtp_status(dev, gen);
		if (!completion_done(&c->io.finished))
			usb_ep_dequeue(ep, req);
		wait_for_completion(&c->io.finished);
		if (!ret)
			ret = req->status ?: (req->actual == c->len ? 0 : -EIO);
		usb_ep_free_request(ep, req);
	}
out:
	up_read(&dev->io);
	return ret;
}

static int mtp_send_range(struct mtp_dev *dev, unsigned int gen, struct file *file,
			  const struct mtp_file_range *r, void *buf, size_t prefix)
{
	struct mtp_chunk chunks[MTP_TX_REQ_MAX];
	unsigned int limit = clamp_t(unsigned int, READ_ONCE(mtp_tx_reqs), 1, MTP_TX_REQ_MAX);
	unsigned int depth = 1, n;
	loff_t pos = r->offset;
	u64 left = r->length;
	int ret;

	chunks[0].buf = buf;
	while (depth < limit && left + prefix > depth * MTP_BULK_BUFFER_SIZE) {
		chunks[depth].buf = kmalloc(MTP_BULK_BUFFER_SIZE, GFP_KERNEL | __GFP_NOWARN);
		if (!chunks[depth].buf)
			break;
		depth++;
	}
	do {
		n = 0;
		do {
			struct mtp_chunk *c = &chunks[n++];
			unsigned int len = min_t(u64, left, MTP_BULK_BUFFER_SIZE - prefix);
			unsigned int done = 0;
			u64 start = ktime_get_ns();

			ret = mtp_status(dev, gen);
			if (ret)
				goto free_buffers;
			while (done < len) {
				ret = kernel_read(file, c->buf + prefix + done, len - done, &pos);
				if (ret <= 0) {
					ret = ret ?: -EIO;
					goto free_buffers;
				}
				done += ret;
			}
			if (len)
				mtp_record(false, len, start);
			c->len = prefix + len;
			prefix = 0;
			left -= len;
		} while (left && n < depth);
		ret = mtp_send_batch(dev, gen, chunks, n, !left);
	} while (!ret && left);
free_buffers:
	while (depth > 1)
		kfree(chunks[--depth].buf);
	return ret;
}

static void mtp_header(struct mtp_data_header *h, const struct mtp_file_range *r)
{
	h->length = cpu_to_le32(min_t(u64, (u64)r->length + sizeof(*h), U32_MAX));
	h->type = cpu_to_le16(2);
	h->command = cpu_to_le16(r->command);
	h->transaction_id = cpu_to_le32(r->transaction_id);
}

struct mtp_rx_work {
	struct work_struct work;
	struct completion ready;
	struct mtp_dev *dev;
	unsigned int gen, len;
	void *buf;
	int result;
};

/* Keep file writes in the caller's context. Only the USB wait runs here. */
static void mtp_rx_worker(struct work_struct *work)
{
	struct mtp_rx_work *rx = container_of(work, struct mtp_rx_work, work);

	rx->result = mtp_transfer(rx->dev, rx->gen, MTP_OUT, rx->buf, rx->len, false);
	complete(&rx->ready);
}

static int mtp_receive_range(struct mtp_dev *dev, unsigned int gen,
			     struct file *file, const struct mtp_file_range *r,
			     void *first)
{
	struct mtp_rx_work rx = { .dev = dev, .gen = gen };
	loff_t pos = r->offset;
	u64 left = r->length;
	bool stream = left == U32_MAX;
	void *second = NULL, *buf = first;
	bool pending = false;
	int ret = 0;

	if (left > MTP_BULK_BUFFER_SIZE)
		second = kmalloc(MTP_BULK_BUFFER_SIZE, GFP_KERNEL | __GFP_NOWARN);
	INIT_WORK_ONSTACK(&rx.work, mtp_rx_worker);
	init_completion(&rx.ready);
	while (left) {
		unsigned int len = min_t(u64, left, MTP_BULK_BUFFER_SIZE);
		unsigned int actual, done = 0;
		u64 start;

		if (pending) {
			ret = wait_for_completion_interruptible(&rx.ready);
			if (ret)
				break;
			flush_work(&rx.work);
			pending = false;
			ret = rx.result;
		} else {
			ret = mtp_transfer(dev, gen, MTP_OUT, buf, len, false);
		}
		if (ret < 0)
			break;
		if (ret > len) {
			ret = -EOVERFLOW;
			break;
		}
		actual = ret;
		if (!stream)
			left -= actual;
		/* A short packet terminates this transfer. Never read past it. */
		if (second && actual == len && left) {
			rx.buf = buf == first ? second : first;
			rx.len = min_t(u64, left, MTP_BULK_BUFFER_SIZE);
			reinit_completion(&rx.ready);
			pending = queue_work(system_unbound_wq, &rx.work);
		}
		start = ktime_get_ns();
		while (done < actual) {
			ret = mtp_status(dev, gen);
			if (ret)
				goto out;
			ret = kernel_write(file, buf + done, actual - done, &pos);
			if (ret <= 0) {
				ret = ret ?: -EIO;
				goto out;
			}
			done += ret;
		}
		if (actual)
			mtp_record(true, actual, start);
		ret = 0;
		if (actual < len)
			break;
		if (pending)
			buf = rx.buf;
	}
out:
	if (pending) {
		WRITE_ONCE(dev->rx_abort, true);
		wake_up_all(&dev->wait);
		cancel_work_sync(&rx.work);
		WRITE_ONCE(dev->rx_abort, false);
	}
	destroy_work_on_stack(&rx.work);
	kfree(second);
	return ret;
}

static int mtp_range(struct mtp_dev *dev, unsigned int gen, struct file *file,
		     unsigned int cmd, const struct mtp_file_range *r, void *buf)
{
	size_t prefix = cmd == MTP_SEND_FILE_WITH_HEADER ? sizeof(struct mtp_data_header) : 0;

	if (cmd == MTP_RECEIVE_FILE)
		return mtp_receive_range(dev, gen, file, r, buf);
	if (prefix)
		mtp_header(buf, r);
	return mtp_send_range(dev, gen, file, r, buf, prefix);
}

#if defined(CONFIG_COMPAT) && defined(CONFIG_ARM64)
/* AArch32 EABI and AArch64 align both 64-bit range members to 8 bytes. */
static_assert(COMPAT_MTP_SEND_FILE == MTP_SEND_FILE);
static_assert(COMPAT_MTP_RECEIVE_FILE == MTP_RECEIVE_FILE);
static_assert(COMPAT_MTP_SEND_FILE_WITH_HEADER == MTP_SEND_FILE_WITH_HEADER);
static_assert(offsetof(struct mtp_file_range, offset) == 8);
static_assert(sizeof(struct mtp_data_header) == 12);
#endif

static long mtp_ioctl(struct file *fp, unsigned int cmd, unsigned long arg)
{
	struct mtp_dev *dev = &transport;
	void __user *ptr = (void __user *)arg;
	struct mtp_file_range range;
	struct mtp_event event;
	struct file *file;
	unsigned int gen;
	void *buf;
	int ret;

	switch (cmd) {
#ifdef CONFIG_COMPAT
	case COMPAT_MTP_SEND_EVENT: {
		struct __compat_mtp_event e;

		if (copy_from_user(&e, ptr, sizeof(e)))
			return -EFAULT;
		event.length = e.length;
		event.data = compat_ptr(e.data);
		goto send_event;
	}
#endif
	case MTP_SEND_EVENT:
		if (copy_from_user(&event, ptr, sizeof(event)))
			return -EFAULT;
#ifdef CONFIG_COMPAT
send_event:
#endif
		if (!event.length || event.length > INTR_BUFFER_SIZE)
			return -EINVAL;
		gen = READ_ONCE(dev->generation);
		buf = memdup_user(event.data, event.length);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
		ret = mtp_transfer(dev, gen, MTP_INTR, buf, event.length, false);
		kfree(buf);
		return ret < 0 ? ret : 0;
	case MTP_SEND_FILE:
	case MTP_RECEIVE_FILE:
	case MTP_SEND_FILE_WITH_HEADER:
		break;
	default:
		return -ENOTTY;
	}

	if (copy_from_user(&range, ptr, sizeof(range)))
		return -EFAULT;
	if (range.offset < 0 || range.length < 0 ||
	    range.length > S64_MAX - range.offset)
		return -EINVAL;
	file = fget(range.fd);
	if (!file)
		return -EBADF;
	if (!S_ISREG(file_inode(file)->i_mode)) {
		ret = -EINVAL;
		goto put;
	}
	ret = mtp_begin(dev, &gen);
	if (ret)
		goto put;
	buf = kmalloc(MTP_BULK_BUFFER_SIZE, GFP_KERNEL);
	ret = buf ? mtp_range(dev, gen, file, cmd, &range, buf) : -ENOMEM;
	kfree(buf);
	ret = mtp_end(dev, ret);
put:
	fput(file);
	return ret;
}

static int mtp_open(struct inode *inode, struct file *fp)
{
	if (atomic_cmpxchg(&transport.opened, 0, 1))
		return -EBUSY;
	return nonseekable_open(inode, fp);
}

static int mtp_release(struct inode *inode, struct file *fp)
{
	atomic_set(&transport.opened, 0);
	return 0;
}

static const struct file_operations mtp_fops = {
	.owner = THIS_MODULE,
	.open = mtp_open,
	.release = mtp_release,
	.read = mtp_read,
	.write = mtp_write,
	.unlocked_ioctl = mtp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static struct miscdevice mtp_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = mtp_shortname,
	.fops = &mtp_fops,
};

static int mtp_create_bulk_endpoints(struct mtp_dev *dev, struct usb_gadget *g,
		struct usb_endpoint_descriptor *in, struct usb_endpoint_descriptor *out,
		struct usb_endpoint_descriptor *intr)
{
	struct usb_ep *ep_in, *ep_out, *ep_intr;

	ep_in = usb_ep_autoconfig(g, in);
	if (!ep_in)
		return -ENODEV;
	ep_out = usb_ep_autoconfig(g, out);
	if (!ep_out)
		goto release_in;
	ep_intr = usb_ep_autoconfig(g, intr);
	if (!ep_intr)
		goto release_out;

	dev->ep_in = ep_in;
	dev->ep_out = ep_out;
	dev->ep_intr = ep_intr;
	return 0;

release_out:
	usb_ep_autoconfig_release(ep_out);
release_in:
	usb_ep_autoconfig_release(ep_in);
	return -ENODEV;
}

static int mtp_ctrlrequest(struct usb_composite_dev *cdev,
				const struct usb_ctrlrequest *ctrl)
{
	struct mtp_dev *dev = &transport;
	int	value = -EOPNOTSUPP;
	u16	w_index = le16_to_cpu(ctrl->wIndex);
	u16	w_value = le16_to_cpu(ctrl->wValue);
	u16	w_length = le16_to_cpu(ctrl->wLength);
	unsigned long	flags;

	VDBG(cdev, "mtp_ctrlrequest "
			"%02x.%02x v%04x i%04x l%u\n",
			ctrl->bRequestType, ctrl->bRequest,
			w_value, w_index, w_length);

	/* Handle MTP OS string */
	if (ctrl->bRequestType ==
			(USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE)
			&& ctrl->bRequest == USB_REQ_GET_DESCRIPTOR
			&& (w_value >> 8) == USB_DT_STRING
			&& (w_value & 0xFF) == MTP_OS_STRING_ID) {
		value = (w_length < sizeof(mtp_os_string)
				? w_length : sizeof(mtp_os_string));
		memcpy(cdev->req->buf, mtp_os_string, value);
	} else if ((ctrl->bRequestType & USB_TYPE_MASK) == USB_TYPE_VENDOR) {
		/* Handle MTP OS descriptor */
		DBG(cdev, "vendor request: %d index: %d value: %d length: %d\n",
			ctrl->bRequest, w_index, w_value, w_length);

		if (ctrl->bRequest == 1
				&& (ctrl->bRequestType & USB_DIR_IN)
				&& (w_index == 4 || w_index == 5)) {
			if (!dev->is_ptp) {
				value = (w_length <
						sizeof(mtp_ext_config_desc) ?
						w_length :
						sizeof(mtp_ext_config_desc));
				memcpy(cdev->req->buf, &mtp_ext_config_desc,
									value);
			} else {
				value = (w_length <
						sizeof(ptp_ext_config_desc) ?
						w_length :
						sizeof(ptp_ext_config_desc));
				memcpy(cdev->req->buf, &ptp_ext_config_desc,
									value);
			}
		}
	} else if ((ctrl->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS) {
		DBG(cdev, "class request: %d index: %d value: %d length: %d\n",
			ctrl->bRequest, w_index, w_value, w_length);

		if (ctrl->bRequest == MTP_REQ_CANCEL && w_index == mtp_interface_desc.bInterfaceNumber
				&& w_value == 0) {
			if (w_length != 6 || (ctrl->bRequestType & USB_DIR_IN))
				return -EINVAL;
			DBG(cdev, "MTP_REQ_CANCEL\n");

			spin_lock_irqsave(&dev->lock, flags);
			if (dev->busy) {
				dev->cancelled = true;
				wake_up_all(&dev->wait);
			}
			spin_unlock_irqrestore(&dev->lock, flags);

			/* We need to queue a request to read the remaining
			 *  bytes, but we don't actually need to look at
			 * the contents.
			 */
			value = w_length;
		} else if (ctrl->bRequest == MTP_REQ_GET_DEVICE_STATUS
				&& (ctrl->bRequestType & USB_DIR_IN) && !w_value
				&& w_index == mtp_interface_desc.bInterfaceNumber) {
			struct mtp_device_status *status = cdev->req->buf;
			status->wLength =
				__constant_cpu_to_le16(sizeof(*status));

			DBG(cdev, "MTP_REQ_GET_DEVICE_STATUS\n");
			spin_lock_irqsave(&dev->lock, flags);
			/* device status is "busy" until we report
			 * the cancelation to userspace
			 */
			if (dev->cancelled)
				status->wCode =
					__cpu_to_le16(MTP_RESPONSE_DEVICE_BUSY);
			else
				status->wCode =
					__cpu_to_le16(MTP_RESPONSE_OK);
			spin_unlock_irqrestore(&dev->lock, flags);
			value = min_t(u16, w_length, sizeof(*status));
		}
	}

	/* respond with data transfer or status phase? */
	if (value >= 0) {
		int rc;
		cdev->req->zero = value < w_length;
		cdev->req->length = value;
		rc = usb_ep_queue(cdev->gadget->ep0, cdev->req, GFP_ATOMIC);
		if (rc < 0)
			return rc;
	}
	return value;
}

static int
mtp_function_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct mtp_dev	*dev = func_to_mtp(f);
	struct mtp_instance *fi_mtp;
	int id, ret, string_id;

	DBG(cdev, "mtp_function_bind dev: %pK\n", dev);

	id = usb_interface_id(c, f);
	if (id < 0)
		return id;

	string_id = mtp_string_defs[INTERFACE_STRING_INDEX].id;
	if (!string_id) {
		string_id = usb_string_id(cdev);
		if (string_id < 0)
			return string_id;
	}

	fi_mtp = container_of(f->fi, struct mtp_instance, func_inst);

	if (cdev->use_os_string) {
		f->os_desc_table = kzalloc(sizeof(*f->os_desc_table),
					GFP_KERNEL);
		if (!f->os_desc_table)
			return -ENOMEM;
		f->os_desc_n = 1;
		f->os_desc_table[0].if_id = id;
		f->os_desc_table[0].os_desc = &fi_mtp->mtp_os_desc;
	}

	/* allocate endpoints */
	ret = mtp_create_bulk_endpoints(dev, cdev->gadget, &mtp_fullspeed_in_desc,
					&mtp_fullspeed_out_desc, &mtp_intr_desc);
	if (ret) {
		kfree(f->os_desc_table);
		f->os_desc_table = NULL;
		f->os_desc_n = 0;
		return ret;
	}

	/* A failed function bind does not get an unbind callback. */
	dev->cdev = cdev;
	mtp_string_defs[INTERFACE_STRING_INDEX].id = string_id;
	mtp_interface_desc.iInterface = string_id;
	ptp_interface_desc.iInterface = string_id;
	mtp_interface_desc.bInterfaceNumber = id;
	ptp_interface_desc.bInterfaceNumber = id;
	mtp_ext_config_desc.function.bFirstInterfaceNumber = id;
	ptp_ext_config_desc.function.bFirstInterfaceNumber = id;

	/* support high speed hardware */
	if (gadget_is_dualspeed(c->cdev->gadget)) {
		mtp_highspeed_in_desc.bEndpointAddress =
			mtp_fullspeed_in_desc.bEndpointAddress;
		mtp_highspeed_out_desc.bEndpointAddress =
			mtp_fullspeed_out_desc.bEndpointAddress;
	}
	/* support super speed hardware */
	if (gadget_is_superspeed(c->cdev->gadget)) {
		unsigned max_burst;

		/* Calculate bMaxBurst, we know packet size is 1024 */
		max_burst = min_t(unsigned, MTP_BULK_BUFFER_SIZE / 1024, 15);
		mtp_ss_in_desc.bEndpointAddress =
			mtp_fullspeed_in_desc.bEndpointAddress;
		mtp_ss_in_comp_desc.bMaxBurst = max_burst;
		mtp_ss_out_desc.bEndpointAddress =
			mtp_fullspeed_out_desc.bEndpointAddress;
		mtp_ss_out_comp_desc.bMaxBurst = max_burst;
	}

	return 0;
}

static void mtp_function_disable(struct usb_function *f)
{
	struct mtp_dev *dev = func_to_mtp(f);
	unsigned long flags;
	bool active;

	spin_lock_irqsave(&dev->lock, flags);
	active = dev->online;
	dev->online = false;
	dev->generation++;
	spin_unlock_irqrestore(&dev->lock, flags);
	if (active) {
		usb_ep_disable(dev->ep_intr);
		usb_ep_disable(dev->ep_out);
		usb_ep_disable(dev->ep_in);
	}
	wake_up_all(&dev->wait);
}

static void mtp_function_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct mtp_dev *dev = func_to_mtp(f);

	mtp_function_disable(f);
	down_write(&dev->io);
	dev->ep_in = NULL;
	dev->ep_out = NULL;
	dev->ep_intr = NULL;
	dev->cdev = NULL;
	mtp_string_defs[INTERFACE_STRING_INDEX].id = 0;
	kfree(f->os_desc_table);
	f->os_desc_table = NULL;
	f->os_desc_n = 0;
	up_write(&dev->io);
}

static int mtp_function_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct mtp_dev *dev = func_to_mtp(f);
	struct usb_ep *eps[] = { dev->ep_in, dev->ep_out, dev->ep_intr };
	unsigned long flags;
	int i, ret;

	if (alt || intf != mtp_interface_desc.bInterfaceNumber)
		return -EINVAL;
	if (dev->online)
		mtp_function_disable(f);
	for (i = 0; i < ARRAY_SIZE(eps); i++) {
		ret = config_ep_by_speed(dev->cdev->gadget, f, eps[i]);
		if (!ret)
			ret = usb_ep_enable(eps[i]);
		if (ret) {
			while (i)
				usb_ep_disable(eps[--i]);
			return ret;
		}
	}
	spin_lock_irqsave(&dev->lock, flags);
	dev->online = true;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up_all(&dev->wait);
	return 0;
}

static struct mtp_instance *to_mtp_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct mtp_instance,
		func_inst.group);
}

static void mtp_attr_release(struct config_item *item)
{
	struct mtp_instance *fi_mtp = to_mtp_instance(item);
	usb_put_function_instance(&fi_mtp->func_inst);
}

static struct configfs_item_operations mtp_item_ops = {
	.release        = mtp_attr_release,
};

static struct config_item_type mtp_func_type = {
	.ct_item_ops    = &mtp_item_ops,
	.ct_owner       = THIS_MODULE,
};


static struct mtp_instance *to_fi_mtp(struct usb_function_instance *fi)
{
	return container_of(fi, struct mtp_instance, func_inst);
}

static int mtp_set_inst_name(struct usb_function_instance *fi, const char *name)
{
	struct mtp_instance *fi_mtp;
	char *ptr;
	int name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrndup(name, name_len, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	fi_mtp = to_fi_mtp(fi);
	fi_mtp->name = ptr;

	return 0;
}

static void mtp_free_inst(struct usb_function_instance *fi)
{
	struct mtp_instance *inst = to_fi_mtp(fi);

	mutex_lock(&mtp_instances);
	if (!--mtp_users) {
		debugfs_remove_recursive(mtp_debug_dir);
		mtp_debug_dir = NULL;
		misc_deregister(&mtp_device);
	}
	mutex_unlock(&mtp_instances);
	kfree(inst->os_group);
	kfree(inst->name);
	kfree(inst);
}

struct usb_function_instance *alloc_inst_mtp_ptp(bool mtp_config)
{
	struct mtp_instance *inst;
	struct usb_os_desc *descs[1];
	char *names[] = { "MTP" };
	int ret = 0;

	inst = kzalloc(sizeof(*inst), GFP_KERNEL);
	if (!inst)
		return ERR_PTR(-ENOMEM);
	inst->func_inst.set_inst_name = mtp_set_inst_name;
	inst->func_inst.free_func_inst = mtp_free_inst;
	inst->mtp_os_desc.ext_compat_id = inst->mtp_ext_compat_id;
	INIT_LIST_HEAD(&inst->mtp_os_desc.ext_prop);
	descs[0] = &inst->mtp_os_desc;
	config_group_init_type_name(&inst->func_inst.group, "", &mtp_func_type);
	inst->os_group = usb_os_desc_prepare_interf_dir(&inst->func_inst.group,
						       1, descs, names, THIS_MODULE);
	if (IS_ERR(inst->os_group)) {
		ret = PTR_ERR(inst->os_group);
		kfree(inst);
		return ERR_PTR(ret);
	}
	mutex_lock(&mtp_instances);
	if (!mtp_users)
		ret = atomic_read(&transport.opened) ? -EBUSY : misc_register(&mtp_device);
	if (!ret && !mtp_users++) {
		mtp_debug_dir = debugfs_create_dir("usb_mtp", NULL);
		debugfs_create_file("status", 0644, mtp_debug_dir, NULL, &mtp_stats_fops);
	}
	mutex_unlock(&mtp_instances);
	if (ret) {
		kfree(inst->os_group);
		kfree(inst);
		return ERR_PTR(ret);
	}
	return &inst->func_inst;
}
EXPORT_SYMBOL_GPL(alloc_inst_mtp_ptp);

static struct usb_function_instance *mtp_alloc_inst(void)
{
		return alloc_inst_mtp_ptp(true);
}

static int mtp_ctrlreq_configfs(struct usb_function *f,
				const struct usb_ctrlrequest *ctrl)
{
	return mtp_ctrlrequest(f->config->cdev, ctrl);
}

static void mtp_free(struct usb_function *f)
{
	mutex_lock(&mtp_instances);
	transport.linked = false;
	wake_up_all(&transport.wait);
	mutex_unlock(&mtp_instances);
}

struct usb_function *function_alloc_mtp_ptp(struct usb_function_instance *fi,
					   bool mtp_config)
{
	struct mtp_dev *dev = &transport;

	mutex_lock(&mtp_instances);
	if (dev->linked) {
		mutex_unlock(&mtp_instances);
		return ERR_PTR(-EBUSY);
	}
	dev->linked = true;
	memset(&dev->function, 0, sizeof(dev->function));
	mutex_unlock(&mtp_instances);
	dev->function.name = mtp_config ? DRIVER_NAME : "ptp";
	dev->function.strings = mtp_strings;
	if (mtp_config) {
		dev->function.fs_descriptors = fs_mtp_descs;
		dev->function.hs_descriptors = hs_mtp_descs;
		dev->function.ss_descriptors = ss_mtp_descs;
	} else {
		dev->function.fs_descriptors = fs_ptp_descs;
		dev->function.hs_descriptors = hs_ptp_descs;
		dev->function.ss_descriptors = ss_ptp_descs;
	}
	dev->function.bind = mtp_function_bind;
	dev->function.unbind = mtp_function_unbind;
	dev->function.set_alt = mtp_function_set_alt;
	dev->function.disable = mtp_function_disable;
	dev->function.setup = mtp_ctrlreq_configfs;
	dev->function.free_func = mtp_free;
	dev->is_ptp = !mtp_config;

	return &dev->function;
}
EXPORT_SYMBOL_GPL(function_alloc_mtp_ptp);

static struct usb_function *mtp_alloc(struct usb_function_instance *fi)
{
	return function_alloc_mtp_ptp(fi, true);
}

DECLARE_USB_FUNCTION_INIT(mtp, mtp_alloc_inst, mtp_alloc);
MODULE_LICENSE("GPL");
