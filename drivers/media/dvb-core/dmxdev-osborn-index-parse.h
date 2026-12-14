/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DVB_DMXDEV_OSBORN_INDEX_PARSE_H
#define _DVB_DMXDEV_OSBORN_INDEX_PARSE_H

#include <linux/dvb/dmx.h>
#include <linux/limits.h>
#include <linux/types.h>

#include "dmxdev-osborn-stamp.h"

#define OSBORN_INDEX_FRAME_ENDS (OSBORN_DMX_IDX_MPEG_I_FRAME_END | \
	OSBORN_DMX_IDX_MPEG_P_FRAME_END | OSBORN_DMX_IDX_MPEG_B_FRAME_END)
#define OSBORN_INDEX_FIRST_FRAME (OSBORN_DMX_IDX_MPEG_FIRST_SEQ_FRAME_START | \
	OSBORN_DMX_IDX_MPEG_FIRST_SEQ_FRAME_END)
#define OSBORN_INDEX_FRAME_STARTS (OSBORN_DMX_IDX_MPEG_I_FRAME_START | \
	OSBORN_DMX_IDX_MPEG_P_FRAME_START | OSBORN_DMX_IDX_MPEG_B_FRAME_START)
#define OSBORN_INDEX_FRAME_TYPES (OSBORN_INDEX_FRAME_ENDS | OSBORN_INDEX_FIRST_FRAME | \
	OSBORN_INDEX_FRAME_STARTS)
#define OSBORN_INDEX_MPEG_TYPES (OSBORN_DMX_IDX_MPEG_SEQ_HEADER | OSBORN_DMX_IDX_MPEG_GOP | \
	OSBORN_INDEX_FRAME_TYPES)
#define OSBORN_INDEX_H264_STARTS (OSBORN_DMX_IDX_H264_IDR_START | OSBORN_DMX_IDX_H264_NON_IDR_START)
#define OSBORN_INDEX_H264_ENDS (OSBORN_DMX_IDX_H264_IDR_END | OSBORN_DMX_IDX_H264_NON_IDR_END)
#define OSBORN_INDEX_H264_FIRST (OSBORN_DMX_IDX_H264_FIRST_SPS_FRAME_START | \
	OSBORN_DMX_IDX_H264_FIRST_SPS_FRAME_END)
#define OSBORN_INDEX_H264_SLICE_TYPES (OSBORN_DMX_IDX_H264_IDR_ISLICE_START | \
	OSBORN_DMX_IDX_H264_NON_IDR_PSLICE_START | OSBORN_DMX_IDX_H264_NON_IDR_BSLICE_START)
#define OSBORN_INDEX_H264_TYPES (OSBORN_INDEX_H264_STARTS | OSBORN_INDEX_H264_ENDS | \
	OSBORN_INDEX_H264_FIRST | OSBORN_DMX_IDX_H264_SPS | OSBORN_DMX_IDX_H264_PPS | \
	OSBORN_DMX_IDX_H264_ACCESS_UNIT_DEL | OSBORN_DMX_IDX_H264_SEI | \
	OSBORN_INDEX_H264_SLICE_TYPES)
#define OSBORN_INDEX_ES_TYPES (OSBORN_INDEX_MPEG_TYPES | OSBORN_INDEX_H264_TYPES)
#define OSBORN_INDEX_TYPES (OSBORN_DMX_IDX_PUSI | OSBORN_DMX_IDX_RAI | OSBORN_INDEX_ES_TYPES)

static inline bool osborn_index_codec_matches(u32 codec, u64 types)
{
	return (!(types & OSBORN_INDEX_MPEG_TYPES) || codec == OSBORN_DMX_VIDEO_CODEC_MPEG2) &&
	       (!(types & OSBORN_INDEX_H264_TYPES) || codec == OSBORN_DMX_VIDEO_CODEC_H264);
}

struct osborn_index_origin {
	u64 packet;
	u64 pusi;
	size_t ring_offset;
	struct osborn_index_stamp stamp;
	u8 byte_offset;
};

typedef int (*osborn_index_emit_t)(void *, const struct osborn_dmx_index_event_info *, size_t);

