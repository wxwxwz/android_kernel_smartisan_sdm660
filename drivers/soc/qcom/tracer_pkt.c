// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <linux/preempt.h>
#include <asm/arch_timer.h>
#include <linux/unaligned.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/types.h>
#include <soc/qcom/tracer_pkt.h>
#define CREATE_TRACE_POINTS
#include "tracer_pkt_private.h"

static unsigned int qdss_tracing;
module_param_named(qdss_tracing_enable, qdss_tracing,
		   uint, 0644);

#define TRACER_PKT_VERSION 1
#define MAX_CC_WLEN 3
#define HEX_DUMP_HDR "Tracer Packet:"

/**
 * struct tracer_pkt_hdr - data structure defining the tracer packet header
 * @version:		Tracer Packet version.
 * @reserved:		Reserved fields in the tracer packet.
 * @id_valid:		Indicates the presence of a subsystem & transport ID.
 * @qdss_tracing:	Enable the event logging to QDSS.
 * @ccl:		Client cookie/private information length in words.
 * @pkt_len:		Length of the tracer packet in words.
 * @pkt_offset:		Offset into the packet to log events, in words.
 * @clnt_event_cfg:	Client-specific event configuration bit mask.
 * @glink_event_cfg:	G-Link-specific event configuration bit mask.
 * @base_ts:		Base timestamp when the tracer packet is initialized.
 * @cc:			Client cookie/private information.
 */
struct tracer_pkt_hdr {
	uint16_t version:4;
	uint16_t reserved:8;
	uint16_t id_valid:1;
	uint16_t qdss_tracing:1;
	uint16_t ccl:2;
	uint16_t pkt_len;
	uint16_t pkt_offset;
	uint16_t clnt_event_cfg;
	uint32_t glink_event_cfg;
	u64 base_ts;
	uint32_t cc[MAX_CC_WLEN];
} __packed;

/**
 * struct tracer_pkt_event - data structure defining the tracer packet event
 * @event_id:	Event ID.
 * @event_ts:	Timestamp at which the event occurred.
 */
struct tracer_pkt_event {
	uint32_t event_id;
	uint32_t event_ts;
};

static_assert(sizeof(struct tracer_pkt_hdr) == 32);
static_assert(sizeof(struct tracer_pkt_event) == 8);

static u64 tracer_pkt_timestamp(void)
{
	u64 timestamp;

	/* The counter erratum handler is per CPU. */
	preempt_disable_notrace();
	timestamp = __arch_counter_get_cntvct_stable();
	preempt_enable_notrace();
	return timestamp;
}

static bool tracer_pkt_valid(const struct tracer_pkt_hdr *hdr)
{
	return hdr && hdr->version == TRACER_PKT_VERSION &&
	       hdr->pkt_offset >= sizeof(*hdr) / sizeof(u32) &&
	       hdr->pkt_offset <= hdr->pkt_len;
}

int tracer_pkt_init(void *data, size_t data_len, u16 client_event_cfg,
		    u32 glink_event_cfg, void *pkt_priv, size_t pkt_priv_len)
{
	struct tracer_pkt_hdr hdr = {};
	size_t len = min(pkt_priv_len, sizeof(hdr.cc));

	if (!data || !data_len || (len && !pkt_priv) ||
	    !IS_ALIGNED(data_len, sizeof(u32)))
		return -EINVAL;
	if (data_len < sizeof(hdr))
		return -ETOOSMALL;
	if (data_len / sizeof(u32) > U16_MAX)
		return -E2BIG;

	hdr.version = TRACER_PKT_VERSION;
	hdr.qdss_tracing = !!READ_ONCE(qdss_tracing);
	hdr.ccl = DIV_ROUND_UP(len, sizeof(u32));
	hdr.pkt_len = data_len / sizeof(u32);
	hdr.pkt_offset = sizeof(hdr) / sizeof(u32);
	hdr.clnt_event_cfg = client_event_cfg;
	hdr.glink_event_cfg = glink_event_cfg;
	hdr.base_ts = tracer_pkt_timestamp();
	if (len)
		memcpy(hdr.cc, pkt_priv, len);
	memcpy(data, &hdr, sizeof(hdr));
	return 0;
}
EXPORT_SYMBOL(tracer_pkt_init);

int tracer_pkt_set_event_cfg(void *data, u16 client_event_cfg, u32 glink_event_cfg)
{
	struct tracer_pkt_hdr *hdr = data;

	if (!tracer_pkt_valid(hdr))
		return -EINVAL;
	hdr->clnt_event_cfg = client_event_cfg;
	hdr->glink_event_cfg = glink_event_cfg;
	return 0;
}
EXPORT_SYMBOL(tracer_pkt_set_event_cfg);

int tracer_pkt_log_event(void *data, u32 event_id)
{
	struct tracer_pkt_hdr *hdr = data;
	struct tracer_pkt_event event;
	u32 cc[MAX_CC_WLEN];

	if (!tracer_pkt_valid(hdr))
		return -EINVAL;
	if (READ_ONCE(qdss_tracing)) {
		memcpy(cc, hdr->cc, sizeof(cc));
		trace_tracer_pkt_event(event_id, cc);
		return 0;
	}
	if (hdr->pkt_len - hdr->pkt_offset < sizeof(event) / sizeof(u32))
		return -ETOOSMALL;

	event.event_id = event_id;
	event.event_ts = lower_32_bits(tracer_pkt_timestamp());
	memcpy(data + hdr->pkt_offset * sizeof(u32), &event, sizeof(event));
	hdr->pkt_offset += sizeof(event) / sizeof(u32);
	return 0;
}
EXPORT_SYMBOL(tracer_pkt_log_event);

size_t tracer_pkt_calc_hex_dump_size(void *data, size_t data_len)
{
	const struct tracer_pkt_hdr *hdr = data;

	if (data_len < sizeof(*hdr) || !tracer_pkt_valid(hdr) ||
	    hdr->pkt_len * sizeof(u32) > data_len)
		return -EINVAL;
	return sizeof(HEX_DUMP_HDR) + hdr->pkt_len * 11 + 1;
}
EXPORT_SYMBOL(tracer_pkt_calc_hex_dump_size);

int tracer_pkt_hex_dump(void *buf, size_t buf_len, void *data, size_t data_len)
{
	size_t need = tracer_pkt_calc_hex_dump_size(data, data_len);
	const struct tracer_pkt_hdr *hdr = data;
	char *dst = buf;
	size_t pos, words, i;

	if (!buf || IS_ERR_VALUE(need) || buf_len < need)
		return -EINVAL;
	words = hdr->pkt_len;
	pos = scnprintf(dst, need, "%s\n", HEX_DUMP_HDR);
	for (i = 0; i < words; i++)
		pos += scnprintf(dst + pos, need - pos, "0x%08x\n",
				 get_unaligned((const u32 *)data + i));
	return 0;
}
EXPORT_SYMBOL(tracer_pkt_hex_dump);
