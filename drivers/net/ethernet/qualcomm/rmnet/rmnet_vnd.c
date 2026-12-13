// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2018, The Linux Foundation. All rights reserved.
 *
 * RMNET Data virtual network driver
 */

#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_arp.h>
#include <linux/uaccess.h>
#include <uapi/linux/msm_rmnet.h>
#include <uapi/linux/rmnet_data.h>
#include <net/pkt_sched.h>
#include <net/osborn_pkt_sched.h>
#include "rmnet_config.h"
#include "rmnet_data_stats.h"
#include "rmnet_data_trace.h"
#include "rmnet_handlers.h"
#include "rmnet_private.h"
#include "rmnet_map.h"
#include "rmnet_vnd.h"

RMNET_LOG_MODULE(RMNET_DATA_LOGMASK_VND);

/* RX/TX Fixup */

void rmnet_vnd_rx_fixup(struct sk_buff *skb, struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_pcpu_stats *pcpu_ptr;

	pcpu_ptr = this_cpu_ptr(priv->pcpu_stats);

	u64_stats_update_begin(&pcpu_ptr->syncp);
	pcpu_ptr->stats.rx_pkts++;
	pcpu_ptr->stats.rx_bytes += skb->len;
	u64_stats_update_end(&pcpu_ptr->syncp);
}

void rmnet_vnd_tx_fixup_len(unsigned int len, struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_pcpu_stats *pcpu_ptr;

	pcpu_ptr = this_cpu_ptr(priv->pcpu_stats);

	u64_stats_update_begin(&pcpu_ptr->syncp);
	pcpu_ptr->stats.tx_pkts++;
	pcpu_ptr->stats.tx_bytes += len;
	u64_stats_update_end(&pcpu_ptr->syncp);
}

void rmnet_vnd_tx_fixup(struct sk_buff *skb, struct net_device *dev)
{
	rmnet_vnd_tx_fixup_len(skb->len, dev);
}

#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
#define RMNET_MAP_FLOW_NUM_TC_HANDLE 3

struct rmnet_map_flow_mapping_s {
	struct list_head list;
	u32 map_flow_id;
	u32 tc_flow_id[RMNET_MAP_FLOW_NUM_TC_HANDLE];
	u16 v4_seq;
	u8 count;
	bool enable;
	bool pending;
};

static struct rmnet_map_flow_mapping_s *
_rmnet_vnd_get_flow_map(struct rmnet_priv *priv, u32 map_flow)
{
	struct rmnet_map_flow_mapping_s *itm;

	lockdep_assert_held(&priv->flow_map_lock);
	list_for_each_entry(itm, &priv->flow_head, list)
		if (itm->map_flow_id == map_flow)
			return itm;
	return NULL;
}

int rmnet_vnd_add_tc_flow(struct net_device *dev, u32 map_flow, u32 tc_flow)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_map_flow_mapping_s *itm;
	int i, rc = RMNET_CONFIG_OK;

	ASSERT_RTNL();
	if (map_flow == U32_MAX)
		return RMNET_CONFIG_INVALID_REQUEST;
	spin_lock_bh(&priv->flow_map_lock);
	itm = _rmnet_vnd_get_flow_map(priv, map_flow);
	if (!itm) {
		itm = kzalloc(sizeof(*itm), GFP_ATOMIC);
		if (!itm) {
			rc = RMNET_CONFIG_NOMEM;
			goto out;
		}
		itm->map_flow_id = map_flow;
		list_add(&itm->list, &priv->flow_head);
	}
	for (i = 0; i < itm->count; i++)
		if (itm->tc_flow_id[i] == tc_flow)
			goto out;
	if (itm->count == RMNET_MAP_FLOW_NUM_TC_HANDLE)
		rc = RMNET_CONFIG_TC_HANDLE_FULL;
	else
		itm->tc_flow_id[itm->count++] = tc_flow;
out:
	spin_unlock_bh(&priv->flow_map_lock);
	return rc;
}