struct osborn_index_parser {
	u64 last_pusi;
	u8 last_cc;
	bool have_pusi;
	bool have_cc;
	bool pes;
	bool pes_bounded;
	u8 header[9];
	u8 header_count;
	u8 optional_left;
	u8 prefix;
	u8 match_offset;
	u8 picture_left;
	u32 h264_slice_type;
	u64 frame_end;
	bool first_pending;
	bool first_notified;
	u16 pes_left;
	struct osborn_index_origin zero[2];
};

static inline void osborn_index_parser_reset(struct osborn_index_parser *p)
{
	*p = (struct osborn_index_parser){};
}

static inline u64 osborn_index_unresolved(const struct osborn_index_parser *p)
{
	return (p->prefix || p->picture_left) ? p->zero[0].packet : U64_MAX;
}

static inline u8 osborn_index_match_offset(const struct osborn_index_parser *p)
{
	return p->match_offset;
}

static inline void osborn_index_es_reset(struct osborn_index_parser *p)
{
	p->pes = false;
	p->prefix = 0;
	p->picture_left = 0;
	p->frame_end = 0;
	p->first_pending = false;
	p->first_notified = false;
}

static inline int osborn_index_emit_pattern(
	struct osborn_index_parser *p, struct osborn_dmx_index_event_info *event,
	u64 type, u64 types, osborn_index_emit_t emit, void *ctx)
{
	if (!(type & types))
		return 0;
	event->type = type;
	event->match_tsp_num = p->zero[0].packet;
	event->last_pusi_tsp_num = p->zero[0].pusi;
	event->stc = p->zero[0].stamp.valid ? p->zero[0].stamp.stc : 0;
	p->match_offset = p->zero[0].byte_offset;
	return emit(ctx, event, p->zero[0].ring_offset);
}

static inline int osborn_index_pattern(
	struct osborn_index_parser *p, struct osborn_dmx_index_event_info *event,
	u64 type, u64 types, bool h264, osborn_index_emit_t emit, void *ctx)
{
	u64 seq = h264 ? OSBORN_DMX_IDX_H264_SPS : OSBORN_DMX_IDX_MPEG_SEQ_HEADER;
	u64 starts = h264 ? OSBORN_INDEX_H264_STARTS : OSBORN_INDEX_FRAME_STARTS;
	u64 first_start = h264 ? OSBORN_DMX_IDX_H264_FIRST_SPS_FRAME_START :
				 OSBORN_DMX_IDX_MPEG_FIRST_SEQ_FRAME_START;
	u64 first_end = h264 ? OSBORN_DMX_IDX_H264_FIRST_SPS_FRAME_END :
			       OSBORN_DMX_IDX_MPEG_FIRST_SEQ_FRAME_END;
	int ret;

	if (p->frame_end) {
		ret = osborn_index_emit_pattern(p, event, p->frame_end, types, emit, ctx);
		if (ret)
			return ret;
		if (p->first_notified && (types & first_end)) {
			ret = osborn_index_emit_pattern(p, event, first_end, types, emit, ctx);
			if (ret)
				return ret;
			p->first_notified = false;
		}
	}
	if (type == seq) {
		p->first_pending = true;
		p->first_notified = false;
		p->frame_end = 0;
	} else if (!(type & starts)) {
		p->frame_end = 0;
	} else {
		if (p->first_pending) {
			p->first_pending = false;
			p->first_notified = true;
			ret = osborn_index_emit_pattern(p, event, first_start, types, emit, ctx);
			if (ret)
				return ret;
		}
		/* In OEM UAPI each picture END bit directly follows its START. */
		p->frame_end = type << 1;
	}
	return osborn_index_emit_pattern(p, event, type, types, emit, ctx);
}

static inline u32 osborn_index_h264_slice(u8 byte, u64 types)
{
	u32 generic = (byte & 0x1f) == 5 ? OSBORN_DMX_IDX_H264_IDR_START :
					   OSBORN_DMX_IDX_H264_NON_IDR_START;
	u32 detail;

	/* The OEM search selects the first enabled match: generic first. */
	if (types & (generic | OSBORN_INDEX_H264_ENDS | OSBORN_INDEX_H264_FIRST))
		return generic;

	/* These are legacy NAL-header markers, not decoded slice_type values. */
	switch (byte) {
	case 0x65:
		detail = OSBORN_DMX_IDX_H264_IDR_ISLICE_START;
		break;
	case 0x41:
		detail = OSBORN_DMX_IDX_H264_NON_IDR_PSLICE_START;
		break;
	case 0x01:
		detail = OSBORN_DMX_IDX_H264_NON_IDR_BSLICE_START;
		break;
	default:
		return 0;
	}

	return types & detail;
}

