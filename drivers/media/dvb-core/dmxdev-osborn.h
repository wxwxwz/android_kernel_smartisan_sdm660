/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by dmxdev.c with CONFIG_DVB_OSBORN_COMPAT. */
#include <linux/dma-buf.h>
#include <linux/mm.h>
#include "../../dma-buf/osborn_ion.h"

static_assert(OSBORN_DMX_SET_BUFFER_MODE != DMX_QUERYBUF);
static_assert(OSBORN_DMX_SET_BUFFER != DMX_EXPBUF);
static_assert(OSBORN_DMX_SET_PES_FILTER != DMX_SET_PES_FILTER);

/* Hold dev->mutex and exclude readers. Producers only hold dev->lock. */
static void osborn_replace_output(struct dmxdev *dev, struct dvb_ringbuffer *ring,
				  struct osborn_dmx_output *owner,
				  struct osborn_dmx_output next,
				  void *data, size_t size)
{
	struct osborn_dmx_output old = *owner;
	void *prev = ring->data;

	spin_lock_irq(&dev->lock);
	*owner = next;
	if (owner == &dev->osborn_dvr) {
		struct dmxdev_feed *feed;

		osborn_dvr_record_reset(dev);
		list_for_each_entry(feed, &dev->dvr_feeds, dvr_node)
			feed->ts->buffer.priv_handle = next.buf;
	}
	ring->data = data;
	ring->size = size;
	dvb_ringbuffer_reset(ring);
	spin_unlock_irq(&dev->lock);

	if (old.buf) {
		dma_buf_end_cpu_access(old.buf, DMA_BIDIRECTIONAL);
		dma_buf_vunmap_unlocked(old.buf, &old.map);
		dma_buf_put(old.buf);
	} else {
		vfree(prev);
	}
	if (owner == &dev->osborn_dvr && dev->osborn_source)
		wake_up_all(&ring->queue);
}

static int osborn_import_output(struct dmxdev *dev, struct dvb_ringbuffer *ring,
				 struct osborn_dmx_output *owner,
				 const struct osborn_dmx_buffer *arg)
{
	struct osborn_dmx_output next = { .external = true };
	struct dma_buf *buf;
	int ret;

	if (!owner->external || arg->size < 2 || arg->handle < 0)
		return -EINVAL;
	if (arg->is_protected)
		return -EOPNOTSUPP;
	buf = dma_buf_get(arg->handle);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	ret = -EINVAL;
	if (arg->size > buf->size)
		goto put;
	ret = -EACCES;
	if (!(buf->file->f_mode & FMODE_WRITE) || !osborn_ion_system_buffer(buf))
		goto put;
	if (buf == owner->buf) {
		ret = arg->size == ring->size ? 0 : -EBUSY;
		goto put;
	}
	ret = dma_buf_vmap_unlocked(buf, &next.map);
	if (ret)
		goto put;
	if (next.map.is_iomem || iosys_map_is_null(&next.map)) {
		ret = -EOPNOTSUPP;
		goto unmap;
	}
	/* The software demux owns the CPU mapping until replacement or close. */
	ret = dma_buf_begin_cpu_access(buf, DMA_BIDIRECTIONAL);
	if (ret)
		goto unmap;
	next.buf = buf;
	osborn_replace_output(dev, ring, owner, next, next.map.vaddr, arg->size);
	return 0;
unmap:
	dma_buf_vunmap_unlocked(buf, &next.map);
put:
	dma_buf_put(buf);
	return ret;
}

