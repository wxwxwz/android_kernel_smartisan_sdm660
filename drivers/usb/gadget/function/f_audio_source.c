// SPDX-License-Identifier: GPL-2.0-only
/* Android accessory USB audio source. Descriptors based on U3ProKernel.
 * Copyright (C) 2012 Google, Inc.
 */
#include <linux/idr.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include <linux/usb/audio.h>
#include "u_audio.h"
#include "../android_configfs_uevent.h"

#define SAMPLE_RATE 44100
#define IN_EP_MAX_PACKET_SIZE 256
#define IN_EP_REQ_COUNT 4

/* B.3.1  Standard AC Interface Descriptor */
static const struct usb_interface_descriptor ac_interface_desc = {
	.bLength =		USB_DT_INTERFACE_SIZE,
	.bDescriptorType =	USB_DT_INTERFACE,
	.bNumEndpoints =	0,
	.bInterfaceClass =	USB_CLASS_AUDIO,
	.bInterfaceSubClass =	USB_SUBCLASS_AUDIOCONTROL,
};

DECLARE_UAC_AC_HEADER_DESCRIPTOR(1);

#define UAC_DT_AC_HEADER_LENGTH	UAC_DT_AC_HEADER_SIZE(1)
/* 1 input terminal, 1 output terminal and 1 feature unit */
#define UAC_DT_TOTAL_LENGTH (UAC_DT_AC_HEADER_LENGTH \
	+ UAC_DT_INPUT_TERMINAL_SIZE + UAC_DT_OUTPUT_TERMINAL_SIZE \
	+ UAC_DT_FEATURE_UNIT_SIZE(2))
/* B.3.2  Class-Specific AC Interface Descriptor */
static const struct uac1_ac_header_descriptor_1 ac_header_desc = {
	.bLength =		UAC_DT_AC_HEADER_LENGTH,
	.bDescriptorType =	USB_DT_CS_INTERFACE,
	.bDescriptorSubtype =	UAC_HEADER,
	.bcdADC =		cpu_to_le16(0x0100),
	.wTotalLength =		cpu_to_le16(UAC_DT_TOTAL_LENGTH),
	.bInCollection =	1,
};

#define INPUT_TERMINAL_ID	1
static const struct uac_input_terminal_descriptor input_terminal_desc = {
	.bLength =		UAC_DT_INPUT_TERMINAL_SIZE,
	.bDescriptorType =	USB_DT_CS_INTERFACE,
	.bDescriptorSubtype =	UAC_INPUT_TERMINAL,
	.bTerminalID =		INPUT_TERMINAL_ID,
	.wTerminalType =	cpu_to_le16(UAC_INPUT_TERMINAL_MICROPHONE),
	.bAssocTerminal =	0,
	.bNrChannels =		2,
	.wChannelConfig =	cpu_to_le16(3),
};

DECLARE_UAC_FEATURE_UNIT_DESCRIPTOR(2);

#define FEATURE_UNIT_ID		2
static const struct uac_feature_unit_descriptor_2 feature_unit_desc = {
	.bLength		= UAC_DT_FEATURE_UNIT_SIZE(2),
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubtype	= UAC_FEATURE_UNIT,
	.bUnitID		= FEATURE_UNIT_ID,
	.bSourceID		= INPUT_TERMINAL_ID,
	.bControlSize		= 2,
};

#define OUTPUT_TERMINAL_ID	3
static const struct uac1_output_terminal_descriptor output_terminal_desc = {
	.bLength		= UAC_DT_OUTPUT_TERMINAL_SIZE,
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubtype	= UAC_OUTPUT_TERMINAL,
	.bTerminalID		= OUTPUT_TERMINAL_ID,
	.wTerminalType		= cpu_to_le16(UAC_TERMINAL_STREAMING),
	.bAssocTerminal		= 0,
	.bSourceID		= FEATURE_UNIT_ID,
};

/* B.4.1  Standard AS Interface Descriptor */
static const struct usb_interface_descriptor as_interface_alt_0_desc = {
	.bLength =		USB_DT_INTERFACE_SIZE,
	.bDescriptorType =	USB_DT_INTERFACE,
	.bAlternateSetting =	0,
	.bNumEndpoints =	0,
	.bInterfaceClass =	USB_CLASS_AUDIO,
	.bInterfaceSubClass =	USB_SUBCLASS_AUDIOSTREAMING,
};

