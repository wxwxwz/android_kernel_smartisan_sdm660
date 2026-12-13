/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _UFS_FAULT_INJECTION_H
#define _UFS_FAULT_INJECTION_H

#include <linux/kconfig.h>
#include <linux/types.h>

/* Preserve the factory scenario bit numbers. Bit zero is reserved for IRQs. */
enum ufs_osborn_fault {
	OSB_INJECT_PWR_CHANGE = 1,
	OSB_INJECT_UIC,
	OSB_INJECT_DME_ATTR,
	OSB_INJECT_QUERY,
	OSB_INJECT_MAX,
};

#if defined(CONFIG_SCSI_UFS_FAULT_INJECTION) && defined(CONFIG_FAULT_INJECTION_DEBUG_FS)
void ufs_osborn_fault_init(struct ufs_hba *hba);
int ufs_osborn_inject(struct ufs_hba *hba, enum ufs_osborn_fault scenario);
#else
static inline void ufs_osborn_fault_init(struct ufs_hba *hba) {}
static inline int ufs_osborn_inject(struct ufs_hba *hba, enum ufs_osborn_fault scenario)
{
	return 0;
}
#endif

#ifdef CONFIG_SCSI_UFS_FAULT_INJECTION
void ufs_fault_inject_hba_init(struct ufs_hba *hba);
bool ufs_trigger_eh(struct ufs_hba *hba);
bool ufs_fail_completion(struct ufs_hba *hba);
#else
static inline void ufs_fault_inject_hba_init(struct ufs_hba *hba)
{
}

static inline bool ufs_trigger_eh(struct ufs_hba *hba)
{
	return false;
}

static inline bool ufs_fail_completion(struct ufs_hba *hba)
{
	return false;
}
#endif

#endif /* _UFS_FAULT_INJECTION_H */
