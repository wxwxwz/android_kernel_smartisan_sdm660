// SPDX-License-Identifier: GPL-2.0
/*
 * DMABUF System heap exporter
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019, 2020 Linaro Ltd.
 *
 * Portions based off of Andrew Davis' SRAM heap:
 * Copyright (C) 2019 Texas Instruments Incorporated - http://www.ti.com/
 *	Andrew F. Davis <afd@ti.com>
 */

#include <linux/dma-buf.h>
#include <linux/dma-direct.h>
#include <linux/dma-mapping.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/highmem.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/swiotlb.h>
#include <linux/vmalloc.h>

#ifdef CONFIG_DMABUF_OSBORN_ION
#include <asm/cacheflush.h>
#include <uapi/linux/msm_ion.h>
#endif
#include "../osborn_ion.h"

struct system_heap_buffer {
	struct dma_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct sg_table sg_table;
	int vmap_cnt;
	void *vaddr;

	bool uncached;
#ifdef CONFIG_DMABUF_OSBORN_ION
	u32 ion_flags;
#endif
#if defined(CONFIG_DMABUF_OSBORN_ION) && defined(CONFIG_DEBUG_FS)
	bool osborn_tracked;
	unsigned long osborn_handles;
#endif
};

struct dma_heap_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	bool mapped;

	bool uncached;
};

#define LOW_ORDER_GFP (GFP_HIGHUSER | __GFP_ZERO)
#define HIGH_ORDER_GFP  (((GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN \
				| __GFP_NORETRY) & ~__GFP_RECLAIM) \
				| __GFP_COMP)
static gfp_t order_flags[] = {HIGH_ORDER_GFP, HIGH_ORDER_GFP, LOW_ORDER_GFP};
/*
 * The selection of the orders used for allocation (1MB, 64K, 4K) is designed
 * to match with the sizes often found in IOMMUs. Using order 4 pages instead
 * of order 0 pages can significantly improve the performance of many IOMMUs
 * by reducing TLB pressure and time spent updating page tables.
 *
 * Note: When the order is 0, the minimum allocation is PAGE_SIZE. The possible
 * page sizes for ARM devices could be 4K, 16K and 64K.
 */
#define ORDER_1M (20 - PAGE_SHIFT)
#define ORDER_64K (16 - PAGE_SHIFT)
#define ORDER_FOR_PAGE_SIZE (0)
static const unsigned int orders[] = {ORDER_1M, ORDER_64K, ORDER_FOR_PAGE_SIZE};

#define NUM_ORDERS ARRAY_SIZE(orders)

static bool needs_swiotlb_bounce(struct device *dev, struct sg_table *table)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	struct scatterlist *sg;
	int i;

	for_each_sgtable_dma_sg(table, sg, i) {
		// SG_DMA_SWIOTLB is set only for dma-iommu, not for dma-direct
		if (domain && IS_ENABLED(CONFIG_NEED_SG_DMA_FLAGS)) {
			if (sg_dma_is_swiotlb(table->sgl))
				return true;
		} else {
			phys_addr_t paddr = domain ?
					    iommu_iova_to_phys(domain, sg_dma_address(sg)) :
					    dma_to_phys(dev, sg_dma_address(sg));
			if (swiotlb_find_pool(dev, paddr))
				return true;
		}
	}
	return false;
}

static int dup_sg_table(struct sg_table *from, struct sg_table *to)
{
	struct scatterlist *sg, *new_sg;
	int ret, i;

	ret = sg_alloc_table(to, from->orig_nents, GFP_KERNEL);
	if (ret)
		return ret;

	new_sg = to->sgl;
	for_each_sgtable_sg(from, sg, i) {
		sg_set_page(new_sg, sg_page(sg), sg->length, sg->offset);
		new_sg = sg_next(new_sg);
	}

	return 0;
}

static int system_heap_attach(struct dma_buf *dmabuf,
			      struct dma_buf_attachment *attachment)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = dup_sg_table(&buffer->sg_table, &a->table);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	a->mapped = false;
	a->uncached = buffer->uncached;
	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void system_heap_detach(struct dma_buf *dmabuf,
			       struct dma_buf_attachment *attachment)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *system_heap_map_dma_buf(struct dma_buf_attachment *attachment,
						enum dma_data_direction direction)
{
	struct dma_heap_attachment *a = attachment->priv;
	struct sg_table *table = &a->table;
	int attr = attachment->dma_map_attrs;
	int ret;

