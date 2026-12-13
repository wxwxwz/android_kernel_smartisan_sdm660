/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __USB_OTG_WAKELOCK_H
#define __USB_OTG_WAKELOCK_H

#include <linux/usb/phy.h>

struct otgwl_lock;

#if IS_ENABLED(CONFIG_USB_OTG_WAKELOCK)
struct otgwl_lock *otg_wakelock_init(struct device *dev);
void otgwl_handle_event(struct otgwl_lock *lock, enum usb_phy_events event);
#else
static inline struct otgwl_lock *otg_wakelock_init(struct device *dev)
{
	return NULL;
}
static inline void otgwl_handle_event(struct otgwl_lock *lock, enum usb_phy_events event)
{
}
#endif
#endif
