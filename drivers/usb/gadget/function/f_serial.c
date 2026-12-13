// SPDX-License-Identifier: GPL-2.0+
/*
 * f_serial.c - generic USB serial function driver
 *
 * Copyright (C) 2003 Al Borchers (alborchers@steinerpoint.com)
 * Copyright (C) 2008 by David Brownell
 * Copyright (C) 2008 by Nokia Corporation
 * Copyright (c) 2013-2016 The Linux Foundation. All rights reserved.
 */

#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/tty.h>
#include <linux/usb/cdc.h>

#include "u_serial.h"


/*
 * This function packages a simple "generic serial" port with no real
 * control mechanisms, just raw data transfer over two bulk endpoints.
 *
 * Because it's not standardized, this isn't as interoperable as the
 * CDC ACM driver.  However, for many purposes it's just as functional
 * if you can arrange appropriate host side drivers.
 */

struct f_gser {
	struct gserial			port;
	u8				data_id;
	u8				port_num;

	/* Factory single-interface modem protocol, enabled only on Osborn. */
	bool factory_modem;
	bool online;
	bool pending;
	spinlock_t lock;
	struct usb_ep *notify;
	struct usb_request *notify_req;
	struct usb_cdc_line_coding line_coding;
	u16 port_handshake_bits;
	u16 serial_state;
};

static inline struct f_gser *func_to_gser(struct usb_function *f)
{
	return container_of(f, struct f_gser, port.func);
}

/*-------------------------------------------------------------------------*/

/* interface descriptor: */

static struct usb_interface_descriptor gser_interface_desc = {
	.bLength =		USB_DT_INTERFACE_SIZE,
	.bDescriptorType =	USB_DT_INTERFACE,
	/* .bInterfaceNumber = DYNAMIC */
	.bNumEndpoints =	2,
	.bInterfaceClass =	USB_CLASS_VENDOR_SPEC,
	.bInterfaceSubClass =	0,
	.bInterfaceProtocol =	0,
	/* .iInterface = DYNAMIC */
};

/* full speed support: */

static struct usb_endpoint_descriptor gser_fs_in_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor gser_fs_out_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_OUT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *gser_fs_function[] = {
	(struct usb_descriptor_header *) &gser_interface_desc,
	(struct usb_descriptor_header *) &gser_fs_in_desc,
	(struct usb_descriptor_header *) &gser_fs_out_desc,
	NULL,
};

/* high speed support: */

static struct usb_endpoint_descriptor gser_hs_in_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	cpu_to_le16(512),
};

static struct usb_endpoint_descriptor gser_hs_out_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	cpu_to_le16(512),
};

static struct usb_descriptor_header *gser_hs_function[] = {
	(struct usb_descriptor_header *) &gser_interface_desc,
	(struct usb_descriptor_header *) &gser_hs_in_desc,
	(struct usb_descriptor_header *) &gser_hs_out_desc,
	NULL,
};

static struct usb_endpoint_descriptor gser_ss_in_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor gser_ss_out_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor gser_ss_bulk_comp_desc = {
	.bLength =              sizeof gser_ss_bulk_comp_desc,
	.bDescriptorType =      USB_DT_SS_ENDPOINT_COMP,
};

static struct usb_descriptor_header *gser_ss_function[] = {
	(struct usb_descriptor_header *) &gser_interface_desc,
	(struct usb_descriptor_header *) &gser_ss_in_desc,
	(struct usb_descriptor_header *) &gser_ss_bulk_comp_desc,
	(struct usb_descriptor_header *) &gser_ss_out_desc,
	(struct usb_descriptor_header *) &gser_ss_bulk_comp_desc,
	NULL,
};

/* string descriptors: */

static struct usb_string gser_string_defs[] = {
	[0].s = "Generic Serial",
	{  } /* end of list */
};

static struct usb_gadget_strings gser_string_table = {
	.language =		0x0409,	/* en-us */
	.strings =		gser_string_defs,
};

static struct usb_gadget_strings *gser_strings[] = {
	&gser_string_table,
	NULL,
};

/*-------------------------------------------------------------------------*/

