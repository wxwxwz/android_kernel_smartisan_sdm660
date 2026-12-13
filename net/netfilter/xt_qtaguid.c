// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel module to match various things tied to sockets associated with
 * locally generated outgoing packets.
 *
 * (C) 2000 Marc Boucher <marc@mbsi.ca>
 *
 * Copyright © CC Computer Consultants GmbH, 2007 - 2008
 */
/* Android socket accounting (C) 2011 Google, Inc. */
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/hashtable.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <linux/netfilter/x_tables.h>
#include <linux/netfilter/xt_qtaguid.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/sock_diag.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <net/inet_sock.h>
#include <net/netfilter/nf_socket.h>
#include <net/sock.h>

#include "xt_qtaguid_print.h"

#define MAX_QTAGUID_CTRL_INPUT_LEN 255
#define MAX_TAG_STATS 4096

/* Cookie keys do not keep sockets alive or expose kernel addresses. */
struct sock_tag {
	struct hlist_node node;
	u64 cookie;
	tag_t tag;
};

struct tag_counter_set {
	struct hlist_node node;
	uid_t uid;
	int active_set;
};

static DEFINE_HASHTABLE(sock_tags, 8);
static DEFINE_HASHTABLE(counter_sets, 8);
static DEFINE_HASHTABLE(tag_stats, 9);
static DEFINE_SPINLOCK(qtaguid_lock);
static unsigned int nr_sockets, nr_sets, nr_stats;

static int owner_check(const struct xt_mtchk_param *par)
{
	struct xt_owner_match_info *info = par->matchinfo;
	struct net *net = par->net;

	if (info->match & ~XT_OWNER_MASK)
		return -EINVAL;

	/* Only allow the common case where the userns of the writer
	 * matches the userns of the network namespace.
	 */
	if ((info->match & (XT_OWNER_UID|XT_OWNER_GID)) &&
	    (current_user_ns() != net->user_ns))
		return -EINVAL;

	/* Ensure the uids are valid */
	if (info->match & XT_OWNER_UID) {
		kuid_t uid_min = make_kuid(net->user_ns, info->uid_min);
		kuid_t uid_max = make_kuid(net->user_ns, info->uid_max);

		if (!uid_valid(uid_min) || !uid_valid(uid_max) ||
		    (info->uid_max < info->uid_min) ||
		    uid_lt(uid_max, uid_min)) {
			return -EINVAL;
		}
	}

	/* Ensure the gids are valid */
	if (info->match & XT_OWNER_GID) {
		kgid_t gid_min = make_kgid(net->user_ns, info->gid_min);
		kgid_t gid_max = make_kgid(net->user_ns, info->gid_max);

		if (!gid_valid(gid_min) || !gid_valid(gid_max) ||
		    (info->gid_max < info->gid_min) ||
		    gid_lt(gid_max, gid_min)) {
			return -EINVAL;
		}
	}

	return 0;
}

static bool owner_mt(struct sock *sk, struct xt_action_param *par)
{
	const struct xt_owner_match_info *info = par->matchinfo;
	const struct file *filp;
	struct net *net = xt_net(par);

	if (!sk || !sk->sk_socket || !net_eq(net, sock_net(sk)))
		return (info->match ^ info->invert) == 0;
	else if (info->match & info->invert & XT_OWNER_SOCKET)
		/*
		 * Socket exists but user wanted ! --socket-exists.
		 * (Single ampersands intended.)
		 */
		return false;

	read_lock_bh(&sk->sk_callback_lock);
	filp = sk->sk_socket ? sk->sk_socket->file : NULL;
	if (filp == NULL) {
		read_unlock_bh(&sk->sk_callback_lock);
		return ((info->match ^ info->invert) &
		       (XT_OWNER_UID | XT_OWNER_GID)) == 0;
	}

	if (info->match & XT_OWNER_UID) {
		kuid_t uid_min = make_kuid(net->user_ns, info->uid_min);
		kuid_t uid_max = make_kuid(net->user_ns, info->uid_max);

		if ((uid_gte(filp->f_cred->fsuid, uid_min) &&
		     uid_lte(filp->f_cred->fsuid, uid_max)) ^
		    !(info->invert & XT_OWNER_UID)) {
			read_unlock_bh(&sk->sk_callback_lock);
			return false;
		}
	}

	if (info->match & XT_OWNER_GID) {
		unsigned int i, match = false;
		kgid_t gid_min = make_kgid(net->user_ns, info->gid_min);
		kgid_t gid_max = make_kgid(net->user_ns, info->gid_max);
		struct group_info *gi = filp->f_cred->group_info;

		if (gid_gte(filp->f_cred->fsgid, gid_min) &&
		    gid_lte(filp->f_cred->fsgid, gid_max))
			match = true;

		if (!match && (info->match & XT_OWNER_SUPPL_GROUPS) && gi) {
			for (i = 0; i < gi->ngroups; ++i) {
				kgid_t group = gi->gid[i];

				if (gid_gte(group, gid_min) &&
				    gid_lte(group, gid_max)) {
					match = true;
					break;
				}
			}
		}

		if (match ^ !(info->invert & XT_OWNER_GID)) {
			read_unlock_bh(&sk->sk_callback_lock);
			return false;
		}
	}

	read_unlock_bh(&sk->sk_callback_lock);
	return true;
}

