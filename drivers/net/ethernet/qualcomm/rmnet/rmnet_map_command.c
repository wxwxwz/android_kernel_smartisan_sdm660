// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2018, The Linux Foundation. All rights reserved.
 */

#include <linux/netdevice.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include "rmnet_config.h"
#include "rmnet_data_stats.h"
#include "rmnet_data_trace.h"
#include "rmnet_map.h"
#include "rmnet_private.h"
#include "rmnet_vnd.h"

RMNET_LOG_MODULE(RMNET_DATA_LOGMASK_MAPC);

static unsigned long rmnet_map_command_stats[RMNET_MAP_COMMAND_ENUM_LENGTH];
module_param_array(rmnet_map_command_stats, ulong, NULL, 0444);
MODULE_PARM_DESC(rmnet_map_command_stats, "MAP command statistics");
static DEFINE_SPINLOCK(rmnet_command_lock);

static u8 rmnet_map_do_flow_control(struct sk_buff *skb,
				    struct rmnet_port *port,
				    int enable)
{
	struct rmnet_map_header *map_header = (void *)skb->data;
	struct rmnet_map_control_command *cmd = (void *)(map_header + 1);
	struct rmnet_endpoint *ep;
	struct net_device *vnd;
	u8 mux_id = map_header->mux_id;
	u32 qos_id;
	u16 fc_seq;

	if (mux_id >= RMNET_MAX_LOGICAL_EP) {
		rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_MAPC_BAD_MUX);
		return RMNET_MAP_COMMAND_INVALID;
	}

	ep = rmnet_get_endpoint(port, mux_id);
	vnd = ep ? READ_ONCE(ep->egress_dev) : NULL;
	if (!vnd) {
		rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_MAPC_MUX_NO_EP);
		return RMNET_MAP_COMMAND_INVALID;
	}

	/* Userspace maps one sequence space for IPv4 and IPv6. */
	fc_seq = get_unaligned_be16(&cmd->flow_control.flow_control_seq_num);
	qos_id = get_unaligned_be32(&cmd->flow_control.qos_id);
	LOGD("qos %08x family %u seq %u en %d",
	     qos_id, cmd->flow_control.ip_family, fc_seq, enable);
	if (rmnet_vnd_do_flow_control(vnd, qos_id, fc_seq, fc_seq, enable)) {
		rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_MAPC_UNSUPPORTED);
		return RMNET_MAP_COMMAND_UNSUPPORTED;
	}
	return RMNET_MAP_COMMAND_ACK;
}

static void rmnet_map_send_ack(struct sk_buff *skb, unsigned char type,
			       struct rmnet_port *port)
{
	struct rmnet_map_header *map_header = (void *)skb->data;
	struct rmnet_map_control_command *cmd = (void *)(map_header + 1);
	struct net_device *dev = skb->dev;
	netdev_tx_t status;

	if (port->data_format & RMNET_FLAGS_INGRESS_MAP_CKSUMV4)
		skb_trim(skb, sizeof(*map_header) + ntohs(map_header->pkt_len));

	skb->protocol = rmnet_map_protocol;
	cmd->cmd_type = type & 0x03;

	netif_tx_lock(dev);
	status = dev->netdev_ops->ndo_start_xmit(skb, dev);
	netif_tx_unlock(dev);
	if (status == NETDEV_TX_BUSY)
		dev_queue_xmit(skb);
}

void rmnet_map_command(struct sk_buff *skb, struct rmnet_port *port)
{
	struct rmnet_map_header *map_header = (void *)skb->data;
	struct rmnet_map_control_command *cmd;
	unsigned int len = ntohs(map_header->pkt_len);
	unsigned int pad = map_header->flags & MAP_PAD_LEN_MASK;
	unsigned int needed = sizeof(*map_header) + len;
	u8 name, rc;

	if (port->data_format & RMNET_FLAGS_INGRESS_MAP_CKSUMV4)
		needed += sizeof(struct rmnet_map_dl_csum_trailer);
	if (len <= pad || skb->len < needed) {
		rmnet_stats_dl_checksum(RMNET_MAP_CHECKSUM_ERR_BAD_BUFFER);
		goto drop;
	}
	cmd = (void *)(map_header + 1);
	name = cmd->command_name;
	spin_lock_bh(&rmnet_command_lock);
	if (name < RMNET_MAP_COMMAND_ENUM_LENGTH)
		rmnet_map_command_stats[name]++;
	if (name != RMNET_MAP_COMMAND_FLOW_ENABLE && name != RMNET_MAP_COMMAND_FLOW_DISABLE)
		rmnet_map_command_stats[RMNET_MAP_COMMAND_UNKNOWN]++;
	spin_unlock_bh(&rmnet_command_lock);

	if (name != RMNET_MAP_COMMAND_FLOW_ENABLE && name != RMNET_MAP_COMMAND_FLOW_DISABLE)
		goto drop;
	if (len - pad < sizeof(*cmd) ||
	    skb_ensure_writable(skb, sizeof(*map_header) + sizeof(*cmd)))
		goto drop;
	rc = rmnet_map_do_flow_control(skb, port, name == RMNET_MAP_COMMAND_FLOW_ENABLE);
	if (rc == RMNET_MAP_COMMAND_ACK)
		rmnet_map_send_ack(skb, rc, port);
	return;
drop:
	rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_MAPC_UNSUPPORTED);
}
