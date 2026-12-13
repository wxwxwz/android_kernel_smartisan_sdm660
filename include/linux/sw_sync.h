/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SW_SYNC_H
#define _LINUX_SW_SYNC_H

#include <linux/types.h>
#include <uapi/linux/sw_sync.h>

struct dma_fence;
struct sync_timeline;

#if defined(CONFIG_OSBORN_LEGACY_SYNC) && defined(CONFIG_SW_SYNC)
/* The owner must stop creating points and advancing before destroy. */
struct sync_timeline *sw_sync_timeline_create(const char *name);
void sw_sync_timeline_inc(struct sync_timeline *timeline, u32 inc);
void sw_sync_timeline_destroy(struct sync_timeline *timeline);
/* Returns a referenced fence, or NULL. The caller drops it with dma_fence_put. */
struct dma_fence *sw_sync_pt_create(struct sync_timeline *timeline, u32 seqno);
#endif
#endif
