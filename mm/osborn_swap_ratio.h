/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * U3ProKernel mm/swap_ratio.c, adapted to the per-node swap lists.
 * Consider only the current entry and its next sibling, without jumping ahead
 * to a lower priority. Choice and quotas are protected by swap_avail_lock.
 */
#ifndef _MM_OSBORN_SWAP_RATIO_H
#define _MM_OSBORN_SWAP_RATIO_H

#define OSBORN_FAST_WRITES 1024U

struct osborn_swap_pick {
	struct swap_info_struct *target;
	unsigned int *remaining;
	unsigned int *refill_fast;
	unsigned int *refill_slow;
	unsigned int slow_budget;
};

#ifdef CONFIG_ZRAM_OSBORN
#include <linux/sysctl.h>

#define OSBORN_PRIO_FIRST (SWAP_FLAG_PRIO_MASK - 9)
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

static unsigned int osborn_ratio_value(void)
{
	unsigned int ratio = READ_ONCE(osborn_ratio);

	return READ_ONCE(osborn_ratio_enable) && ratio <= 100 ? ratio : 0;
}

static void setup_swap_ratio(struct swap_info_struct *si, int prio)
{
	lockdep_assert_held(&swap_avail_lock);
	if (prio >= OSBORN_PRIO_FIRST && prio <= SWAP_FLAG_PRIO_MASK)
		write_pending[si->type] = si->flags & SWP_FAST ?
			OSBORN_FAST_WRITES : OSBORN_SLOW_WRITES;
}

static bool osborn_pick_swap(struct swap_info_struct *si, struct swap_info_struct *next,
			     int node, unsigned int ratio, bool large,
			     struct osborn_swap_pick *pick)
{
	struct plist_head *head = &swap_avail_heads[node];
	unsigned int *first = &write_pending[si->type];
	unsigned int *fast, *slow;
	bool first_fast;

	lockdep_assert_held(&swap_avail_lock);
	if (si->prio < OSBORN_PRIO_FIRST || si->prio > SWAP_FLAG_PRIO_MASK ||
	    list_is_last(&si->avail_lists[node].node_list, &head->node_list))
		return false;

	first_fast = si->flags & SWP_FAST;
	if (!large && first_fast && *first) {
		pick->remaining = first;
		return true;
	}

	/* The other lane must be adjacent, opposite and at this priority. */
	if (si->prio != next->prio || !((si->flags ^ next->flags) & SWP_FAST))
		return false;

	fast = &write_pending[first_fast ? si->type : next->type];
	slow = &write_pending[first_fast ? next->type : si->type];
	if (!*fast && !*slow) {
		pick->refill_fast = fast;
		pick->refill_slow = slow;
		pick->slow_budget = OSBORN_FAST_WRITES * 100 / ratio - OSBORN_FAST_WRITES;
	}
	pick->remaining = *fast || pick->refill_fast ? fast : slow;
	if (pick->remaining != first)
		pick->target = next;

	return true;
}
#else
static inline unsigned int osborn_ratio_value(void) { return 0; }
static inline void setup_swap_ratio(struct swap_info_struct *si, int prio) { }
static inline bool osborn_pick_swap(struct swap_info_struct *si, struct swap_info_struct *next,
				    int node, unsigned int ratio, bool large,
				    struct osborn_swap_pick *pick)
{
	return false;
}
#endif
#endif
