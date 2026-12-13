/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_PLATFORM_H
#define _LINUX_OSBORN_PLATFORM_H

#include <linux/types.h>

struct device_node;
struct irq_data;
struct phy;

/* Built-in GICv3 and IRQ core only. Called with the descriptor locked. */
void osborn_irq_mark_masked(struct irq_data *d);

#ifdef CONFIG_OSBORN_CORE_COMPAT
#ifdef CONFIG_OF_ADDRESS
const __be32 *of_get_address_by_name(struct device_node *np, const char *name,
				     u64 *size, unsigned int *flags);
void __iomem *of_iomap_by_name(struct device_node *np, const char *name);
#endif
#ifdef CONFIG_MAGIC_SYSRQ
bool sysrq_on(void);
#endif
#if defined(CONFIG_PHY_QCOM_QMP_UFS) || defined(CONFIG_PHY_QCOM_QMP_UFS_MODULE)
const char *ufs_qcom_phy_name(struct phy *phy);
#endif
#endif
#endif
