/* drivers/usb/gadget/f_diag.c
 * Diag Function Device - Route ARM9 and ARM11 DIAG messages
 * between HOST and DEVICE.
 * Copyright (C) 2007 Google, Inc.
 * Copyright (c) 2008-2017, The Linux Foundation. All rights reserved.
 * Author: Brian Swetland <swetland@google.com>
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
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/usb/usbdiag.h>
#include <linux/usb/composite.h>
#define MAX_INST_NAME_LEN	40

/* for configfs support */
struct diag_opts {
	struct usb_function_instance func_inst;
	char *name;
};

static inline struct diag_opts *to_diag_opts(struct config_item *item)
{
	return container_of(to_config_group(item), struct diag_opts,
			    func_inst.group);
}
static struct usb_interface_descriptor intf_desc = {
	.bLength            =	sizeof intf_desc,
	.bDescriptorType    =	USB_DT_INTERFACE,
	.bNumEndpoints      =	2,
	.bInterfaceClass    =	0xFF,
	.bInterfaceSubClass =	0xFF,
	.bInterfaceProtocol =	0x30,
};

static struct usb_endpoint_descriptor hs_bulk_in_desc = {
	.bLength 			=	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType 	=	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes 		=	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize 	=	__constant_cpu_to_le16(512),
	.bInterval 			=	0,
};
static struct usb_endpoint_descriptor fs_bulk_in_desc = {
	.bLength          =	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes     =	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(64),
	.bInterval        =	0,
};

static struct usb_endpoint_descriptor hs_bulk_out_desc = {
	.bLength          =	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_OUT,
	.bmAttributes     =	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(512),
	.bInterval        =	0,
};

static struct usb_endpoint_descriptor fs_bulk_out_desc = {
	.bLength          =	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_OUT,
	.bmAttributes     =	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(64),
	.bInterval        =	0,
};

static struct usb_endpoint_descriptor ss_bulk_in_desc = {
	.bLength          =	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes     =	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor ss_bulk_in_comp_desc = {
	.bLength =		sizeof ss_bulk_in_comp_desc,
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	/* .bMaxBurst =		0, */
	/* .bmAttributes =	0, */
};

static struct usb_endpoint_descriptor ss_bulk_out_desc = {
	.bLength          =	USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_OUT,
	.bmAttributes     =	USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor ss_bulk_out_comp_desc = {
	.bLength =		sizeof ss_bulk_out_comp_desc,
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	/* .bMaxBurst =		0, */
	/* .bmAttributes =	0, */
};

static struct usb_descriptor_header *fs_diag_desc[] = {
	(struct usb_descriptor_header *) &intf_desc,
	(struct usb_descriptor_header *) &fs_bulk_in_desc,
	(struct usb_descriptor_header *) &fs_bulk_out_desc,
	NULL,
	};
static struct usb_descriptor_header *hs_diag_desc[] = {
	(struct usb_descriptor_header *) &intf_desc,
	(struct usb_descriptor_header *) &hs_bulk_in_desc,
	(struct usb_descriptor_header *) &hs_bulk_out_desc,
	NULL,
};

static struct usb_descriptor_header *ss_diag_desc[] = {
	(struct usb_descriptor_header *) &intf_desc,
	(struct usb_descriptor_header *) &ss_bulk_in_desc,
	(struct usb_descriptor_header *) &ss_bulk_in_comp_desc,
	(struct usb_descriptor_header *) &ss_bulk_out_desc,
	(struct usb_descriptor_header *) &ss_bulk_out_comp_desc,
	NULL,
};


static void diag_opts_release(struct config_item *item)
{
	struct diag_opts *opts = to_diag_opts(item);

	usb_put_function_instance(&opts->func_inst);
}

static struct configfs_item_operations diag_item_ops = {
	.release	= diag_opts_release,
};

static struct config_item_type diag_func_type = {
	.ct_item_ops	= &diag_item_ops,
	.ct_owner	= THIS_MODULE,
};

static int diag_set_inst_name(struct usb_function_instance *fi,
	const char *name)
{
	struct diag_opts *opts = container_of(fi, struct diag_opts, func_inst);
	char *ptr;
	int name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrndup(name, name_len, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	opts->name = ptr;

	return 0;
}

static void diag_free_inst(struct usb_function_instance *f)
{
	struct diag_opts *opts;

	opts = container_of(f, struct diag_opts, func_inst);
	kfree(opts->name);
	kfree(opts);
}

static struct usb_function_instance *diag_alloc_inst(void)
{
	struct diag_opts *opts;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);

	opts->func_inst.set_inst_name = diag_set_inst_name;
	opts->func_inst.free_func_inst = diag_free_inst;
	config_group_init_type_name(&opts->func_inst.group, "",
				    &diag_func_type);

	return &opts->func_inst;
}

/* USB requests own their buffers. An unplug or a client close can race a
 * completion, so callbacks only borrow the client while inside RCU.
 */
static DEFINE_SPINLOCK(diag_lock);
static LIST_HEAD(channels);

struct diag_port {
	struct usb_function func;
	struct usb_ep *in, *out;
	struct usb_diag_ch *client;
	struct list_head pool[2];
	unsigned int interface;
	bool active;
};

static struct usb_diag_ch *find_client(const char *name)
{
	struct usb_diag_ch *ch;

