/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DMABUF_OSBORN_ION_H
#define _DMABUF_OSBORN_ION_H

struct dma_buf;
struct dma_heap;
struct dma_heap_ops;

bool osborn_ion_heap_ops(const struct dma_heap_ops *ops, u32 flags);
struct dma_buf *osborn_ion_buffer_alloc(struct dma_heap *heap, size_t len, u32 flags);
unsigned long osborn_ion_buffer_flags(struct dma_buf *buf);

#ifdef CONFIG_DEBUG_FS
struct osborn_ion_totals {
	u64 allocated;
	u64 held;
};

void osborn_ion_handle_change(struct dma_buf *buf, bool add);
void osborn_ion_read_totals(struct osborn_ion_totals *totals);
#endif

int osborn_ion_cache_range(struct dma_buf *buf, unsigned int cmd,
			   unsigned int offset, unsigned int len);
bool osborn_ion_system_buffer(const struct dma_buf *buf);

#endif
