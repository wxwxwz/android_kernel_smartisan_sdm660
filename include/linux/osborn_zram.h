/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_ZRAM_H
#define _LINUX_OSBORN_ZRAM_H

#include <linux/types.h>

struct swap_info_struct;

/* Caller holds an active swap device reference or a locked swapcache folio. */
#ifdef CONFIG_ZRAM_OSBORN
bool osborn_zram_swap(const struct swap_info_struct *si);
#else
static inline bool osborn_zram_swap(const struct swap_info_struct *si)
{
	return false;
}
#endif

#endif
