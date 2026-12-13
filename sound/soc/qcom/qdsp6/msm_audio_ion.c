// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2013-2017, The Linux Foundation. All rights reserved.

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/msm_audio_ion.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <uapi/linux/msm_ion.h>

#define MSM_AUDIO_SMMU_SID_OFFSET 32

struct msm_audio_alloc_data {
	struct list_head list;
	struct ion_client *client;
	struct ion_handle *handle;
	struct dma_buf *dma_buf;
	struct dma_buf_attachment *attach;
	struct sg_table *table;
	dma_addr_t phys;
	unsigned int users;
};

static DEFINE_MUTEX(list_mutex);
static LIST_HEAD(alloc_list);
static struct device *cb_dev;
static dma_addr_t smmu_sid_bits;

static void msm_audio_dma_buf_detach(struct msm_audio_alloc_data *data)
{
	lockdep_assert_held(&list_mutex);
	if (!data->table)
		return;
	dma_buf_unmap_attachment_unlocked(data->attach, data->table, DMA_BIDIRECTIONAL);
	dma_buf_detach(data->dma_buf, data->attach);
	dma_buf_put(data->dma_buf);
	data->table = NULL;
}

static void msm_audio_dma_buf_unmap(struct msm_audio_alloc_data *data)
{
	msm_audio_dma_buf_detach(data);
	list_del(&data->list);
	kfree(data);
}

static void msm_audio_ion_remove(void *dev)
{
	struct msm_audio_alloc_data *data, *tmp;

	guard(mutex)(&list_mutex);
	if (cb_dev != dev)
		return;
	cb_dev = NULL;
	/* Leave CPU references for the client to release after unbind. */
	list_for_each_entry_safe(data, tmp, &alloc_list, list)
		msm_audio_dma_buf_detach(data);
}

/* The Q6ASM DAI already owns the LPASS context bank in the SDM6xx DT. */
int msm_audio_smmu_init(struct device *dev, u32 sid)
{
	struct iommu_domain *domain;

	if (!dev || !of_machine_is_compatible("smartisan,osborn") || sid > 0xf ||
	    !of_device_is_compatible(dev->of_node, "qcom,q6asm-dais"))
		return -EINVAL;
	domain = iommu_get_domain_for_dev(dev);
	if (!domain || !iommu_is_dma_domain(domain))
		return -ENODEV;

	scoped_guard(mutex, &list_mutex) {
		if (cb_dev)
			return -EBUSY;
		cb_dev = dev;
		smmu_sid_bits = (dma_addr_t)sid << MSM_AUDIO_SMMU_SID_OFFSET;
	}
	return devm_add_action_or_reset(dev, msm_audio_ion_remove, dev);
}
EXPORT_SYMBOL_GPL(msm_audio_smmu_init);

bool msm_audio_ion_is_smmu_available(void)
{
	guard(mutex)(&list_mutex);
	return !!cb_dev;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_is_smmu_available);

u32 msm_audio_populate_upper_32_bits(ion_phys_addr_t pa)
{
	return upper_32_bits(pa);
}
EXPORT_SYMBOL_GPL(msm_audio_populate_upper_32_bits);

static struct msm_audio_alloc_data *msm_audio_dma_buf_find(struct ion_client *client,
							   struct ion_handle *handle)
{
	struct msm_audio_alloc_data *data;

	lockdep_assert_held(&list_mutex);
	list_for_each_entry(data, &alloc_list, list)
		if (data->client == client && data->handle == handle)
			return data;
	return NULL;
}

/* The DSP sees one linear IOVA with the stream ID in the upper word.
 * Validate the DMA segments, never derive an address from the backing pages.
 */
static int msm_audio_ion_get_phys(struct msm_audio_alloc_data *data)
{
	struct scatterlist *sg;
	dma_addr_t next, start;
	unsigned int i;

	if (!data->table->nents)
		return -EINVAL;
	start = sg_dma_address(data->table->sgl);
	if (!IS_ALIGNED(start, PAGE_SIZE) || start > U32_MAX ||
	    data->dma_buf->size > BIT_ULL(32) - start)
		return -ERANGE;

	next = start;
	for_each_sgtable_dma_sg(data->table, sg, i) {
		if (sg_dma_address(sg) != next || !sg_dma_len(sg) ||
		    sg_dma_len(sg) > data->dma_buf->size - (next - start))
			return -ERANGE;
		next += sg_dma_len(sg);
	}
	if (next - start != data->dma_buf->size)
		return -ERANGE;
	data->phys = start | smmu_sid_bits;
	return 0;
}