	list_for_each_entry(ch, &channels, list)
		if (!strcmp(name, ch->name))
			return ch;
	return NULL;
}

struct usb_diag_ch *usb_diag_open(const char *name, void *priv,
		void (*notify)(void *, unsigned, struct diag_request *))
{
	struct usb_diag_ch *ch;
	unsigned long flags;

	if (!name || !*name || !notify || strlen(name) >= MAX_INST_NAME_LEN)
		return ERR_PTR(-EINVAL);
	ch = kzalloc(sizeof(*ch) + strlen(name) + 1, GFP_KERNEL);
	if (!ch)
		return ERR_PTR(-ENOMEM);
	ch->name = strcpy((char *)(ch + 1), name);
	ch->notify = notify;
	ch->priv = priv;
	spin_lock_irqsave(&diag_lock, flags);
	if (find_client(name)) {
		spin_unlock_irqrestore(&diag_lock, flags);
		kfree(ch);
		return ERR_PTR(-EBUSY);
	}
	list_add_tail(&ch->list, &channels);
	spin_unlock_irqrestore(&diag_lock, flags);
	return ch;
}
EXPORT_SYMBOL(usb_diag_open);

/* Process context only. The client stops submitting before close. */
void usb_diag_close(struct usb_diag_ch *ch)
{
	struct diag_port *port;
	unsigned long flags;

	if (IS_ERR_OR_NULL(ch))
		return;
	spin_lock_irqsave(&diag_lock, flags);
	list_del(&ch->list);
	port = ch->priv_usb;
	if (port)
		port->client = NULL;
	spin_unlock_irqrestore(&diag_lock, flags);
	synchronize_rcu();
	kfree(ch);
}
EXPORT_SYMBOL(usb_diag_close);

int usb_diag_request_size(struct usb_diag_ch *ch)
{
	return 16 * 1024 * 1024;
}
EXPORT_SYMBOL(usb_diag_request_size);

static void free_pool(struct usb_ep *ep, struct list_head *pool)
{
	struct usb_request *req, *tmp;

	list_for_each_entry_safe(req, tmp, pool, list) {
		list_del(&req->list);
		usb_ep_free_request(ep, req);
	}
}

static void diag_done(struct usb_ep *ep, struct usb_request *req)
{
	struct diag_port *port = ep->driver_data;
	struct diag_request *d = req->context;
	struct usb_diag_ch *ch;
	bool tx = ep == port->in;
	unsigned long flags;
	void *buf = req->buf;
	int actual = req->actual, status = req->status;

	req->buf = NULL;
	rcu_read_lock();
	spin_lock_irqsave(&diag_lock, flags);
	ch = port->client;
	list_add_tail(&req->list, &port->pool[tx]);
	spin_unlock_irqrestore(&diag_lock, flags);
	if (ch) {
		d->status = status;
		d->actual = actual;
		if (!tx && !status && actual)
			memcpy(d->buf, buf, min(actual, d->length));
		ch->notify(ch->priv, tx ? USB_DIAG_WRITE_DONE : USB_DIAG_READ_DONE, d);
	}
	rcu_read_unlock();
	kfree(buf);
}

int usb_diag_alloc_req(struct usb_diag_ch *ch, int n_write, int n_read)
{
	int count[2] = { n_read, n_write };
	struct diag_port *port;
	unsigned long flags;
	LIST_HEAD(rx);
	LIST_HEAD(tx);
	int i, ret = 0;

	if (!ch || n_write < 0 || n_read < 0)
		return -EINVAL;
	spin_lock_irqsave(&diag_lock, flags);
	port = ch->priv_usb;
	if (!port || !port->active) {
		ret = -ENODEV;
		goto out;
	}
	for (i = 0; i < 2; i++) {
		while (count[i]--) {
			struct usb_request *req;

			req = usb_ep_alloc_request(i ? port->in : port->out, GFP_ATOMIC);
			if (!req) {
				free_pool(port->in, &tx);
				free_pool(port->out, &rx);
				ret = -ENOMEM;
				goto out;
			}
			req->complete = diag_done;
			list_add_tail(&req->list, i ? &tx : &rx);
		}
	}
	list_splice_tail(&rx, &port->pool[0]);
	list_splice_tail(&tx, &port->pool[1]);
out:
	spin_unlock_irqrestore(&diag_lock, flags);
	return ret;
}
EXPORT_SYMBOL(usb_diag_alloc_req);

static int diag_submit(struct usb_diag_ch *ch, struct diag_request *d, bool tx)
{
	struct diag_port *port;
	struct usb_request *req;
	struct usb_ep *ep;
	unsigned long flags;
	void *buf;
	int ret;

	if (!ch || !d || !d->buf || d->length <= 0 ||
	    d->length > usb_diag_request_size(ch))
		return -EINVAL;
	buf = tx ? kmemdup(d->buf, d->length, GFP_ATOMIC) :
		   kmalloc(d->length, GFP_ATOMIC);
	if (!buf)
		return -ENOMEM;
	spin_lock_irqsave(&diag_lock, flags);
	port = ch->priv_usb;
	if (!port || !port->active) {
		ret = -EIO;
		goto out;
	}
	if (list_empty(&port->pool[tx])) {
		ret = -EAGAIN;
		goto out;
	}
	ep = tx ? port->in : port->out;
	req = list_first_entry(&port->pool[tx], struct usb_request, list);
	list_del_init(&req->list);
	req->buf = buf;
	req->context = d;
	req->length = d->length;
	req->zero = tx && !(d->length % ep->maxpacket);
	ret = usb_ep_queue(ep, req, GFP_ATOMIC);
	if (ret) {
		req->buf = NULL;
		list_add_tail(&req->list, &port->pool[tx]);
	}
out:
	spin_unlock_irqrestore(&diag_lock, flags);
	if (ret)
		kfree(buf);
	return ret;
}

int usb_diag_read(struct usb_diag_ch *ch, struct diag_request *d)
{
	return diag_submit(ch, d, false);
}
EXPORT_SYMBOL(usb_diag_read);

int usb_diag_write(struct usb_diag_ch *ch, struct diag_request *d)
{
	return diag_submit(ch, d, true);
}
EXPORT_SYMBOL(usb_diag_write);

static void diag_disable(struct usb_function *f)
{
	struct diag_port *port = container_of(f, struct diag_port, func);
	struct usb_diag_ch *ch;
	unsigned long flags;

	spin_lock_irqsave(&diag_lock, flags);
	if (!port->active) {
		spin_unlock_irqrestore(&diag_lock, flags);
		return;
	}
	port->active = false;
	spin_unlock_irqrestore(&diag_lock, flags);
	usb_ep_disable(port->in);
	usb_ep_disable(port->out);
	port->in->driver_data = port->out->driver_data = NULL;
	free_pool(port->in, &port->pool[1]);
	free_pool(port->out, &port->pool[0]);
	rcu_read_lock();
	spin_lock_irqsave(&diag_lock, flags);
	ch = port->client;
	if (ch)
		ch->priv_usb = NULL;
	port->client = NULL;
	spin_unlock_irqrestore(&diag_lock, flags);
	if (ch)
		ch->notify(ch->priv, USB_DIAG_DISCONNECT, NULL);
	rcu_read_unlock();
}

static int diag_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
	struct diag_port *port = container_of(f, struct diag_port, func);
	struct usb_gadget *g = f->config->cdev->gadget;
	struct usb_diag_ch *ch;
	unsigned long flags;
	int ret;