static struct sock_tag *sock_tag_find(u64 cookie)
{
	struct sock_tag *entry;

	hash_for_each_possible(sock_tags, entry, node, cookie)
		if (entry->cookie == cookie)
			return entry;
	return NULL;
}

static struct tag_counter_set *counter_set_find(uid_t uid)
{
	struct tag_counter_set *entry;

	hash_for_each_possible(counter_sets, entry, node, uid)
		if (entry->uid == uid)
			return entry;
	return NULL;
}

static void tag_stat_update(const char *name, tag_t tag, int set, enum ifs_tx_rx dir,
			    enum ifs_proto proto, unsigned int bytes)
{
	struct byte_packet_counters *bp;
	struct tag_stat *entry;

	hash_for_each_possible(tag_stats, entry, node, tag)
		if (entry->tag == tag && !strcmp(entry->ifname, name))
			goto found;
	if (nr_stats >= MAX_TAG_STATS)
		return;
	entry = kzalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		return;
	entry->tag = tag;
	strscpy(entry->ifname, name);
	hash_add(tag_stats, &entry->node, tag);
	nr_stats++;
found:
	bp = &entry->counters.bpc[set][dir][proto];
	bp->bytes += bytes;
	bp->packets++;
}

static void account_for_uid(const struct sk_buff *skb, struct sock *sk,
			    struct xt_action_param *par)
{
	struct net_device *dev = xt_in(par) ?: xt_out(par);
	enum ifs_tx_rx dir = xt_in(par) ? IFS_RX : IFS_TX;
	struct tag_counter_set *active;
	char name[IFNAMSIZ];
	struct sock_tag *st;
	enum ifs_proto proto;
	u64 cookie = 0;
	tag_t tag = 0;
	u8 protocol;
	int set;

	if (!dev)
		return;
	netdev_copy_name(dev, name);
	protocol = xt_family(par) == NFPROTO_IPV4 ?
		   ip_hdr(skb)->protocol : ipv6_hdr(skb)->nexthdr;
	proto = protocol == IPPROTO_TCP ? IFS_TCP :
		protocol == IPPROTO_UDP ? IFS_UDP : IFS_PROTO_OTHER;
	if (sk && net_eq(sock_net(sk), &init_net)) {
		read_lock_bh(&sk->sk_callback_lock);
		if (sk->sk_socket && sk->sk_socket->file)
			tag = from_kuid(&init_user_ns, sk->sk_socket->file->f_cred->fsuid);
		read_unlock_bh(&sk->sk_callback_lock);
		cookie = sock_gen_cookie(sk);
	}

	spin_lock_bh(&qtaguid_lock);
	st = cookie ? sock_tag_find(cookie) : NULL;
	if (st)
		tag = st->tag;
	active = counter_set_find(get_uid_from_tag(tag));
	set = active ? active->active_set : 0;
	tag_stat_update(name, get_utag_from_tag(tag), set, dir, proto, skb->len);
	if (get_atag_from_tag(tag))
		tag_stat_update(name, tag, set, dir, proto, skb->len);
	spin_unlock_bh(&qtaguid_lock);
}

