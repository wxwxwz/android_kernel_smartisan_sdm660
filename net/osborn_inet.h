/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_OSBORN_INET_H
#define _NET_OSBORN_INET_H

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/osborn_napi.h>

/* Factory AID_INET is an absolute Android GID. */
static inline bool osborn_inet_allowed(void)
{
	return !IS_ENABLED(CONFIG_IP_OSBORN_PARANOID_NETWORK) ||
	       in_egroup_p(KGIDT_INIT(3003)) || capable(CAP_NET_RAW);
}

static inline bool osborn_raw_allowed(void)
{
#ifdef CONFIG_IP_OSBORN_COMPAT
	/* Raw sockets had a separate init-userns check even without AID_INET. */
	if (osborn_softnet)
		return capable(CAP_NET_RAW);
#endif
	return !IS_ENABLED(CONFIG_IP_OSBORN_PARANOID_NETWORK) ||
	       capable(CAP_NET_RAW);
}

#endif