static int osborn_ring_ioctl(struct dmxdev *dev, struct dmxdev_filter *filter,
			     unsigned int cmd, void *arg)
{
	struct dvb_ringbuffer *ring = filter ? &filter->buffer : &dev->dvr_buffer;
	struct osborn_dmx_output *owner = filter ? &filter->osborn : &dev->osborn_dvr;
	struct osborn_dmx_buffer_status *status = arg;
	unsigned long count = (unsigned long)arg;
	int ret = 0;

	lockdep_assert_held(&dev->mutex);
	if (!filter)
		lockdep_assert_held(&dev->osborn_read);

	if (cmd == OSBORN_DMX_SET_BUFFER_MODE || cmd == OSBORN_DMX_SET_BUFFER) {
		struct osborn_dmx_output next = {};
		size_t size = filter ? 8192 : DVR_BUFFER_SIZE;
		void *data = NULL;
		u32 mode;

		if (filter && filter->state >= DMXDEV_STATE_GO)
			return -EBUSY;
		if (filter && filter->osborn_idx)
			return -EOPNOTSUPP;
		if (!filter) {
			osborn_dvr_index_retire_empty(dev);
			if (osborn_dvr_index_active(dev) &&
			    (cmd == OSBORN_DMX_SET_BUFFER ||
			     *(u32 *)arg != OSBORN_DMX_BUFFER_MODE_INTERNAL))
				return -EOPNOTSUPP;
		}
		if (cmd == OSBORN_DMX_SET_BUFFER)
			return osborn_import_output(dev, ring, owner, arg);
		mode = *(u32 *)arg;
		if (mode > OSBORN_DMX_BUFFER_MODE_EXTERNAL)
			return -EINVAL;
		if (owner->external == mode)
			return 0;
		next.external = mode;
		if (!mode) {
			data = vmalloc_user(size);
			if (!data)
				return -ENOMEM;
		}
		osborn_replace_output(dev, ring, owner, next, data, size);
		return 0;
	}
	if (filter && filter->type == DMXDEV_TYPE_PES &&
	    filter->params.pes.output == DMX_OUT_DECODER)
		return -ENODEV;
	if (!ring->data)
		return -EINVAL;

	spin_lock_irq(&dev->lock);
	switch (cmd) {
	case OSBORN_DMX_GET_BUFFER_STATUS:
		status->error = ring->error;
		status->fullness = dvb_ringbuffer_avail(ring);
		status->free_bytes = dvb_ringbuffer_free(ring);
		status->read_offset = ring->pread;
		status->write_offset = ring->pwrite;
		status->size = ring->size;
		ring->error = 0;
		if (status->error == -EOVERFLOW && dvb_dmxdev_auto_flush_buffer(dev)) {
			dvb_ringbuffer_flush(ring);
			if (!filter)
				osborn_dvr_record_reset(dev);
			if (filter) {
				osborn_events_reset(filter->osborn_events);
				osborn_record_index_reset(filter, false);
				filter->todo = 0;
			}
		}
		break;
	case OSBORN_DMX_RELEASE_DATA:
		if (count > dvb_ringbuffer_avail(ring)) {
			ret = -EINVAL;
			break;
		}
		DVB_RINGBUFFER_SKIP(ring, count);
		if (filter)
			osborn_events_consume(filter->osborn_events, count, ring->size);
		else
			osborn_dvr_record_consumed(dev, count);
		break;
	case OSBORN_DMX_FLUSH_BUFFER:
		if (filter && filter->state != DMXDEV_STATE_GO) {
			ret = -EINVAL;
			break;
		}
		dvb_ringbuffer_flush(ring);
		if (!filter)
			osborn_dvr_record_reset(dev);
		if (filter) {
			osborn_events_reset(filter->osborn_events);
			osborn_record_index_reset(filter, false);
			filter->todo = 0;
		}
		break;
	default:
		ret = -ENOTTY;
	}
	spin_unlock_irq(&dev->lock);
	if (!ret && cmd == OSBORN_DMX_RELEASE_DATA)
		dvb_dmxdev_notify_data_read(filter ? filter : dev->dvr_feed, count);
	if (!ret && dev->osborn_source && cmd == OSBORN_DMX_FLUSH_BUFFER) {
		struct dmxdev_feed *feed;

		if (!filter) {
			list_for_each_entry(feed, &dev->dvr_feeds, dvr_node)
				feed->ts->flush_buffer(feed->ts, 0);
		} else if (filter->type == DMXDEV_TYPE_PES) {
			list_for_each_entry(feed, &filter->feed.ts, next)
				feed->ts->flush_buffer(feed->ts, 0);
		}
	}
	if (!ret && cmd != OSBORN_DMX_GET_BUFFER_STATUS)
		wake_up_all(&ring->queue);
	return ret;
}

