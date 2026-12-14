/* SPDX-License-Identifier: GPL-2.0-only */
/* Metadata for the ordinary 188-byte Osborn software recording ring. */

#define OSBORN_INDEX_PIDS 8
#define OSBORN_TS_PACKET_SIZE 188
/*
 * A packet has at most 184 ES bytes and can finish one code from the
 * preceding packet. Each code consumes at least four bytes and can produce
 * up to four events, plus up to two packet-header events.
 */
#define OSBORN_INDEX_PACKET_EVENTS (4 * (184 / 4 + 1) + 2)

struct osborn_index_packet_events {
	struct osborn_index_slot events[OSBORN_INDEX_PACKET_EVENTS];
	unsigned int count;
};

struct osborn_index_pid {
	struct osborn_index_parser parser;
	u64 types;
	u16 pid;
};

struct osborn_index_stream {
	struct osborn_index_queue queue;
	struct osborn_index_pid pids[OSBORN_INDEX_PIDS];
	struct osborn_index_packet_events packet_events;
	u64 packets;
	unsigned int used;
};

static struct osborn_index_stream *osborn_record_index(struct dmxdev_filter *f)
{
	return f->osborn_idx ?
		container_of(f->osborn_idx, struct osborn_index_stream, queue) : NULL;
}

static u64 osborn_record_index_next_packet(struct dmxdev_filter *f)
{
	struct osborn_index_stream *stream = osborn_record_index(f);

	lockdep_assert_held(&f->dev->lock);
	return stream ? stream->packets : 0;
}

static void osborn_record_index_break(struct osborn_index_stream *stream)
{
	unsigned int i;

	for (i = 0; i < stream->used; i++)
		osborn_index_parser_reset(&stream->pids[i].parser);
}

static void osborn_record_index_reset(struct dmxdev_filter *f, bool restart)
{
	struct osborn_index_stream *stream = osborn_record_index(f);

	lockdep_assert_held(&f->dev->lock);
	if (!stream)
		return;

	osborn_index_reset(&stream->queue);
	osborn_record_index_break(stream);
	if (restart)
		stream->packets = 0;
	/* A flush after EOS does not authorize new packet writes. */
	if (!restart && f->osborn_events->eos_state)
		osborn_index_advance(&stream->queue, U64_MAX);
}

static void osborn_record_index_release(struct dmxdev_filter *f)
{
	struct osborn_index_stream *stream;

	spin_lock_irq(&f->dev->lock);
	stream = osborn_record_index(f);
	f->osborn_idx = NULL;
	spin_unlock_irq(&f->dev->lock);
	kvfree(stream);
}

static int osborn_record_index_collect(void *data,
				       const struct osborn_dmx_index_event_info *event,
				       size_t match_offset)
{
	struct osborn_index_packet_events *out = data;
	struct osborn_index_slot *slot;

	if (out->count == ARRAY_SIZE(out->events))
		return -EOVERFLOW;
	slot = &out->events[out->count++];
	slot->event = *event;
	slot->ring_offset = match_offset;
	return 0;
}

/* The recorder lock protecting this stream and its queue is held. */
static void osborn_record_index_stream_advance(struct osborn_index_stream *stream)
{
	u64 watermark = stream->packets;
	unsigned int i;

	for (i = 0; i < stream->used; i++) {
		struct osborn_index_pid *p = &stream->pids[i];

		if (p->types)
			watermark = min(watermark, osborn_index_unresolved(&p->parser));
	}
	osborn_index_advance(&stream->queue, watermark);
}

/* A successful ring write has already published this packet; its ordinal
 * includes unindexed PIDs, but never missing or rejected data. The caller
 * holds the lock of the recorder ring; a stream belongs to only one ring.
 */
static int osborn_record_index_stream_packet(struct osborn_index_stream *stream,
					    const u8 *ts, size_t offset,
					    size_t ring_size, u32 disabled_mask,
					    struct osborn_index_stamp stamp)
{
	struct osborn_index_packet_events *out;
	struct osborn_index_queue *q;
	u16 pid = ((ts[1] & 0x1f) << 8) | ts[2];
	u64 packet;
	unsigned int i;
	int ret;

	if (!stream)
		return -EOVERFLOW;

	q = &stream->queue;
	out = &stream->packet_events;
	out->count = 0;
	if (stream->packets == U64_MAX)
		return -EOVERFLOW;
	packet = stream->packets++;

