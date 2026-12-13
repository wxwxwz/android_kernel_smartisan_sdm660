/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SHOW_MEM_NOTIFIER_H
#define _LINUX_SHOW_MEM_NOTIFIER_H
#include <linux/notifier.h>

#if defined(CONFIG_OSBORN_DIAGNOSTICS) && defined(CONFIG_DEBUG_FS)
#define OSBORN_SHOW_MEM
int show_mem_notifier_register(struct notifier_block *nb);
int show_mem_notifier_unregister(struct notifier_block *nb);
void show_mem_call_notifiers(void);
#endif
#endif
