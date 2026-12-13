/* Copyright (c) 2015, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef _NET_CNSS_PREALLOC_H_
#define _NET_CNSS_PREALLOC_H_

#include <linux/kconfig.h>
#include <linux/stddef.h>

#define WCNSS_PRE_ALLOC_GET_THRESHOLD (4 * 1024)

#if IS_REACHABLE(CONFIG_WCNSS_MEM_PRE_ALLOC)
void *wcnss_prealloc_get(unsigned int size);
int wcnss_prealloc_put(void *ptr);
/* The recovery caller must quiesce every pool user before resetting it. */
int wcnss_pre_alloc_reset(void);
void wcnss_prealloc_check_memory_leak(void);
#else
static inline void *wcnss_prealloc_get(unsigned int size)
{
	return NULL;
}

static inline int wcnss_prealloc_put(void *ptr)
{
	return 0;
}

static inline int wcnss_pre_alloc_reset(void)
{
	return 0;
}

static inline void wcnss_prealloc_check_memory_leak(void)
{
}
#endif

#endif /* _NET_CNSS_PREALLOC_H_ */