/*
 * The 4.4 factory gser has CDC controls on its vendor interface, with
 * a separate 10-byte interrupt-IN notification endpoint.
 */
#define GS_NOTIFY_MAXPACKET	10
#define GS_LOG2_NOTIFY_INTERVAL	5

static inline struct f_gser *port_to_gser(struct gserial *p)
{
	return container_of(p, struct f_gser, port);
}

/* Called with lock held and IRQs disabled. Completion also takes lock. */
static int gser_notify_locked(struct f_gser *gser)
{
	struct usb_request *req = gser->notify_req;
	struct usb_cdc_notification *notify;
	__le16 state;
	int ret;

	if (!gser->online)
		return 0;
	if (!req) {
		gser->pending = true;
		return 0;
	}
	gser->notify_req = NULL;
	gser->pending = false;
	notify = req->buf;
	notify->bmRequestType = USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE;
	notify->bNotificationType = USB_CDC_NOTIFY_SERIAL_STATE;
	notify->wValue = 0;
	notify->wIndex = cpu_to_le16(gser->data_id);
	notify->wLength = cpu_to_le16(sizeof(state));
	state = cpu_to_le16(gser->serial_state);
	memcpy(notify + 1, &state, sizeof(state));
	req->length = sizeof(*notify) + sizeof(state);

	/* Endpoint callbacks must not deadlock on the state lock. */
	spin_unlock(&gser->lock);
	ret = usb_ep_queue(gser->notify, req, GFP_ATOMIC);
	spin_lock(&gser->lock);
	if (ret) {
		gser->notify_req = req;
		gser->pending = gser->online;
	}
	return ret;
}

static void gser_notify_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_gser *gser = req->context;
	unsigned long flags;

	spin_lock_irqsave(&gser->lock, flags);
	gser->notify_req = req;
	if (!req->status && gser->pending)
		gser_notify_locked(gser);
	spin_unlock_irqrestore(&gser->lock, flags);
}

static int gser_update_state(struct f_gser *gser, u16 set, u16 clear)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&gser->lock, flags);
	gser->serial_state = (gser->serial_state | set) & ~clear;
	ret = gser_notify_locked(gser);
	spin_unlock_irqrestore(&gser->lock, flags);
	return ret;
}

static int gser_get_mctrl(struct gserial *port)
{
	struct f_gser *gser = port_to_gser(port);
	unsigned long flags;
	int result = 0;

	spin_lock_irqsave(&gser->lock, flags);
	if (gser->port_handshake_bits & USB_CDC_CTRL_DTR)
		result |= TIOCM_DTR;
	if (gser->port_handshake_bits & USB_CDC_CTRL_RTS)
		result |= TIOCM_RTS;
	if (gser->serial_state & USB_CDC_SERIAL_STATE_DCD)
		result |= TIOCM_CD;
	if (gser->serial_state & USB_CDC_SERIAL_STATE_RING_SIGNAL)
		result |= TIOCM_RI;
	spin_unlock_irqrestore(&gser->lock, flags);
	return result;
}

static u16 gser_mctrl_to_state(unsigned int bits)
{
	u16 state = 0;

	if (bits & TIOCM_CD)
		state |= USB_CDC_SERIAL_STATE_DCD;
	if (bits & TIOCM_RI)
		state |= USB_CDC_SERIAL_STATE_RING_SIGNAL;
	return state;
}

static int gser_set_mctrl(struct gserial *port, unsigned int set,
			  unsigned int clear)
{
	return gser_update_state(port_to_gser(port), gser_mctrl_to_state(set),
				 gser_mctrl_to_state(clear));
}

static void gser_factory_connect(struct gserial *port)
{
	gser_update_state(port_to_gser(port),
			  USB_CDC_SERIAL_STATE_DSR | USB_CDC_SERIAL_STATE_DCD, 0);
}

static void gser_factory_disconnect(struct gserial *port)
{
	gser_update_state(port_to_gser(port), 0,
			  USB_CDC_SERIAL_STATE_DSR | USB_CDC_SERIAL_STATE_DCD);
}