	if (a->uncached)
		attr |= DMA_ATTR_SKIP_CPU_SYNC;

	ret = dma_map_sgtable(attachment->dev, table, direction, attr);
	if (ret)
		return ERR_PTR(ret);

	if (a->uncached && needs_swiotlb_bounce(attachment->dev, table)) {
		pr_err("Cannot map uncached system heap buffer for %s, as it requires SWIOTLB",
			dev_name(attachment->dev));
		dma_unmap_sgtable(attachment->dev, table, direction, attr);
		return ERR_PTR(-EINVAL);
	}

	a->mapped = true;
	return table;
}

static void system_heap_unmap_dma_buf(struct dma_buf_attachment *attachment,
				      struct sg_table *table,
				      enum dma_data_direction direction)
{
	struct dma_heap_attachment *a = attachment->priv;
	int attr = attachment->dma_map_attrs;

	if (a->uncached)
		attr |= DMA_ATTR_SKIP_CPU_SYNC;
	a->mapped = false;
	dma_unmap_sgtable(attachment->dev, table, direction, attr);
}

static int system_heap_dma_buf_begin_cpu_access(struct dma_buf *dmabuf,
						enum dma_data_direction direction)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		invalidate_kernel_vmap_range(buffer->vaddr, buffer->len);

	if (!buffer->uncached) {
		list_for_each_entry(a, &buffer->attachments, list) {
			if (!a->mapped)
				continue;
			dma_sync_sgtable_for_cpu(a->dev, &a->table, direction);
		}
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static int system_heap_dma_buf_end_cpu_access(struct dma_buf *dmabuf,
					      enum dma_data_direction direction)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		flush_kernel_vmap_range(buffer->vaddr, buffer->len);

	if (!buffer->uncached) {
		list_for_each_entry(a, &buffer->attachments, list) {
			if (!a->mapped)
				continue;
			dma_sync_sgtable_for_device(a->dev, &a->table, direction);
		}
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static int system_heap_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct sg_table *table = &buffer->sg_table;
	unsigned long addr = vma->vm_start;
	struct sg_page_iter piter;
	int ret;

	if (buffer->uncached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	for_each_sgtable_page(table, &piter, vma->vm_pgoff) {
		struct page *page = sg_page_iter_page(&piter);

		ret = remap_pfn_range(vma, addr, page_to_pfn(page), PAGE_SIZE,
				      vma->vm_page_prot);
		if (ret)
			return ret;
		addr += PAGE_SIZE;
		if (addr >= vma->vm_end)
			return 0;
	}
	return 0;
}

struct pages_mem {
	struct page **pages;
	size_t size;
	void (*free_fn)(const void *addr);
};

static int __maybe_unused msm_ion_heap_alloc_pages_mem(struct pages_mem *mem)
{
	size_t count = mem->size >> PAGE_SHIFT;

	if (!count || count > UINT_MAX)
		return -EINVAL;

	mem->pages = kvmalloc_array(count, sizeof(*mem->pages), GFP_KERNEL);
	mem->free_fn = kvfree;
	return mem->pages ? 0 : -ENOMEM;
}

static void msm_ion_heap_free_pages_mem(struct pages_mem *mem)
{
	mem->free_fn(mem->pages);
}

static void *system_heap_do_vmap(struct system_heap_buffer *buffer)
{
	struct sg_table *table = &buffer->sg_table;
	struct pages_mem mem = { .size = PAGE_ALIGN(buffer->len) };
	size_t npages = mem.size >> PAGE_SHIFT;
	struct sg_page_iter piter;
	pgprot_t pgprot = PAGE_KERNEL;
	void *vaddr = ERR_PTR(-EINVAL);
	size_t i = 0;

#ifdef CONFIG_DMABUF_OSBORN_ION
	if (buffer->ion_flags) {
		int ret = msm_ion_heap_alloc_pages_mem(&mem);

		if (ret)
			return ERR_PTR(ret);
	} else
#endif
	{
		if (!npages || npages > UINT_MAX)
			return ERR_PTR(-EINVAL);
		mem.pages = vmalloc_array(npages, sizeof(*mem.pages));
		if (!mem.pages)
			return ERR_PTR(-ENOMEM);
		mem.free_fn = vfree;
	}

	if (buffer->uncached)
		pgprot = pgprot_writecombine(PAGE_KERNEL);

	for_each_sgtable_page(table, &piter, 0) {
		if (WARN_ON_ONCE(i >= npages))
			goto out;
		mem.pages[i++] = sg_page_iter_page(&piter);
	}
	if (WARN_ON_ONCE(i != npages))
		goto out;

	vaddr = vmap(mem.pages, npages, VM_MAP, pgprot);
	if (!vaddr)
		vaddr = ERR_PTR(-ENOMEM);
out:
	msm_ion_heap_free_pages_mem(&mem);
	return vaddr;
}

static int system_heap_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	void *vaddr;
	int ret = 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt) {
		buffer->vmap_cnt++;
		iosys_map_set_vaddr(map, buffer->vaddr);
		goto out;
	}

	vaddr = system_heap_do_vmap(buffer);
	if (IS_ERR(vaddr)) {
		ret = PTR_ERR(vaddr);
		goto out;
	}

	buffer->vaddr = vaddr;
	buffer->vmap_cnt++;
	iosys_map_set_vaddr(map, buffer->vaddr);
out:
	mutex_unlock(&buffer->lock);

	return ret;
}