static struct msm_audio_alloc_data *msm_audio_dma_buf_map(struct ion_client *client,
							  struct ion_handle *handle)
{
	struct msm_audio_alloc_data *data;
	int ret;

	lockdep_assert_held(&list_mutex);
	if (!cb_dev)
		return ERR_PTR(-ENODEV);
	data = msm_audio_dma_buf_find(client, handle);
	if (data) {
		if (!data->table)
			return ERR_PTR(-ENODEV);
		if (data->users == UINT_MAX)
			return ERR_PTR(-EOVERFLOW);
		data->users++;
		return data;
	}
	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return ERR_PTR(-ENOMEM);
	data->client = client;
	data->handle = handle;
	data->users = 1;
	data->dma_buf = ion_share_dma_buf(client, handle);
	if (IS_ERR(data->dma_buf)) {
		ret = PTR_ERR(data->dma_buf);
		goto free;
	}
	data->attach = dma_buf_attach(data->dma_buf, cb_dev);
	if (IS_ERR(data->attach)) {
		ret = PTR_ERR(data->attach);
		goto put;
	}
	data->table = dma_buf_map_attachment_unlocked(data->attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(data->table)) {
		ret = PTR_ERR(data->table);
		goto detach;
	}
	ret = msm_audio_ion_get_phys(data);
	if (ret)
		goto unmap;
	list_add_tail(&data->list, &alloc_list);
	return data;
unmap:
	dma_buf_unmap_attachment_unlocked(data->attach, data->table, DMA_BIDIRECTIONAL);
detach:
	dma_buf_detach(data->dma_buf, data->attach);
put:
	dma_buf_put(data->dma_buf);
free:
	kfree(data);
	return ERR_PTR(ret);
}

struct ion_client *msm_audio_ion_client_create(const char *name)
{
	return msm_ion_client_create(name);
}
EXPORT_SYMBOL_GPL(msm_audio_ion_client_create);

void msm_audio_ion_client_destroy(struct ion_client *client)
{
	struct msm_audio_alloc_data *data, *tmp;

	if (IS_ERR_OR_NULL(client))
		return;
	scoped_guard(mutex, &list_mutex) {
		list_for_each_entry_safe(data, tmp, &alloc_list, list)
			if (data->client == client)
				msm_audio_dma_buf_unmap(data);
	}
	ion_client_destroy(client);
}
EXPORT_SYMBOL_GPL(msm_audio_ion_client_destroy);

static int msm_audio_ion_add_allocation(struct ion_client *client, struct ion_handle *handle,
					unsigned long *ionflag, size_t bufsz,
					ion_phys_addr_t *paddr, size_t *pa_len, void **vaddr)
{
	struct msm_audio_alloc_data *data;
	unsigned long flags;
	void *addr;
	size_t len;
	int ret;

	ret = ion_handle_get_size(client, handle, &len);
	if (ret)
		return ret;
	if (bufsz > len)
		return -EINVAL;
	ret = ion_handle_get_flags(client, handle, &flags);
	if (ret)
		return ret;
	addr = ion_map_kernel(client, handle);
	if (IS_ERR(addr))
		return PTR_ERR(addr);

	guard(mutex)(&list_mutex);
	data = msm_audio_dma_buf_map(client, handle);
	if (IS_ERR(data)) {
		ion_unmap_kernel(client, handle);
		return PTR_ERR(data);
	}
	if (ionflag)
		*ionflag = flags;
	*paddr = data->phys;
	*pa_len = len;
	*vaddr = addr;
	return 0;
}

