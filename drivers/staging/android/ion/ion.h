/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2011 Google, Inc. */
#ifndef _LINUX_ION_H
#define _LINUX_ION_H

#include <linux/err.h>
#include <uapi/linux/ion.h>

struct ion_device;
struct ion_client;
struct ion_handle;
struct dma_buf;

#define ion_phys_addr_t dma_addr_t

struct ion_platform_heap {
	enum ion_heap_type type;
	unsigned int id;
	const char *name;
	ion_phys_addr_t base;
	size_t size;
	unsigned int has_outer_cache;
	void *extra_data;
	ion_phys_addr_t align;
	void *priv;
};

struct ion_platform_data {
	unsigned int has_outer_cache;
	int nr;
	struct ion_platform_heap *heaps;
};

#ifdef CONFIG_DMABUF_OSBORN_ION
/* Kernel clients have a private ID space. Quiesce callers before destroy. */
struct ion_client *msm_ion_client_create(const char *name);
void ion_client_destroy(struct ion_client *client);
struct ion_handle *ion_alloc(struct ion_client *client, size_t len, size_t align,
			     unsigned int heap_id_mask, unsigned int flags);
void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle);
void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle);
void ion_free(struct ion_client *client, struct ion_handle *handle);
struct ion_handle *ion_import_dma_buf(struct ion_client *client, int fd);
struct dma_buf *ion_share_dma_buf(struct ion_client *client, struct ion_handle *handle);
int ion_share_dma_buf_fd(struct ion_client *client, struct ion_handle *handle);
struct ion_handle *ion_handle_get_by_id(struct ion_client *client, int id);
int ion_handle_put(struct ion_handle *handle);
int ion_handle_get_flags(struct ion_client *client, struct ion_handle *handle,
			 unsigned long *flags);
int ion_handle_get_size(struct ion_client *client, struct ion_handle *handle, size_t *size);
int msm_ion_do_cache_op(struct ion_client *client, struct ion_handle *handle,
			void *vaddr, unsigned long len, unsigned int cmd);
int msm_ion_do_cache_offset_op(struct ion_client *client, struct ion_handle *handle,
			       void *vaddr, unsigned int offset, unsigned long len,
			       unsigned int cmd);
#else
static inline struct ion_client *msm_ion_client_create(const char *name)
{
	return ERR_PTR(-ENODEV);
}

static inline void ion_client_destroy(struct ion_client *client)
{
}

static inline struct ion_handle *ion_alloc(struct ion_client *client, size_t len, size_t align,
					   unsigned int heap_id_mask, unsigned int flags)
{
	return ERR_PTR(-ENODEV);
}

static inline void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle)
{
	return ERR_PTR(-ENODEV);
}

static inline void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle)
{
}

static inline void ion_free(struct ion_client *client, struct ion_handle *handle)
{
}

static inline struct ion_handle *ion_import_dma_buf(struct ion_client *client, int fd)
{
	return ERR_PTR(-ENODEV);
}

static inline struct dma_buf *ion_share_dma_buf(struct ion_client *client,
						struct ion_handle *handle)
{
	return ERR_PTR(-ENODEV);
}

static inline int ion_share_dma_buf_fd(struct ion_client *client, struct ion_handle *handle)
{
	return -ENODEV;
}

static inline struct ion_handle *ion_handle_get_by_id(struct ion_client *client, int id)
{
	return ERR_PTR(-ENODEV);
}

static inline int ion_handle_put(struct ion_handle *handle)
{
	return -ENODEV;
}

static inline int ion_handle_get_flags(struct ion_client *client, struct ion_handle *handle,
				       unsigned long *flags)
{
	return -ENODEV;
}

static inline int ion_handle_get_size(struct ion_client *client, struct ion_handle *handle,
				      size_t *size)
{
	return -ENODEV;
}

static inline int msm_ion_do_cache_op(struct ion_client *client, struct ion_handle *handle,
				      void *vaddr, unsigned long len, unsigned int cmd)
{
	return -ENODEV;
}

static inline int msm_ion_do_cache_offset_op(struct ion_client *client, struct ion_handle *handle,
					     void *vaddr, unsigned int offset, unsigned long len,
					     unsigned int cmd)
{
	return -ENODEV;
}

static inline void ion_reserve(struct ion_platform_data *data)
{
}

static inline struct ion_client *ion_client_create(struct ion_device *dev,
						   unsigned int heap_id_mask, const char *name)
{
	return ERR_PTR(-ENODEV);
}

static inline int ion_phys(struct ion_client *client, struct ion_handle *handle,
			   ion_phys_addr_t *addr, size_t *len)
{
	return -ENODEV;
}

static inline struct sg_table *ion_sg_table(struct ion_client *client, struct ion_handle *handle)
{
	return ERR_PTR(-ENODEV);
}
#endif /* CONFIG_DMABUF_OSBORN_ION */

#endif /* _LINUX_ION_H */