static inline int osborn_index_h264_header(struct osborn_index_parser *p, u8 byte,
					  struct osborn_dmx_index_event_info *event,
					  u64 types, osborn_index_emit_t emit, void *ctx)
{
	u8 nal = byte & 0x1f;
	u64 type, mask;

	if (byte & 0x80)
		return 0;
	switch (nal) {
	case 1:
	case 5:
		p->h264_slice_type = osborn_index_h264_slice(byte, types);
		if (p->h264_slice_type)
			p->picture_left = 1;
		return 0;
	case 6:
		type = OSBORN_DMX_IDX_H264_SEI;
		break;
	case 7:
		type = OSBORN_DMX_IDX_H264_SPS;
		break;
	case 8:
		type = OSBORN_DMX_IDX_H264_PPS;
		break;
	case 9:
		type = OSBORN_DMX_IDX_H264_ACCESS_UNIT_DEL;
		break;
	default:
		return 0;
	}

	mask = type;
	if (type == OSBORN_DMX_IDX_H264_SPS)
		mask |= OSBORN_INDEX_H264_FIRST;
	if (!(types & mask))
		return 0;
	return osborn_index_pattern(p, event, type, types, true, emit, ctx);
}

static inline int osborn_index_es_byte(struct osborn_index_parser *p, u8 byte,
				      const struct osborn_index_origin *origin,
				      struct osborn_dmx_index_event_info *event,
				      u64 types, osborn_index_emit_t emit, void *ctx)
{
	bool h264 = types & OSBORN_INDEX_H264_TYPES;

	if (p->picture_left) {
		u64 type;

		if (--p->picture_left)
			return 0;
		if (h264) {
			/* The OEM marker requires first_mb_in_slice == 0. */
			if (!(byte & 0x80))
				return 0;
			return osborn_index_pattern(p, event, p->h264_slice_type, types, true,
						    emit, ctx);
		}
		switch ((byte >> 3) & 7) {
		case 1:
			type = OSBORN_DMX_IDX_MPEG_I_FRAME_START;
			break;
		case 2:
			type = OSBORN_DMX_IDX_MPEG_P_FRAME_START;
			break;
		case 3:
			type = OSBORN_DMX_IDX_MPEG_B_FRAME_START;
			break;
		default:
			return 0;
		}
		if (!(types & (type | OSBORN_INDEX_FRAME_ENDS | OSBORN_INDEX_FIRST_FRAME)))
			return 0;
		return osborn_index_pattern(p, event, type, types, false, emit, ctx);
	}
	if (p->prefix == 3) {
		p->prefix = 0;
		if (h264)
			return osborn_index_h264_header(p, byte, event, types, emit, ctx);
		if (!byte && (types & OSBORN_INDEX_FRAME_TYPES)) {
			p->picture_left = 2;
			return 0;
		}
		if (byte == 0xb3 && (types & (OSBORN_DMX_IDX_MPEG_SEQ_HEADER |
					      OSBORN_INDEX_FIRST_FRAME)))
			return osborn_index_pattern(p, event, OSBORN_DMX_IDX_MPEG_SEQ_HEADER,
						    types, false, emit, ctx);
		if (byte == 0xb8 && (types & OSBORN_DMX_IDX_MPEG_GOP))
			return osborn_index_pattern(p, event, OSBORN_DMX_IDX_MPEG_GOP,
						    types, false, emit, ctx);
		return 0;
	}
	if (!byte) {
		if (p->prefix == 2) {
			p->zero[0] = p->zero[1];
			p->zero[1] = *origin;
		} else {
			p->zero[p->prefix++] = *origin;
		}
	} else if (byte == 1 && p->prefix == 2) {
		p->prefix = 3;
	} else {
		p->prefix = 0;
	}
	return 0;
}