static int osborn_map_output(struct dmxdev *dev, struct dvb_ringbuffer *ring,
			     struct osborn_dmx_output *owner, struct vm_area_struct *vma)
{
	int ret = -EINVAL;

	if (!osborn_dmx_compat())
		return -ENODEV;
	if ((vma->vm_flags & VM_WRITE) || !(vma->vm_flags & VM_MAYSHARE) || vma->vm_pgoff)
		return -EINVAL;
	/* mmap_lock is held. Never wait on a reader doing copy_to_user(). */
	if (!mutex_trylock(&dev->mutex))
		return -EAGAIN;
	if (!owner->external && ring->data &&
	    vma->vm_end - vma->vm_start == PAGE_ALIGN(ring->size)) {
		vm_flags_clear(vma, VM_MAYWRITE);
		vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND);
		ret = remap_vmalloc_range(vma, ring->data, 0);
	}
	mutex_unlock(&dev->mutex);
	return ret;
}

static int osborn_demux_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct dmxdev_filter *filter = file->private_data;

	return osborn_map_output(filter->dev, &filter->buffer, &filter->osborn, vma);
}

static int osborn_dvr_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dev = dvbdev->priv;

	if ((file->f_flags & O_ACCMODE) != O_RDONLY)
		return -EACCES;
	return osborn_map_output(dev, &dev->dvr_buffer, &dev->osborn_dvr, vma);
}

static int osborn_scrambling_bits(struct dmxdev_filter *filter,
				   struct osborn_dmx_scrambling_bits *bits)
{
	struct dmxdev_feed *feed;

	if (filter->state != DMXDEV_STATE_GO)
		return -EINVAL;
	if (filter->type == DMXDEV_TYPE_SEC) {
		struct dmx_section_feed *sec = filter->feed.sec;

		if (!sec || !sec->get_scrambling_bits)
			return -EINVAL;
		return sec->get_scrambling_bits(sec, &bits->value);
	}
	if (filter->type != DMXDEV_TYPE_PES)
		return -EINVAL;
	list_for_each_entry(feed, &filter->feed.ts, next) {
		if (feed->pid == bits->pid && feed->ts && feed->ts->get_scrambling_bits)
			return feed->ts->get_scrambling_bits(feed->ts, &bits->value);
	}
	return -EINVAL;
}

/* Insertion state belongs to a filter. Its mutex serializes list changes.
 * Work takes only the producer lock, so cancellation may hold the mutex.
 */
struct osborn_insertion {
	struct delayed_work work;
	struct list_head node;
	struct dmxdev_filter *filter;
	u32 id, interval;
	size_t size;
	bool fixed_188;
	u8 packets[];
};

static bool osborn_insertion_valid(struct dmxdev_filter *f, size_t size)
{
	return f->dev->osborn_source && f->state >= DMXDEV_STATE_SET &&
	       f->type == DMXDEV_TYPE_PES &&
	       (f->params.pes.output == DMX_OUT_TS_TAP ||
		f->params.pes.output == DMX_OUT_TSDEMUX_TAP) &&
	       size && !(size % (f->osborn_out_format ? 192 : 188));
}

static bool osborn_dvr_index_insertions_ok(struct dmxdev_filter *f)
{
	struct osborn_insertion *ins;

	if (f->osborn_out_format != OSBORN_DMX_TSP_FORMAT_188)
		return list_empty(&f->osborn_insertions);
	list_for_each_entry(ins, &f->osborn_insertions, node)
		if (!ins->fixed_188)
			return false;
	return true;
}

static bool osborn_insertion_fixed_188(const u8 *data, size_t size)
{
	size_t i;

	if (size > OSBORN_DVR_INDEX_INSERT_MAX || size % OSBORN_TS_PACKET_SIZE)
		return false;
	for (i = 0; i < size; i += OSBORN_TS_PACKET_SIZE)
		if (data[i] != 0x47)
			return false;
	return true;
}

