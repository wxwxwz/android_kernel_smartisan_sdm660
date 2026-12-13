// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android PPPoLAC (RFC 2661) and PPPoPNS (RFC 2637) data channels.
 * Based on pppolac.c and pppopns.c, Copyright (C) 2009 Google, Inc.
 * Original author: Chia-chi Yeh <chiachi@android.com>
 */
#include <linux/file.h>
#include <linux/if_pppolac.h>
#include <linux/if_pppopns.h>
#include <linux/if_pppox.h>
#include <linux/module.h>
#include <linux/ppp_defs.h>
#include <linux/unaligned.h>
#include <net/udp_tunnel.h>

#define LAC_CONTROL	0x80
#define LAC_LENGTH	0x40
#define LAC_SEQUENCE	0x08
#define LAC_OFFSET	0x02
#define PNS_SEQUENCE	0x1000
#define PNS_ACK		0x0080

struct osborn_pppox {
	struct pppox_sock po;
	struct socket *transport;
	struct work_struct rx_work;
	struct work_struct tx_work;
	struct sk_buff_head pending;
	struct sk_buff_head reorder;
	struct sk_buff_head outgoing;
};

struct osborn_ppp_cb {
	u32 seq;
	u32 when;
};

#define PPP_CB(skb) ((struct osborn_ppp_cb *)(skb)->cb)

static bool is_lac(struct osborn_pppox *s)
{
	return s->po.sk.sk_protocol == PX_PROTO_OLAC;
}

/* Tunnel/session and GRE call IDs are already in wire order in sockaddr. */
static int lac_parse(const u8 *p, unsigned int len, u32 local, u32 *seq,
		     bool *numbered)
{
	unsigned int id, off;

	if (len < 6 || (p[0] & LAC_CONTROL) || (p[1] & 0xf) != 2)
		return -EINVAL;
	id = p[0] & LAC_LENGTH ? 4 : 2;
	if (id == 4 && get_unaligned_be16(p + 2) != len)
		return -EINVAL;
	*numbered = p[0] & LAC_SEQUENCE;
	off = id + 4 + (*numbered ? 4 : 0) + (p[0] & LAC_OFFSET ? 2 : 0);
	if (off > len || memcmp(p + id, &local, sizeof(local)))
		return -EINVAL;
	if (*numbered)
		*seq = get_unaligned_be16(p + id + 4);
	if (p[0] & LAC_OFFSET)
		off += get_unaligned_be16(p + off - 2);
	if (off > len)
		return -EINVAL;
	return off;
}

static int pns_parse(const u8 *p, unsigned int len, u16 local, u32 *seq,
		     bool *numbered)
{
	unsigned int off;
	u16 bits;

	if (len < 8)
		return -EINVAL;
	bits = get_unaligned_be16(p);
	if ((bits & 0xef7f) != 0x2001 || get_unaligned_be16(p + 2) != 0x880b ||
	    memcmp(p + 6, &local, sizeof(local)))
		return -EINVAL;
	*numbered = bits & PNS_SEQUENCE;
	off = 8 + (*numbered ? 4 : 0) + (bits & PNS_ACK ? 4 : 0);
	if (off > len || get_unaligned_be16(p + 4) != len - off)
		return -EINVAL;
	if (*numbered)
		*seq = get_unaligned_be32(p + 8);
	return off;
}

static int seq_order(bool lac, u32 a, u32 b)
{
	return lac ? (s16)(a - b) : (s32)(a - b);
}

static void deliver(struct osborn_pppox *s, struct sk_buff *skb)
{
	skb_orphan(skb);
	memset(skb->cb, 0, sizeof(skb->cb));
	skb_reset_network_header(skb);
	ppp_input(&s->po.chan, skb);
}

/* The per-session RX worker is the sole owner of this sorted queue. */
static void reorder(struct osborn_pppox *s, struct sk_buff *skb, u32 seq)
{
	struct sock *sk = &s->po.sk;
	struct sk_buff_head *q = &s->reorder;
	bool lac = is_lac(s);
	u32 *next = lac ? &s->po.proto.lac.recv_sequence :
			  &s->po.proto.pns.recv_sequence;
	u32 now = jiffies;
	struct sk_buff *pos;

	if (seq_order(lac, seq, *next) < 0)
		goto drop;
	PPP_CB(skb)->seq = seq;
	PPP_CB(skb)->when = now;
	skb_queue_walk(q, pos) {
		int order = seq_order(lac, seq, PPP_CB(pos)->seq);

		if (!order)
			goto drop;
		if (order < 0) {
			PPP_CB(skb)->when = PPP_CB(pos)->when;
			break;
		}
	}
	__skb_queue_before(q, pos, skb);
	while ((pos = skb_peek(q))) {
		if (PPP_CB(pos)->seq != *next &&
		    now - PPP_CB(pos)->when < HZ &&
		    sk_rmem_alloc_get(sk) < READ_ONCE(sk->sk_rcvbuf))
			break;
		__skb_unlink(pos, q);
		*next = PPP_CB(pos)->seq + 1;
		if (lac)
			*next &= 0xffff;
		deliver(s, pos);
	}
	return;
drop:
	kfree_skb(skb);
}

