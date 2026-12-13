/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PROCESS_RECLAIM_H
#define _LINUX_PROCESS_RECLAIM_H
struct mm_struct;
int process_reclaim_write(struct mm_struct *mm, char *command);
#endif
