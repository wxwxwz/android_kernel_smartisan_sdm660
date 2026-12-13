/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * U3ProKernel mm/swap_ratio.c, adapted to the per-node swap lists.
 * The first two devices at the highest priority form a candidate pair. Quotas are
 * protected by swap_avail_lock, and never keep a device pointer on swapoff.
 */
#ifndef _MM_OSBORN_SWAP_RATIO_H
#define _MM_OSBORN_SWAP_RATIO_H

#ifdef CONFIG_ZRAM_OSBORN
#include <linux/sysctl.h>

#define OSBORN_PRIO_FIRST (SWAP_FLAG_PRIO_MASK - 9)
#define OSBORN_FAST_WRITES 1024U
#define OSBORN_SLOW_WRITES 256U

static int osborn_ratio = 100;
static int osborn_ratio_enable;

static const struct ctl_table osborn_swap_table[] = {
	{
		.procname = "swap_ratio",
		.data = &osborn_ratio,
		.maxlen = sizeof(osborn_ratio),
		.mode = 0644,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE_HUNDRED,
	},
	{
		.procname = "swap_ratio_enable",
		.data = &osborn_ratio_enable,
		.maxlen = sizeof(osborn_ratio_enable),
		.mode = 0644,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE,
	},
};

/* Indexed by swap type, reset on activation before publishing the device. */
static unsigned int write_pending[MAX_SWAPFILES];

static bool osborn_ratio_active(void)
{
	return READ_ONCE(osborn_ratio_enable) && READ_ONCE(osborn_ratio);
}

static void setup_swap_ratio(struct swap_info_struct *si, int prio)
{
	lockdep_assert_held(&swap_avail_lock);
	if (prio >= OSBORN_PRIO_FIRST && prio <= SWAP_FLAG_PRIO_MASK)
		write_pending[si->type] = si->flags & SWP_FAST ?
			OSBORN_FAST_WRITES : OSBORN_SLOW_WRITES;
}

static unsigned int *osborn_pick_swap(int node)
{
	struct plist_head *head = &swap_avail_heads[node];
	struct swap_info_struct *si, *first = NULL;
	unsigned int *fast, *slow, *left;
	unsigned int ratio;
	bool first_fast;

	lockdep_assert_held(&swap_avail_lock);
	if (!READ_ONCE(osborn_ratio_enable))
		return NULL;
	ratio = READ_ONCE(osborn_ratio);
	if (!ratio || ratio > 100)
		return NULL;

	plist_for_each_entry(si, head, avail_lists[node]) {
		if (!first) {
			if (si->prio < OSBORN_PRIO_FIRST || si->prio > SWAP_FLAG_PRIO_MASK)
				return NULL;
			first = si;
			continue;
		}

		/* Only the leading adjacent pair can be selected without
		 * bypassing a higher priority device or changing list order.
		 */
		if (first->prio != si->prio || !((first->flags ^ si->flags) & SWP_FAST))
			return NULL;
		first_fast = first->flags & SWP_FAST;
		fast = &write_pending[first_fast ? first->type : si->type];
		slow = &write_pending[first_fast ? si->type : first->type];
		if (!*fast && !*slow) {
			*fast = OSBORN_FAST_WRITES;
			*slow = OSBORN_FAST_WRITES * 100 / ratio - OSBORN_FAST_WRITES;
		}
		left = *fast ? fast : slow;
		if ((left == fast) != first_fast)
			plist_requeue(&first->avail_lists[node], head);
		return left;
	}
	return NULL;
}
#else
static inline bool osborn_ratio_active(void) { return false; }
static inline void setup_swap_ratio(struct swap_info_struct *si, int prio) { }
static inline unsigned int *osborn_pick_swap(int node) { return NULL; }
#endif
#endif