static bool qtaguid_mt(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct xt_qtaguid_match_info *info = par->matchinfo;
	struct sock *sk = skb_to_full_sk(skb);
	struct sock *lookup = NULL;
	bool result;

	if (!sk && xt_in(par)) {
		if (xt_family(par) == NFPROTO_IPV4)
			lookup = nf_sk_lookup_slow_v4(xt_net(par), skb, xt_in(par));
#if IS_BUILTIN(CONFIG_NF_SOCKET_IPV6)
		else
			lookup = nf_sk_lookup_slow_v6(xt_net(par), skb, xt_in(par));
#endif
		if (lookup && sk_fullsock(lookup))
			sk = lookup;
	}

	/* Accounting tags never change the credentials used to match a rule. */
	result = owner_mt(sk, par);
	if (!(info->match & XT_QTAGUID_UID) && net_eq(xt_net(par), &init_net))
		account_for_uid(skb, sk, par);
	if (lookup)
		sock_gen_put(lookup);
	return result;
}

static int ctrl_cmd_tag(int fd, tag_t tag, bool remove)
{
	struct sock_tag *entry;
	struct socket *sock;
	u64 cookie;
	int ret;

	sock = sockfd_lookup(fd, &ret);
	if (!sock)
		return ret;
	if (!sock->sk || !net_eq(sock_net(sock->sk), &init_net)) {
		sockfd_put(sock);
		return -EINVAL;
	}
	cookie = sock_gen_cookie(sock->sk);
	sockfd_put(sock);

	ret = 0;
	spin_lock_bh(&qtaguid_lock);
	entry = sock_tag_find(cookie);
	if (remove) {
		if (!entry) {
			ret = -EINVAL;
		} else {
			hash_del(&entry->node);
			kfree(entry);
			nr_sockets--;
		}
	} else if (entry) {
		entry->tag = tag;
	} else if (nr_sockets >= DEFAULT_MAX_SOCK_TAGS) {
		ret = -ENOSPC;
	} else {
		entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
		if (!entry) {
			ret = -ENOMEM;
		} else {
			entry->cookie = cookie;
			entry->tag = tag;
			hash_add(sock_tags, &entry->node, cookie);
			nr_sockets++;
		}
	}
	spin_unlock_bh(&qtaguid_lock);
	return ret;
}

static int ctrl_cmd_counter_set(uid_t uid, int set)
{
	struct tag_counter_set *entry;

	if (set < 0 || set >= IFS_MAX_COUNTER_SETS)
		return -EINVAL;
	guard(spinlock_bh)(&qtaguid_lock);
	entry = counter_set_find(uid);
	if (entry) {
		entry->active_set = set;
		return 0;
	}
	if (nr_sets >= MAX_TAG_STATS)
		return -ENOSPC;
	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		return -ENOMEM;
	entry->uid = uid;
	entry->active_set = set;
	hash_add(counter_sets, &entry->node, uid);
	nr_sets++;
	return 0;
}

static void ctrl_cmd_delete(tag_t acct, uid_t uid)
{
	struct tag_counter_set *active;
	struct hlist_node *tmp;
	struct tag_stat *stat;
	struct sock_tag *st;
	int bkt;

	guard(spinlock_bh)(&qtaguid_lock);
	hash_for_each_safe(sock_tags, bkt, tmp, st, node) {
		if (get_uid_from_tag(st->tag) == uid &&
		    (!acct || get_atag_from_tag(st->tag) == acct)) {
			hash_del(&st->node);
			kfree(st);
			nr_sockets--;
		}
	}
	hash_for_each_safe(tag_stats, bkt, tmp, stat, node) {
		if (get_uid_from_tag(stat->tag) != uid)
			continue;
		if (acct && get_atag_from_tag(stat->tag) != acct)
			continue;
		hash_del(&stat->node);
		kfree(stat);
		nr_stats--;
	}
	active = counter_set_find(uid);
	if (!acct && active) {
		hash_del(&active->node);
		kfree(active);
		nr_sets--;
	}
}

