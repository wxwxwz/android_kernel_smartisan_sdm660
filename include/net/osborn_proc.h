/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_OSBORN_PROC_H
#define _NET_OSBORN_PROC_H

#include <net/inet_sock.h>

/* Only decorate the proc column. TCP_LISTEN and queue accounting use the
 * unmodified socket state. Request and TIME_WAIT sockets do not call here.
 */
static inline int osborn_proc_state(const struct sock *sk, int state)
{
#ifdef CONFIG_IP_OSBORN_COMPAT
	if (inet_test_bit(TRANSPARENT, sk))
		state |= 0x80;
#endif
	return state;
}

#endif
