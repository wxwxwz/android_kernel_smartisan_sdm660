/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * U3ProKernel mm/swap_ratio.c, adapted to the per-node swap lists.
 * Only a pair at the highest eligible priority participates. Quotas are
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

struct osborn_quota {
	unsigned int fast, slow;
};

static struct osborn_quota osborn_quotas[10];

static bool osborn_ratio_active(void)
{
	return READ_ONCE(osborn_ratio_enable) && READ_ONCE(osborn_ratio);
}

static void osborn_reset_quota(int prio)
{
	if (prio >= OSBORN_PRIO_FIRST && prio <= SWAP_FLAG_PRIO_MASK)
		osborn_quotas[prio - OSBORN_PRIO_FIRST] =
			(struct osborn_quota){ OSBORN_FAST_WRITES, OSBORN_SLOW_WRITES };
}

static bool osborn_choose_fast(struct osborn_quota *q, unsigned int ratio,
			       unsigned int pages)
{
	unsigned int *left;

	if (!q->fast && !q->slow) {
		q->fast = OSBORN_FAST_WRITES;
		q->slow = OSBORN_FAST_WRITES * 100 / ratio - OSBORN_FAST_WRITES;
	}
	left = q->fast ? &q->fast : &q->slow;
	*left -= min(*left, pages);
	return left == &q->fast;
}

static void osborn_pick_swap(int node, unsigned int order)
{
	struct plist_head *head = &swap_avail_heads[node];
	struct swap_info_struct *si, *first = NULL, *second = NULL;
	struct osborn_quota *q;
	unsigned int ratio;
	bool fast;

	lockdep_assert_held(&swap_avail_lock);
	if (!READ_ONCE(osborn_ratio_enable))
		return;
	ratio = READ_ONCE(osborn_ratio);
	if (!ratio || ratio > 100)
		return;
	plist_for_each_entry(si, head, avail_lists[node]) {
		if (!first) {
			if (si->prio < OSBORN_PRIO_FIRST || si->prio > SWAP_FLAG_PRIO_MASK)
				return;
			first = si;
		} else if (first->prio != si->prio) {
			break;
		} else if (!second) {
			second = si;
		} else {
			return;
		}
	}
	if (!second)
		return;
	fast = osborn_zram_swap(first);
	if (fast == osborn_zram_swap(second))
		return;

	q = &osborn_quotas[first->prio - OSBORN_PRIO_FIRST];
	if (osborn_choose_fast(q, ratio, 1U << order) != fast)
		plist_requeue(&first->avail_lists[node], head);
}
#else
static inline bool osborn_ratio_active(void) { return false; }
static inline void osborn_reset_quota(int prio) { }
static inline void osborn_pick_swap(int node, unsigned int order) { }
#endif
#endif
