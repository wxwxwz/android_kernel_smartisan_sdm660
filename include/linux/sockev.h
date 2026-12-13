/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_SOCKEV_H
#define _LINUX_OSBORN_SOCKEV_H

#include <linux/notifier.h>
#include <linux/socket.h>

#define SOCKEV_SOCKET	0x00
#define SOCKEV_BIND	0x01
#define SOCKEV_LISTEN	0x02
#define SOCKEV_ACCEPT	0x03
#define SOCKEV_CONNECT	0x04
#define SOCKEV_SHUTDOWN	0x05

#ifdef CONFIG_IP_OSBORN_COMPAT
int sockev_register_notify(struct notifier_block *nb);
int sockev_unregister_notify(struct notifier_block *nb);
void sockev_notify(unsigned long event, struct socket *sock);
#else
static inline void sockev_notify(unsigned long event, struct socket *sock) {}
#endif

#endif