int rmnet_vnd_del_tc_flow(struct net_device *dev, u32 map_flow, u32 tc_flow)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_map_flow_mapping_s *itm;
	int i, rc = RMNET_CONFIG_OK;

	ASSERT_RTNL();
	spin_lock_bh(&priv->flow_map_lock);
	itm = _rmnet_vnd_get_flow_map(priv, map_flow);
	if (!itm) {
		rc = RMNET_CONFIG_INVALID_REQUEST;
		goto out;
	}
	for (i = 0; i < itm->count; i++) {
		if (itm->tc_flow_id[i] != tc_flow)
			continue;
		itm->tc_flow_id[i] = itm->tc_flow_id[--itm->count];
		if (!itm->count) {
			list_del(&itm->list);
			kfree(itm);
		}
		break;
	}
out:
	spin_unlock_bh(&priv->flow_map_lock);
	return rc;
}

/* RTNL serializes map membership with netlink. RX only changes the
 * pending state and sequence. Never wait for RTNL during ndo_uninit.
 */
static void _rmnet_vnd_wq_flow_control(struct work_struct *work)
{
	struct rmnet_priv *priv = container_of(to_delayed_work(work), struct rmnet_priv, fc_work);
	struct rmnet_map_flow_mapping_s *itm;
	bool enable;
	int i, rc;

	if (!rtnl_trylock()) {
		spin_lock_bh(&priv->flow_map_lock);
		if (!priv->flow_dead)
			schedule_delayed_work(&priv->fc_work, 1);
		spin_unlock_bh(&priv->flow_map_lock);
		return;
	}
	list_for_each_entry(itm, &priv->flow_head, list) {
		spin_lock_bh(&priv->flow_map_lock);
		if (!itm->pending) {
			spin_unlock_bh(&priv->flow_map_lock);
			continue;
		}
		enable = itm->enable;
		itm->pending = false;
		spin_unlock_bh(&priv->flow_map_lock);
		for (i = 0; i < itm->count; i++) {
			rc = tc_qdisc_flow_control(priv->vnd, itm->tc_flow_id[i], enable);
			LOGD("tc handle %08x en %d",
			     itm->tc_flow_id[i], enable);
			trace_rmnet_fc_map(itm->tc_flow_id[i], rc, enable);
		}
	}
	rtnl_unlock();
}

static int rmnet_vnd_add_qos_header(struct sk_buff *skb, u32 qos_version)
{
	struct qmi_qos_hdr8_s hdr = {};
	unsigned int size = sizeof(hdr);

	if (qos_version == RMNET_IOCTL_QOS_MODE_6) {
		hdr.hdr.version = 1;
		size = sizeof(hdr.hdr);
	}
	hdr.hdr.flow_id = skb->mark;
	/* The MAP checksum parser expects IP immediately after its header. */
	if (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb))
		return -EINVAL;
	if (skb_cow_head(skb, size + sizeof(struct rmnet_map_header) +
			 sizeof(struct rmnet_map_ul_csum_header)))
		return -ENOMEM;
	memcpy(skb_push(skb, size), &hdr, size);
	return 0;
}
#endif

/* Network Device Operations */

static netdev_tx_t rmnet_vnd_start_xmit(struct sk_buff *skb,
					struct net_device *dev)
{
	struct rmnet_priv *priv;

	trace_rmnet_vnd_start_xmit(skb);
	priv = netdev_priv(dev);
	if (priv->real_dev) {
#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
		u32 qos = READ_ONCE(priv->qos_version);

		if (qos && rmnet_vnd_add_qos_header(skb, qos)) {
			this_cpu_inc(priv->pcpu_stats->stats.tx_drops);
			rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_EGR_MAPFAIL);
			return NETDEV_TX_OK;
		}
#endif
		rmnet_egress_handler(skb);
	} else {
		this_cpu_inc(priv->pcpu_stats->stats.tx_drops);
		rmnet_kfree_skb(skb, RMNET_STATS_SKBFREE_VND_NO_EGRESS);
	}
	return NETDEV_TX_OK;
}

static int rmnet_vnd_headroom(struct rmnet_port *port)
{
	u32 headroom;

	headroom = sizeof(struct rmnet_map_header);

	if (port->data_format & RMNET_FLAGS_EGRESS_MAP_CKSUMV4)
		headroom += sizeof(struct rmnet_map_ul_csum_header);

	return headroom;
}

