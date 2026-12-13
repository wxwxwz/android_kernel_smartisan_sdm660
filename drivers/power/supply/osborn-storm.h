/* SPDX-License-Identifier: GPL-2.0-only */
/* Based on Qualcomm storm-watch.c, Copyright (c) 2016-2017 The Linux Foundation. */
#ifndef _OSBORN_STORM_H
#define _OSBORN_STORM_H

#define OSBORN_STORM_PERIOD_MS	1000
#define OSBORN_WEAK_COUNT	8
#define OSBORN_BOOST_COUNT	3
#define OSBORN_BOOST_HOLD_MS	750
#define OSBORN_WEAK_ICL_UA	500000U

/* The caller serializes events, cable changes, and policy snapshots. */
struct osborn_storm {
	s64 last_ns;
	s64 hold_until_ns;
	unsigned int count;
	bool weak;
};

enum osborn_storm_event {
	OSBORN_STABLE,
	OSBORN_WEAK,
	OSBORN_BOOST,
};

static inline enum osborn_storm_event
osborn_storm_sample(struct osborn_storm *watch, s64 now_ns)
{
	unsigned int threshold = watch->weak ? OSBORN_BOOST_COUNT : OSBORN_WEAK_COUNT;

	/* Count short inter-event intervals, not events in a sliding window. */
	if (now_ns - watch->last_ns < OSBORN_STORM_PERIOD_MS * NSEC_PER_MSEC)
		watch->count++;
	else
		watch->count = 0;
	watch->last_ns = now_ns;
	if (watch->count <= threshold)
		return OSBORN_STABLE;
	watch->count = 0;
	if (!watch->weak) {
		watch->weak = true;
		return OSBORN_WEAK;
	}
	/* schedule_delayed_work in the original does not extend a pending hold. */
	if (now_ns >= watch->hold_until_ns)
		watch->hold_until_ns = now_ns + OSBORN_BOOST_HOLD_MS * NSEC_PER_MSEC;
	return OSBORN_BOOST;
}

static inline unsigned int osborn_storm_remaining(const struct osborn_storm *watch,
						   s64 now_ns)
{
	if (now_ns >= watch->hold_until_ns)
		return 0;
	return DIV_ROUND_UP_ULL(watch->hold_until_ns - now_ns, NSEC_PER_MSEC);
}

#endif