static void system_heap_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct system_heap_buffer *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	if (!--buffer->vmap_cnt) {
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}
	mutex_unlock(&buffer->lock);
	iosys_map_clear(map);
}

#if defined(CONFIG_DMABUF_OSBORN_ION) && defined(CONFIG_DEBUG_FS)
/*
 * Count only buffers visible to the legacy system heap. A shared fd can
 * outlive all ION handles; keep its bytes charged until DMA-BUF release.
 * No callback or lock acquisition is allowed inside the stats lock.
 */
static DEFINE_SPINLOCK(osborn_ion_stats_lock);
static struct osborn_ion_totals osborn_stats;

void osborn_ion_handle_change(struct dma_buf *buf, bool add)
{
	struct system_heap_buffer *buffer;

	if (WARN_ON_ONCE(!osborn_ion_system_buffer(buf)))
		return;
	buffer = buf->priv;
	guard(spinlock)(&osborn_ion_stats_lock);
	if (add) {
		if (!buffer->osborn_tracked) {
			osborn_stats.allocated += buffer->len;
			buffer->osborn_tracked = true;
		}
		if (!buffer->osborn_handles++)
			osborn_stats.held += buffer->len;
	} else {
		if (WARN_ON_ONCE(!buffer->osborn_handles))
			return;
		if (!--buffer->osborn_handles)
			osborn_stats.held -= buffer->len;
	}
}

static void osborn_ion_release_stats(struct system_heap_buffer *buffer)
{
	if (!buffer->osborn_tracked)
		return;
	guard(spinlock)(&osborn_ion_stats_lock);
	if (WARN_ON_ONCE(buffer->osborn_handles))
		osborn_stats.held -= buffer->len;
	osborn_stats.allocated -= buffer->len;
}

void osborn_ion_read_totals(struct osborn_ion_totals *totals)
{
	guard(spinlock)(&osborn_ion_stats_lock);
	*totals = osborn_stats;
}
#endif

static void system_heap_dma_buf_release(struct dma_buf *dmabuf)
{
	struct system_heap_buffer *buffer = dmabuf->priv;
	struct sg_table *table;
	struct scatterlist *sg;
	int i;

#if defined(CONFIG_DMABUF_OSBORN_ION) && defined(CONFIG_DEBUG_FS)
	osborn_ion_release_stats(buffer);
#endif
	table = &buffer->sg_table;
	for_each_sgtable_sg(table, sg, i) {
		struct page *page = sg_page(sg);

		__free_pages(page, compound_order(page));
	}
	sg_free_table(table);
	kfree(buffer);
}

static const struct dma_buf_ops system_heap_buf_ops = {
	.attach = system_heap_attach,
	.detach = system_heap_detach,
	.map_dma_buf = system_heap_map_dma_buf,
	.unmap_dma_buf = system_heap_unmap_dma_buf,
	.begin_cpu_access = system_heap_dma_buf_begin_cpu_access,
	.end_cpu_access = system_heap_dma_buf_end_cpu_access,
	.mmap = system_heap_mmap,
	.vmap = system_heap_vmap,
	.vunmap = system_heap_vunmap,
	.release = system_heap_dma_buf_release,
};

