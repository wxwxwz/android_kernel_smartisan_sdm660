/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_OSBORN_IDLETIMER_H
#define _NET_OSBORN_IDLETIMER_H

struct xt_target;

#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_BUILTIN(CONFIG_NETFILTER_XT_TARGET_IDLETIMER)
struct xt_target *osborn_idletimer_target(struct xt_target *target,
					  unsigned int size);
#else
static inline struct xt_target *
osborn_idletimer_target(struct xt_target *target, unsigned int size)
{
	return target;
}
#endif

#endif