static void rx_one(struct osborn_pppox *s, struct sk_buff *skb)
{
	struct pppox_sock *po = &s->po;
	bool numbered;
	u32 seq = 0;
	int off;

	if (skb_linearize_cow(skb))
		goto drop;
	if (is_lac(s)) {
		if (!skb_pull(skb, sizeof(struct udphdr)))
			goto drop;
		off = lac_parse(skb->data, skb->len, po->proto.lac.local,
				&seq, &numbered);
	} else {
		off = skb_transport_offset(skb);
		if (off < 0 || !skb_pull(skb, off))
			goto drop;
		off = pns_parse(skb->data, skb->len, po->proto.pns.local,
				&seq, &numbered);
	}
	if (off < 0 || !skb_pull(skb, off))
		goto drop;
	if (skb->len >= 2 && get_unaligned_be16(skb->data) == 0xff03)
		skb_pull(skb, 2);
	if (skb->len && (skb->data[0] & 1)) {
		skb_push(skb, 1);
		skb->data[0] = 0;
	}
	if (skb->len < 2)
		goto drop;
	if (is_lac(s))
		atomic_set(&po->proto.lac.sequencing, numbered);
	if (numbered) {
		reorder(s, skb, seq);
	} else {
		__skb_queue_purge(&s->reorder);
		deliver(s, skb);
	}
	return;
drop:
	kfree_skb(skb);
}

static void rx_work(struct work_struct *work)
{
	struct osborn_pppox *s = container_of(work, struct osborn_pppox, rx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&s->pending)))
		rx_one(s, skb);
}

static void queue_rx(struct osborn_pppox *s, struct sk_buff *skb)
{
	struct sock *sk = &s->po.sk;

	if (sk_rmem_alloc_get(sk) >= READ_ONCE(sk->sk_rcvbuf)) {
		kfree_skb(skb);
		return;
	}
	skb_scrub_packet(skb, false);
	skb->dev = NULL;
	skb->ip_summed = CHECKSUM_NONE;
	skb_set_owner_r(skb, sk);
	skb_queue_tail(&s->pending, skb);
	schedule_work(&s->rx_work);
}

/* Returning 1 leaves L2TP control packets on the original UDP socket. */
static int lac_recv(struct sock *sk, struct sk_buff *skb)
{
	int ret = 1;

	if (!pskb_may_pull(skb, sizeof(struct udphdr) + 6)) {
		kfree_skb(skb);
		return 0;
	}
	if (skb->data[sizeof(struct udphdr)] & LAC_CONTROL)
		return 1;
	read_lock_bh(&sk->sk_callback_lock);
	if (READ_ONCE(udp_sk(sk)->encap_rcv) == lac_recv && sk->sk_user_data) {
		queue_rx(sk->sk_user_data, skb);
		ret = 0;
	}
	read_unlock_bh(&sk->sk_callback_lock);
	return ret;
}

static void pns_ready(struct sock *sk)
{
	struct sk_buff *skb;

	read_lock_bh(&sk->sk_callback_lock);
	if (sk->sk_data_ready == pns_ready && sk->sk_user_data)
		while ((skb = skb_dequeue(&sk->sk_receive_queue)))
			queue_rx(sk->sk_user_data, skb);
	read_unlock_bh(&sk->sk_callback_lock);
}

static void lac_build(u8 *p, u32 remote, bool numbered, u16 seq)
{
	p[0] = numbered ? LAC_SEQUENCE : 0;
	p[1] = 2;
	memcpy(p + 2, &remote, sizeof(remote));
	if (numbered) {
		put_unaligned_be16(seq, p + 6);
		put_unaligned_be16(0, p + 8);
	}
}