static int rmnet_vnd_change_mtu(struct net_device *rmnet_dev, int new_mtu)
{
	struct rmnet_priv *priv = netdev_priv(rmnet_dev);
	struct rmnet_port *port;
	u32 headroom;

	port = rmnet_get_port_rtnl(priv->real_dev);

	headroom = rmnet_vnd_headroom(port);

	if (new_mtu < 0 || new_mtu > RMNET_MAX_PACKET_SIZE ||
	    new_mtu > (priv->real_dev->mtu - headroom))
		return -EINVAL;

	WRITE_ONCE(rmnet_dev->mtu, new_mtu);
	return 0;
}

static int rmnet_vnd_get_iflink(const struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);

	return READ_ONCE(priv->real_dev->ifindex);
}

static int rmnet_vnd_init(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	int err;

	priv->pcpu_stats = alloc_percpu(struct rmnet_pcpu_stats);
	if (!priv->pcpu_stats)
		return -ENOMEM;
#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
	spin_lock_init(&priv->flow_map_lock);
	INIT_LIST_HEAD(&priv->flow_head);
	INIT_DELAYED_WORK(&priv->fc_work, _rmnet_vnd_wq_flow_control);
	priv->vnd = dev;
#endif

	err = gro_cells_init(&priv->gro_cells, dev);
	if (err) {
		free_percpu(priv->pcpu_stats);
		return err;
	}

	return 0;
}

static void rmnet_vnd_uninit(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);

#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
	struct rmnet_map_flow_mapping_s *itm, *next;

	spin_lock_bh(&priv->flow_map_lock);
	priv->flow_dead = true;
	spin_unlock_bh(&priv->flow_map_lock);
	cancel_delayed_work_sync(&priv->fc_work);
	list_for_each_entry_safe(itm, next, &priv->flow_head, list) {
		list_del(&itm->list);
		kfree(itm);
	}
#endif
	gro_cells_destroy(&priv->gro_cells);
	free_percpu(priv->pcpu_stats);
}

static void rmnet_get_stats64(struct net_device *dev,
			      struct rtnl_link_stats64 *s)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_vnd_stats total_stats = { };
	struct rmnet_pcpu_stats *pcpu_ptr;
	struct rmnet_vnd_stats snapshot;
	unsigned int cpu, start;

	for_each_possible_cpu(cpu) {
		pcpu_ptr = per_cpu_ptr(priv->pcpu_stats, cpu);

		do {
			start = u64_stats_fetch_begin(&pcpu_ptr->syncp);
			snapshot = pcpu_ptr->stats;	/* struct assignment */
		} while (u64_stats_fetch_retry(&pcpu_ptr->syncp, start));

		total_stats.rx_pkts += snapshot.rx_pkts;
		total_stats.rx_bytes += snapshot.rx_bytes;
		total_stats.tx_pkts += snapshot.tx_pkts;
		total_stats.tx_bytes += snapshot.tx_bytes;
		total_stats.tx_drops += snapshot.tx_drops;
	}

	s->rx_packets = total_stats.rx_pkts;
	s->rx_bytes = total_stats.rx_bytes;
	s->tx_packets = total_stats.tx_pkts;
	s->tx_bytes = total_stats.tx_bytes;
	s->tx_dropped = total_stats.tx_drops;
}

#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
static int rmnet_vnd_ioctl_extended(struct rmnet_priv *priv, void __user *data)
{
	struct rmnet_ioctl_extended_s ext;

	if (copy_from_user(&ext, data, sizeof(ext)))
		return -EFAULT;
	switch (ext.extended_ioctl) {
	case RMNET_IOCTL_GET_SUPPORTED_FEATURES:
		ext.u.data = 0;
		break;
	case RMNET_IOCTL_GET_DRIVER_NAME:
		strscpy((char *)ext.u.if_name, "rmnet_data", sizeof(ext.u.if_name));
		break;
	case RMNET_IOCTL_GET_SUPPORTED_QOS_MODES:
		ext.u.data = RMNET_IOCTL_QOS_MODE_6 | RMNET_IOCTL_QOS_MODE_8;
		break;
	case RMNET_IOCTL_GET_QOS_VERSION:
		ext.u.data = READ_ONCE(priv->qos_version);
		break;
	case RMNET_IOCTL_SET_QOS_VERSION:
		if (ext.u.data && ext.u.data != RMNET_IOCTL_QOS_MODE_6 &&
		    ext.u.data != RMNET_IOCTL_QOS_MODE_8)
			return -EINVAL;
		WRITE_ONCE(priv->qos_version, ext.u.data);
		break;
	default:
		return -EINVAL;
	}
	return copy_to_user(data, &ext, sizeof(ext)) ? -EFAULT : 0;
}

