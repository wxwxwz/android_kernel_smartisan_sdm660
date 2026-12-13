// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2011-2024 Google LLC
 */
#include "android_configfs_uevent.h"
#include <linux/device.h>
#include <linux/device/class.h>
#include <linux/err.h>
#include <linux/kdev_t.h>
#include <linux/spinlock.h>

static struct android_uevent_opts *android_opts;

static DEFINE_SPINLOCK(opts_lock);
static DEFINE_IDA(android_ida);

static void android_work(struct work_struct *data)
{
	struct android_uevent_opts *opts = container_of(data,
			struct android_uevent_opts, work);

	char *disconnected_strs[2] = { "USB_STATE=DISCONNECTED", NULL };
	char *connected_strs[2] = { "USB_STATE=CONNECTED", NULL };
	char *configured_strs[2] = { "USB_STATE=CONFIGURED", NULL };
	unsigned long flags;
	bool disconnected = false;
	bool connected = false;
	bool configured = false;
	bool uevent_sent = false;
	struct device *dev;

	/*
	 * I believe locking is important due to the fact that we are checking
	 * several conditions here, and if the state changes after checking one
	 * we could potentially drop a uevent to userspace. Additionally, we
	 * want to prevent teardown until after events are sent.
	 */
	spin_lock_irqsave(&opts_lock, flags);

	/*
	 * If the device does not exist, it means we were torn down after
	 * scheduling this work, but before the work ran, so return to prevent
	 * use after free.
	 */
	if (!opts->dev) {
		spin_unlock_irqrestore(&opts_lock, flags);
		return;
	}

	/*
	 * Cache the dev pointer in the locked area incase it gets cleared by
	 * android_device_destroy() after we release the lock. The call to
	 * flush_work in the cleanup path ensures we finish our work prior to
	 * destroying the dev which we have cached the pointer to. Ideally,
	 * this would be handled differently (using reference counting), but
	 * for now this should work.
	 */
	dev = opts->dev;

	if (opts->connected != opts->sw_connected) {
		if (opts->connected)
			connected = true;
		else
			disconnected = true;
		opts->sw_connected = opts->connected;
	}
	if (opts->configured)
		configured = true;

	spin_unlock_irqrestore(&opts_lock, flags);

	/*
	 * This is an abuse of uevents, however the android userspace parses
	 * the uevent string for information instead of reading the state from
	 * sysfs entries. This is one of several things about this driver which
	 * would need to change to upstream it. In an attempt to keep the
	 * exising userspace api unmodified until either an upstream solution
	 * is implemented or this functionality is otherwise replaced, leave
	 * the pre-existing logic in place.
	 */
	if (connected) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
				       connected_strs)) {
			dev_err(dev, "Failed to send connected uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", connected_strs[0]);
			uevent_sent = true;
		}
	}

	if (configured) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
					configured_strs)) {
			dev_err(dev, "Failed to send configured uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", configured_strs[0]);
			uevent_sent = true;
		}
	}

	if (disconnected) {
		if (kobject_uevent_env(&dev->kobj, KOBJ_CHANGE,
					disconnected_strs)) {
			dev_err(dev, "Failed to send disconnected uevent\n");
		} else {
			dev_dbg(dev, "sent uevent %s\n", disconnected_strs[0]);
			uevent_sent = true;
		}
	}

	if (!uevent_sent) {
		/*
		 * This is an odd case, but not necessarily an error- the state
		 * of the device may have changed since the work was scheduled,
		 * and if the state changed, there is likely another scheduled
		 *  work which will send a uevent.
		 */
		dev_dbg(dev, "did not send uevent\n");
	}
}

static ssize_t state_show(struct device *pdev,
		struct device_attribute *attr,
		char *buf)
{
	struct android_uevent_opts *opts = dev_get_drvdata(pdev);
	char *state = "DISCONNECTED";

	if (opts->configured)
		state = "CONFIGURED";
	else if (opts->connected)
		state = "CONNECTED";

	return sysfs_emit(buf, "%s\n", state);
}
static DEVICE_ATTR_RO(state);

static struct attribute *android_usb_attrs[] = {
	&dev_attr_state.attr,
	NULL,
};

ATTRIBUTE_GROUPS(android_usb);

#ifdef CONFIG_USB_OSBORN_CONFIG_COMPAT
static LIST_HEAD(midi_bindings);
static DEFINE_MUTEX(midi_lock);

void osborn_midi_publish(struct osborn_midi_binding *entry,
			 struct android_uevent_opts *owner, int card, int device)
{
	mutex_lock(&midi_lock);
	entry->owner = owner;
	entry->card = card;
	entry->device = device;
	list_add_tail(&entry->node, &midi_bindings);
	mutex_unlock(&midi_lock);
}
EXPORT_SYMBOL_GPL(osborn_midi_publish);

void osborn_midi_remove(struct osborn_midi_binding *entry)
{
	mutex_lock(&midi_lock);
	list_del_init(&entry->node);
	mutex_unlock(&midi_lock);
}
EXPORT_SYMBOL_GPL(osborn_midi_remove);

static ssize_t alsa_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct osborn_midi_binding *entry;
	int card = -1, device = -1;

	/* Snapshot numbers only. Never dereference an ALSA card from sysfs. */
	mutex_lock(&midi_lock);
	list_for_each_entry(entry, &midi_bindings, node) {
		if (entry->owner == dev_get_drvdata(dev)) {
			card = entry->card;
			device = entry->device;
			break;
		}
	}
	mutex_unlock(&midi_lock);
	return sysfs_emit(buf, "%d %d\n", card, device);
}
static DEVICE_ATTR_RO(alsa);

