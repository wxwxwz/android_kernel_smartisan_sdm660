/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_OSBORN_RECLAIM_H
#define _MM_OSBORN_RECLAIM_H
#include <linux/rmap.h>

extern bool osborn_reclaim;
#ifdef CONFIG_PROCESS_RECLAIM
unsigned long osborn_reclaim_pages(struct list_head *folios,
				   struct vm_area_struct *vma);
void osborn_unmap_vma(struct folio *folio, enum ttu_flags flags,
		      struct vm_area_struct *vma);
#endif
#endif