	if (!(disabled_mask & OSBORN_DMX_EVENT_NEW_INDEX_ENTRY)) {
		for (i = 0; i < stream->used; i++) {
			struct osborn_index_pid *p = &stream->pids[i];

			if (!p->types || p->pid != pid)
				continue;

			ret = osborn_index_parse(&p->parser, ts, packet, offset, p->types,
						 stamp, osborn_record_index_collect, out);
			if (ret)
				return ret;
			break;
		}

		/* A full queue must not expose a partial packet event batch. */
		if (out->count > OSBORN_INDEX_QUEUE_SIZE - q->count)
			return -EOVERFLOW;
		for (i = 0; i < out->count; i++) {
			const struct osborn_index_slot *slot = &out->events[i];

			if (slot->event.match_tsp_num < q->watermark ||
			    slot->event.match_tsp_num > packet ||
			    slot->ring_offset >= ring_size)
				return -ERANGE;
		}
		for (i = 0; i < out->count; i++) {
			const struct osborn_index_slot *slot = &out->events[i];

			ret = osborn_index_enqueue(q, &slot->event, slot->ring_offset);
			if (ret)
				return ret;
		}
		osborn_record_index_stream_advance(stream);
	} else {
		osborn_index_advance(q, stream->packets);
	}
	return 0;
}

static int osborn_record_index_packet(struct dmxdev_filter *f, const u8 *ts,
				      size_t offset, struct osborn_index_stamp stamp)
{
	lockdep_assert_held(&f->dev->lock);
	return osborn_record_index_stream_packet(osborn_record_index(f), ts,
						 offset, f->buffer.size,
						 f->osborn_events->mask.disable_mask, stamp);
}

static bool osborn_record_index_supported(struct dmxdev_filter *f)
{
	return f->dev->osborn_source && f->osborn_events &&
	       f->type == DMXDEV_TYPE_PES &&
	       f->params.pes.output == DMX_OUT_TSDEMUX_TAP &&
	       f->params.pes.pes_type == DMX_PES_OTHER &&
	       f->osborn_out_format == OSBORN_DMX_TSP_FORMAT_188 &&
	       !f->sec_mode.is_secured && !f->osborn.external &&
	       !dvb_vb2_is_streaming(&f->vb2_ctx) &&
	       list_empty(&f->osborn_insertions);
}

static int osborn_record_index_configure(struct dmxdev_filter *f,
					 const struct osborn_dmx_indexing_params *p)
{
	struct osborn_index_stream *stream = osborn_record_index(f);
	struct dmxdev_feed *feed;
	bool found = false;
	unsigned int i;

	if (f->state != DMXDEV_STATE_SET)
		return f->state >= DMXDEV_STATE_GO ? -EBUSY : -EINVAL;
	if (!osborn_record_index_supported(f))
		return -EOPNOTSUPP;
	if (p->pid >= 0x2000 || (p->enable != 0 && p->enable != 1) ||
	    (p->enable && !p->types))
		return -EINVAL;
	if (p->enable && (p->types & ~(u64)OSBORN_INDEX_TYPES))
		return -EOPNOTSUPP;
	if (p->enable && (p->types & OSBORN_INDEX_MPEG_TYPES) &&
	    f->video_codec != OSBORN_DMX_VIDEO_CODEC_MPEG2)
		return -EOPNOTSUPP;

	list_for_each_entry(feed, &f->feed.ts, next) {
		if (p->enable && feed->pid >= 0x2000)
			return -EOPNOTSUPP; /* The all-TS filter can duplicate PID feeds. */
		if (feed->pid == p->pid)
			found = true;
	}
	if (!found)
		return -EINVAL;

	if (!stream) {
		if (!p->enable)
			return 0;
		stream = kvzalloc(sizeof(*stream), GFP_KERNEL_ACCOUNT);
		if (!stream)
			return -ENOMEM;
		spin_lock_irq(&f->dev->lock);
		f->osborn_idx = &stream->queue;
		spin_unlock_irq(&f->dev->lock);
	}

	for (i = 0; i < stream->used; i++)
		if (stream->pids[i].pid == p->pid)
			break;

	if (p->enable) {
		if (i == ARRAY_SIZE(stream->pids))
			return -ENOSPC;
		stream->pids[i].pid = p->pid;
		stream->pids[i].types = p->types;
		if (i == stream->used)
			stream->used++;
	} else if (i < stream->used) {
		stream->pids[i] = stream->pids[--stream->used];
		if (!stream->used)
			osborn_record_index_release(f);
	}
	return 0;
}

static void osborn_record_index_remove_pid(struct dmxdev_filter *f, u16 pid)
{
	struct osborn_index_stream *stream = osborn_record_index(f);
	unsigned int i;

	if (!stream)
		return;
	for (i = 0; i < stream->used; i++)
		if (stream->pids[i].pid == pid) {
			stream->pids[i] = stream->pids[--stream->used];
			if (!stream->used)
				osborn_record_index_release(f);
			break;
		}
}
