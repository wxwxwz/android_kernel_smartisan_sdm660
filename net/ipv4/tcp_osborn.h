/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _TCP_OSBORN_H
#define _TCP_OSBORN_H

#include <net/tcp.h>

#ifdef CONFIG_IP_OSBORN_COMPAT
extern int sysctl_tcp_default_init_rwnd;
extern int sysctl_tcp_delack_seg;
extern int sysctl_tcp_use_userconfig;

static inline u32 osborn_init_rwnd(u32 mss)
{
	u32 segs = READ_ONCE(sysctl_tcp_default_init_rwnd);

	if (mss > 1460)
		segs = max(1460 * segs / mss, 2U);
	return segs;
}
#endif

static inline u32 osborn_ack_threshold(const struct sock *sk, u32 mss)
{
#ifdef CONFIG_IP_OSBORN_COMPAT
	if (net_eq(sock_net(sk), &init_net))
		return mss * READ_ONCE(sysctl_tcp_delack_seg);
#endif
	return mss;
}
#endif
