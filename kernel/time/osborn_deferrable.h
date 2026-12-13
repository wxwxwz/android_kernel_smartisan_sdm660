/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_DEFERRABLE_H
#define _OSBORN_DEFERRABLE_H

#if defined(CONFIG_OSBORN_CORE_COMPAT) && defined(CONFIG_SMP) && \
	defined(CONFIG_NO_HZ_COMMON) && !defined(CONFIG_PREEMPT_RT)
#define OSBORN_DEFERRABLE_TIMERS
bool osborn_deferred_due(void);
#else
static inline bool osborn_deferred_due(void)
{
	return false;
}
#endif
#endif
