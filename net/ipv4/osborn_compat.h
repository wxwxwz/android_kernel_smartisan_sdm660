/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _IPV4_OSBORN_COMPAT_H
#define _IPV4_OSBORN_COMPAT_H

#include <net/ip.h>

#ifdef CONFIG_IP_OSBORN_COMPAT
extern int sysctl_reserved_port_bind;
#endif

static inline bool osborn_bind_blocked(struct net *net, unsigned short port)
{
#ifdef CONFIG_IP_OSBORN_COMPAT
	return !READ_ONCE(sysctl_reserved_port_bind) &&
	       inet_is_local_reserved_port(net, port);
#else
	return false;
#endif
}

#endif
