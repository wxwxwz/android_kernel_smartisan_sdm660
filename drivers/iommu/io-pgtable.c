// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic page table allocator for IOMMUs.
 *
 * Copyright (C) 2014 ARM Limited
 *
 * Author: Will Deacon <will.deacon@arm.com>
 */

#define pr_fmt(fmt) "io-pgtable: " fmt

#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/io-pgtable.h>
#include <linux/kernel.h>
#include <linux/types.h>

#include "io-pgtable.h"
#include "iommu-debug.h"
#include "iommu-pages.h"

/* The original counter is in allocation-order pages, not live PTEs. */
static bool osborn_lpae_stats __ro_after_init;
static atomic_t osborn_lpae_pages = ATOMIC_INIT(0);

#if defined(CONFIG_DEBUG_FS) && defined(CONFIG_OF) && defined(CONFIG_IOMMU_API)
static int __init osborn_lpae_stats_init(void)
{
	osborn_lpae_stats = of_machine_is_compatible("smartisan,osborn");
	return 0;
}
early_initcall(osborn_lpae_stats_init);

static int osborn_lpae_pages_show(struct seq_file *s, void *unused)
{
	seq_printf(s, "%d\n", atomic_read(&osborn_lpae_pages));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_lpae_pages);

static int __init osborn_lpae_debugfs_init(void)
{
	struct dentry *root, *dir;

	if (!osborn_lpae_stats)
		return 0;

	root = iommu_debugfs_top;
	if (IS_ERR_OR_NULL(root))
		return 0;

	dir = debugfs_create_dir("io-pgtable", root);
	if (!IS_ERR_OR_NULL(dir))
		debugfs_create_file("pages", 0400, dir, NULL, &osborn_lpae_pages_fops);
	return 0;
}
postcore_initcall(osborn_lpae_debugfs_init);
#endif

void *io_pgtable_alloc_pages_exact(struct io_pgtable_cfg *cfg, void *cookie,
				   size_t size, gfp_t gfp_mask)
{
	void *pages;

	if (cfg->alloc)
		pages = cfg->alloc(cookie, size, gfp_mask);
	else
		pages = iommu_alloc_pages_node_sz(dev_to_node(cfg->iommu_dev), gfp_mask, size);

	if (pages && osborn_lpae_stats)
		atomic_add(1 << get_order(size), &osborn_lpae_pages);
	return pages;
}

void io_pgtable_free_pages_exact(struct io_pgtable_cfg *cfg, void *cookie,
				 void *virt, size_t size)
{
	if (cfg->free)
		cfg->free(cookie, virt, size);
	else
		iommu_free_pages(virt);
	if (osborn_lpae_stats)
		atomic_sub(1 << get_order(size), &osborn_lpae_pages);
}

static const struct io_pgtable_init_fns *
io_pgtable_init_table[IO_PGTABLE_NUM_FMTS] = {
#ifdef CONFIG_IOMMU_IO_PGTABLE_LPAE
	[ARM_32_LPAE_S1] = &io_pgtable_arm_32_lpae_s1_init_fns,
	[ARM_32_LPAE_S2] = &io_pgtable_arm_32_lpae_s2_init_fns,
	[ARM_64_LPAE_S1] = &io_pgtable_arm_64_lpae_s1_init_fns,
	[ARM_64_LPAE_S2] = &io_pgtable_arm_64_lpae_s2_init_fns,
	[ARM_MALI_LPAE] = &io_pgtable_arm_mali_lpae_init_fns,
#endif
#ifdef CONFIG_IOMMU_IO_PGTABLE_DART
	[APPLE_DART] = &io_pgtable_apple_dart_init_fns,
	[APPLE_DART2] = &io_pgtable_apple_dart_init_fns,
#endif
#ifdef CONFIG_IOMMU_IO_PGTABLE_ARMV7S
	[ARM_V7S] = &io_pgtable_arm_v7s_init_fns,
#endif
#ifdef CONFIG_AMD_IOMMU
	[AMD_IOMMU_V1] = &io_pgtable_amd_iommu_v1_init_fns,
	[AMD_IOMMU_V2] = &io_pgtable_amd_iommu_v2_init_fns,
#endif
};

static int check_custom_allocator(enum io_pgtable_fmt fmt,
				  struct io_pgtable_cfg *cfg)
{
	/* No custom allocator, no need to check the format. */
	if (!cfg->alloc && !cfg->free)
		return 0;

	/* When passing a custom allocator, both the alloc and free
	 * functions should be provided.
	 */
	if (!cfg->alloc || !cfg->free)
		return -EINVAL;

	/* Make sure the format supports custom allocators. */
	if (io_pgtable_init_table[fmt]->caps & IO_PGTABLE_CAP_CUSTOM_ALLOCATOR)
		return 0;

	return -EINVAL;
}

struct io_pgtable_ops *alloc_io_pgtable_ops(enum io_pgtable_fmt fmt,
					    struct io_pgtable_cfg *cfg,
					    void *cookie)
{
	struct io_pgtable *iop;
	const struct io_pgtable_init_fns *fns;

	if (fmt >= IO_PGTABLE_NUM_FMTS)
		return NULL;

	fns = io_pgtable_init_table[fmt];
	if (!fns || check_custom_allocator(fmt, cfg))
		return NULL;

	iop = fns->alloc(cfg, cookie);
	if (!iop)
		return NULL;

	iop->fmt	= fmt;
	iop->cookie	= cookie;
	iop->cfg	= *cfg;

	return &iop->ops;
}
EXPORT_SYMBOL_GPL(alloc_io_pgtable_ops);

/*
 * It is the IOMMU driver's responsibility to ensure that the page table
 * is no longer accessible to the walker by this point.
 */
void free_io_pgtable_ops(struct io_pgtable_ops *ops)
{
	struct io_pgtable *iop;

	if (!ops)
		return;

	iop = io_pgtable_ops_to_pgtable(ops);
	io_pgtable_tlb_flush_all(iop);
	io_pgtable_init_table[iop->fmt]->free(iop);
}
EXPORT_SYMBOL_GPL(free_io_pgtable_ops);
