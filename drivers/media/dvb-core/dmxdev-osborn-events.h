/* SPDX-License-Identifier: GPL-2.0-only */
/* Software demux events for Osborn. All queue operations hold dev->lock. */
#define OSBORN_DMX_EVENT_QUEUE_SIZE 500
static_assert(OSBORN_DMX_GET_EVENT != DMX_REQBUFS);

/*
 * Index metadata does not pin recording-ring data. Keep this queue separate
 * from section payload cursors and allocate it only for indexing.
 */
#define OSBORN_INDEX_QUEUE_SIZE OSBORN_DMX_EVENT_QUEUE_SIZE

struct osborn_index_slot {
	struct osborn_dmx_index_event_info event;
	size_t ring_offset;
};

struct osborn_index_queue {
	u16 head, count, ready;
	u64 watermark;
	u64 event_cutoff[OSBORN_DMX_EVENT_QUEUE_SIZE];
	struct osborn_index_slot entries[OSBORN_INDEX_QUEUE_SIZE];
};

static void osborn_index_reset(struct osborn_index_queue *q)
{
	if (q) {
		q->head = 0;
		q->count = 0;
		q->ready = 0;
		q->watermark = 0;
	}
}

static struct osborn_index_slot *osborn_index_slot(struct osborn_index_queue *q,
						  unsigned int pos)
{
	return &q->entries[(q->head + pos) % OSBORN_INDEX_QUEUE_SIZE];
}

static unsigned int osborn_index_rank(u64 type)
{
	if (type == OSBORN_DMX_IDX_PUSI)
		return 0;
	if (type == OSBORN_DMX_IDX_RAI)
		return 1;
	return 2;
}

static int osborn_index_enqueue(struct osborn_index_queue *q,
				const struct osborn_dmx_index_event_info *event,
				size_t ring_offset)
{
	unsigned int pos = q->count;
	struct osborn_index_slot *slot;

	/* Never insert ahead of already published or consumed entries. */
	if (q->watermark == U64_MAX || event->match_tsp_num < q->watermark)
		return -ERANGE;
	if (q->count == OSBORN_INDEX_QUEUE_SIZE)
		return -EOVERFLOW;

	while (pos > q->ready) {
		slot = osborn_index_slot(q, pos - 1);
		if (slot->event.match_tsp_num < event->match_tsp_num ||
		    (slot->event.match_tsp_num == event->match_tsp_num &&
		     osborn_index_rank(slot->event.type) <= osborn_index_rank(event->type)))
			break;
		*osborn_index_slot(q, pos--) = *slot;
	}
	slot = osborn_index_slot(q, pos);
	/* Start with zeroed ABI padding before returning the entry to userspace. */
	memset(&slot->event, 0, sizeof(slot->event));
	slot->event.type = event->type;
	slot->event.pid = event->pid;
	slot->event.match_tsp_num = event->match_tsp_num;
	slot->event.last_pusi_tsp_num = event->last_pusi_tsp_num;
	slot->event.stc = event->stc;
	slot->ring_offset = ring_offset;
	q->count++;
	return 0;
}

static void osborn_index_advance(struct osborn_index_queue *q, u64 watermark)
{
	if (!q || watermark < q->watermark)
		return;
	q->watermark = watermark;
	while (q->ready < q->count &&
	       (watermark == U64_MAX ||
		osborn_index_slot(q, q->ready)->event.match_tsp_num < watermark))
		q->ready++;
}

struct osborn_event_queue {
	struct osborn_dmx_events_mask mask;
	/* GET_EVENT advances notified. Data slots stay until read/release. */
	u16 head, count, notified;
	/* Recording chunks refer to unread bytes in the per-filter ring. */
	u32 rec_chunk_size, rec_notified;
	bool timed_out, received, eos_state;
	u16 pending_crc, pending_status, pending_marker, pending_eos;
	struct {
		union {
			u32 offset;
			struct osborn_dmx_marker_event_info marker;
			struct osborn_dmx_scrambling_status_event_info status;
		};
		u16 type, length;
	} entries[OSBORN_DMX_EVENT_QUEUE_SIZE];
};

static bool osborn_index_events_enabled(struct dmxdev_filter *f)
{
	lockdep_assert_held(&f->dev->lock);
	return f->osborn_idx &&
	       !(f->osborn_events->mask.disable_mask & OSBORN_DMX_EVENT_NEW_INDEX_ENTRY);
}

static unsigned int osborn_index_ready(struct dmxdev_filter *f)
{
	return osborn_index_events_enabled(f) ? f->osborn_idx->ready : 0;
}

