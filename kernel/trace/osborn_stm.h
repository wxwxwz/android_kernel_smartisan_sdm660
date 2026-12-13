/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_TRACE_STM_H
#define _OSBORN_TRACE_STM_H

/* Private trace_export selectors for unpadded events and terminated text. */
#define OSBORN_EXPORT_EVENT	BIT(27)
#define OSBORN_EXPORT_PRINTK	BIT(28)
#define OSBORN_EXPORT_MARKER	BIT(29)
#define OSBORN_EXPORT_OST	(OSBORN_EXPORT_PRINTK | OSBORN_EXPORT_MARKER | OSBORN_EXPORT_EVENT)

#endif
