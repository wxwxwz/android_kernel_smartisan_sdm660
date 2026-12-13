/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_OSBORN_PKT_SCHED_H
#define _NET_OSBORN_PKT_SCHED_H

#include <linux/netdevice.h>

#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
/* Caller holds RTNL. Returns the previous queue length or a negative error. */
int tc_qdisc_flow_control(struct net_device *dev, u32 tcm_handle, int enable_flow);
#endif

#endif