/* Only non-data events carry a recording checkpoint. EOS finalizes all PIDs. */
static bool osborn_index_blocks(struct dmxdev_filter *f, unsigned int idx)
{
	struct osborn_event_queue *q = f->osborn_events;

	return osborn_index_events_enabled(f) && !q->entries[idx].length &&
	       q->entries[idx].type != OSBORN_DMX_EVENT_EOS &&
	       f->osborn_idx->watermark < f->osborn_idx->event_cutoff[idx];
}

static void osborn_index_checkpoint(struct dmxdev_filter *f, unsigned int idx)
{
	if (f->osborn_idx)
		f->osborn_idx->event_cutoff[idx] = osborn_record_index_next_packet(f);
}

static bool osborn_index_emit(struct dmxdev_filter *f,
			      struct osborn_dmx_filter_event *event, u64 before)
{
	struct osborn_index_queue *q = f->osborn_idx;

	if (!osborn_index_ready(f) ||
	    (before != U64_MAX &&
	     osborn_index_slot(q, 0)->event.match_tsp_num >= before))
		return false;
	event->type = OSBORN_DMX_EVENT_NEW_INDEX_ENTRY;
	memcpy(&event->params.index, &osborn_index_slot(q, 0)->event,
	       sizeof(event->params.index));
	q->head = (q->head + 1) % OSBORN_INDEX_QUEUE_SIZE;
	q->count--;
	q->ready--;
	return true;
}

static void osborn_events_reset(struct osborn_event_queue *q)
{
	q->head = 0;
	q->count = 0;
	q->notified = 0;
	q->rec_notified = 0;
	q->timed_out = false;
	q->pending_crc = 0;
	q->pending_status = 0;
	q->pending_marker = 0;
	q->pending_eos = 0;
}

static void osborn_events_consume(struct osborn_event_queue *q,
				  u32 bytes, size_t ring_size)
{
	/* The recording cursor is independent of queued marker/status events. */
	if (q->rec_chunk_size) {
		q->rec_notified -= min(q->rec_notified, bytes);
		return;
	}

	while (q->count && bytes) {
		u32 len = q->entries[q->head].length;
		u16 type = q->entries[q->head].type;

		if (bytes < len) {
			q->entries[q->head].length -= bytes;
			q->entries[q->head].offset =
				((size_t)q->entries[q->head].offset + bytes) % ring_size;
			break;
		}
		bytes -= len;
		q->head = (q->head + 1) % OSBORN_DMX_EVENT_QUEUE_SIZE;
		q->count--;
		if (q->notified)
			q->notified--;
		else if (type == OSBORN_DMX_EVENT_SECTION_CRC_ERROR)
			q->pending_crc--;
		else if (type == OSBORN_DMX_EVENT_SCRAMBLING_STATUS_CHANGE)
			q->pending_status--;
		else if (type == OSBORN_DMX_EVENT_MARKER)
			q->pending_marker--;
		else if (type == OSBORN_DMX_EVENT_EOS)
			q->pending_eos--;
	}
}

static u32 osborn_rec_chunk_size(u32 requested, size_t size, u32 format)
{
	u32 packet = format == OSBORN_DMX_TSP_FORMAT_188 ? 188 : 192;
	u32 chunk = max_t(u32, requested, OSBORN_DMX_REC_BUFF_CHUNK_MIN_SIZE);

	if (chunk >= size)
		chunk = size >> 2;
	return max(packet, rounddown(chunk, packet));
}

static size_t osborn_rec_unreported(struct dmxdev_filter *f)
{
	struct osborn_event_queue *q = f->osborn_events;
	struct dvb_ringbuffer *ring = &f->buffer;
	size_t available;

	lockdep_assert_held(&f->dev->lock);
	if (!q->rec_chunk_size || !ring->data ||
	    (q->mask.disable_mask & OSBORN_DMX_EVENT_NEW_REC_CHUNK))
		return 0;

	available = dvb_ringbuffer_avail(ring);
	return available > q->rec_notified ? available - q->rec_notified : 0;
}

static u32 osborn_rec_chunks_ready(struct dmxdev_filter *f)
{
	struct osborn_event_queue *q = f->osborn_events;
	size_t bytes = osborn_rec_unreported(f);

	if (!bytes)
		return 0;
	return bytes / q->rec_chunk_size +
	       (q->eos_state && bytes % q->rec_chunk_size != 0);
}

static bool osborn_rec_emit(struct dmxdev_filter *f,
			    struct osborn_dmx_filter_event *event)
{
	struct osborn_event_queue *q = f->osborn_events;
	struct dvb_ringbuffer *ring = &f->buffer;
	size_t bytes = osborn_rec_unreported(f);
	u32 length;

