/* SPDX-License-Identifier: GPL-2.0-only */
/* One index epoch and one packet ordinal for the actual shared TS_TAP ring. */

#define OSBORN_DVR_INDEX_INSERT_MAX (32 * OSBORN_TS_PACKET_SIZE)

struct osborn_dvr_index {
	struct osborn_index_stream stream;
	struct dmxdev_filter *owner[OSBORN_INDEX_PIDS];
	u64 mask[OSBORN_INDEX_PIDS];
	unsigned int configured;
	u32 format;
	bool epoch;
};

/* Callers hold either the output spinlock or the device control mutex. */
static bool osborn_dvr_index_active(struct dmxdev *dev)
{
	return dev->dvr_index && READ_ONCE(dev->dvr_index->epoch);
}

static u32 osborn_dvr_index_format(struct dmxdev *dev)
{
	return osborn_dvr_index_active(dev) ? dev->dvr_index->format :
					     OSBORN_DMX_TSP_FORMAT_188;
}

static u32 osborn_dvr_index_packet_size(struct dmxdev *dev)
{
	return osborn_dvr_index_format(dev) == OSBORN_DMX_TSP_FORMAT_188 ?
		OSBORN_TS_PACKET_SIZE : OSBORN_TS_PACKET_SIZE + DVB_OSBORN_TIMESTAMP_LEN;
}

static bool osborn_dvr_index_format_allowed(struct dmxdev_filter *f, u32 format)
{
	struct dmxdev *dev = f->dev;
	struct osborn_dvr_index *index = dev->dvr_index;
	unsigned int i;

	lockdep_assert_held(&dev->mutex);
	if (!osborn_dvr_index_active(dev) || index->format == format)
		return true;
	for (i = 0; i < ARRAY_SIZE(index->owner); i++)
		if (index->owner[i] == f)
			return false;
	return true;
}

static bool osborn_dvr_index_empty(struct dmxdev *dev)
{
	lockdep_assert_held(&dev->lock);
	return !dev->dvr_feeds_count && !dev->dvr_produced &&
	       (!dev->dvr_events || !dev->dvr_events->count) &&
	       (!dev->dvr_buffer.data || dvb_ringbuffer_empty(&dev->dvr_buffer));
}

static struct osborn_index_queue *osborn_dvr_index_events(struct dmxdev *dev)
{
	lockdep_assert_held(&dev->lock);
	return osborn_dvr_index_active(dev) ? &dev->dvr_index->stream.queue : NULL;
}

static void osborn_dvr_index_reset(struct dmxdev *dev)
{
	struct osborn_dvr_index *index = dev->dvr_index;

	lockdep_assert_held(&dev->lock);
	if (!index)
		return;
	osborn_index_reset(&index->stream.queue);
	osborn_record_index_break(&index->stream);
	index->stream.packets = 0;
}

static void osborn_dvr_index_break(struct dmxdev *dev)
{
	struct osborn_index_stream *stream;

	lockdep_assert_held(&dev->lock);
	if (!osborn_dvr_index_active(dev))
		return;
	stream = &dev->dvr_index->stream;
	osborn_record_index_break(stream);
	/* Frames are not fabricated; any already completed metadata can drain. */
	stream->packets = div_u64(dev->dvr_produced, osborn_dvr_index_packet_size(dev));
	osborn_index_advance(&stream->queue, stream->packets);
}

static void osborn_dvr_index_feed(struct dmxdev_filter *f, u16 pid, bool start)
{
	struct dmxdev *dev = f->dev;
	struct osborn_dvr_index *index;
	unsigned int i;

	lockdep_assert_held(&dev->mutex);
	scoped_guard(spinlock_irq, &dev->lock) {
		index = dev->dvr_index;
		if (!index)
			return;
		for (i = 0; i < ARRAY_SIZE(index->owner); i++) {
			struct osborn_index_pid *p = &index->stream.pids[i];

			if (index->owner[i] != f || p->pid != pid)
				continue;
			osborn_index_parser_reset(&p->parser);
			p->types = start ? index->mask[i] : 0;
			osborn_record_index_stream_advance(&index->stream);
			break;
		}
		if (i == ARRAY_SIZE(index->owner))
			return;
	}
	wake_up_all(&dev->dvr_buffer.queue);
}

static void osborn_dvr_index_unset(struct dmxdev_filter *f)
{
	struct dmxdev *dev = f->dev;
	struct osborn_dvr_index *index;
	unsigned int i;

	lockdep_assert_held(&dev->mutex);
	scoped_guard(spinlock_irq, &dev->lock) {
		index = dev->dvr_index;
		if (!index)
			return;
		for (i = 0; i < ARRAY_SIZE(index->owner); i++) {
			if (index->owner[i] != f)
				continue;
			index->owner[i] = NULL;
			index->mask[i] = 0;
			index->stream.pids[i] = (struct osborn_index_pid){};
			index->configured--;
		}
		osborn_record_index_stream_advance(&index->stream);
		if (!index->configured && !index->stream.queue.count && osborn_dvr_index_empty(dev))
			WRITE_ONCE(index->epoch, false);
	}
	wake_up_all(&dev->dvr_buffer.queue);
}

