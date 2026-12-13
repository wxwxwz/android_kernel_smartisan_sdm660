/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_DM_H
#define _LINUX_OSBORN_DM_H

#include <linux/init.h>

#ifdef CONFIG_DM_INIT
void __init osborn_dm_run_setup(void);
#else
static inline void osborn_dm_run_setup(void) {}
#endif

#endif