	if (alt || intf != port->interface)
		return -EINVAL;
	diag_disable(f);
	if (config_ep_by_speed(g, f, port->in) || config_ep_by_speed(g, f, port->out))
		return -EINVAL;
	ret = usb_ep_enable(port->in);
	if (ret)
		return ret;
	ret = usb_ep_enable(port->out);
	if (ret)
		goto disable_in;
	port->in->driver_data = port;
	port->out->driver_data = port;
	rcu_read_lock();
	spin_lock_irqsave(&diag_lock, flags);
	ch = find_client(f->name);
	if (!ch || ch->priv_usb) {
		ret = ch ? -EBUSY : -ENODEV;
		spin_unlock_irqrestore(&diag_lock, flags);
		rcu_read_unlock();
		usb_ep_disable(port->out);
		goto disable_in;
	}
	ch->priv_usb = port;
	port->client = ch;
	port->active = true;
	spin_unlock_irqrestore(&diag_lock, flags);
	ch->notify(ch->priv, USB_DIAG_CONNECT, NULL);
	rcu_read_unlock();
	return 0;
disable_in:
	usb_ep_disable(port->in);
	port->in->driver_data = port->out->driver_data = NULL;
	return ret;
}

static DEFINE_MUTEX(diag_bind_lock);

static int diag_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct diag_port *port = container_of(f, struct diag_port, func);
	struct usb_gadget *g = c->cdev->gadget;
	int ret, id = usb_interface_id(c, f);

