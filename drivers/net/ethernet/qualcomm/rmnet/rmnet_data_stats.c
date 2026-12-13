// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2014, 2016 The Linux Foundation. All rights reserved. */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/netdevice.h>
#include <net/rmnet_config.h>
#include "rmnet_config.h"
#include "rmnet_data_stats.h"
#define CREATE_TRACE_POINTS
#include "rmnet_data_trace.h"
#include "rmnet_map.h"

enum rmnet_deagg_e {
	RMNET_STATS_AGG_BUFF,
	RMNET_STATS_AGG_PKT,
	RMNET_STATS_AGG_MAX
};

static DEFINE_SPINLOCK(rmnet_skb_free_lock);
static unsigned long skb_free[RMNET_STATS_SKBFREE_MAX];
module_param_array(skb_free, ulong, NULL, 0444);
MODULE_PARM_DESC(skb_free, "SKBs dropped or freed");

static DEFINE_SPINLOCK(rmnet_queue_xmit_lock);
static unsigned long queue_xmit[RMNET_STATS_QUEUE_XMIT_MAX * 2];
module_param_array(queue_xmit, ulong, NULL, 0444);
MODULE_PARM_DESC(queue_xmit, "SKBs queued for transmit");

static DEFINE_SPINLOCK(rmnet_deagg_count);
static unsigned long deagg_count[RMNET_STATS_AGG_MAX];
module_param_array(deagg_count, ulong, NULL, 0444);
MODULE_PARM_DESC(deagg_count, "SKBs De-aggregated");

static DEFINE_SPINLOCK(rmnet_agg_count);
static unsigned long agg_count[RMNET_STATS_AGG_MAX];
module_param_array(agg_count, ulong, NULL, 0444);
MODULE_PARM_DESC(agg_count, "SKBs Aggregated");

static DEFINE_SPINLOCK(rmnet_checksum_dl_stats);
static unsigned long checksum_dl_stats[RMNET_MAP_CHECKSUM_ENUM_LENGTH];
module_param_array(checksum_dl_stats, ulong, NULL, 0444);
MODULE_PARM_DESC(checksum_dl_stats, "Downlink Checksum Statistics");

static DEFINE_SPINLOCK(rmnet_checksum_ul_stats);
static unsigned long checksum_ul_stats[RMNET_MAP_CHECKSUM_ENUM_LENGTH];
module_param_array(checksum_ul_stats, ulong, NULL, 0444);
MODULE_PARM_DESC(checksum_ul_stats, "Uplink Checksum Statistics");

void rmnet_kfree_skb(struct sk_buff *skb, unsigned int reason)
{
	unsigned long flags;

	if (reason >= RMNET_STATS_SKBFREE_MAX)
		reason = RMNET_STATS_SKBFREE_UNKNOWN;

	spin_lock_irqsave(&rmnet_skb_free_lock, flags);
	skb_free[reason]++;
	spin_unlock_irqrestore(&rmnet_skb_free_lock, flags);

	if (skb) {
		struct rmnet_port *port;

		rcu_read_lock_bh();
		port = skb->dev ? rmnet_get_port_rcu(skb->dev) : NULL;
		if (port && port->phys_ep.recycle)
			port->phys_ep.recycle(skb);
		else
			kfree_skb(skb);
		rcu_read_unlock_bh();
	}
}

void rmnet_stats_queue_xmit(int rc, unsigned int reason)
{
	unsigned long flags;

	if (rc != 0)
		reason += RMNET_STATS_QUEUE_XMIT_MAX;
	if (reason >= RMNET_STATS_QUEUE_XMIT_MAX * 2)
		reason = RMNET_STATS_QUEUE_XMIT_UNKNOWN;

	spin_lock_irqsave(&rmnet_queue_xmit_lock, flags);
	queue_xmit[reason]++;
	spin_unlock_irqrestore(&rmnet_queue_xmit_lock, flags);
}

void rmnet_stats_agg_pkts(int aggcount)
{
	unsigned long flags;

	spin_lock_irqsave(&rmnet_agg_count, flags);
	agg_count[RMNET_STATS_AGG_BUFF]++;
	agg_count[RMNET_STATS_AGG_PKT] += aggcount;
	spin_unlock_irqrestore(&rmnet_agg_count, flags);
}

void rmnet_stats_deagg_pkts(int aggcount)
{
	unsigned long flags;

	spin_lock_irqsave(&rmnet_deagg_count, flags);
	deagg_count[RMNET_STATS_AGG_BUFF]++;
	deagg_count[RMNET_STATS_AGG_PKT] += aggcount;
	spin_unlock_irqrestore(&rmnet_deagg_count, flags);
}

void rmnet_stats_dl_checksum(unsigned int rc)
{
	unsigned long flags;

	if (rc >= RMNET_MAP_CHECKSUM_ENUM_LENGTH)
		rc = RMNET_MAP_CHECKSUM_ERR_UNKOWN;

	spin_lock_irqsave(&rmnet_checksum_dl_stats, flags);
	checksum_dl_stats[rc]++;
	spin_unlock_irqrestore(&rmnet_checksum_dl_stats, flags);
}

void rmnet_stats_ul_checksum(unsigned int rc)
{
	unsigned long flags;

	if (rc >= RMNET_MAP_CHECKSUM_ENUM_LENGTH)
		rc = RMNET_MAP_CHECKSUM_ERR_UNKOWN;

	spin_lock_irqsave(&rmnet_checksum_ul_stats, flags);
	checksum_ul_stats[rc]++;
	spin_unlock_irqrestore(&rmnet_checksum_ul_stats, flags);
}
