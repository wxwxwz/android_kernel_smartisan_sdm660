/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OSBORN_NAPI_H
#define _LINUX_OSBORN_NAPI_H

#include <linux/percpu.h>

struct napi_struct;

#ifdef CONFIG_IP_OSBORN_COMPAT
/* Borrowed only during the current softirq poll; never retain this pointer. */
struct napi_struct *get_current_napi_context(void);
DECLARE_PER_CPU(unsigned int, osborn_gro_coalesced);
extern bool osborn_softnet;
#endif
#endif