static struct attribute *midi_attrs[] = {
	&dev_attr_alsa.attr,
	NULL,
};
ATTRIBUTE_GROUPS(midi);
#endif

static struct class android_usb_class = {
	.name = "android_usb",
};

#if IS_ENABLED(CONFIG_USB_F_AUDIO_SRC)
int android_audio_source_create(struct usb_function_instance *fi,
				struct android_uevent_opts *owner)
{
	struct android_audio_instance *audio;
	struct device *parent = NULL;
	struct device *dev;

	/* Configfs pins this gadget while creating its function group. */
	if (IS_ENABLED(CONFIG_USB_OSBORN_CONFIG_COMPAT)) {
		parent = owner->dev;
		if (!parent)
			return -EINVAL;
	}

	audio = container_of(fi, struct android_audio_instance, inst);
	dev = device_create_with_groups(&android_usb_class, parent, MKDEV(0, 0),
					fi, audio->groups, audio->id ?
					"f_audio_source%d" : "f_audio_source", audio->id);
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	audio->dev = dev;
	return 0;
}
#endif

int android_class_create(void)
{
	return class_register(&android_usb_class);
}

void android_class_destroy(void)
{
	class_unregister(&android_usb_class);
}

int android_device_create(struct android_uevent_opts *opts)
{
	unsigned long flags;
	struct device *dev;

	spin_lock_irqsave(&opts_lock, flags);
	INIT_WORK(&opts->work, android_work);

	opts->device_id = ida_alloc(&android_ida, GFP_ATOMIC);
	//Unlock prior to calling device_create() since it may sleep
	spin_unlock_irqrestore(&opts_lock, flags);
	if (opts->device_id < 0)
		return opts->device_id;

	dev = device_create_with_groups(&android_usb_class, NULL, MKDEV(0, 0),
					opts, android_usb_groups, "android%d",
					opts->device_id);
#ifdef CONFIG_USB_OSBORN_CONFIG_COMPAT
	if (!IS_ERR(dev) && IS_ENABLED(CONFIG_USB_F_MIDI)) {
		struct device *child;

		child = device_create_with_groups(&android_usb_class, dev, MKDEV(0, 0),
				opts, midi_groups, opts->device_id ? "f_midi%d" : "f_midi",
				opts->device_id);
		if (IS_ERR(child)) {
			device_unregister(dev);
			dev = child;
		}
	}
#endif

	spin_lock_irqsave(&opts_lock, flags);
	if (IS_ERR(dev)) {
		ida_free(&android_ida, opts->device_id);
		opts->device_id = -1;
		spin_unlock_irqrestore(&opts_lock, flags);
		return PTR_ERR(dev);
	}
	opts->dev = dev;
	ida_init(&opts->function_ida);
	if (!android_opts)
		android_opts = opts;
	spin_unlock_irqrestore(&opts_lock, flags);

	return 0;
}

#ifdef CONFIG_USB_OSBORN_CONFIG_COMPAT
static int remove_midi_child(struct device *child, void *data)
{
	if (child->class == &android_usb_class && dev_get_drvdata(child) == data)
		device_unregister(child);
	return 0;
}
#endif

void android_device_destroy(struct android_uevent_opts *opts)
{
	unsigned long flags;
	struct device *dev;

	/*
	 * This scheme is used to safely cleanup any remaining work. Once
	 * opts->dev is set to NULL, any newly scheduled work will return
	 * after getting the lock and checking for NULL. Any currently
	 * running work finishes with the flush_work (the worker caches
	 * opts->dev so it can continue), before we free the device.
	 *
	 * Ideally, this cleanup would be handled via reference counting, but
	 * there are nuances around device destroy (or the fact that we are
	 * currently statically allocating opts) which prevent this from
	 * being implemented without a significant refactor.
	 */
	spin_lock_irqsave(&opts_lock, flags);
	dev = opts->dev;
	opts->dev = NULL;
	spin_unlock_irqrestore(&opts_lock, flags);

	flush_work(&opts->work);
#ifdef CONFIG_USB_OSBORN_CONFIG_COMPAT
	device_for_each_child(dev, opts, remove_midi_child);
#endif
	device_unregister(dev);

	spin_lock_irqsave(&opts_lock, flags);
	if (opts->device_id >= 0)
		ida_free(&android_ida, opts->device_id);

	android_opts = NULL;
	ida_destroy(&opts->function_ida);
	spin_unlock_irqrestore(&opts_lock, flags);
}

static void __android_set_connected(struct android_uevent_opts *opts,
		bool connected)
{
	unsigned long flags;

	spin_lock_irqsave(&opts_lock, flags);
	// Don't send the uevent if connected state is not changed
	if (opts->connected != connected) {
		opts->connected = connected;
		schedule_work(&opts->work);
	}
	spin_unlock_irqrestore(&opts_lock, flags);
}

static void __android_set_configured(struct android_uevent_opts *opts,
		bool configured)
{
	unsigned long flags;

	spin_lock_irqsave(&opts_lock, flags);
	// Don't send the uevent if configure state is not changed
	if (opts->configured != configured) {
		opts->configured = configured;
		schedule_work(&opts->work);
	}
	spin_unlock_irqrestore(&opts_lock, flags);
}

void android_set_connected(struct android_uevent_opts *opts)
{
	__android_set_connected(opts, true);
}

void android_set_disconnected(struct android_uevent_opts *opts)
{
	__android_set_connected(opts, false);
}

void android_set_configured(struct android_uevent_opts *opts)
{
	__android_set_configured(opts, true);
}

void android_set_unconfigured(struct android_uevent_opts *opts)
{
	__android_set_configured(opts, false);
}