static int gser_send_break(struct gserial *port, int duration)
{
	return gser_update_state(port_to_gser(port),
			duration ? USB_CDC_SERIAL_STATE_BREAK : 0,
			duration ? 0 : USB_CDC_SERIAL_STATE_BREAK);
}

static void gser_complete_set_line_coding(struct usb_ep *ep,
					  struct usb_request *req)
{
	struct f_gser *gser = ep->driver_data;
	unsigned long flags;

	if (req->status)
		return;
	if (req->actual != sizeof(gser->line_coding)) {
		usb_ep_set_halt(ep);
		return;
	}
	spin_lock_irqsave(&gser->lock, flags);
	memcpy(&gser->line_coding, req->buf, sizeof(gser->line_coding));
	spin_unlock_irqrestore(&gser->lock, flags);
}

static int gser_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct f_gser *gser = func_to_gser(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_length = le16_to_cpu(ctrl->wLength);
	unsigned long flags;
	int value;

	if (w_index != gser->data_id)
		return -EOPNOTSUPP;
	switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_SET_LINE_CODING:
		if (w_length != sizeof(gser->line_coding) || w_value)
			return -EINVAL;
		cdev->gadget->ep0->driver_data = gser;
		req->complete = gser_complete_set_line_coding;
		value = w_length;
		break;
	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_GET_LINE_CODING:
		if (w_value)
			return -EINVAL;
		value = min_t(unsigned int, w_length, sizeof(gser->line_coding));
		spin_lock_irqsave(&gser->lock, flags);
		memcpy(req->buf, &gser->line_coding, value);
		spin_unlock_irqrestore(&gser->lock, flags);
		break;
	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_SET_CONTROL_LINE_STATE:
		if (w_length)
			return -EINVAL;
		spin_lock_irqsave(&gser->lock, flags);
		gser->port_handshake_bits = w_value;
		spin_unlock_irqrestore(&gser->lock, flags);
		if (gser->port.notify_modem)
			gser->port.notify_modem(&gser->port, 0, w_value);
		value = 0;
		break;
	default:
		return -EOPNOTSUPP;
	}
	req->zero = 0;
	req->length = value;
	return usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
}

static void gser_stop_notify(struct f_gser *gser)
{
	unsigned long flags;

	if (!gser->factory_modem || !gser->notify)
		return;
	spin_lock_irqsave(&gser->lock, flags);
	gser->online = false;
	gser->pending = false;
	gser->port_handshake_bits = 0;
	gser->serial_state = 0;
	spin_unlock_irqrestore(&gser->lock, flags);
	if (gser->notify->enabled) {
		usb_ep_fifo_flush(gser->notify);
		usb_ep_disable(gser->notify);
	}
}

static int gser_start_notify(struct usb_function *f)
{
	struct f_gser *gser = func_to_gser(f);
	struct usb_gadget *gadget = f->config->cdev->gadget;
	unsigned long flags;
	int ret;

	if (!gser->factory_modem)
		return 0;
	ret = config_ep_by_speed(gadget, f, gser->notify);
	if (ret)
		return ret;
	ret = usb_ep_enable(gser->notify);
	if (ret)
		return ret;
	spin_lock_irqsave(&gser->lock, flags);
	gser->online = true;
	spin_unlock_irqrestore(&gser->lock, flags);
	return 0;
}

static int gser_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
	struct f_gser		*gser = func_to_gser(f);
	struct usb_composite_dev *cdev = f->config->cdev;

	int ret;

	if (alt || intf != gser->data_id)
		return -EINVAL;

	/* This is an activation or a reset. */

	if (gser->port.in->enabled) {
		dev_dbg(&cdev->gadget->dev,
			"reset generic ttyGS%d\n", gser->port_num);
		gserial_disconnect(&gser->port);
	}
	gser_stop_notify(gser);
	if (!gser->port.in->desc || !gser->port.out->desc) {
		dev_dbg(&cdev->gadget->dev,
			"activate generic ttyGS%d\n", gser->port_num);
		if (config_ep_by_speed(cdev->gadget, f, gser->port.in) ||
		    config_ep_by_speed(cdev->gadget, f, gser->port.out)) {
			gser->port.in->desc = NULL;
			gser->port.out->desc = NULL;
			return -EINVAL;
		}
	}
	ret = gser_start_notify(f);
	if (ret)
		return ret;
	ret = gserial_connect(&gser->port, gser->port_num);
	if (ret) {
		gserial_disconnect(&gser->port);
		gser_stop_notify(gser);
	}
	return ret;
}

