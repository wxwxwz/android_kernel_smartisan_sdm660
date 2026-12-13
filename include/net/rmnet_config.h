/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016, The Linux Foundation. All rights reserved. */

#ifndef _NET_RMNET_CONFIG_H_
#define _NET_RMNET_CONFIG_H_

#include <linux/skbuff.h>

struct rmnet_phys_ep_conf_s {
	void (*recycle)(struct sk_buff *skb); /* Destruct function */
	void *config;
};

#endif /* _NET_RMNET_CONFIG_H_ */