static void osborn_insert_packets(struct work_struct *work)
{
	struct osborn_insertion *ins = container_of(to_delayed_work(work),
						   struct osborn_insertion, work);
	struct dmxdev_filter *f = ins->filter;
	struct dmxdev *dev = f->dev;
	struct dvb_ringbuffer *ring;
	bool written = false;

	spin_lock_irq(&dev->lock);
	if (f->state != DMXDEV_STATE_GO) {
		spin_unlock_irq(&dev->lock);
		return;
	}
	ring = f->params.pes.output == DMX_OUT_TS_TAP ? &dev->dvr_buffer : &f->buffer;
	/* No partial packet writes, including when DVR is closed or replaced. */
	if (ring->data && !ring->error && ins->size < dvb_ringbuffer_free(ring)) {
		if (ring == &dev->dvr_buffer) {
			if (!dev->dvr_eos &&
			    (!osborn_dvr_index_active(dev) ||
			     (osborn_dvr_index_format(dev) == OSBORN_DMX_TSP_FORMAT_188 &&
			      ins->fixed_188))) {
				int ret = osborn_dvr_record_commit(dev, ins->packets, ins->size,
								   NULL, 0);

				if (ret)
					ring->error = ret;
				written = true;
			}
		} else {
			dvb_ringbuffer_write(ring, ins->packets, ins->size);
			written = true;
		}
	}
	spin_unlock_irq(&dev->lock);
	if (written)
		wake_up_all(&ring->queue);
	if (ins->interval)
		schedule_delayed_work(&ins->work, msecs_to_jiffies(ins->interval));
}

static void osborn_cancel_insertions(struct dmxdev_filter *f, bool release)
{
	struct osborn_insertion *ins, *tmp;

	list_for_each_entry_safe(ins, tmp, &f->osborn_insertions, node) {
		cancel_delayed_work_sync(&ins->work);
		if (release) {
			list_del(&ins->node);
			kvfree(ins);
		}
	}
}

static void osborn_start_insertions(struct dmxdev_filter *f)
{
	struct osborn_insertion *ins;

	list_for_each_entry(ins, &f->osborn_insertions, node)
		if (osborn_insertion_valid(f, ins->size))
			schedule_delayed_work(&ins->work, 0);
}

static int osborn_set_insertion(struct dmxdev_filter *f,
				const struct osborn_dmx_set_ts_insertion *arg)
{
	struct osborn_insertion *ins;

	if (!osborn_insertion_valid(f, arg->size) || arg->size > INT_MAX)
		return -EINVAL;
	ins = kvmalloc(struct_size(ins, packets, arg->size), GFP_KERNEL_ACCOUNT);
	if (!ins)
		return -ENOMEM;
	if (copy_from_user(ins->packets, (const u8 __user *)arg->ts_packets, arg->size)) {
		kvfree(ins);
		return -EFAULT;
	}
	ins->fixed_188 = osborn_insertion_fixed_188(ins->packets, arg->size);
	if (f->params.pes.output == DMX_OUT_TS_TAP && osborn_dvr_index_active(f->dev) &&
	    (osborn_dvr_index_format(f->dev) != OSBORN_DMX_TSP_FORMAT_188 || !ins->fixed_188)) {
		kvfree(ins);
		return -EOPNOTSUPP;
	}
	ins->id = arg->identifier;
	ins->interval = arg->repetition_time ? max(arg->repetition_time, 25U) : 0;
	ins->size = arg->size;
	ins->filter = f;
	INIT_DELAYED_WORK(&ins->work, osborn_insert_packets);
	list_add_tail(&ins->node, &f->osborn_insertions);
	if (f->state == DMXDEV_STATE_GO)
		schedule_delayed_work(&ins->work, 0);
	return 0;
}

static int osborn_abort_insertion(struct dmxdev_filter *f,
				  const struct osborn_dmx_abort_ts_insertion *arg)
{
	struct osborn_insertion *ins;

	list_for_each_entry(ins, &f->osborn_insertions, node) {
		if (ins->id != arg->identifier)
			continue;
		cancel_delayed_work_sync(&ins->work);
		list_del(&ins->node);
		kvfree(ins);
		return 0;
	}
	return -EINVAL;
}