#ifdef CONFIG_DMABUF_OSBORN_ION
/*
 * The original MSM ioctls operate on the backing pages even before a
 * device attaches. This heap has no partial DMA-BUF CPU access callbacks.
 * Use only the immutable, original SG entries, never an IOVA or a user VA.
 */
int osborn_ion_cache_range(struct dma_buf *buf, unsigned int cmd,
			   unsigned int offset, unsigned int len)
{
	struct system_heap_buffer *buffer;
	void (*op)(unsigned long, unsigned long);
	struct scatterlist *sg;
	int i;

	if (!osborn_ion_system_buffer(buf))
		return -EINVAL;
	buffer = buf->priv;
	if (offset > buffer->len || len > buffer->len - offset)
		return -EINVAL;

	switch (cmd) {
	case ION_IOC_CLEAN_CACHES:
		op = dcache_clean_poc;
		break;
	case ION_IOC_INV_CACHES:
		op = dcache_inval_poc;
		break;
	case ION_IOC_CLEAN_INV_CACHES:
		op = dcache_clean_inval_poc;
		break;
	default:
		return -ENOTTY;
	}
	if (buffer->uncached || !len)
		return 0;

	mutex_lock(&buffer->lock);
	for_each_sgtable_sg(&buffer->sg_table, sg, i) {
		unsigned long start;
		unsigned int size;

		if (offset >= sg->length) {
			offset -= sg->length;
			continue;
		}
		size = min(len, sg->length - offset);
		start = (unsigned long)sg_virt(sg) + offset;
		op(start, start + size);
		len -= size;
		if (!len)
			break;
		offset = 0;
		cond_resched();
	}
	mutex_unlock(&buffer->lock);
	return len ? -EINVAL : 0;
}

unsigned long osborn_ion_buffer_flags(struct dma_buf *buf)
{
	struct system_heap_buffer *buffer = buf->priv;

	/* Native system-heap imports do not carry legacy allocation flags. */
	if (buffer->ion_flags)
		return buffer->ion_flags;
	return ION_FLAG_CACHED_NEEDS_SYNC | (buffer->uncached ? 0 : ION_FLAG_CACHED);
}

bool osborn_ion_system_buffer(const struct dma_buf *buf)
{
	return buf->ops == &system_heap_buf_ops;
}
#endif

static struct page *alloc_largest_available(unsigned long size,
					    unsigned int max_order)
{
	struct page *page;
	int i;

	for (i = 0; i < NUM_ORDERS; i++) {
		if (size < (PAGE_SIZE << orders[i]))
			continue;
		if (max_order < orders[i])
			continue;

		page = alloc_pages(order_flags[i], orders[i]);
		if (!page)
			continue;
		return page;
	}
	return NULL;
}

#ifdef CONFIG_DMABUF_OSBORN_ION
static struct page *ion_alloc_largest_available(unsigned long size, unsigned int max_order)
{
	static const unsigned int ion_orders[] = { 21 - PAGE_SHIFT, ORDER_1M, ORDER_64K, 0 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ion_orders); i++) {
		unsigned int order = ion_orders[i];
		struct page *page;

		if (order > max_order || (PAGE_SIZE << order) > size)
			continue;
		/* Keep zero-on-allocation even for uncached or forced buffers. */
		page = alloc_pages(order ? HIGH_ORDER_GFP : LOW_ORDER_GFP | __GFP_NOWARN, order);
		if (page)
			return page;
	}
	return NULL;
}
#endif