static int osborn_dvr_index_configure(struct dmxdev_filter *f,
				      const struct osborn_dmx_indexing_params *p)
{
	struct osborn_dvr_index *index, *fresh = NULL;
	struct dmxdev *dev = f->dev;
	struct dmxdev_feed *feed;
	bool found = false;
	unsigned int i, empty;
	int ret = 0;

	lockdep_assert_held(&dev->mutex);
	if (f->state != DMXDEV_STATE_SET)
		return f->state >= DMXDEV_STATE_GO ? -EBUSY : -EINVAL;
	if (!dev->osborn_source || f->type != DMXDEV_TYPE_PES ||
	    f->params.pes.output != DMX_OUT_TS_TAP)
		return -EOPNOTSUPP;
	if (p->pid >= 0x2000 || (p->enable != 0 && p->enable != 1) ||
	    (p->enable && !p->types))
		return -EINVAL;
	list_for_each_entry(feed, &f->feed.ts, next)
		if (feed->pid == p->pid)
			found = true;
	if (!found)
		return -EINVAL;
	if (!p->enable) {
		osborn_dvr_index_unset(f);
		return 0;
	}
	if (p->types & ~(u64)OSBORN_INDEX_TYPES ||
	    !osborn_index_codec_matches(f->video_codec, p->types) ||
	    f->osborn_out_format > OSBORN_DMX_TSP_FORMAT_192_HEAD ||
	    f->params.pes.pes_type != DMX_PES_OTHER || f->sec_mode.is_secured ||
	    dev->osborn_dvr.external || dvb_vb2_is_streaming(&dev->dvr_vb2_ctx) ||
	    (f->osborn_out_format != OSBORN_DMX_TSP_FORMAT_188 &&
	     !list_empty(&f->osborn_insertions)))
		return -EOPNOTSUPP;

	index = dev->dvr_index;
	if (!index) {
		fresh = kvzalloc(sizeof(*index), GFP_KERNEL_ACCOUNT);
		if (!fresh)
			return -ENOMEM;
		fresh->stream.used = ARRAY_SIZE(fresh->owner);
		index = fresh;
	}

	spin_lock_irq(&dev->lock);
	/* Establish an epoch only for an empty ring and pin its exact format. */
	if (!index->epoch && (!osborn_dvr_index_empty(dev) || index->stream.queue.count)) {
		ret = -EBUSY;
		goto unlock;
	}
	if (index->epoch && index->format != f->osborn_out_format) {
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	empty = ARRAY_SIZE(index->owner);
	for (i = 0; i < ARRAY_SIZE(index->owner); i++) {
		if (!index->owner[i]) {
			if (empty == ARRAY_SIZE(index->owner))
				empty = i;
		} else if (index->stream.pids[i].pid == p->pid) {
			if (index->owner[i] != f) {
				ret = -EBUSY;
				goto unlock;
			}
			break;
		}
	}
	if (i == ARRAY_SIZE(index->owner)) {
		if (empty == i) {
			ret = -ENOSPC;
			goto unlock;
		}
		i = empty;
		index->configured++;
	}
	index->owner[i] = f;
	index->stream.pids[i] = (struct osborn_index_pid){ .pid = p->pid };
	index->mask[i] = p->types;
	if (!index->epoch)
		index->format = f->osborn_out_format;
	WRITE_ONCE(index->epoch, true);
	if (fresh) {
		dev->dvr_index = fresh;
		fresh = NULL;
	}
unlock:
	spin_unlock_irq(&dev->lock);
	kvfree(fresh);
	return ret;
}

static void osborn_dvr_index_retire_empty(struct dmxdev *dev)
{
	struct osborn_dvr_index *index = dev->dvr_index;

	lockdep_assert_held(&dev->mutex);
	guard(spinlock_irq)(&dev->lock);
	if (index && !index->configured && !index->stream.queue.count &&
	    osborn_dvr_index_empty(dev))
		WRITE_ONCE(index->epoch, false);
}

/* Source spans are already committed. Offsets refer to each real TS packet. */
static int osborn_dvr_index_span(struct dmxdev *dev, const u8 *src, size_t len,
				 size_t *pos, struct osborn_index_stamp stamp)
{
	struct osborn_index_stream *stream = &dev->dvr_index->stream;
	size_t size = dev->dvr_buffer.size, width = osborn_dvr_index_packet_size(dev);
	size_t ts_offset = osborn_dvr_index_format(dev) == OSBORN_DMX_TSP_FORMAT_192_HEAD ?
			   DVB_OSBORN_TIMESTAMP_LEN : 0;
	int ret;

	while (len) {
		ret = osborn_record_index_stream_packet(stream, src + ts_offset, *pos, size,
						       0, stamp);
		if (ret)
			return ret;
		if (size - *pos > width)
			*pos += width;
		else
			*pos = width - (size - *pos);
		src += width;
		len -= width;
	}
	return 0;
}
