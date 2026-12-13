// SPDX-License-Identifier: GPL-2.0-only
/* Socket accounting for Osborn, based on xt_qtaguid (C) 2011 Google, Inc. */
#include "xt_qtaguid_print.h"

void pp_stats_header(struct seq_file *m)
{
	seq_puts(m, "idx iface acct_tag_hex uid_tag_int cnt_set ");
	seq_puts(m, "rx_bytes rx_packets ");
	seq_puts(m, "tx_bytes tx_packets ");
	seq_puts(m, "rx_tcp_bytes rx_tcp_packets ");
	seq_puts(m, "rx_udp_bytes rx_udp_packets ");
	seq_puts(m, "rx_other_bytes rx_other_packets ");
	seq_puts(m, "tx_tcp_bytes tx_tcp_packets ");
	seq_puts(m, "tx_udp_bytes tx_udp_packets ");
	seq_puts(m, "tx_other_bytes tx_other_packets\n");
}

void pp_stats_line(struct seq_file *m, struct tag_stat *entry, unsigned int index, int set)
{
	struct data_counters *cnts = &entry->counters;
	int dir, proto;

	seq_printf(m, "%u %s 0x%llx %u %d %llu %llu %llu %llu", index, entry->ifname,
		   get_atag_from_tag(entry->tag), get_uid_from_tag(entry->tag), set,
		   dc_sum_bytes(cnts, set, IFS_RX), dc_sum_packets(cnts, set, IFS_RX),
		   dc_sum_bytes(cnts, set, IFS_TX), dc_sum_packets(cnts, set, IFS_TX));
	for (dir = IFS_RX; dir >= IFS_TX; dir--) {
		for (proto = 0; proto < IFS_MAX_PROTOS; proto++) {
			struct byte_packet_counters *bp = &cnts->bpc[set][dir][proto];

			seq_printf(m, " %llu %llu", bp->bytes, bp->packets);
		}
	}
	seq_putc(m, '\n');
}
