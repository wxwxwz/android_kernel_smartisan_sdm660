/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_IOMMU_DEBUG_H
#define _OSBORN_IOMMU_DEBUG_H

#include <linux/iommu.h>

int osborn_report_iommu_fault(struct iommu_domain *domain, struct device *dev,
			      unsigned long iova, int flags);

#ifdef CONFIG_ARM_SMMU
/* Internal Osborn diagnostics. Callers must pin the domain and mapping. */
phys_addr_t iommu_iova_to_phys_hard(struct iommu_domain *domain, dma_addr_t iova);
bool iommu_is_iova_coherent(struct iommu_domain *domain, dma_addr_t iova);
#endif

#ifdef CONFIG_DEBUG_FS
extern struct dentry *iommu_debugfs_top;
#endif

#ifdef CONFIG_IOMMU_DEBUG_TRACKING
void iommu_debug_attach_device(struct iommu_domain *domain, struct device *dev);
void iommu_debug_domain_remove(struct iommu_domain *domain);
#else
static inline void iommu_debug_attach_device(struct iommu_domain *domain,
					     struct device *dev) {}
static inline void iommu_debug_domain_remove(struct iommu_domain *domain) {}
#endif

/* The domain bitmap is finalized by the driver when its table is allocated. */
static inline bool iommu_debug_domain_paging(const struct iommu_domain *domain)
{
	return READ_ONCE(domain->pgsize_bitmap) != 0;
}

#endif