static void pns_build(u8 *p, u16 remote, u16 len, u32 seq)
{
	put_unaligned_be16(0x2001 | PNS_SEQUENCE, p);
	put_unaligned_be16(0x880b, p + 2);
	put_unaligned_be16(len, p + 4);
	memcpy(p + 6, &remote, sizeof(remote));
	put_unaligned_be32(seq, p + 8);
}

static void tx_work(struct work_struct *work)
{
	struct osborn_pppox *s = container_of(work, struct osborn_pppox, tx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&s->outgoing))) {
		struct msghdr msg = { .msg_flags = MSG_DONTWAIT | MSG_NOSIGNAL };
		struct kvec iov = { .iov_base = skb->data, .iov_len = skb->len };

		kernel_sendmsg(s->transport, &msg, &iov, 1, skb->len);
		kfree_skb(skb);
	}
}

static int osborn_xmit(struct ppp_channel *chan, struct sk_buff *skb)
{
	struct osborn_pppox *s = chan->private;
	struct sock *sk = &s->po.sk;
	unsigned int len;
	u8 *p;

	if (!(READ_ONCE(sk->sk_state) & PPPOX_CONNECTED) ||
	    skb->len > U16_MAX - 2 ||
	    sk_wmem_alloc_get(sk) >= READ_ONCE(sk->sk_sndbuf) ||
	    skb_cow_head(skb, chan->hdrlen) || skb_linearize(skb)) {
		kfree_skb(skb);
		return 1;
	}
	put_unaligned_be16(0xff03, skb_push(skb, 2));
	if (is_lac(s)) {
		struct pppolac_opt *lac = &s->po.proto.lac;
		bool numbered = atomic_read(&lac->sequencing);

		p = skb_push(skb, numbered ? 10 : 6);
		lac_build(p, lac->remote, numbered, lac->xmit_sequence);
		if (numbered)
			lac->xmit_sequence++;
	} else {
		struct pppopns_opt *pns = &s->po.proto.pns;

		len = skb->len;
		pns_build(skb_push(skb, 12), pns->remote, len,
			  pns->xmit_sequence++);
	}
	/* The queued frame may outlive the original route and netdevice. */
	skb_scrub_packet(skb, false);
	skb->dev = NULL;
	skb_set_owner_w(skb, sk);
	skb_queue_tail(&s->outgoing, skb);
	schedule_work(&s->tx_work);
	return 1;
}

static const struct ppp_channel_ops osborn_ops = {
	.start_xmit = osborn_xmit,
};

/* Preserve the route used by the control socket when the PPP device itself
 * becomes the default route. Only bind previously unbound transports.
 */
static int carrier_ifindex(struct sock *sk)
{
	struct dst_entry *dst;
	int ifindex = READ_ONCE(sk->sk_bound_dev_if);

	if (ifindex)
		return ifindex;
	dst = sk_dst_get(sk);
	if (!dst)
		return -ENODEV;
	rcu_read_lock();
	ifindex = dst_dev_rcu(dst)->ifindex;
	rcu_read_unlock();
	dst_release(dst);
	return ifindex;
}

static int lac_connect(struct osborn_pppox *s, struct sockaddr_pppolac *addr)
{
	struct pppolac_opt *lac = &s->po.proto.lac;
	struct net *net = sock_net(&s->po.sk);
	struct socket *udp;
	struct sock *sk;
	int index, err;

	if (!addr->local.tunnel || !addr->local.session ||
	    !addr->remote.tunnel || !addr->remote.session)
		return -EINVAL;
	udp = sockfd_lookup(addr->udp_socket, &err);
	if (!udp)
		return err;
	sk = udp->sk;
	err = -EAFNOSUPPORT;
	if (!sk || sk->sk_family != AF_INET || !net_eq(net, sock_net(sk)))
		goto put;
	err = -EPROTONOSUPPORT;
	if (udp->type != SOCK_DGRAM || sk->sk_protocol != IPPROTO_UDP)
		goto put;
	lock_sock_nested(sk, SINGLE_DEPTH_NESTING);
	err = -EDESTADDRREQ;
	if (sk->sk_state != TCP_ESTABLISHED)
		goto unlock;
	err = -EBUSY;
	if (udp_sk(sk)->encap_type || sk->sk_user_data || udp_sk(sk)->encap_rcv)
		goto unlock;
	index = carrier_ifindex(sk);
	if (index < 0) {
		err = index;
		goto unlock;
	}
	memcpy(&lac->local, &addr->local, sizeof(lac->local));
	memcpy(&lac->remote, &addr->remote, sizeof(lac->remote));
	atomic_set(&lac->sequencing, 1);
	s->transport = udp;
	s->po.chan.hdrlen = 12;
	err = ppp_register_net_channel(net, &s->po.chan);
	if (err) {
		s->transport = NULL;
		goto unlock;
	}
	udp_tunnel_encap_enable(sk);
	write_lock_bh(&sk->sk_callback_lock);
	if (sk->sk_user_data) {
		write_unlock_bh(&sk->sk_callback_lock);
		ppp_unregister_channel(&s->po.chan);
		s->transport = NULL;
		err = -EBUSY;
		goto unlock;
	}
	WRITE_ONCE(sk->sk_bound_dev_if, index);
	rcu_assign_sk_user_data(sk, s);
	WRITE_ONCE(udp_sk(sk)->encap_rcv, lac_recv);
	WRITE_ONCE(udp_sk(sk)->encap_type, UDP_ENCAP_L2TPINUDP);
	write_unlock_bh(&sk->sk_callback_lock);
unlock:
	release_sock(sk);
put:
	if (err)
		sockfd_put(udp);
	return err;
}

