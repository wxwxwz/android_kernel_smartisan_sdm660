/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __DRM_PANEL_OSBORN_H__
#define __DRM_PANEL_OSBORN_H__

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct drm_panel;

/* U3ProKernel FB_EVENT_BLANK, scoped to the internal Osborn display. */
#define OSBORN_FB_EVENT_BLANK 0x09

#if IS_ENABLED(CONFIG_FB_DEVICE) && IS_REACHABLE(CONFIG_FB_CORE)
bool osborn_fb_report_panel_dead(void);
#else
static inline bool osborn_fb_report_panel_dead(void)
{
	return false;
}
#endif

#if IS_REACHABLE(CONFIG_DRM_PANEL_BOE_TD4310_OSBORN)
int osborn_td4310_set_level(unsigned int level);
int osborn_td4310_glove_handler(struct drm_panel *panel, void *data,
				int (*set)(void *, int, bool));
#else
static inline int osborn_td4310_glove_handler(struct drm_panel *panel, void *data,
				int (*set)(void *, int, bool))
{
	return -ENODEV;
}
static inline int osborn_td4310_set_level(unsigned int level)
{
	return -ENODEV;
}
#endif

#endif