static const struct usb_interface_descriptor as_interface_alt_1_desc = {
	.bLength =		USB_DT_INTERFACE_SIZE,
	.bDescriptorType =	USB_DT_INTERFACE,
	.bAlternateSetting =	1,
	.bNumEndpoints =	1,
	.bInterfaceClass =	USB_CLASS_AUDIO,
	.bInterfaceSubClass =	USB_SUBCLASS_AUDIOSTREAMING,
};

/* B.4.2  Class-Specific AS Interface Descriptor */
static const struct uac1_as_header_descriptor as_header_desc = {
	.bLength =		UAC_DT_AS_HEADER_SIZE,
	.bDescriptorType =	USB_DT_CS_INTERFACE,
	.bDescriptorSubtype =	UAC_AS_GENERAL,
	.bTerminalLink =	OUTPUT_TERMINAL_ID,
	.bDelay =		1,
	.wFormatTag =		cpu_to_le16(UAC_FORMAT_TYPE_I_PCM),
};

DECLARE_UAC_FORMAT_TYPE_I_DISCRETE_DESC(1);

static const struct uac_format_type_i_discrete_descriptor_1 as_type_i_desc = {
	.bLength =		UAC_FORMAT_TYPE_I_DISCRETE_DESC_SIZE(1),
	.bDescriptorType =	USB_DT_CS_INTERFACE,
	.bDescriptorSubtype =	UAC_FORMAT_TYPE,
	.bFormatType =		UAC_FORMAT_TYPE_I,
	.bNrChannels =		2,
	.bSubframeSize =	2,
	.bBitResolution =	16,
	.bSamFreqType =		1,
	.tSamFreq =		{{ SAMPLE_RATE & 0xff, SAMPLE_RATE >> 8, 0 }},
};

/* Standard ISO IN Endpoint Descriptor for highspeed */
static const struct usb_endpoint_descriptor hs_as_in_ep_desc  = {
	.bLength =		USB_DT_ENDPOINT_AUDIO_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_SYNC_SYNC
				| USB_ENDPOINT_XFER_ISOC,
	.wMaxPacketSize =	cpu_to_le16(IN_EP_MAX_PACKET_SIZE),
	.bInterval =		4, /* poll 1 per millisecond */
};

/* Standard ISO IN Endpoint Descriptor for full speed */
static const struct usb_endpoint_descriptor fs_as_in_ep_desc  = {
	.bLength =		USB_DT_ENDPOINT_AUDIO_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_SYNC_SYNC
				| USB_ENDPOINT_XFER_ISOC,
	.wMaxPacketSize =	cpu_to_le16(IN_EP_MAX_PACKET_SIZE),
	.bInterval =		1, /* poll 1 per millisecond */
};

/* Class-specific AS ISO IN Endpoint Descriptor */
static const struct uac_iso_endpoint_descriptor as_iso_in_desc = {
	.bLength =		UAC_ISO_ENDPOINT_DESC_SIZE,
	.bDescriptorType =	USB_DT_CS_ENDPOINT,
	.bDescriptorSubtype =	UAC_EP_GENERAL,
	.bmAttributes =		1,
	.bLockDelayUnits =	1,
	.wLockDelay =		cpu_to_le16(1),
};

struct source_opts {
	struct android_audio_instance audio;
	atomic_t card;
};

struct source {
	struct g_audio audio;
	struct source_opts *opts;
	u8 control, stream, ep_addr;
	bool active;
};

static DEFINE_IDA(source_ids);

static struct source *to_source(struct usb_function *f)
{
	return container_of(func_to_g_audio(f), struct source, audio);
}

static ssize_t pcm_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct usb_function_instance *fi = dev_get_drvdata(dev);
	struct source_opts *opts = container_of(fi, struct source_opts, audio.inst);
	int card = atomic_read(&opts->card);

	/* g_audio_setup() creates PCM device zero. */
	if (card < 0)
		return sysfs_emit(buf, "-1 -1\n");
	return sysfs_emit(buf, "%d 0\n", card);
}
static DEVICE_ATTR_RO(pcm);

static struct attribute *source_attrs[] = {
	&dev_attr_pcm.attr,
	NULL,
};
ATTRIBUTE_GROUPS(source);

