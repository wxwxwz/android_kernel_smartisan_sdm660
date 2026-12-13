/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_WAKE_H
#define _LINUX_OSBORN_WAKE_H

#ifdef CONFIG_CGROUP_SCHEDTUNE
/* Reuse the board's existing task byte without changing task_struct layout.
 * Low bits are the runnable-group slot. The high bit survives dequeue and fork.
 */
#define OSBORN_ST_SLOT_MASK	0x07
#define OSBORN_WAKE_IDLE	0x80

struct task_struct;

bool sched_get_wake_up_idle(const struct task_struct *p);
void sched_set_wake_up_idle(struct task_struct *p, bool enable);
bool osborn_full_boost(void);
#else
static inline bool osborn_full_boost(void)
{
	return false;
}
#endif
#endif
