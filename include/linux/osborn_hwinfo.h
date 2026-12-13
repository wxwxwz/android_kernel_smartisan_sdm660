/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_HWINFO_H
#define _LINUX_OSBORN_HWINFO_H
#include <linux/kconfig.h>
#include <linux/types.h>

struct drm_panel;
#if IS_REACHABLE(CONFIG_DRM_PANEL_BOE_TD4310_OSBORN)
bool osborn_panel_native_touch_axes(const struct drm_panel *panel);
#else
static inline bool osborn_panel_native_touch_axes(const struct drm_panel *panel)
{
	return false;
}
#endif

#if IS_ENABLED(CONFIG_OSBORN_HWINFO)
void osborn_hwinfo_set_emmc(u32 manfid, u64 sectors);
void osborn_hwinfo_set_ufs_disk(const char *vendor, u64 sectors);
void osborn_hwinfo_set_ufs_version(u16 version);
void osborn_hwinfo_set_panel(const char *panel);
void osborn_hwinfo_set_battery_id(int ohms);
u32 get_ufs_flag(void);
#else
static inline void osborn_hwinfo_set_emmc(u32 manfid, u64 sectors) { }
static inline void osborn_hwinfo_set_ufs_disk(const char *vendor, u64 sectors) { }
static inline void osborn_hwinfo_set_ufs_version(u16 version) { }
static inline void osborn_hwinfo_set_panel(const char *panel) { }
static inline void osborn_hwinfo_set_battery_id(int ohms) { }
static inline u32 get_ufs_flag(void) { return 0; }
#endif
#endif