static struct dma_buf *system_heap_do_allocate(struct dma_heap *heap,
					       unsigned long len,
					       u32 fd_flags,
					       u64 heap_flags,
					       bool uncached)
{
	struct system_heap_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	unsigned long size_remaining = len;
	unsigned int max_order = orders[0];
	struct dma_buf *dmabuf;
	struct sg_table *table;
	struct scatterlist *sg;
	struct list_head pages;
	struct page *page, *tmp_page;
	int i, ret = -ENOMEM;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->heap = heap;
	buffer->len = len;
	buffer->uncached = uncached;
#ifdef CONFIG_DMABUF_OSBORN_ION
	buffer->ion_flags = heap_flags;
	if (buffer->ion_flags)
		max_order = IS_ENABLED(CONFIG_ALLOC_BUFFERS_IN_4K_CHUNKS) ? 0 : 21 - PAGE_SHIFT;
#endif

	INIT_LIST_HEAD(&pages);
	i = 0;
	while (size_remaining > 0) {
		/*
		 * Avoid trying to allocate memory if the process
		 * has been killed by SIGKILL
		 */
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto free_buffer;
		}

#ifdef CONFIG_DMABUF_OSBORN_ION
		if (buffer->ion_flags)
			page = ion_alloc_largest_available(size_remaining, max_order);
		else
#endif
			page = alloc_largest_available(size_remaining, max_order);
		if (!page)
			goto free_buffer;

		list_add_tail(&page->lru, &pages);
		size_remaining -= page_size(page);
		max_order = compound_order(page);
		i++;
	}

	table = &buffer->sg_table;
	if (sg_alloc_table(table, i, GFP_KERNEL))
		goto free_buffer;

	sg = table->sgl;
	list_for_each_entry_safe(page, tmp_page, &pages, lru) {
		sg_set_page(sg, page, page_size(page), 0);
		sg = sg_next(sg);
		list_del(&page->lru);
	}

	/*
	 * For uncached buffers, we need to initially flush cpu cache, since
	 * the __GFP_ZERO on the allocation means the zeroing was done by the
	 * cpu and thus it is likely cached. Map (and implicitly flush) and
	 * unmap it now so we don't get corruption later on.
	 */
	if (buffer->uncached) {
		ret = dma_map_sgtable(dma_heap_get_dev(heap), table, DMA_BIDIRECTIONAL, 0);
		if (ret)
			goto free_pages;
		dma_unmap_sgtable(dma_heap_get_dev(heap), table, DMA_BIDIRECTIONAL, 0);
	}

	/* create the dmabuf */
	exp_info.exp_name = dma_heap_get_name(heap);
	exp_info.ops = &system_heap_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto free_pages;
	}

	return dmabuf;

free_pages:
	for_each_sgtable_sg(table, sg, i) {
		struct page *p = sg_page(sg);

		__free_pages(p, compound_order(p));
	}
	sg_free_table(table);
free_buffer:
	list_for_each_entry_safe(page, tmp_page, &pages, lru)
		__free_pages(page, compound_order(page));
	kfree(buffer);

	return ERR_PTR(ret);
}

static struct dma_buf *system_heap_allocate(struct dma_heap *heap,
					    unsigned long len,
					    u32 fd_flags,
					    u64 heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags, false);
}

static const struct dma_heap_ops system_heap_ops = {
	.allocate = system_heap_allocate,
};

static struct dma_buf *system_uncached_heap_allocate(struct dma_heap *heap,
						     unsigned long len,
						     u32 fd_flags,
						     u64 heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags, true);
}

/* Dummy function to be used until we can call coerce_mask_and_coherent */
static struct dma_buf *system_uncached_heap_not_initialized(struct dma_heap *heap,
							    unsigned long len,
							    u32 fd_flags,
							    u64 heap_flags)
{
	return ERR_PTR(-EBUSY);
}

static struct dma_heap_ops system_uncached_heap_ops = {
	/* After system_heap_create is complete, we will swap this */
	.allocate = system_uncached_heap_not_initialized,
};

#ifdef CONFIG_DMABUF_OSBORN_ION
bool osborn_ion_heap_ops(const struct dma_heap_ops *ops, u32 flags)
{
	return ops == (flags & ION_FLAG_CACHED ? &system_heap_ops : &system_uncached_heap_ops);
}
#endif

static int __init system_heap_create(void)
{
	struct dma_heap_export_info exp_info;
	struct dma_heap *sys_uncached_heap;
	struct dma_heap *sys_heap;

	exp_info.name = "system";
	exp_info.ops = &system_heap_ops;
	exp_info.priv = NULL;

	sys_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_heap))
		return PTR_ERR(sys_heap);

	exp_info.name = "system-uncached";
	exp_info.ops = &system_uncached_heap_ops;
	exp_info.priv = NULL;

	sys_uncached_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_uncached_heap))
		return PTR_ERR(sys_uncached_heap);

	dma_coerce_mask_and_coherent(dma_heap_get_dev(sys_uncached_heap), DMA_BIT_MASK(64));
	mb(); /* make sure we only set allocate after dma_mask is set */
	system_uncached_heap_ops.allocate = system_uncached_heap_allocate;

	return 0;
}
module_init(system_heap_create);
MODULE_LICENSE("GPL v2");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");