#define DESC(d) ((struct usb_descriptor_header *)&(d))
#define SOURCE_DESCS(ep) DESC(ac), DESC(header), DESC(input_terminal_desc), \
	DESC(feature_unit_desc), DESC(output_terminal_desc), DESC(idle), \
	DESC(stream), DESC(as_header_desc), DESC(as_type_i_desc), DESC(ep)

static int source_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct source *src = to_source(f);
	struct g_audio *audio = &src->audio;
	struct usb_gadget *gadget = c->cdev->gadget;
	struct usb_interface_descriptor ac = ac_interface_desc;
	struct uac1_ac_header_descriptor_1 header = ac_header_desc;
	struct usb_interface_descriptor idle = as_interface_alt_0_desc;
	struct usb_interface_descriptor stream = as_interface_alt_1_desc;
	struct usb_endpoint_descriptor fs_ep = fs_as_in_ep_desc;
	struct usb_endpoint_descriptor hs_ep = hs_as_in_ep_desc;
	struct usb_ss_ep_comp_descriptor comp = {
		.bLength = USB_DT_SS_EP_COMP_SIZE,
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
		.wBytesPerInterval = cpu_to_le16(IN_EP_MAX_PACKET_SIZE),
	};
	struct usb_descriptor_header *fs[] = {
		SOURCE_DESCS(fs_ep), DESC(as_iso_in_desc), NULL,
	};
	struct usb_descriptor_header *hs[] = {
		SOURCE_DESCS(hs_ep), DESC(as_iso_in_desc), NULL,
	};
	struct usb_descriptor_header *ss[] = {
		SOURCE_DESCS(hs_ep), DESC(comp), DESC(as_iso_in_desc), NULL,
	};
	int ret;

	/* One sysfs location can describe only one active card per instance. */
	if (atomic_cmpxchg(&src->opts->card, -1, -2) != -1)
		return -EBUSY;

	ret = usb_interface_id(c, f);
	if (ret < 0)
		goto reset;
	ac.bInterfaceNumber = src->control = ret;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		goto reset;
	idle.bInterfaceNumber = stream.bInterfaceNumber = ret;
	header.baInterfaceNr[0] = src->stream = ret;

	audio->gadget = gadget;
	audio->in_ep = usb_ep_autoconfig(gadget, &fs_ep);
	if (!audio->in_ep) {
		ret = -ENODEV;
		goto reset;
	}
	hs_ep.bEndpointAddress = src->ep_addr = fs_ep.bEndpointAddress;
	ret = usb_assign_descriptors(f, fs, hs, ss, ss);
	if (ret)
		goto release;

	audio->in_ep_maxpsize = IN_EP_MAX_PACKET_SIZE;
	audio->params.p_chmask = 3;
	audio->params.p_ssize = 2;
	audio->params.p_srates[0] = SAMPLE_RATE;
	audio->params.req_number = IN_EP_REQ_COUNT;
	audio->fixed_playback_pitch = true;
	ret = g_audio_setup(audio, "USB audio source", "audio_source");
	if (ret) {
		audio->uac = NULL;
		usb_free_all_descriptors(f);
		goto release;
	}
	atomic_set(&src->opts->card, audio->card_number);
	return 0;

release:
	usb_ep_autoconfig_release(audio->in_ep);
reset:
	atomic_set(&src->opts->card, -1);
	return ret;
}

static void source_disable(struct usb_function *f)
{
	struct source *src = to_source(f);

	if (src->active) {
		src->active = false;
		u_audio_stop_playback(&src->audio);
	}
}

static int source_set_alt(struct usb_function *f, unsigned int intf,
			  unsigned int alt)
{
	struct source *src = to_source(f);
	int ret;

	if (intf == src->control)
		return alt ? -EINVAL : 0;
	if (intf != src->stream || alt > 1)
		return -EINVAL;

	source_disable(f);
	if (!alt)
		return 0;

	ret = u_audio_start_playback(&src->audio);
	if (ret)
		return ret;
	src->active = true;
	return 0;
}

static int source_get_alt(struct usb_function *f, unsigned int intf)
{
	struct source *src = to_source(f);

	if (intf == src->control)
		return 0;
	return intf == src->stream ? src->active : -EINVAL;
}