static void gser_disable(struct usb_function *f)
{
	struct f_gser	*gser = func_to_gser(f);
	struct usb_composite_dev *cdev = f->config->cdev;

	dev_dbg(&cdev->gadget->dev,
		"generic ttyGS%d deactivated\n", gser->port_num);
	gserial_disconnect(&gser->port);
	gser_stop_notify(gser);
}

/*-------------------------------------------------------------------------*/

/* serial function driver setup/binding */

/* Bind the original vendor interface + CDC class descriptors + notification. */
static int gser_factory_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_gser *gser = func_to_gser(f);
	struct usb_interface_descriptor intf = gser_interface_desc;
	struct usb_cdc_header_desc header = {
		.bLength = sizeof(header),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubType = USB_CDC_HEADER_TYPE,
		.bcdCDC = cpu_to_le16(0x0110),
	};
	struct usb_cdc_call_mgmt_descriptor call = {
		.bLength = sizeof(call),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubType = USB_CDC_CALL_MANAGEMENT_TYPE,
		.bDataInterface = gser->data_id,
	};
	struct usb_cdc_acm_descriptor acm = {
		.bLength = sizeof(acm),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubType = USB_CDC_ACM_TYPE,
		.bmCapabilities = USB_CDC_CAP_LINE,
	};
	struct usb_cdc_union_desc un = {
		.bLength = sizeof(un),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubType = USB_CDC_UNION_TYPE,
		.bMasterInterface0 = gser->data_id,
		.bSlaveInterface0 = gser->data_id,
	};
	struct usb_endpoint_descriptor fs_notify = {
		.bLength = USB_DT_ENDPOINT_SIZE,
		.bDescriptorType = USB_DT_ENDPOINT,
		.bEndpointAddress = USB_DIR_IN,
		.bmAttributes = USB_ENDPOINT_XFER_INT,
		.wMaxPacketSize = cpu_to_le16(GS_NOTIFY_MAXPACKET),
		.bInterval = 1 << GS_LOG2_NOTIFY_INTERVAL,
	};
	struct usb_endpoint_descriptor hs_notify = fs_notify, ss_notify;
	struct usb_ss_ep_comp_descriptor notify_comp = {
		.bLength = sizeof(notify_comp),
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
		.wBytesPerInterval = cpu_to_le16(GS_NOTIFY_MAXPACKET),
	};
	struct usb_descriptor_header *fs[] = {
		(void *)&intf, (void *)&header, (void *)&call, (void *)&acm,
		(void *)&un, (void *)&fs_notify,
		(void *)&gser_fs_in_desc, (void *)&gser_fs_out_desc, NULL,
	};
	struct usb_descriptor_header *hs[] = {
		(void *)&intf, (void *)&header, (void *)&call, (void *)&acm,
		(void *)&un, (void *)&hs_notify,
		(void *)&gser_hs_in_desc, (void *)&gser_hs_out_desc, NULL,
	};
	struct usb_descriptor_header *ss[] = {
		(void *)&intf, (void *)&header, (void *)&call, (void *)&acm,
		(void *)&un, (void *)&ss_notify, (void *)&notify_comp,
		(void *)&gser_ss_in_desc, (void *)&gser_ss_bulk_comp_desc,
		(void *)&gser_ss_out_desc, (void *)&gser_ss_bulk_comp_desc, NULL,
	};
	int ret;

	intf.bNumEndpoints = 3;
	gser->notify = usb_ep_autoconfig(c->cdev->gadget, &fs_notify);
	if (!gser->notify)
		return -ENODEV;
	hs_notify.bEndpointAddress = fs_notify.bEndpointAddress;
	/* HS/SS exponent for the same 32 ms interval. */
	hs_notify.bInterval = GS_LOG2_NOTIFY_INTERVAL + 4;
	ss_notify = hs_notify;

	gser->notify_req = gs_alloc_req(gser->notify, GS_NOTIFY_MAXPACKET,
					GFP_KERNEL);
	if (!gser->notify_req)
		return -ENOMEM;
	gser->notify_req->complete = gser_notify_complete;
	gser->notify_req->context = gser;
	ret = usb_assign_descriptors(f, fs, hs, ss, ss);
	if (ret) {
		gs_free_req(gser->notify, gser->notify_req);
		gser->notify_req = NULL;
	}
	return ret;
}

