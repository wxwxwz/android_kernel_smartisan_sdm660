// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 socket event compatibility.
 * Copyright (c) 2014-2015, The Linux Foundation. All rights reserved.
 */
#include <linux/init.h>
#include <linux/of.h>
#include <linux/sockev.h>
#include <net/netlink.h>
#include <net/sock.h>

static BLOCKING_NOTIFIER_HEAD(sockev_notifier_list);
static bool sockev_enabled __ro_after_init;

int sockev_register_notify(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&sockev_notifier_list, nb);
}
EXPORT_SYMBOL(sockev_register_notify);

int sockev_unregister_notify(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&sockev_notifier_list, nb);
}
EXPORT_SYMBOL(sockev_unregister_notify);

/* The syscall holds the file (or the newly created socket) over this call. */
void sockev_notify(unsigned long event, struct socket *sock)
{
	struct sock *sk;

	if (!sockev_enabled || !sock)
		return;

	sk = READ_ONCE(sock->sk);
	if (sk && (event == SOCKEV_BIND || event == SOCKEV_LISTEN))
		sock_hold(sk);
	blocking_notifier_call_chain(&sockev_notifier_list, event, sock);
	if (sk && (event == SOCKEV_BIND || event == SOCKEV_LISTEN))
		sock_put(sk);
}

/* Protocol 22 is also reserved for SMC. Never register over that transport. */
#ifdef CONFIG_SOCKEV_NLMCAST
#include <uapi/linux/sockev.h>

static_assert(sizeof(struct sknlsockevmsg) == 56);
static_assert(offsetof(struct sknlsockevmsg, skflags) == 48);

static struct sock *sockev_nl __ro_after_init;

static int sockev_client_cb(struct notifier_block *nb, unsigned long event,
			    void *data)
{
	struct socket *sock = data;
	struct sock *sk = READ_ONCE(sock->sk);
	struct sknlsockevmsg *msg;
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	u16 family;

	if ((event != SOCKEV_BIND && event != SOCKEV_LISTEN) || !sk)
		return NOTIFY_DONE;
	family = READ_ONCE(sk->sk_family);
	if ((family != AF_INET && family != AF_INET6) ||
	    !net_eq(sock_net(sk), &init_net) ||
	    !netlink_has_listeners(sockev_nl, SKNLGRP_SOCKEV))
		return NOTIFY_DONE;

	skb = nlmsg_new(sizeof(*msg), GFP_KERNEL);
	if (!skb)
		return NOTIFY_DONE;
	nlh = nlmsg_put(skb, 0, 0, event, sizeof(*msg), 0);
	if (!nlh) {
		kfree_skb(skb);
		return NOTIFY_DONE;
	}
	msg = nlmsg_data(nlh);
	/* Zero ABI padding, including the six bytes before skflags. */
	memset(msg, 0, sizeof(*msg));
	strscpy((char *)msg->event, event == SOCKEV_BIND ? "SOCKEV_BIND" :
		"SOCKEV_LISTEN", sizeof(msg->event));
	msg->pid = task_pid_nr(current);
	msg->skfamily = family;
	msg->skstate = READ_ONCE(sk->sk_state);
	msg->skprotocol = READ_ONCE(sk->sk_protocol);
	msg->sktype = READ_ONCE(sk->sk_type);
	msg->skflags = READ_ONCE(sk->sk_flags);
	NETLINK_CB(skb).dst_group = SKNLGRP_SOCKEV;
	nlmsg_notify(sockev_nl, skb, 0, SKNLGRP_SOCKEV, 0, GFP_KERNEL);
	return NOTIFY_DONE;
}

static struct notifier_block sockev_nb = {
	.notifier_call = sockev_client_cb,
};

static int __init sockev_client_init(void)
{
	/* No NL_CFG_F_NONROOT_RECV. Subscribing requires CAP_NET_ADMIN. */
	struct netlink_kernel_cfg cfg = { .groups = SKNLGRP_SOCKEV };
	int ret;

	sockev_nl = netlink_kernel_create(&init_net, NETLINK_SOCKEV, &cfg);
	if (!sockev_nl)
		return -EADDRINUSE;
	ret = sockev_register_notify(&sockev_nb);
	if (ret) {
		netlink_kernel_release(sockev_nl);
		sockev_nl = NULL;
	}
	return ret;
}
#endif

static int __init sockev_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	sockev_enabled = true;
#ifdef CONFIG_SOCKEV_NLMCAST
	return sockev_client_init();
#else
	return 0;
#endif
}
device_initcall(sockev_init);
