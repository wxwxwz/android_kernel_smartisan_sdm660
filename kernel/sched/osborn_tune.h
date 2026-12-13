/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OSBORN_TUNE_H
#define _OSBORN_TUNE_H
#ifdef CONFIG_SCHED_TUNE
unsigned long osborn_st_util(int cpu, unsigned long util);
#else
static inline unsigned long osborn_st_util(int cpu, unsigned long util) { return util; }
#endif
#ifdef CONFIG_CGROUP_SCHEDTUNE
bool osborn_st_boost_on_big(void);
bool osborn_st_capacity_boost(struct task_struct *p);
void osborn_st_enqueue(struct task_struct *p, int cpu);
void osborn_st_dequeue(struct task_struct *p, int cpu);
int osborn_st_idle(struct task_struct *p, int prev);
#else
static inline bool osborn_st_boost_on_big(void) { return false; }
static inline bool osborn_st_capacity_boost(struct task_struct *p) { return false; }
static inline void osborn_st_enqueue(struct task_struct *p, int cpu) {}
static inline void osborn_st_dequeue(struct task_struct *p, int cpu) {}
static inline int osborn_st_idle(struct task_struct *p, int prev) { return -1; }
#endif
#endif