static int gser_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct f_gser		*gser = func_to_gser(f);
	int			status;
	struct usb_ep		*ep;

	/* REVISIT might want instance-specific strings to help
	 * distinguish instances ...
	 */

	/* maybe allocate device-global string ID */
	if (gser_string_defs[0].id == 0) {
		status = usb_string_id(c->cdev);
		if (status < 0)
			return status;
		gser_string_defs[0].id = status;
	}

	/* allocate instance-specific interface IDs */
	status = usb_interface_id(c, f);
	if (status < 0)
		goto fail;
	gser->data_id = status;
	gser_interface_desc.bInterfaceNumber = status;

	status = -ENODEV;

	/* allocate instance-specific endpoints */
	ep = usb_ep_autoconfig(cdev->gadget, &gser_fs_in_desc);
	if (!ep)
		goto fail;
	gser->port.in = ep;

	ep = usb_ep_autoconfig(cdev->gadget, &gser_fs_out_desc);
	if (!ep)
		goto fail;
	gser->port.out = ep;

	/* support all relevant hardware speeds... we expect that when
	 * hardware is dual speed, all bulk-capable endpoints work at
	 * both speeds
	 */
	gser_hs_in_desc.bEndpointAddress = gser_fs_in_desc.bEndpointAddress;
	gser_hs_out_desc.bEndpointAddress = gser_fs_out_desc.bEndpointAddress;

	gser_ss_in_desc.bEndpointAddress = gser_fs_in_desc.bEndpointAddress;
	gser_ss_out_desc.bEndpointAddress = gser_fs_out_desc.bEndpointAddress;

	if (gser->factory_modem)
		status = gser_factory_bind(c, f);
	else
		status = usb_assign_descriptors(f, gser_fs_function, gser_hs_function,
				gser_ss_function, gser_ss_function);
	if (status)
		goto fail;
	dev_dbg(&cdev->gadget->dev, "generic ttyGS%d: IN/%s OUT/%s\n",
		gser->port_num,
		gser->port.in->name, gser->port.out->name);
	return 0;

fail:
	ERROR(cdev, "%s: can't bind, err %d\n", f->name, status);

	return status;
}

static inline struct f_serial_opts *to_f_serial_opts(struct config_item *item)
{
	return container_of(to_config_group(item), struct f_serial_opts,
			    func_inst.group);
}

static void serial_attr_release(struct config_item *item)
{
	struct f_serial_opts *opts = to_f_serial_opts(item);

	usb_put_function_instance(&opts->func_inst);
}

static struct configfs_item_operations serial_item_ops = {
	.release	= serial_attr_release,
};

#ifdef CONFIG_U_SERIAL_CONSOLE

static ssize_t f_serial_console_store(struct config_item *item,
		const char *page, size_t count)
{
	return gserial_set_console(to_f_serial_opts(item)->port_num,
				   page, count);
}

static ssize_t f_serial_console_show(struct config_item *item, char *page)
{
	return gserial_get_console(to_f_serial_opts(item)->port_num, page);
}

CONFIGFS_ATTR(f_serial_, console);

#endif /* CONFIG_U_SERIAL_CONSOLE */

static ssize_t f_serial_port_num_show(struct config_item *item, char *page)
{
	return sprintf(page, "%u\n", to_f_serial_opts(item)->port_num);
}

CONFIGFS_ATTR_RO(f_serial_, port_num);