static void source_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct source *src = to_source(f);

	atomic_set(&src->opts->card, -2);
	source_disable(f);
	g_audio_cleanup(&src->audio);
	usb_free_all_descriptors(f);
	atomic_set(&src->opts->card, -1);
}

static void source_rate_complete(struct usb_ep *ep, struct usb_request *req)
{
	if (!req->status && (req->actual != 3 ||
			     get_unaligned_le24(req->buf) != SAMPLE_RATE))
		usb_ep_set_halt(ep);
}

static void source_range_complete(struct usb_ep *ep, struct usb_request *req)
{
	if (!req->status && req->actual != 3)
		usb_ep_set_halt(ep);
}

static int source_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	u16 len = le16_to_cpu(ctrl->wLength);

	if (le16_to_cpu(ctrl->wIndex) != to_source(f)->ep_addr ||
	    le16_to_cpu(ctrl->wValue) != (UAC_EP_CS_ATTR_SAMPLE_RATE << 8))
		return -EOPNOTSUPP;

	switch (ctrl->bRequestType) {
	case USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_ENDPOINT:
		switch (ctrl->bRequest) {
		case UAC_GET_CUR:
		case UAC_GET_MIN:
		case UAC_GET_MAX:
		case UAC_GET_RES:
			put_unaligned_le24(SAMPLE_RATE, req->buf);
			break;
		default:
			return -EOPNOTSUPP;
		}
		req->length = min_t(u16, len, 3);
		break;
	case USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT:
		if (len != 3)
			return -EOPNOTSUPP;
		switch (ctrl->bRequest) {
		case UAC_SET_CUR:
		case UAC_SET_MIN:
		case UAC_SET_MAX:
		case UAC_SET_RES:
			/* The legacy source acknowledges range writes but has
			 * no mutable rate controls. Keep CUR validation.
			 */
			req->complete = ctrl->bRequest == UAC_SET_CUR ?
					source_rate_complete : source_range_complete;
			break;
		default:
			return -EOPNOTSUPP;
		}
		req->length = 3;
		break;
	default:
		return -EOPNOTSUPP;
	}
	req->zero = 0;
	return usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
}

static void source_free(struct usb_function *f)
{
	kfree(to_source(f));
}

static struct usb_function *source_alloc(struct usb_function_instance *fi)
{
	struct source *src = kzalloc(sizeof(*src), GFP_KERNEL);
	struct usb_function *f;

	if (!src)
		return ERR_PTR(-ENOMEM);
	src->opts = container_of(fi, struct source_opts, audio.inst);
	f = &src->audio.func;
	f->name = "audio_source";
	f->bind = source_bind;
	f->unbind = source_unbind;
	f->setup = source_setup;
	f->set_alt = source_set_alt;
	f->get_alt = source_get_alt;
	f->disable = source_disable;
	f->free_func = source_free;
	return f;
}

static void source_release(struct config_item *item)
{
	struct usb_function_instance *fi;

	fi = container_of(to_config_group(item), struct usb_function_instance, group);
	usb_put_function_instance(fi);
}

static struct configfs_item_operations source_item_ops = {
	.release = source_release,
};

static const struct config_item_type source_type = {
	.ct_item_ops = &source_item_ops,
	.ct_owner = THIS_MODULE,
};

static void source_free_inst(struct usb_function_instance *fi)
{
	struct source_opts *opts = container_of(fi, struct source_opts, audio.inst);

	if (opts->audio.dev)
		device_unregister(opts->audio.dev);
	ida_free(&source_ids, opts->audio.id);
	kfree(opts);
}

static struct usb_function_instance *source_alloc_inst(void)
{
	struct source_opts *opts;
	int err;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);
	opts->audio.id = ida_alloc(&source_ids, GFP_KERNEL);
	if (opts->audio.id < 0) {
		err = opts->audio.id;
		goto fail;
	}
	atomic_set(&opts->card, -1);
	opts->audio.groups = source_groups;
	opts->audio.inst.free_func_inst = source_free_inst;
	config_group_init_type_name(&opts->audio.inst.group, "", &source_type);
	return &opts->audio.inst;

fail:
	kfree(opts);
	return ERR_PTR(err);
}

DECLARE_USB_FUNCTION_INIT(audio_source, source_alloc_inst, source_alloc);
MODULE_DESCRIPTION("Android accessory audio source");
MODULE_LICENSE("GPL");
