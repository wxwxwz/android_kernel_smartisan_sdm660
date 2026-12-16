/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DVB_DMXDEV_OSBORN_DVR_EVENTS_H
#define _DVB_DMXDEV_OSBORN_DVR_EVENTS_H

#include <linux/dvb/dmx.h>
#include <linux/errno.h>
#include <linux/math64.h>
#include <linux/types.h>

#define OSBORN_DVR_EVENTS_MAX 32

struct osborn_dvr_event_fence {
	u64 end;
	u64 marker;
	u32 chunk_size;
	enum osborn_dmx_event type;
};

struct osborn_dvr_events {
	struct osborn_dvr_event_fence fifo[OSBORN_DVR_EVENTS_MAX];
	unsigned int head;
	unsigned int count;
};

/* Caller serializes every operation with the shared recorder ring lock. */
static inline void osborn_dvr_events_reset(struct osborn_dvr_events *q)
{
	if (!q)
		return;
	q->head = 0;
	q->count = 0;
}

static inline bool osborn_dvr_events_full(const struct osborn_dvr_events *q)
{
	return !q || q->count == OSBORN_DVR_EVENTS_MAX;
}

static inline int osborn_dvr_event_add(struct osborn_dvr_events *q,
				      u32 type,
				      u64 marker, u64 produced, u32 chunk_size)
{
	unsigned int index;

	if (type != OSBORN_DMX_EVENT_MARKER && type != OSBORN_DMX_EVENT_EOS)
		return -EINVAL;
	if (osborn_dvr_events_full(q))
		return -ENOSPC;
	index = (q->head + q->count) % OSBORN_DVR_EVENTS_MAX;
	q->fifo[index] = (struct osborn_dvr_event_fence){
		.end = produced, .marker = marker, .chunk_size = chunk_size, .type = type,
	};
	q->count++;
	return 0;
}

/* Never issue a range for bytes already released, or past the first fence. */
static inline u32 osborn_dvr_event_chunk(const struct osborn_dvr_events *q,
					u64 start, u64 produced, u32 chunk)
{
	const struct osborn_dvr_event_fence *next = q && q->count ? &q->fifo[q->head] : NULL;
	u64 end = next ? next->end : produced;
	u64 length;

	if (next)
		chunk = next->chunk_size;
	if (!chunk || end <= start || end > produced)
		return 0;
	length = end - start;
	if (length >= chunk)
		return chunk;
	return next && next->type == OSBORN_DMX_EVENT_EOS ? (u32)length : 0;
}

static inline bool osborn_dvr_events_ready(const struct osborn_dvr_events *q,
				    u64 consumed, u64 produced, u32 chunk, u32 notified)
{
	if (consumed > produced || notified > produced - consumed)
		return false;
	return (q && q->count && q->fifo[q->head].end <= produced) ||
	       osborn_dvr_event_chunk(q, consumed + notified, produced, chunk);
}

static inline int osborn_dvr_event_get(struct osborn_dvr_events *q,
				      u64 consumed, u64 produced, u32 chunk,
				      u32 pread, u32 ring_size, u32 *notified,
				      struct osborn_dmx_filter_event *event)
{
	u32 delta = *notified;
	u32 length;

	if (!osborn_dvr_events_ready(q, consumed, produced, chunk, delta))
		return -ENODATA;
	length = osborn_dvr_event_chunk(q, consumed + delta, produced, chunk);
	if (length) {
		u32 room;

		if (!ring_size || pread >= ring_size || delta >= ring_size ||
		    produced - consumed >= ring_size)
			return -ERANGE;
		room = ring_size - pread;
		event->type = OSBORN_DMX_EVENT_NEW_REC_CHUNK;
		event->params.recording_chunk.offset = delta < room ?
			pread + delta : delta - room;
		event->params.recording_chunk.size = length;
		*notified += length;
		return 0;
	}
	event->type = q->fifo[q->head].type;
	if (event->type == OSBORN_DMX_EVENT_MARKER)
		event->params.marker.id = q->fifo[q->head].marker;
	q->head = (q->head + 1) % OSBORN_DVR_EVENTS_MAX;
	q->count--;
	return 0;
}

/* Indexed epochs start at byte zero and commit whole records of one width. */
static inline bool osborn_dvr_index_cutoff(const struct osborn_dvr_events *q,
					   u64 produced, u32 width, u64 *cutoff)
{
	u32 rem;

	div_u64_rem(produced, width, &rem);
	if (rem)
		return false;
	if (!q || !q->count) {
		*cutoff = U64_MAX;
		return true;
	}
	if (q->fifo[q->head].end > produced)
		return false;
	*cutoff = div_u64_rem(q->fifo[q->head].end, width, &rem);
	return !rem;
}

static inline bool osborn_dvr_index_before(struct osborn_index_queue *index,
					  u64 cutoff)
{
	return index && index->ready &&
	       (cutoff == U64_MAX ||
		osborn_index_slot(index, 0)->event.match_tsp_num < cutoff);
}

static inline bool osborn_dvr_index_waiting(const struct osborn_dvr_events *q,
					   const struct osborn_index_queue *index,
					   u64 cutoff)
{
	return index && q && q->count && index->watermark < cutoff;
}

static inline bool osborn_dvr_indexed_ready(const struct osborn_dvr_events *q,
					   u64 consumed, u64 produced, u32 chunk,
					   u32 notified, u32 width,
					   struct osborn_index_queue *index)
{
	u64 cutoff;

	if (!index)
		return osborn_dvr_events_ready(q, consumed, produced, chunk, notified);
	if (consumed > produced || notified > produced - consumed ||
	    !osborn_dvr_index_cutoff(q, produced, width, &cutoff))
		return false;
	if (osborn_dvr_index_before(index, cutoff))
		return true;
	if (osborn_dvr_index_waiting(q, index, cutoff))
		return osborn_dvr_event_chunk(q, consumed + notified, produced, chunk) != 0;
	return osborn_dvr_events_ready(q, consumed, produced, chunk, notified);
}

static inline int osborn_dvr_indexed_get(struct osborn_dvr_events *q,
					u64 consumed, u64 produced, u32 chunk,
					u32 pread, u32 ring_size, u32 *notified,
					struct osborn_dmx_filter_event *event,
					u32 width, struct osborn_index_queue *index)
{
	u64 cutoff;

	if (!index)
		return osborn_dvr_event_get(q, consumed, produced, chunk, pread, ring_size,
					    notified, event);
	if (!osborn_dvr_index_cutoff(q, produced, width, &cutoff))
		return -ERANGE;
	if (!osborn_dvr_indexed_ready(q, consumed, produced, chunk, *notified, width, index))
		return -ENODATA;
	if (osborn_dvr_index_before(index, cutoff)) {
		event->type = OSBORN_DMX_EVENT_NEW_INDEX_ENTRY;
		memcpy(&event->params.index, &osborn_index_slot(index, 0)->event,
		       sizeof(event->params.index));
		index->head = (index->head + 1) % OSBORN_INDEX_QUEUE_SIZE;
		index->count--;
		index->ready--;
		return 0;
	}

	return osborn_dvr_event_get(q, consumed, produced, chunk, pread, ring_size,
				    notified, event);
}

#endif
