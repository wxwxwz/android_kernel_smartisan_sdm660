// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2011 Google, Inc.
 *
 * Osborn uses a generic PHY. Receive the factory USB_PHY events directly
 * from the cable detector and UDC instead of binding an arbitrary USB2 PHY.
 */
#include <linux/device.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>

#include "otg-wakelock.h"

#define TEMPORARY_HOLD_TIME	2000

struct otgwl_lock {
	struct list_head node;
	struct wakeup_source *wakelock;
	enum usb_phy_events last_event;
	bool held;
};

static bool enabled = true;
static DEFINE_SPINLOCK(otgwl_spinlock);
static LIST_HEAD(otgwl_locks);

static void otgwl_hold(struct otgwl_lock *lock)
{
	if (!lock->held) {
		__pm_stay_awake(lock->wakelock);
		lock->held = true;
	}
}

static void otgwl_temporary_hold(struct otgwl_lock *lock)
{
	__pm_wakeup_event(lock->wakelock, TEMPORARY_HOLD_TIME);
	lock->held = false;
}

static void otgwl_drop(struct otgwl_lock *lock)
{
	__pm_relax(lock->wakelock);
	lock->held = false;
}

static void otgwl_apply_event(struct otgwl_lock *lock)
{
	if (!enabled) {
		otgwl_drop(lock);
		return;
	}

	switch (lock->last_event) {
	case USB_EVENT_VBUS:
	case USB_EVENT_ENUMERATED:
		otgwl_hold(lock);
		break;
	case USB_EVENT_NONE:
	case USB_EVENT_ID:
	case USB_EVENT_CHARGER:
		otgwl_temporary_hold(lock);
		break;
	}
}

void otgwl_handle_event(struct otgwl_lock *lock, enum usb_phy_events event)
{
	unsigned long flags;

	if (!lock)
		return;

	spin_lock_irqsave(&otgwl_spinlock, flags);
	/* The PM660 also polls. Don't extend a timed hold on every poll. */
	if (lock->last_event != event) {
		lock->last_event = event;
		otgwl_apply_event(lock);
	}
	spin_unlock_irqrestore(&otgwl_spinlock, flags);
}
EXPORT_SYMBOL_GPL(otgwl_handle_event);

static int set_enabled(const char *val, const struct kernel_param *kp)
{
	struct otgwl_lock *lock;
	unsigned long flags;
	bool value;
	int ret;

	ret = kstrtobool(val, &value);
	if (ret)
		return ret;

	spin_lock_irqsave(&otgwl_spinlock, flags);
	enabled = value;
	list_for_each_entry(lock, &otgwl_locks, node)
		otgwl_apply_event(lock);
	spin_unlock_irqrestore(&otgwl_spinlock, flags);
	return 0;
}

static const struct kernel_param_ops enabled_param_ops = {
	.set = set_enabled,
	.get = param_get_bool,
};

module_param_cb(enabled, &enabled_param_ops, &enabled, 0644);
MODULE_PARM_DESC(enabled, "enable wakelock when VBUS present");

static void otgwl_unregister(void *data)
{
	struct otgwl_lock *lock = data;
	unsigned long flags;

	spin_lock_irqsave(&otgwl_spinlock, flags);
	list_del(&lock->node);
	otgwl_drop(lock);
	spin_unlock_irqrestore(&otgwl_spinlock, flags);
	wakeup_source_unregister(lock->wakelock);
}

struct otgwl_lock *otg_wakelock_init(struct device *dev)
{
	struct otgwl_lock *lock;
	unsigned long flags;
	char *name;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return NULL;
	lock = devm_kzalloc(dev, sizeof(*lock), GFP_KERNEL);
	if (!lock)
		goto fail;
	name = devm_kasprintf(dev, GFP_KERNEL, "vbus-%s", dev_name(dev));
	if (!name)
		goto fail;
	lock->wakelock = wakeup_source_register(dev, name);
	if (!lock->wakelock)
		goto fail;

	spin_lock_irqsave(&otgwl_spinlock, flags);
	list_add_tail(&lock->node, &otgwl_locks);
	spin_unlock_irqrestore(&otgwl_spinlock, flags);

	if (devm_add_action_or_reset(dev, otgwl_unregister, lock))
		goto fail;
	return lock;
fail:
	dev_warn(dev, "Cannot register USB wakeup source\n");
	return NULL;
}
EXPORT_SYMBOL_GPL(otg_wakelock_init);

MODULE_LICENSE("GPL");
