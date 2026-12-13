/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM skb
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_skb

#if !defined(_OSBORN_SKB_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _OSBORN_SKB_TRACE_H

#include <linux/tracepoint.h>

TRACE_EVENT(print_skb_gso,

	TP_PROTO(struct sk_buff *skb, __be16 src, __be16 dest),

	TP_ARGS(skb, src, dest),

	TP_STRUCT__entry(
		__field(void *,	skbaddr)
		__field(int   ,	len)
		__field(int   ,	data_len)
		__field(__be16, src)
		__field(__be16, dest)
	),

	TP_fast_assign(
		__entry->skbaddr = skb;
		__entry->len = skb->len;
		__entry->data_len = skb->data_len;
		__entry->src = src;
		__entry->dest = dest;
	),

	TP_printk("GSO: skbaddr=%pK, len=%d, data_len=%d, src=%u, dest=%u",
		__entry->skbaddr, __entry->len, __entry->data_len,
		be16_to_cpu(__entry->src), be16_to_cpu(__entry->dest))
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../net/core
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn_skb_trace
#include <trace/define_trace.h>