static int rmnet_osborn_flow_ioctl(struct net_device *dev, struct ifreq *ifr,
				   void __user *data, int cmd)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_ioctl_data_s req = {};
	int ret;

	if (!ns_capable(dev_net(dev)->user_ns, CAP_NET_ADMIN))
		return -EPERM;
	if (cmd == RMNET_IOCTL_FLOW_ENABLE || cmd == RMNET_IOCTL_FLOW_DISABLE) {
		if (copy_from_user(&req, data, sizeof(req)))
			return -EFAULT;
		ret = tc_qdisc_flow_control(dev, req.u.tcm_handle, cmd == RMNET_IOCTL_FLOW_ENABLE);
		trace_rmnet_fc_qmi(req.u.tcm_handle, ret, cmd == RMNET_IOCTL_FLOW_ENABLE);
		return ret < 0 ? ret : 0;
	}
	if (rmnet_map_protocol != htons(RMNET_OSBORN_MAP_PROTO))
		return -EOPNOTSUPP;

	switch (cmd) {
	case RMNET_IOCTL_OPEN:
	case RMNET_IOCTL_CLOSE:
	case RMNET_IOCTL_SET_LLP_IP:
		return 0;
	case RMNET_IOCTL_GET_LLP:
		req.u.operation_mode = RMNET_MODE_LLP_IP;
		break;
	case RMNET_IOCTL_SET_QOS_ENABLE:
		if (!READ_ONCE(priv->qos_version))
			WRITE_ONCE(priv->qos_version, RMNET_IOCTL_QOS_MODE_6);
		return 0;
	case RMNET_IOCTL_SET_QOS_DISABLE:
		WRITE_ONCE(priv->qos_version, 0);
		return 0;
	case RMNET_IOCTL_GET_QOS:
		req.u.operation_mode = READ_ONCE(priv->qos_version) == RMNET_IOCTL_QOS_MODE_6;
		break;
	case RMNET_IOCTL_EXTENDED:
		return rmnet_vnd_ioctl_extended(priv, data);
	default:
		return -EINVAL;
	}
	return copy_to_user(data, &req, sizeof(req)) ? -EFAULT : 0;
}
#endif

static const struct net_device_ops rmnet_vnd_ops = {
#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
	.ndo_siocdevprivate = rmnet_osborn_flow_ioctl,
#endif
	.ndo_start_xmit = rmnet_vnd_start_xmit,
	.ndo_change_mtu = rmnet_vnd_change_mtu,
	.ndo_get_iflink = rmnet_vnd_get_iflink,
	.ndo_add_slave  = rmnet_add_bridge,
	.ndo_del_slave  = rmnet_del_bridge,
	.ndo_init       = rmnet_vnd_init,
	.ndo_uninit     = rmnet_vnd_uninit,
	.ndo_get_stats64 = rmnet_get_stats64,
};

static const char rmnet_gstrings_stats[][ETH_GSTRING_LEN] = {
	"Checksum ok",
	"Bad IPv4 header checksum",
	"Checksum valid bit not set",
	"Checksum validation failed",
	"Checksum error bad buffer",
	"Checksum error bad ip version",
	"Checksum error bad transport",
	"Checksum skipped on ip fragment",
	"Checksum skipped",
	"Checksum computed in software",
	"Checksum computed in hardware",
};

static void rmnet_get_strings(struct net_device *dev, u32 stringset, u8 *buf)
{
	switch (stringset) {
	case ETH_SS_STATS:
		memcpy(buf, &rmnet_gstrings_stats,
		       sizeof(rmnet_gstrings_stats));
		break;
	}
}

