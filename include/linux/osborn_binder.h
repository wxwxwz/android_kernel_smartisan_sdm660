/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_BINDER_H
#define _LINUX_OSBORN_BINDER_H

#include <linux/types.h>

#define OSBORN_RELEASED_PIDS 20
struct pid;
struct task_struct;

#ifdef CONFIG_ANDROID_BINDER_OSBORN_BG
bool cgroup_task_in_cpu_bg(struct task_struct *p);
int __cgroup_get_bg_released_pids(int *pids, int length);
bool osborn_binder_bg_current(void);
unsigned int osborn_binder_take_released(struct pid **pids, bool enable);
#endif

#endif
