/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DVB_DMXDEV_OSBORN_INDEX_PARSE_H
#define _DVB_DMXDEV_OSBORN_INDEX_PARSE_H

#include <linux/dvb/dmx.h>
#include <linux/limits.h>
#include <linux/types.h>

#define OSBORN_INDEX_TYPES (OSBORN_DMX_IDX_PUSI | OSBORN_DMX_IDX_RAI)

struct osborn_index_parser {
	u64 last_pusi;
	u8 last_cc;
	bool have_pusi;
	bool have_cc;
};

static inline void osborn_index_parser_reset(struct osborn_index_parser *p)
{
	*p = (struct osborn_index_parser){};
}

static inline u64 osborn_index_unresolved(const struct osborn_index_parser *p)
{
	/* Packet header events never require looking at a subsequent packet. */
	return U64_MAX;
}

/* Called only for a complete committed packet of the selected recording PID. */
static inline int osborn_index_parse(
	struct osborn_index_parser *p, const u8 ts[188], u64 nr, u64 types,
	int (*emit)(void *, const struct osborn_dmx_index_event_info *), void *ctx)
{
	struct osborn_dmx_index_event_info event = { .match_tsp_num = nr };
	unsigned int afc = (ts[3] >> 4) & 3;
	unsigned int cc = ts[3] & 15;
	bool payload = afc & 1;
	u8 adaptation = 0;
	int ret;

	if (ts[0] != 0x47 || (ts[1] & 0x80) || (ts[3] & 0xc0) ||
	    !afc || (afc == 2 && ts[4] != 183) ||
	    (afc == 3 && ts[4] > 182)) {
		osborn_index_parser_reset(p);
		return 0;
	}

	if ((afc & 2) && ts[4])
		adaptation = ts[5];
	if (adaptation & 0x80)
		osborn_index_parser_reset(p);
	if (payload && p->have_cc) {
		/* A repeated continuity counter cannot establish a new anchor. */
		if (cc == p->last_cc) {
			p->have_pusi = false;
			return 0;
		}
		if (cc != ((p->last_cc + 1) & 15))
			p->have_pusi = false;
	}
	if (payload) {
		p->last_cc = cc;
		p->have_cc = true;
	}

	event.pid = ((ts[1] & 0x1f) << 8) | ts[2];
	/* OEM software demux leaves STC zero without a timestamp converter. */
	if (payload && (ts[1] & 0x40)) {
		p->last_pusi = nr;
		p->have_pusi = true;
		if (types & OSBORN_DMX_IDX_PUSI) {
			event.type = OSBORN_DMX_IDX_PUSI;
			event.last_pusi_tsp_num = nr;
			ret = emit(ctx, &event);
			if (ret)
				return ret;
		}
	}
	if (p->have_pusi && (adaptation & 0x40) &&
	    (types & OSBORN_DMX_IDX_RAI)) {
		event.type = OSBORN_DMX_IDX_RAI;
		event.last_pusi_tsp_num = p->last_pusi;
		return emit(ctx, &event);
	}
	return 0;
}

#endif