static int pns_connect(struct osborn_pppox *s, struct sockaddr_pppopns *addr)
{
	struct net *net = sock_net(&s->po.sk);
	struct sockaddr_storage peer = {};
	struct socket *tcp, *raw;
	struct sock *sk;
	int index, len, err;

	tcp = sockfd_lookup(addr->tcp_socket, &err);
	if (!tcp)
		return err;
	sk = tcp->sk;
	err = -EPROTONOSUPPORT;
	if (!sk || (sk->sk_family != AF_INET && sk->sk_family != AF_INET6) ||
	    tcp->type != SOCK_STREAM || sk->sk_protocol != IPPROTO_TCP ||
	    !net_eq(net, sock_net(sk)))
		goto put;
	len = kernel_getpeername(tcp, (struct sockaddr *)&peer);
	if (len < 0) {
		err = len;
		goto put;
	}
	index = carrier_ifindex(sk);
	if (index < 0) {
		err = index;
		goto put;
	}
	/* Use the caller's raw-socket permission and LSM checks. */
	err = sock_create(peer.ss_family, SOCK_RAW, IPPROTO_GRE, &raw);
	if (err)
		goto put;
	sk = raw->sk;
	err = -EXDEV;
	if (!net_eq(net, sock_net(sk)))
		goto free_raw;
	WRITE_ONCE(sk->sk_bound_dev_if, index);
	err = kernel_connect(raw, (struct sockaddr *)&peer, len, 0);
	if (err)
		goto free_raw;
	/* The raw socket was briefly unconnected before kernel_connect(). */
	skb_queue_purge(&sk->sk_receive_queue);
	s->po.proto.pns.local = addr->local;
	s->po.proto.pns.remote = addr->remote;
	s->po.chan.hdrlen = 14;
	s->transport = raw;
	err = ppp_register_net_channel(net, &s->po.chan);
	if (err) {
		s->transport = NULL;
		goto free_raw;
	}
	write_lock_bh(&sk->sk_callback_lock);
	s->po.proto.pns.data_ready = sk->sk_data_ready;
	rcu_assign_sk_user_data(sk, s);
	WRITE_ONCE(sk->sk_data_ready, pns_ready);
	write_unlock_bh(&sk->sk_callback_lock);
	goto put;
free_raw:
	sock_release(raw);
put:
	sockfd_put(tcp);
	return err;
}

static int osborn_connect(struct socket *sock, struct sockaddr *addr,
			  int len, int flags)
{
	struct sock *sk = sock->sk;
	struct osborn_pppox *s = (struct osborn_pppox *)sk;
	int err = -EALREADY;

	if (len != (is_lac(s) ? sizeof(struct sockaddr_pppolac) :
			       sizeof(struct sockaddr_pppopns)))
		return -EINVAL;
	lock_sock(sk);
	if (sk->sk_state == PPPOX_NONE) {
		err = is_lac(s) ?
			lac_connect(s, (struct sockaddr_pppolac *)addr) :
			pns_connect(s, (struct sockaddr_pppopns *)addr);
		if (!err)
			WRITE_ONCE(sk->sk_state, PPPOX_CONNECTED);
	}
	release_sock(sk);
	return err;
}