	if (!bytes || (!q->eos_state && bytes < q->rec_chunk_size))
		return false;

	length = min_t(size_t, bytes, q->rec_chunk_size);
	event->type = OSBORN_DMX_EVENT_NEW_REC_CHUNK;
	event->params.recording_chunk.offset =
		((size_t)ring->pread + q->rec_notified) % ring->size;
	event->params.recording_chunk.size = length;
	q->rec_notified += length;
	return true;
}

static bool osborn_events_ready(struct dmxdev_filter *f)
{
	struct osborn_event_queue *q = f->osborn_events;
	unsigned int n = 0;

	/*
	 * Count only reachable events when a checkpoint awaits a backreference.
	 * Ready indexes beyond that checkpoint must not make poll busy.
	 */
	if (osborn_index_events_enabled(f)) {
		struct osborn_index_queue *index = f->osborn_idx;
		unsigned int i;

		for (i = q->notified; i < q->count; i++) {
			unsigned int pos = (q->head + i) % OSBORN_DMX_EVENT_QUEUE_SIZE;

			if (osborn_index_blocks(f, pos)) {
				/* Ready entries are before the watermark and thus this cut. */
				if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_NEW_INDEX_ENTRY))
					n += index->ready;
				return n && n >= q->mask.wakeup_threshold;
			}
			if (!(q->mask.no_wakeup_mask & q->entries[pos].type))
				n++;
		}
		n = 0;
	}

	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_NEW_REC_CHUNK))
		n = osborn_rec_chunks_ready(f);
	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_NEW_INDEX_ENTRY))
		n += osborn_index_ready(f);

	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_NEW_SECTION))
		n += q->count - q->notified - q->pending_crc - q->pending_status -
		    q->pending_marker - q->pending_eos;
	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_MARKER))
		n += q->pending_marker;
	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_EOS))
		n += q->pending_eos;
	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_SCRAMBLING_STATUS_CHANGE))
		n += q->pending_status;
	if (!(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_SECTION_CRC_ERROR))
		n += q->pending_crc;
	if (q->timed_out && !(q->mask.no_wakeup_mask & OSBORN_DMX_EVENT_SECTION_TIMEOUT))
		n++;
	return (n || !osborn_index_events_enabled(f)) &&
	       n >= q->mask.wakeup_threshold;
}

static int osborn_event_ioctl(struct dmxdev_filter *f, unsigned int cmd, void *arg)
{
	struct osborn_event_queue *q = f->osborn_events;
	struct osborn_dmx_filter_event *event = arg;
	struct osborn_dmx_events_mask *mask = arg;
	struct dvb_ringbuffer *ring = &f->buffer;
	unsigned int idx;

	if (cmd == OSBORN_DMX_GET_EVENTS_MASK) {
		*mask = q->mask;
		return 0;
	}
	if (cmd == OSBORN_DMX_SET_EVENTS_MASK) {
		if (mask->wakeup_threshold >= OSBORN_DMX_EVENT_QUEUE_SIZE)
			return -EINVAL;
		if (f->state == DMXDEV_STATE_GO)
			return -EBUSY;
		q->mask = *mask;
		q->mask.disable_mask &= ~OSBORN_DMX_EVENT_BUFFER_OVERFLOW;
		q->mask.no_wakeup_mask &= ~OSBORN_DMX_EVENT_BUFFER_OVERFLOW;
		return 0;
	}

	memset(event, 0, sizeof(*event));
	if (ring->error == -EOVERFLOW) {
		event->type = OSBORN_DMX_EVENT_BUFFER_OVERFLOW;
		if (!dvb_dmxdev_auto_flush_buffer(f->dev)) {
			ring->error = 0;
			return 0;
		}
		dvb_ringbuffer_flush(ring);
		osborn_events_reset(q);
		osborn_record_index_reset(f, false);
		f->todo = 0;
	} else if (q->notified < q->count) {
		struct osborn_dmx_section_event_info *sec = &event->params.section;

		idx = (q->head + q->notified) % OSBORN_DMX_EVENT_QUEUE_SIZE;
		/* Keep controls behind earlier indexes, including unresolved ones. */
		if (q->entries[idx].type == OSBORN_DMX_EVENT_EOS) {
			if (osborn_index_emit(f, event, U64_MAX) || osborn_rec_emit(f, event))
				return 0;
		} else if (osborn_index_events_enabled(f) && !q->entries[idx].length) {
			if (osborn_index_emit(f, event, f->osborn_idx->event_cutoff[idx]))
				return 0;
			if (osborn_index_blocks(f, idx))
				return -ENODATA;
		}
		q->notified++;
		if (!q->entries[idx].length) {
			event->type = q->entries[idx].type;
			if (event->type == OSBORN_DMX_EVENT_SECTION_CRC_ERROR) {
				q->pending_crc--;
			} else if (event->type == OSBORN_DMX_EVENT_EOS) {
				q->pending_eos--;
			} else if (event->type == OSBORN_DMX_EVENT_MARKER) {
				q->pending_marker--;
				event->params.marker = q->entries[idx].marker;
			} else {
				q->pending_status--;
				event->params.scrambling_status = q->entries[idx].status;
			}
			if (q->notified == 1) {
				q->head = (q->head + 1) % OSBORN_DMX_EVENT_QUEUE_SIZE;
				q->notified--;
				q->count--;
			}
			return 0;
		}
		event->type = OSBORN_DMX_EVENT_NEW_SECTION;
		sec->base_offset = sec->start_offset = q->entries[idx].offset;
		sec->total_length = sec->actual_length = q->entries[idx].length;
	} else if (osborn_index_emit(f, event, U64_MAX) || osborn_rec_emit(f, event)) {
		return 0;
	} else if (q->timed_out) {
		event->type = OSBORN_DMX_EVENT_SECTION_TIMEOUT;
		q->timed_out = false;
		ring->error = 0;
	} else {
		return -ENODATA;
	}
	return 0;
}

