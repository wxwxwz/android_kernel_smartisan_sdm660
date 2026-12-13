/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SMARTISAN_HWINFO_H
#define _SMARTISAN_HWINFO_H
#include <linux/kconfig.h>
#include <linux/errno.h>

/* Original Smartisan hwinfo enum numbering kept stable. */
enum HWINFO_E {
	CPU_TYPE, emmc_sn, emmc_manufacturer, emmc_capacity,
	ufs_manufacturer, ufs_capacity, ufs_version, lpddr_manufacturer,
	LCD_MFR, TP_MFR, FP_MFR, BATTARY_MFR, nfc_support,
	version_id, secboot_version, pon_reason, HWINFO_MAX
};
#if IS_ENABLED(CONFIG_OSBORN_HWINFO)
int smartisan_hwinfo_register(enum HWINFO_E id, char *name);
int get_nfc_support(void);
int get_hw_version_id(void);
#else
static inline int smartisan_hwinfo_register(enum HWINFO_E id, char *name)
{
	return -EOPNOTSUPP;
}
#endif
#endif