static int qtaguid_ctrl_parse(int argc, char **argv)
{
	uid_t uid = from_kuid(&init_user_ns, current_fsuid());
	tag_t acct = 0;
	int val;

	if (argc < 2 || strlen(argv[0]) != 1)
		return -EINVAL;
	switch (*argv[0]) {
	case 't':
		if (argc > 4 || kstrtoint(argv[1], 10, &val) ||
		    (argc >= 3 && kstrtou64(argv[2], 10, &acct)) || !valid_atag(acct) ||
		    (argc == 4 && kstrtouint(argv[3], 10, &uid)) || uid == (uid_t)-1)
			return -EINVAL;
		return ctrl_cmd_tag(val, combine_atag_with_uid(acct, uid), false);
	case 'u':
		if (argc != 2 || kstrtoint(argv[1], 10, &val))
			return -EINVAL;
		return ctrl_cmd_tag(val, 0, true);
	case 's':
		if (argc != 3 || kstrtoint(argv[1], 10, &val) ||
		    kstrtouint(argv[2], 10, &uid) || uid == (uid_t)-1)
			return -EINVAL;
		return ctrl_cmd_counter_set(uid, val);
	case 'd':
		if (argc > 3 || kstrtou64(argv[1], 10, &acct) || !valid_atag(acct) ||
		    (argc == 3 && kstrtouint(argv[2], 10, &uid)))
			return -EINVAL;
		ctrl_cmd_delete(acct, uid);
		return 0;
	default:
		return -EINVAL;
	}
}

static ssize_t qtaguid_ctrl_proc_write(struct file *file, const char __user *buf,
				       size_t count, loff_t *ppos)
{
	char input[MAX_QTAGUID_CTRL_INPUT_LEN + 1];
	int argc, ret;
	char **argv;

	if (!capable(CAP_NET_ADMIN) || !file_ns_capable(file, &init_user_ns, CAP_NET_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(input))
		return -EINVAL;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	if (memchr(input, 0, count))
		return -EINVAL;
	input[count] = 0;
	argv = argv_split(GFP_KERNEL, input, &argc);
	if (!argv)
		return -ENOMEM;
	ret = qtaguid_ctrl_parse(argc, argv);
	argv_free(argv);
	if (ret)
		return ret;
	return count;
}

static const struct proc_ops proc_qtaguid_ctrl_fops = {
	.proc_write = qtaguid_ctrl_proc_write,
};

static int qtaguid_stats_proc_show(struct seq_file *m, void *v)
{
	struct tag_stat *entry;
	unsigned int index = 1;
	int bkt, set;

	if (!capable(CAP_NET_ADMIN) || !file_ns_capable(m->file, &init_user_ns, CAP_NET_ADMIN))
		return -EPERM;
	pp_stats_header(m);
	for (bkt = 0; bkt < HASH_SIZE(tag_stats); bkt++) {
		guard(spinlock_bh)(&qtaguid_lock);
		hlist_for_each_entry(entry, &tag_stats[bkt], node) {
			for (set = 0; set < IFS_MAX_COUNTER_SETS; set++)
				pp_stats_line(m, entry, ++index, set);
			if (seq_has_overflowed(m))
				return 0;
		}
	}
	return 0;
}

#define QTAGUID_MATCH(fam) { \
	.name = "owner", .revision = 1, .family = (fam), \
	.checkentry = owner_check, .match = qtaguid_mt, \
	.matchsize = sizeof(struct xt_qtaguid_match_info), \
	.hooks = BIT(NF_INET_LOCAL_IN) | BIT(NF_INET_LOCAL_OUT) | BIT(NF_INET_POST_ROUTING), \
	.me = THIS_MODULE, \
}

static struct xt_match qtaguid_mt_reg[] __read_mostly = {
	QTAGUID_MATCH(NFPROTO_IPV4),
	QTAGUID_MATCH(NFPROTO_IPV6),
};

static int __init qtaguid_mt_init(void)
{
	struct proc_dir_entry *dir;
	int ret = -ENOMEM;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	dir = proc_mkdir("xt_qtaguid", init_net.proc_net);
	if (!dir)
		return -ENOMEM;
	if (!proc_create("ctrl", 0200, dir, &proc_qtaguid_ctrl_fops) ||
	    !proc_create_single("stats", 0400, dir, qtaguid_stats_proc_show))
		goto fail;
	ret = xt_register_matches(qtaguid_mt_reg, ARRAY_SIZE(qtaguid_mt_reg));
	if (!ret)
		return 0;
fail:
	proc_remove(dir);
	return ret;
}
module_init(qtaguid_mt_init);
MODULE_DESCRIPTION("Osborn socket owner accounting");
MODULE_LICENSE("GPL");
MODULE_ALIAS("ipt_owner");
MODULE_ALIAS("ip6t_owner");
MODULE_ALIAS("ipt_qtaguid");
MODULE_ALIAS("ip6t_qtaguid");