int msm_audio_ion_alloc(const char *name, struct ion_client **client, struct ion_handle **handle,
			size_t bufsz, ion_phys_addr_t *paddr, size_t *pa_len, void **vaddr)
{
	struct ion_client *c;
	struct ion_handle *h;
	int ret;

	if (!name || !client || !handle || !bufsz || !paddr || !pa_len || !vaddr)
		return -EINVAL;
	if (!msm_audio_ion_is_smmu_available())
		return -ENODEV;
	c = msm_audio_ion_client_create(name);
	if (IS_ERR(c))
		return PTR_ERR(c);
	/* Osborn exposes only the zeroed, uncached system heap to this path. */
	h = ion_alloc(c, bufsz, SZ_4K, ION_HEAP(ION_SYSTEM_HEAP_ID), 0);
	if (IS_ERR(h)) {
		ret = PTR_ERR(h);
		goto destroy;
	}
	ret = msm_audio_ion_add_allocation(c, h, NULL, bufsz, paddr, pa_len, vaddr);
	if (ret) {
		ion_free(c, h);
		goto destroy;
	}
	*client = c;
	*handle = h;
	return 0;
destroy:
	msm_audio_ion_client_destroy(c);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_alloc);

int msm_audio_ion_import_legacy(const char *name, struct ion_client *client,
				struct ion_handle **handle, int fd, unsigned long *ionflag,
				size_t bufsz, ion_phys_addr_t *paddr, size_t *pa_len, void **vaddr)
{
	struct ion_handle *h;
	int ret;

	if (!name || IS_ERR_OR_NULL(client) || !handle || !paddr || !pa_len || !vaddr)
		return -EINVAL;
	h = ion_import_dma_buf(client, fd);
	if (IS_ERR(h))
		return PTR_ERR(h);
	ret = msm_audio_ion_add_allocation(client, h, ionflag, bufsz, paddr, pa_len, vaddr);
	if (ret) {
		ion_free(client, h);
		return ret;
	}
	*handle = h;
	return 0;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_import_legacy);

int msm_audio_ion_import(const char *name, struct ion_client **client, struct ion_handle **handle,
			 int fd, unsigned long *ionflag, size_t bufsz, ion_phys_addr_t *paddr,
			 size_t *pa_len, void **vaddr)
{
	struct ion_client *c;
	int ret;

	if (!client)
		return -EINVAL;
	c = msm_audio_ion_client_create(name);
	if (IS_ERR(c))
		return PTR_ERR(c);
	ret = msm_audio_ion_import_legacy(name, c, handle, fd, ionflag, bufsz,
					  paddr, pa_len, vaddr);
	if (ret) {
		msm_audio_ion_client_destroy(c);
		return ret;
	}
	*client = c;
	return 0;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_import);

int msm_audio_ion_free_legacy(struct ion_client *client, struct ion_handle *handle)
{
	struct msm_audio_alloc_data *data;

	guard(mutex)(&list_mutex);
	data = msm_audio_dma_buf_find(client, handle);
	if (!data)
		return -EINVAL;
	if (!--data->users)
		msm_audio_dma_buf_unmap(data);
	ion_unmap_kernel(client, handle);
	ion_free(client, handle);
	return 0;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_free_legacy);

int msm_audio_ion_free(struct ion_client *client, struct ion_handle *handle)
{
	int ret = msm_audio_ion_free_legacy(client, handle);

	if (!ret)
		msm_audio_ion_client_destroy(client);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_free);

int msm_audio_ion_mmap(struct audio_buffer *ab, struct vm_area_struct *vma)
{
	struct dma_buf *buf;
	int ret;

	if (!ab || !vma || !ab->client || !ab->handle)
		return -EINVAL;
	buf = ion_share_dma_buf(ab->client, ab->handle);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	ret = dma_buf_mmap(buf, vma, vma->vm_pgoff);
	dma_buf_put(buf);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_audio_ion_mmap);

int msm_audio_ion_cache_operations(struct audio_buffer *abuff, int cache_op)
{
	unsigned long flags;
	int ret;

	if (!abuff || !abuff->client || !abuff->handle)
		return -EINVAL;
	ret = ion_handle_get_flags(abuff->client, abuff->handle, &flags);
	if (ret || !(flags & ION_FLAG_CACHED))
		return ret;
	return msm_ion_do_cache_op(abuff->client, abuff->handle, abuff->data,
				   abuff->size, cache_op);
}
EXPORT_SYMBOL_GPL(msm_audio_ion_cache_operations);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Osborn Q6ASM ION mappings");
MODULE_LICENSE("GPL");
