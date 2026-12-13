/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef IOMMU_IO_PGTABLE_H
#define IOMMU_IO_PGTABLE_H

#include <linux/io-pgtable.h>

/* Use the same allocation size and cookie on both sides of the pair. */
void *io_pgtable_alloc_pages_exact(struct io_pgtable_cfg *cfg, void *cookie,
				   size_t size, gfp_t gfp_mask);
void io_pgtable_free_pages_exact(struct io_pgtable_cfg *cfg, void *cookie,
				 void *virt, size_t size);

#endif