static int osborn_release(struct socket *sock)
{
	struct sock *sk = sock->sk;
	struct osborn_pppox *s = (struct osborn_pppox *)sk;
	struct sock *carrier;

	if (!sk)
		return 0;
	lock_sock(sk);
	if (s->transport) {
		carrier = s->transport->sk;
		/* Detach both producers before cancelling work and freeing queues. */
		lock_sock_nested(carrier, SINGLE_DEPTH_NESTING);
		write_lock_bh(&carrier->sk_callback_lock);
		if (is_lac(s)) {
			if (udp_sk(carrier)->encap_rcv == lac_recv) {
				WRITE_ONCE(udp_sk(carrier)->encap_type, 0);
				WRITE_ONCE(udp_sk(carrier)->encap_rcv, NULL);
			}
		} else {
			WRITE_ONCE(carrier->sk_data_ready, s->po.proto.pns.data_ready);
		}
		if (carrier->sk_user_data == s)
			rcu_assign_sk_user_data(carrier, NULL);
		write_unlock_bh(&carrier->sk_callback_lock);
		release_sock(carrier);
		cancel_work_sync(&s->rx_work);
		pppox_unbind_sock(sk);
		cancel_work_sync(&s->tx_work);
		skb_queue_purge(&s->pending);
		skb_queue_purge(&s->reorder);
		skb_queue_purge(&s->outgoing);
		if (is_lac(s))
			sockfd_put(s->transport);
		else
			sock_release(s->transport);
	}
	sock_orphan(sk);
	sock->sk = NULL;
	release_sock(sk);
	sock_put(sk);
	return 0;
}

static const struct proto_ops osborn_socket_ops = {
	.family = PF_PPPOX,
	.owner = THIS_MODULE,
	.release = osborn_release,
	.bind = sock_no_bind,
	.connect = osborn_connect,
	.socketpair = sock_no_socketpair,
	.accept = sock_no_accept,
	.getname = sock_no_getname,
	.ioctl = pppox_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = pppox_compat_ioctl,
#endif
	.listen = sock_no_listen,
	.shutdown = sock_no_shutdown,
	.sendmsg = sock_no_sendmsg,
	.recvmsg = sock_no_recvmsg,
	.mmap = sock_no_mmap,
};

static struct proto osborn_proto = {
	.name = "OsbornPPPoX",
	.owner = THIS_MODULE,
	.obj_size = sizeof(struct osborn_pppox),
};

static int osborn_create(struct net *net, struct socket *sock, int kern,
			 unsigned int protocol)
{
	struct osborn_pppox *s;
	struct sock *sk;

	sk = sk_alloc(net, PF_PPPOX, GFP_KERNEL, &osborn_proto, kern);
	if (!sk)
		return -ENOMEM;
	sock_init_data(sock, sk);
	sock->state = SS_UNCONNECTED;
	sock->ops = &osborn_socket_ops;
	sk->sk_protocol = protocol;
	sk->sk_state = PPPOX_NONE;
	s = (struct osborn_pppox *)sk;
	s->po.chan.ops = &osborn_ops;
	s->po.chan.mtu = PPP_MRU - 80;
	s->po.chan.private = s;
	skb_queue_head_init(&s->pending);
	skb_queue_head_init(&s->reorder);
	skb_queue_head_init(&s->outgoing);
	INIT_WORK(&s->rx_work, rx_work);
	INIT_WORK(&s->tx_work, tx_work);
	return 0;
}

static int lac_create(struct net *net, struct socket *sock, int kern)
{
	return osborn_create(net, sock, kern, PX_PROTO_OLAC);
}

static int pns_create(struct net *net, struct socket *sock, int kern)
{
	return osborn_create(net, sock, kern, PX_PROTO_OPNS);
}

static const struct pppox_proto lac_proto = {
	.create = lac_create,
	.owner = THIS_MODULE,
};

static const struct pppox_proto pns_proto = {
	.create = pns_create,
	.owner = THIS_MODULE,
};

static int __init osborn_pppox_init(void)
{
	int err;

	err = proto_register(&osborn_proto, 0);
	if (err)
		return err;
	if (IS_ENABLED(CONFIG_PPPOLAC)) {
		err = register_pppox_proto(PX_PROTO_OLAC, &lac_proto);
		if (err)
			goto unregister;
	}
	if (IS_ENABLED(CONFIG_PPPOPNS)) {
		err = register_pppox_proto(PX_PROTO_OPNS, &pns_proto);
		if (err) {
			if (IS_ENABLED(CONFIG_PPPOLAC))
				unregister_pppox_proto(PX_PROTO_OLAC);
			goto unregister;
		}
	}
	return 0;
unregister:
	proto_unregister(&osborn_proto);
	return err;
}
device_initcall(osborn_pppox_init);