static int rmnet_get_sset_count(struct net_device *dev, int sset)
{
	switch (sset) {
	case ETH_SS_STATS:
		return ARRAY_SIZE(rmnet_gstrings_stats);
	default:
		return -EOPNOTSUPP;
	}
}

static void rmnet_get_ethtool_stats(struct net_device *dev,
				    struct ethtool_stats *stats, u64 *data)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_priv_stats *st = &priv->stats;

	if (!data)
		return;

	memcpy(data, st, ARRAY_SIZE(rmnet_gstrings_stats) * sizeof(u64));
}

static int rmnet_get_coalesce(struct net_device *dev,
			      struct ethtool_coalesce *coal,
			      struct kernel_ethtool_coalesce *kernel_coal,
			      struct netlink_ext_ack *extack)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_port *port;

	port = rmnet_get_port_rtnl(priv->real_dev);

	memset(kernel_coal, 0, sizeof(*kernel_coal));
	kernel_coal->tx_aggr_max_bytes = port->egress_agg_params.bytes;
	kernel_coal->tx_aggr_max_frames = port->egress_agg_params.count;
	kernel_coal->tx_aggr_time_usecs = div_u64(port->egress_agg_params.time_nsec,
						  NSEC_PER_USEC);

	return 0;
}

static int rmnet_set_coalesce(struct net_device *dev,
			      struct ethtool_coalesce *coal,
			      struct kernel_ethtool_coalesce *kernel_coal,
			      struct netlink_ext_ack *extack)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_port *port;

	port = rmnet_get_port_rtnl(priv->real_dev);

	if (kernel_coal->tx_aggr_max_frames < 1 || kernel_coal->tx_aggr_max_frames > 64)
		return -EINVAL;

	if (kernel_coal->tx_aggr_max_bytes > 32768)
		return -EINVAL;

	rmnet_map_update_ul_agg_config(port, kernel_coal->tx_aggr_max_bytes,
				       kernel_coal->tx_aggr_max_frames,
				       kernel_coal->tx_aggr_time_usecs);

	return 0;
}

static const struct ethtool_ops rmnet_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_TX_AGGR,
	.get_coalesce = rmnet_get_coalesce,
	.set_coalesce = rmnet_set_coalesce,
	.get_ethtool_stats = rmnet_get_ethtool_stats,
	.get_strings = rmnet_get_strings,
	.get_sset_count = rmnet_get_sset_count,
};

/* Called by kernel whenever a new rmnet<n> device is created. Sets MTU,
 * flags, ARP type, needed headroom, etc...
 */
void rmnet_vnd_setup(struct net_device *rmnet_dev)
{
	rmnet_dev->netdev_ops = &rmnet_vnd_ops;
	rmnet_dev->mtu = RMNET_DFLT_PACKET_SIZE;
	rmnet_dev->needed_headroom = RMNET_NEEDED_HEADROOM;
	eth_hw_addr_random(rmnet_dev);
	rmnet_dev->tx_queue_len = RMNET_TX_QUEUE_LEN;

	/* Raw IP mode */
	rmnet_dev->header_ops = NULL;  /* No header */
	rmnet_dev->type = ARPHRD_RAWIP;
	rmnet_dev->hard_header_len = 0;
	rmnet_dev->flags &= ~(IFF_BROADCAST | IFF_MULTICAST);

	rmnet_dev->needs_free_netdev = true;
	rmnet_dev->ethtool_ops = &rmnet_ethtool_ops;

	rmnet_dev->lltx = true;

	/* This perm addr will be used as interface identifier by IPv6 */
	rmnet_dev->addr_assign_type = NET_ADDR_RANDOM;
	eth_random_addr(rmnet_dev->perm_addr);
}

/* Exposed API */

int rmnet_vnd_newlink(u8 id, struct net_device *rmnet_dev,
		      struct rmnet_port *port,
		      struct net_device *real_dev,
		      struct rmnet_endpoint *ep,
		      struct netlink_ext_ack *extack)

{
	struct rmnet_priv *priv = netdev_priv(rmnet_dev);
	u32 headroom;
	int rc;

