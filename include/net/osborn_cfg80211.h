/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_OSBORN_CFG80211_H
#define _NET_OSBORN_CFG80211_H

#include <net/cfg80211.h>

#ifdef CONFIG_IP_OSBORN_COMPAT
/* For trusted application hints only, after registration of the wiphy. */
int regulatory_hint_user(const char *alpha2,
			 enum nl80211_user_reg_hint_type user_reg_hint_type);
void cfg80211_ap_stopped(struct net_device *netdev, gfp_t gfp);
bool cfg80211_is_gratuitous_arp_unsolicited_na(struct sk_buff *skb);
#endif

#endif