static struct configfs_attribute *acm_attrs[] = {
#ifdef CONFIG_U_SERIAL_CONSOLE
	&f_serial_attr_console,
#endif
	&f_serial_attr_port_num,
	NULL,
};

static const struct config_item_type serial_func_type = {
	.ct_item_ops	= &serial_item_ops,
	.ct_attrs	= acm_attrs,
	.ct_owner	= THIS_MODULE,
};

static void gser_free_inst(struct usb_function_instance *f)
{
	struct f_serial_opts *opts;

	opts = container_of(f, struct f_serial_opts, func_inst);
	gserial_free_line(opts->port_num);
	kfree(opts);
}

static struct usb_function_instance *gser_alloc_inst(void)
{
	struct f_serial_opts *opts;
	int ret;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);

	opts->func_inst.free_func_inst = gser_free_inst;
	ret = gserial_alloc_line(&opts->port_num);
	if (ret) {
		kfree(opts);
		return ERR_PTR(ret);
	}
	config_group_init_type_name(&opts->func_inst.group, "",
				    &serial_func_type);

	return &opts->func_inst;
}

static void gser_free(struct usb_function *f)
{
	struct f_gser *serial;

	serial = func_to_gser(f);
	kfree(serial);
}

static void gser_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_gser	*gser = func_to_gser(f);

	/* Ensure port is disconnected before unbinding */
	gserial_disconnect(&gser->port);
	gser_stop_notify(gser);
	if (gser->notify_req) {
		gs_free_req(gser->notify, gser->notify_req);
		gser->notify_req = NULL;
	}
	gser->notify = NULL;
	usb_free_all_descriptors(f);
}

static void gser_resume(struct usb_function *f)
{
	struct f_gser *gser = func_to_gser(f);

	gserial_resume(&gser->port);
}

static void gser_suspend(struct usb_function *f)
{
	struct f_gser *gser = func_to_gser(f);

	gserial_suspend(&gser->port);
}

static int gser_get_status(struct usb_function *f)
{
	return (f->func_wakeup_armed ? USB_INTRF_STAT_FUNC_RW : 0) |
		USB_INTRF_STAT_FUNC_RW_CAP;
}

static struct usb_function *gser_alloc(struct usb_function_instance *fi)
{
	struct f_gser	*gser;
	struct f_serial_opts *opts;

	/* allocate and initialize one new instance */
	gser = kzalloc(sizeof(*gser), GFP_KERNEL);
	if (!gser)
		return ERR_PTR(-ENOMEM);

	opts = container_of(fi, struct f_serial_opts, func_inst);

	gser->port_num = opts->port_num;
	spin_lock_init(&gser->lock);
	gser->factory_modem = of_machine_is_compatible("smartisan,osborn");
	gser->line_coding.dwDTERate = cpu_to_le32(9600);
	gser->line_coding.bDataBits = 8;

	gser->port.func.name = "gser";
	gser->port.func.strings = gser_strings;
	gser->port.func.bind = gser_bind;
	gser->port.func.unbind = gser_unbind;
	gser->port.func.set_alt = gser_set_alt;
	gser->port.func.disable = gser_disable;
	gser->port.func.free_func = gser_free;
	gser->port.func.resume = gser_resume;
	gser->port.func.suspend = gser_suspend;
	gser->port.func.get_status = gser_get_status;

	if (gser->factory_modem) {
		if (gser->port_num == 0)
			gser->port.func.name = "modem";
		else if (gser->port_num == 1)
			gser->port.func.name = "nmea";
		else
			gser->port.func.name = "modem2";
		gser->port.func.setup = gser_setup;
		gser->port.connect = gser_factory_connect;
		gser->port.disconnect = gser_factory_disconnect;
		gser->port.send_break = gser_send_break;
		gser->port.get_mctrl = gser_get_mctrl;
		gser->port.set_mctrl = gser_set_mctrl;
	}
	return &gser->port.func;
}

DECLARE_USB_FUNCTION_INIT(gser, gser_alloc_inst, gser_alloc);
MODULE_DESCRIPTION("generic USB serial function driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Al Borchers");
MODULE_AUTHOR("David Brownell");