	if (id < 0)
		return id;
	guard(mutex)(&diag_bind_lock);
	port->interface = id;
	intf_desc.bInterfaceNumber = id;
	port->in = usb_ep_autoconfig(g, &fs_bulk_in_desc);
	if (!port->in)
		return -ENODEV;
	port->out = usb_ep_autoconfig(g, &fs_bulk_out_desc);
	if (!port->out) {
		usb_ep_autoconfig_release(port->in);
		return -ENODEV;
	}
	hs_bulk_in_desc.bEndpointAddress = ss_bulk_in_desc.bEndpointAddress =
		fs_bulk_in_desc.bEndpointAddress;
	hs_bulk_out_desc.bEndpointAddress = ss_bulk_out_desc.bEndpointAddress =
		fs_bulk_out_desc.bEndpointAddress;
	ret = usb_assign_descriptors(f, fs_diag_desc, hs_diag_desc,
				     ss_diag_desc, ss_diag_desc);
	if (ret) {
		usb_ep_autoconfig_release(port->out);
		usb_ep_autoconfig_release(port->in);
	}
	return ret;
}

static void diag_unbind(struct usb_configuration *c, struct usb_function *f)
{
	diag_disable(f);
	usb_free_all_descriptors(f);
}

static void diag_free(struct usb_function *f)
{
	kfree(container_of(f, struct diag_port, func));
}

static struct usb_function *diag_alloc(struct usb_function_instance *fi)
{
	struct diag_opts *opts = container_of(fi, struct diag_opts, func_inst);
	struct diag_port *port;

	if (!opts->name || !*opts->name)
		return ERR_PTR(-EINVAL);
	port = kzalloc(sizeof(*port), GFP_KERNEL);
	if (!port)
		return ERR_PTR(-ENOMEM);
	INIT_LIST_HEAD(&port->pool[0]);
	INIT_LIST_HEAD(&port->pool[1]);
	port->func.name = opts->name;
	port->func.bind = diag_bind;
	port->func.unbind = diag_unbind;
	port->func.set_alt = diag_set_alt;
	port->func.disable = diag_disable;
	port->func.free_func = diag_free;
	return &port->func;
}

DECLARE_USB_FUNCTION_INIT(diag, diag_alloc_inst, diag_alloc);
MODULE_DESCRIPTION("Osborn diagnostic USB channel");
MODULE_LICENSE("GPL v2");