static inline int osborn_index_pes_byte(struct osborn_index_parser *p, u8 byte,
				       const struct osborn_index_origin *origin,
				       struct osborn_dmx_index_event_info *event,
				       u64 types, osborn_index_emit_t emit, void *ctx)
{
	if (p->header_count < sizeof(p->header)) {
		unsigned int n;

		p->header[p->header_count++] = byte;
		if (p->header_count != sizeof(p->header))
			return 0;
		n = (p->header[4] << 8) | p->header[5];
		/* Clear MPEG-2 syntax video PES; never scan the optional header. */
		if (p->header[0] || p->header[1] || p->header[2] != 1 ||
		    (p->header[3] & 0xf0) != 0xe0 ||
		    (p->header[6] & 0xf0) != 0x80 ||
		    (p->header[7] & 0xc0) == 0x40 ||
		    ((p->header[7] & 0xc0) == 0x80 && byte < 5) ||
		    ((p->header[7] & 0xc0) == 0xc0 && byte < 10) ||
		    (n && n < 3U + byte)) {
			osborn_index_es_reset(p);
			return 0;
		}
		/* An aligned video PES starts at a new access/sync boundary. */
		if (p->header[6] & 0x04) {
			p->prefix = 0;
			p->picture_left = 0;
		}
		p->pes_bounded = n != 0;
		p->pes_left = n ? n - 3 : 0;
		p->optional_left = byte;
		return 0;
	}
	if (p->pes_bounded) {
		if (!p->pes_left)
			return 0;
		p->pes_left--;
	}
	if (p->optional_left) {
		p->optional_left--;
		return 0;
	}
	return osborn_index_es_byte(p, byte, origin, event, types, emit, ctx);
}

/* Called only for a complete committed packet of the selected recording PID. */
static inline int osborn_index_parse(
	struct osborn_index_parser *p, const u8 ts[188], u64 nr,
	size_t ring_offset, u64 types, struct osborn_index_stamp stamp,
	osborn_index_emit_t emit, void *ctx)
{
	struct osborn_dmx_index_event_info event = {
		.match_tsp_num = nr,
		.stc = stamp.valid ? stamp.stc : 0,
	};
	unsigned int afc = (ts[3] >> 4) & 3;
	unsigned int cc = ts[3] & 15;
	bool payload = afc & 1;
	u8 adaptation = 0;
	unsigned int i;
	struct osborn_index_origin origin;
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
			osborn_index_es_reset(p);
			return 0;
		}
		if (cc != ((p->last_cc + 1) & 15)) {
			p->have_pusi = false;
			osborn_index_es_reset(p);
		}
	}
	if (payload) {
		p->last_cc = cc;
		p->have_cc = true;
	}

	p->match_offset = 0;
	event.pid = ((ts[1] & 0x1f) << 8) | ts[2];
	if (payload && (ts[1] & 0x40)) {
		if (!p->pes || p->header_count < sizeof(p->header) ||
		    p->optional_left || (p->pes_bounded && p->pes_left))
			osborn_index_es_reset(p);
		p->pes = true;
		p->header_count = 0;
		p->last_pusi = nr;
		p->have_pusi = true;
		if (types & OSBORN_DMX_IDX_PUSI) {
			event.type = OSBORN_DMX_IDX_PUSI;
			event.last_pusi_tsp_num = nr;
			ret = emit(ctx, &event, ring_offset);
			if (ret)
				return ret;
		}
	}
	if (p->have_pusi && (adaptation & 0x40) &&
	    (types & OSBORN_DMX_IDX_RAI)) {
		event.type = OSBORN_DMX_IDX_RAI;
		event.last_pusi_tsp_num = p->last_pusi;
		ret = emit(ctx, &event, ring_offset);
		if (ret)
			return ret;
	}
	if (!payload || !p->pes || !p->have_pusi || !(types & OSBORN_INDEX_ES_TYPES))
		return 0;
	origin = (struct osborn_index_origin){
		.packet = nr, .pusi = p->last_pusi, .ring_offset = ring_offset,
		.stamp = stamp,
	};
	i = (afc & 2) ? 5 + ts[4] : 4;
	for (; i < 188 && p->pes; i++) {
		origin.byte_offset = i;
		ret = osborn_index_pes_byte(p, ts[i], &origin, &event, types, emit, ctx);
		if (ret)
			return ret;
	}
	return 0;
}

#endif
