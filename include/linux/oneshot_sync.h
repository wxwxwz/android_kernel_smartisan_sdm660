/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ONESHOT_SYNC_H
#define _LINUX_ONESHOT_SYNC_H

#include <linux/errno.h>
#include <linux/types.h>
#include <uapi/linux/oneshot_sync.h>

struct oneshot_sync_timeline;
struct sync_file;

#ifdef CONFIG_ONESHOT_SYNC
/* The caller owns the timeline and serializes destruction against API calls.
 * Return a referenced sync_file. Install its file or release it with fput().
 */
struct oneshot_sync_timeline *oneshot_timeline_create(const char *name);
void oneshot_timeline_destroy(struct oneshot_sync_timeline *timeline);
struct sync_file *oneshot_fence_create(struct oneshot_sync_timeline *timeline,
				       const char *name);
int oneshot_fence_signal(struct oneshot_sync_timeline *timeline,
			 struct sync_file *sync);
#else
static inline struct oneshot_sync_timeline *oneshot_timeline_create(const char *name)
{
	return NULL;
}
static inline void oneshot_timeline_destroy(struct oneshot_sync_timeline *timeline) {}
static inline struct sync_file *oneshot_fence_create(struct oneshot_sync_timeline *timeline,
						     const char *name)
{
	return NULL;
}
static inline int oneshot_fence_signal(struct oneshot_sync_timeline *timeline,
				       struct sync_file *sync)
{
	return -EINVAL;
}
#endif
#endif