static int osborn_section_write(struct dmxdev_filter *f, const u8 *a, size_t na,
				const u8 *b, size_t nb)
{
	struct osborn_event_queue *q = f->osborn_events;
	struct dvb_ringbuffer *ring = &f->buffer;
	bool notify = !(q->mask.disable_mask & OSBORN_DMX_EVENT_NEW_SECTION);
	size_t free = dvb_ringbuffer_free(ring);
	unsigned int idx;

	if ((!na && !nb) || q->eos_state || ring->error ||
	    (notify && q->count == OSBORN_DMX_EVENT_QUEUE_SIZE - 1))
		return 0;
	q->received = true;
	timer_delete(&f->timer);
	if (na > free || nb > free - na || na + nb > U16_MAX) {
		ring->error = -EOVERFLOW;
		return -EOVERFLOW;
	}
	if (notify) {
		idx = (q->head + q->count++) % OSBORN_DMX_EVENT_QUEUE_SIZE;
		q->entries[idx].type = OSBORN_DMX_EVENT_NEW_SECTION;
		q->entries[idx].offset = ring->pwrite;
		q->entries[idx].length = na + nb;
	}
	if (na)
		dvb_ringbuffer_write(ring, a, na);
	if (nb)
		dvb_ringbuffer_write(ring, b, nb);
	if (f->params.sec.flags & DMX_ONESHOT)
		smp_store_release(&f->state, DMXDEV_STATE_DONE);
	return 1;
}

static void osborn_status_event(struct dmxdev_filter *f, u16 type, u16 pid,
				u8 old, u8 new)
{
	struct osborn_event_queue *q;
	unsigned int idx;

	if (!f)
		return;
	spin_lock(&f->dev->lock);
	q = f->osborn_events;
	if (!q || q->eos_state || f->state != DMXDEV_STATE_GO || f->buffer.error ||
	    (q->mask.disable_mask & type) ||
	    q->count == OSBORN_DMX_EVENT_QUEUE_SIZE - 1) {
		spin_unlock(&f->dev->lock);
		return;
	}
	idx = (q->head + q->count++) % OSBORN_DMX_EVENT_QUEUE_SIZE;
	osborn_index_checkpoint(f, idx);
	q->entries[idx].length = 0;
	q->entries[idx].type = type;
	if (type == OSBORN_DMX_EVENT_SECTION_CRC_ERROR) {
		q->pending_crc++;
	} else {
		q->entries[idx].status.pid = pid;
		q->entries[idx].status.old_value = old;
		q->entries[idx].status.new_value = new;
		q->pending_status++;
	}
	spin_unlock(&f->dev->lock);
	wake_up_all(&f->buffer.queue);
}

static void osborn_section_crc_error(struct dmx_section_filter *filter)
{
	osborn_status_event(filter->priv, OSBORN_DMX_EVENT_SECTION_CRC_ERROR, 0, 0, 0);
}

static void osborn_status_change(void *priv, u16 pid, u8 old, u8 new)
{
	osborn_status_event(priv, OSBORN_DMX_EVENT_SCRAMBLING_STATUS_CHANGE, pid, old, new);
}