	if (rmnet_get_endpoint(port, id)) {
		NL_SET_ERR_MSG_MOD(extack, "MUX ID already exists");
		return -EBUSY;
	}

	rmnet_dev->hw_features = NETIF_F_RXCSUM;
	rmnet_dev->hw_features |= NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM;
	rmnet_dev->hw_features |= NETIF_F_SG;

	priv->real_dev = real_dev;

	headroom = rmnet_vnd_headroom(port);

	if (rmnet_vnd_change_mtu(rmnet_dev, real_dev->mtu - headroom)) {
		NL_SET_ERR_MSG_MOD(extack, "Invalid MTU on real dev");
		return -EINVAL;
	}

	rc = register_netdevice(rmnet_dev);
	if (!rc) {
		ep->egress_dev = rmnet_dev;
		ep->mux_id = id;
		port->nr_rmnet_devs++;

		rmnet_dev->rtnl_link_ops = &rmnet_link_ops;

		priv->mux_id = id;

		netdev_dbg(rmnet_dev, "rmnet dev created\n");
	}

	return rc;
}

int rmnet_vnd_dellink(u8 id, struct rmnet_port *port,
		      struct rmnet_endpoint *ep)
{
	if (id >= RMNET_MAX_LOGICAL_EP || !ep->egress_dev)
		return -EINVAL;

	ep->egress_dev = NULL;
	port->nr_rmnet_devs--;
	return 0;
}

int rmnet_vnd_do_flow_control(struct net_device *rmnet_dev, u32 map_flow_id,
			      u16 v4_seq, u16 v6_seq, int enable)
{
#if defined(CONFIG_IP_OSBORN_COMPAT) && IS_ENABLED(CONFIG_NET_SCHED)
	struct rmnet_priv *priv = netdev_priv(rmnet_dev);
	struct rmnet_map_flow_mapping_s *itm;

	guard(spinlock_bh)(&priv->flow_map_lock);
	if (priv->flow_dead)
		return -ENODEV;
	if (rmnet_map_protocol == htons(RMNET_OSBORN_MAP_PROTO)) {
		if (map_flow_id != U32_MAX) {
			itm = _rmnet_vnd_get_flow_map(priv, map_flow_id);
			if (itm && (!v4_seq || v4_seq >= itm->v4_seq)) {
				itm->v4_seq = v4_seq;
				itm->enable = enable;
				itm->pending = true;
				schedule_delayed_work(&priv->fc_work, 0);
			}
			return 0;
		}
		if (v4_seq && v4_seq < priv->root_seq)
			return 0;
		priv->root_seq = v4_seq;
		trace_rmnet_fc_map(U32_MAX, 0, enable);
	}
#endif
	if (unlikely(enable))
		netif_wake_queue(rmnet_dev);
	else
		netif_stop_queue(rmnet_dev);
	return 0;
}

int rmnet_vnd_validate_real_dev_mtu(struct net_device *real_dev)
{
	struct hlist_node *tmp_ep;
	struct rmnet_endpoint *ep;
	struct rmnet_port *port;
	unsigned long bkt_ep;
	u32 headroom;

	port = rmnet_get_port_rtnl(real_dev);

	headroom = rmnet_vnd_headroom(port);

	hash_for_each_safe(port->muxed_ep, bkt_ep, tmp_ep, ep, hlnode) {
		if (ep->egress_dev->mtu > (real_dev->mtu - headroom))
			return -1;
	}

	return 0;
}

int rmnet_vnd_update_dev_mtu(struct rmnet_port *port,
			     struct net_device *real_dev)
{
	struct hlist_node *tmp_ep;
	struct rmnet_endpoint *ep;
	unsigned long bkt_ep;
	u32 headroom;

	headroom = rmnet_vnd_headroom(port);

	hash_for_each_safe(port->muxed_ep, bkt_ep, tmp_ep, ep, hlnode) {
		if (ep->egress_dev->mtu <= (real_dev->mtu - headroom))
			continue;

		if (rmnet_vnd_change_mtu(ep->egress_dev,
					 real_dev->mtu - headroom))
			return -1;
	}

	return 0;
}
