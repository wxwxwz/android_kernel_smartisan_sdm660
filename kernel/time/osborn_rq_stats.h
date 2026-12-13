// SPDX-License-Identifier: GPL-2.0-only
#ifndef OSBORN_RQ_STATS_H
#define OSBORN_RQ_STATS_H
#ifdef CONFIG_OSBORN_RQ_STATS
void osborn_rq_tick(void);
#else
static inline void osborn_rq_tick(void) {}
#endif
#endif
