/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_COMPAT_H
#define _LINUX_OSBORN_COMPAT_H

#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/plist.h>
#include <linux/radix-tree.h>
#include <linux/types.h>

#ifdef CONFIG_OSBORN_CORE_COMPAT
#define DECLARE_BITMAP_ARRAY(name, nr, bits) unsigned long name[nr][BITS_TO_LONGS(bits)]
#define plist_next_entry(pos, type, member) container_of(plist_next(pos), type, member)

struct rcu_sync;
void rcu_sync_enter_start(struct rcu_sync *rsp);

#ifdef CONFIG_TICK_ONESHOT
u64 jiffy_to_ktime_ns(u64 *now, u64 *jiffy_ktime_ns);
/* Access only while the per-CPU clockevent is stable. Do not retain it. */
ktime_t *get_next_event_cpu(unsigned int cpu);
#endif

enum zone_stat_item;
unsigned long global_page_state_snapshot(enum zone_stat_item item);

struct fast_hash_ops {
	u32 (*hash)(const void *data, u32 len, u32 seed);
	u32 (*hash2)(const u32 *data, u32 words, u32 seed);
};

/* As on the original ARM64 target, leave the generic hash pair in place. */
static inline void setup_arch_fast_hash(struct fast_hash_ops *ops)
{
}

u32 arch_fast_hash(const void *data, u32 len, u32 seed);
u32 arch_fast_hash2(const u32 *data, u32 words, u32 seed);

/* The release callback drops lock with spin_unlock(), not irqrestore. */
static inline int kref_put_spinlock_irqsave(struct kref *kref,
					     void (*release)(struct kref *),
					     spinlock_t *lock)
{
	unsigned long flags;

	if (!refcount_dec_and_lock_irqsave(&kref->refcount, lock, &flags))
		return 0;
	release(kref);
	local_irq_restore(flags);
	return 1;
}

/* As with radix_tree_gang_lookup(), the caller protects the returned items. */
unsigned int radix_tree_gang_lookup_index(const struct radix_tree_root *root,
					   void **results, unsigned long *indices,
					   unsigned long first, unsigned int max_items);
#endif
#endif
