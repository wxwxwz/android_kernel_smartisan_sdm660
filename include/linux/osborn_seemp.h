/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_SEEMP_H
#define _LINUX_OSBORN_SEEMP_H

#include <linux/types.h>

#ifdef CONFIG_OSBORN_SEEMP
void osborn_seemp_sendto(int fd, size_t len);
#else
static inline void osborn_seemp_sendto(int fd, size_t len) {}
#endif

#endif
