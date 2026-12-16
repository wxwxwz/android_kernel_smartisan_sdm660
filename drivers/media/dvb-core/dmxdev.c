// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * dmxdev.c - DVB demultiplexer device
 *
 * Copyright (C) 2000 Ralph Metzler & Marcus Metzler
 *		      for convergence integrated media GmbH
 */

#define pr_fmt(fmt) "dmxdev: " fmt

#include <linux/sched.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/ioctl.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <media/dmxdev.h>
#include <media/dvb_vb2.h>

#include "dmxdev-osborn-stamp.h"

static int debug;

module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "Turn on/off debugging (default:off).");

#define dprintk(fmt, arg...) do {					\
	if (debug)							\
		printk(KERN_DEBUG pr_fmt("%s: " fmt),			\
			__func__, ##arg);				\
} while (0)

static bool osborn_dmx_compat(void)
{
	return IS_ENABLED(CONFIG_DVB_OSBORN_COMPAT) &&
	       of_machine_is_compatible("smartisan,osborn");
}

static void *dmx_alloc_output(unsigned long size)
{
	return osborn_dmx_compat() ? vmalloc_user(size) : vmalloc(size);
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
#include <linux/compat.h>
#include <linux/sizes.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <media/dvb_demux.h>
#include <linux/workqueue.h>

static int overflow_auto_flush = 1;
module_param(overflow_auto_flush, int, 0644);
MODULE_PARM_DESC(overflow_auto_flush, "Automatically flush MPQ buffer on overflow (default: on)");

static bool dvb_dmxdev_auto_flush_buffer(struct dmxdev *dev)
{
	return !dev->osborn_source || (dev->auto_flush_supported && READ_ONCE(overflow_auto_flush));
}

static void dvb_dmxdev_notify_data_read(struct dmxdev_filter *filter, u32 bytes)
{
	struct dmxdev_feed *feed;

	if (!filter || !filter->dev->osborn_source || !bytes)
		return;
	if (filter->type == DMXDEV_TYPE_SEC) {
		struct dmx_section_feed *sec = filter->feed.sec;

		if (sec && filter->filter.sec && sec->notify_data_read)
			sec->notify_data_read(filter->filter.sec, bytes);
	} else if (filter->type == DMXDEV_TYPE_PES) {
		feed = list_first_entry_or_null(&filter->feed.ts, struct dmxdev_feed, next);
		if (feed && feed->ts && feed->ts->notify_data_read)
			feed->ts->notify_data_read(feed->ts, bytes);
	}
}

static u64 osborn_record_index_next_packet(struct dmxdev_filter *f);
static void osborn_record_index_reset(struct dmxdev_filter *f, bool restart);

#include "dmxdev-osborn-events.h"
#include "dmxdev-osborn-index-parse.h"
#include "dmxdev-osborn-index.h"
#include "dmxdev-osborn-dvr-events.h"
#include "dmxdev-osborn-dvr-index.h"

/* The output ring has just been emptied. Only a new feed restarts EOS. */
static void osborn_dvr_record_reset(struct dmxdev *dev)
{
	lockdep_assert_held(&dev->lock);
	dev->dvr_notified = 0;
	dev->dvr_produced = 0;
	dev->dvr_consumed = 0;
	if (dev->dvr_events)
		osborn_dvr_events_reset(dev->dvr_events);
	osborn_dvr_index_reset(dev);
}

static void osborn_dvr_record_consumed(struct dmxdev *dev, size_t count)
{
	lockdep_assert_held(&dev->lock);
	dev->dvr_notified -= min_t(size_t, dev->dvr_notified, count);
	if (dev->osborn_source)
		dev->dvr_consumed += count;
}

static int osborn_dvr_record_commit(struct dmxdev *dev, const u8 *a,
				    size_t na, const u8 *b, size_t nb);

#include "dmxdev-osborn.h"

#define DMX_DEFAULT_DECODER_BUFFER_SIZE 32768

static int dvb_dmxdev_oob_event(struct dmxdev_filter *filter, struct dmx_data_ready *data)
{
	struct osborn_event_queue *q = filter->osborn_events;
	bool eos = data->status == DMX_OK_EOS;
	u16 type = eos ? OSBORN_DMX_EVENT_EOS : OSBORN_DMX_EVENT_MARKER;
	unsigned int idx;
	int ret = 0;

	if (!eos && data->status != DMX_OK_MARKER)
		return -EINVAL;
	spin_lock_irq(&filter->dev->lock);
	if (!q || q->eos_state || filter->state != DMXDEV_STATE_GO)
		goto out;
	if (eos) {
		WRITE_ONCE(q->eos_state, true);
		osborn_index_advance(filter->osborn_idx, U64_MAX);
		q->received = true;
		timer_delete(&filter->timer);
	}
	if (q->mask.disable_mask & type)
		goto out;
	if (q->count == OSBORN_DMX_EVENT_QUEUE_SIZE - 1) {
		ret = -ENOSPC;
		goto out;
	}
	idx = (q->head + q->count++) % OSBORN_DMX_EVENT_QUEUE_SIZE;
	osborn_index_checkpoint(filter, idx);
	q->entries[idx].length = 0;
	q->entries[idx].type = type;
	if (eos) {
		q->pending_eos++;
	} else {
		q->entries[idx].marker.id = data->marker.id;
		q->pending_marker++;
	}
out:
	spin_unlock_irq(&filter->dev->lock);
	wake_up_all(&filter->buffer.queue);
	return ret;
}

static int dvb_dmxdev_section_event_cb(struct dmx_section_filter *source,
				       struct dmx_data_ready *data)
{
	if (data->status == DMX_CRC_ERROR) {
		osborn_section_crc_error(source);
		return 0;
	}
	return dvb_dmxdev_oob_event(source->priv, data);
}

static int dvb_dmxdev_ts_event_cb(struct dmx_ts_feed *source, struct dmx_data_ready *data)
{
	return dvb_dmxdev_oob_event(source->priv, data);
}

static bool osborn_filter_eos(struct dmxdev_filter *filter)
{
	return filter->osborn_events && READ_ONCE(filter->osborn_events->eos_state);
}
#else
static bool osborn_filter_eos(struct dmxdev_filter *filter)
{
	return false;
}
#endif

static bool osborn_recording_ring(struct dmxdev_filter *f)
{
#ifdef CONFIG_DVB_OSBORN_COMPAT
	return f->dev->osborn_source && f->params.pes.output == DMX_OUT_TSDEMUX_TAP;
#else
	return false;
#endif
}

static int dvb_dmxdev_buffer_write(struct dvb_ringbuffer *buf,
				   const u8 *src, size_t len)
{
	ssize_t free;

	if (!len)
		return 0;
	if (!buf->data)
		return 0;

	free = dvb_ringbuffer_free(buf);
	if (len > free) {
		dprintk("buffer overflow\n");
		return -EOVERFLOW;
	}

	return dvb_ringbuffer_write(buf, src, len);
}

static size_t dvb_dmxdev_record_copy(struct dvb_ringbuffer *buf, size_t pos,
				     const u8 *src, size_t len)
{
	size_t tail = min_t(size_t, len, buf->size - pos);

	if (tail)
		memcpy(buf->data + pos, src, tail);
	if (len > tail) {
		memcpy(buf->data, src + tail, len - tail);
		return len - tail;
	}

	pos += tail;
	return pos == buf->size ? 0 : pos;
}

/* The producer holds dev->lock. Publish both spans as one recording write. */
static int dvb_dmxdev_record_write(struct dvb_ringbuffer *buf,
				   const u8 *src1, size_t len1,
				   const u8 *src2, size_t len2)
{
	ssize_t space;
	size_t pos;

	if (!buf->data || (!len1 && !len2))
		return 0;

	space = dvb_ringbuffer_free(buf);
	if (space < 0 || len1 > (size_t)space || len2 > (size_t)space - len1)
		return -EOVERFLOW;

	pos = dvb_dmxdev_record_copy(buf, buf->pwrite, src1, len1);
	pos = dvb_dmxdev_record_copy(buf, pos, src2, len2);
	/* Pairs with the acquire loads in dvb_ringbuffer_avail()/empty(). */
	smp_store_release(&buf->pwrite, pos);

	return 0;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int osborn_dvr_record_commit_stamped(struct dmxdev *dev, const u8 *a,
					   size_t na, const u8 *b, size_t nb,
					   struct osborn_index_stamp stamp)
{
	struct dvb_ringbuffer *ring = &dev->dvr_buffer;
	bool indexed = osborn_dvr_index_active(dev);
	u32 width = osborn_dvr_index_packet_size(dev);
	size_t pos;
	int ret;

	lockdep_assert_held(&dev->lock);
	if (dev->dvr_eos || !ring->data)
		return 0;
	if (na > U64_MAX - dev->dvr_produced ||
	    nb > U64_MAX - dev->dvr_produced - na ||
	    (indexed && (na % width || nb % width)))
		goto overflow;

	pos = ring->pwrite;
	ret = dvb_dmxdev_record_write(ring, a, na, b, nb);
	if (ret)
		goto overflow;
	dev->dvr_produced += na + nb;

	/* An input stamp describes exactly one committed TS packet. */
	if (na != width || nb)
		stamp.valid = false;
	if (indexed &&
	    (osborn_dvr_index_span(dev, a, na, &pos, stamp) ||
	     osborn_dvr_index_span(dev, b, nb, &pos, (struct osborn_index_stamp){})))
		goto overflow;
	return 0;
overflow:
	osborn_dvr_index_break(dev);
	return -EOVERFLOW;
}

static int osborn_dvr_record_commit(struct dmxdev *dev, const u8 *a,
				    size_t na, const u8 *b, size_t nb)
{
	return osborn_dvr_record_commit_stamped(dev, a, na, b, nb,
					      (struct osborn_index_stamp){});
}

static int dvb_dmxdev_record_write_indexed(struct dmxdev_filter *f,
					   const u8 *packet, size_t len, size_t other_len,
					   struct osborn_index_stamp stamp)
{
	struct dvb_ringbuffer *ring = &f->buffer;
	struct osborn_index_stream *idx = osborn_record_index(f);
	size_t pos, size = OSBORN_TS_PACKET_SIZE, ts_offset = 0;
	int ret;

	lockdep_assert_held(&f->dev->lock);
	if (!ring->data)
		return 0;
	switch (f->osborn_out_format) {
	case OSBORN_DMX_TSP_FORMAT_188:
		break;
	case OSBORN_DMX_TSP_FORMAT_192_HEAD:
		ts_offset = DVB_OSBORN_TIMESTAMP_LEN;
		fallthrough;
	case OSBORN_DMX_TSP_FORMAT_192_TAIL:
		size += DVB_OSBORN_TIMESTAMP_LEN;
		break;
	default:
		goto overflow;
	}
	if (len != size || other_len)
		goto overflow;

	pos = ring->pwrite;
	ret = dvb_dmxdev_record_write(ring, packet, len, NULL, 0);
	if (!ret)
		ret = osborn_record_index_packet(f, packet + ts_offset, pos, stamp);
	if (!ret)
		return 0;

overflow:
	/* Keep older ready events if userspace disables auto-flush. */
	osborn_record_index_break(idx);
	osborn_index_advance(&idx->queue, idx->packets);
	return -EOVERFLOW;
}
#endif

/*
 * A per-filter recording event refers to data not yet read. Keep the
 * published cursor unchanged until both pieces of a wrapped read succeed.
 */
static ssize_t dvb_dmxdev_buffer_read_complete(struct dvb_ringbuffer *src,
					       u8 __user *buf, size_t len)
{
	size_t pos = src->pread;
	size_t first = min(len, src->size - pos);

	if (copy_to_user(buf, src->data + pos, first))
		return -EFAULT;
	if (len > first && copy_to_user(buf + first, src->data, len - first))
		return -EFAULT;

	/* Pairs with READ_ONCE(pread) in dvb_ringbuffer_free(). */
	smp_store_release(&src->pread, (pos + len) % src->size);
	return len;
}

static ssize_t __dvb_dmxdev_buffer_read(struct dvb_ringbuffer *src,
					int non_blocking, char __user *buf,
					size_t count, bool complete)
{
	size_t todo;
	ssize_t avail;
	ssize_t ret = 0;

	if (!src->data)
		return 0;

	if (src->error) {
		ret = xchg(&src->error, 0);
		return ret;
	}

	for (todo = count; todo > 0; todo -= ret) {
		if (non_blocking && dvb_ringbuffer_empty(src)) {
			ret = -EWOULDBLOCK;
			break;
		}

		ret = wait_event_interruptible(src->queue,
					       !dvb_ringbuffer_empty(src) ||
					       (src->error != 0));
		if (ret < 0)
			break;

		if (src->error) {
			ret = xchg(&src->error, 0);
			break;
		}

		avail = dvb_ringbuffer_avail(src);
		if (avail > todo)
			avail = todo;

		if (complete)
			ret = dvb_dmxdev_buffer_read_complete(src, buf, avail);
		else
			ret = dvb_ringbuffer_read_user(src, buf, avail);
		if (ret < 0)
			break;

		buf += ret;
	}

	if (count - todo)
		wake_up_all(&src->queue);
	return (count - todo) ? (count - todo) : ret;
}

static ssize_t dvb_dmxdev_buffer_read(struct dvb_ringbuffer *src,
				      int non_blocking, char __user *buf,
				      size_t count, loff_t *ppos)
{
	return __dvb_dmxdev_buffer_read(src, non_blocking, buf, count, false);
}

static struct dmx_frontend *get_fe(struct dmx_demux *demux, int type)
{
	struct list_head *head, *pos;

	head = demux->get_frontends(demux);
	if (!head)
		return NULL;
	list_for_each(pos, head)
		if (DMX_FE_ENTRY(pos)->source == type)
			return DMX_FE_ENTRY(pos);

	return NULL;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Writers and buffer swaps hold dev->mutex. Poll takes only dvr_in_lock. */
static void osborn_dvr_replace_input(struct dmxdev *dev, void *data, size_t size)
{
	struct dvb_ringbuffer *ring = &dev->dvr_input_buffer;
	void *old;

	lockdep_assert_held(&dev->mutex);
	spin_lock_irq(&dev->dvr_in_lock);
	old = ring->data;
	ring->data = data;
	ring->size = size;
	dvb_ringbuffer_reset(ring);
	spin_unlock_irq(&dev->dvr_in_lock);
	vfree(old);
	wake_up_all(&ring->queue);
}
#endif

static int dvb_dvr_open(struct inode *inode, struct file *file)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	struct dmx_frontend *front;
	bool need_ringbuffer = false;

	dprintk("%s\n", __func__);

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	if (dmxdev->exit) {
		mutex_unlock(&dmxdev->mutex);
		return -ENODEV;
	}

	dmxdev->may_do_mmap = 0;

	/*
	 * The logic here is a little tricky due to the ifdef.
	 *
	 * The ringbuffer is used for both read and mmap.
	 *
	 * It is not needed, however, on two situations:
	 *	- Write devices (access with O_WRONLY);
	 *	- For duplex device nodes, opened with O_RDWR.
	 */

	if ((file->f_flags & O_ACCMODE) == O_RDONLY)
		need_ringbuffer = true;
	else if ((file->f_flags & O_ACCMODE) == O_RDWR) {
		if (!(dmxdev->capabilities & DMXDEV_CAP_DUPLEX)) {
#ifdef CONFIG_DVB_MMAP
			dmxdev->may_do_mmap = 1;
			need_ringbuffer = true;
#else
			mutex_unlock(&dmxdev->mutex);
			return -EOPNOTSUPP;
#endif
		}
	}

	if (need_ringbuffer) {
		void *mem;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		struct osborn_dvr_events *events = NULL;
#endif

		if (!dvbdev->readers) {
			mutex_unlock(&dmxdev->mutex);
			return -EBUSY;
		}
		mem = dmx_alloc_output(DVR_BUFFER_SIZE);
		if (!mem) {
			mutex_unlock(&dmxdev->mutex);
			return -ENOMEM;
		}
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source &&
		    (file->f_flags & O_ACCMODE) == O_RDONLY) {
			events = kzalloc(sizeof(*events), GFP_KERNEL_ACCOUNT);
			if (!events) {
				vfree(mem);
				mutex_unlock(&dmxdev->mutex);
				return -ENOMEM;
			}
		}
#endif
		spin_lock_irq(&dmxdev->lock);
		dmxdev->dvr_buffer.data = mem;
		dmxdev->dvr_buffer.size = DVR_BUFFER_SIZE;
		dvb_ringbuffer_reset(&dmxdev->dvr_buffer);
#ifdef CONFIG_DVB_OSBORN_COMPAT
		dmxdev->dvr_events = events;
		osborn_dvr_record_reset(dmxdev);
#endif
		spin_unlock_irq(&dmxdev->lock);
		if (dmxdev->may_do_mmap)
			dvb_vb2_init(&dmxdev->dvr_vb2_ctx, "dvr",
				     file->f_flags & O_NONBLOCK);
		dvbdev->readers--;
	}

	if ((file->f_flags & O_ACCMODE) == O_WRONLY) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source && dmxdev->osborn_writing) {
			mutex_unlock(&dmxdev->mutex);
			return -EBUSY;
		}
#endif
		dmxdev->dvr_orig_fe = dmxdev->demux->frontend;

		if (!dmxdev->demux->write) {
			mutex_unlock(&dmxdev->mutex);
			return -EOPNOTSUPP;
		}

		front = get_fe(dmxdev->demux, DMX_MEMORY_FE);

		if (!front) {
			mutex_unlock(&dmxdev->mutex);
			return -EINVAL;
		}
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source) {
			void *mem;

			/* MPQ already has its own connected memory frontend. */
			if (dmxdev->demux->frontend != front) {
				mutex_unlock(&dmxdev->mutex);
				return -ENODEV;
			}
			mem = vmalloc_user(DVR_BUFFER_SIZE);
			if (!mem) {
				mutex_unlock(&dmxdev->mutex);
				return -ENOMEM;
			}
			osborn_dvr_replace_input(dmxdev, mem, DVR_BUFFER_SIZE);
			dvb_dmx_osborn_reset_input(dmxdev->demux);
			dmxdev->demux->dvr_input.priv_handle = NULL;
			dmxdev->demux->dvr_input_protected = false;
			dmxdev->demux->dvr_input.ringbuff = &dmxdev->dvr_input_buffer;
			dmxdev->osborn_writing = true;
		} else
#endif
		{
			dmxdev->demux->disconnect_frontend(dmxdev->demux);
			dmxdev->demux->connect_frontend(dmxdev->demux, front);
		}
	}
	dvbdev->users++;
	mutex_unlock(&dmxdev->mutex);
	return 0;
}

static int dvb_dvr_release(struct inode *inode, struct file *file)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	unsigned int mode = file->f_flags & O_ACCMODE;
	bool reader = mode == O_RDONLY;
	bool mmap;

	mutex_lock(&dmxdev->mutex);

	mmap = dmxdev->may_do_mmap;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	/* This shared flag may have changed when a demux fd opened. */
	if (dmxdev->osborn_source)
		mmap = mode == O_RDWR && !(dmxdev->capabilities & DMXDEV_CAP_DUPLEX);
#endif
	if (mode == O_WRONLY) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source) {
			if (dmxdev->demux->write_cancel)
				dmxdev->demux->write_cancel(dmxdev->demux);
			dmxdev->demux->dvr_input = (struct data_buffer){};
			dmxdev->demux->dvr_input_protected = false;
			osborn_dvr_replace_input(dmxdev, NULL, 0);
			/* Open did not replace the MPQ memory frontend. */
			dmxdev->osborn_writing = false;
		} else
#endif
		{
			dmxdev->demux->disconnect_frontend(dmxdev->demux);
			dmxdev->demux->connect_frontend(dmxdev->demux,
							dmxdev->dvr_orig_fe);
		}
	}

	if (reader || mmap) {
		void *mem;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		struct osborn_dvr_events *events = NULL;
#endif

		if (mmap) {
			if (dvb_vb2_is_streaming(&dmxdev->dvr_vb2_ctx))
				dvb_vb2_stream_off(&dmxdev->dvr_vb2_ctx);
			dvb_vb2_release(&dmxdev->dvr_vb2_ctx);
		}
		dvbdev->readers++;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_dvr.external)
			osborn_replace_output(dmxdev, &dmxdev->dvr_buffer,
					      &dmxdev->osborn_dvr,
					      (struct osborn_dmx_output){}, NULL, 8192);
#endif
		spin_lock_irq(&dmxdev->lock);
		mem = dmxdev->dvr_buffer.data;
		dmxdev->dvr_buffer.data = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source) {
			events = dmxdev->dvr_events;
			dmxdev->dvr_events = NULL;
			osborn_dvr_record_reset(dmxdev);
		}
#endif
		spin_unlock_irq(&dmxdev->lock);
#ifdef CONFIG_DVB_OSBORN_COMPAT
		kfree(events);
		if (dmxdev->osborn_source)
			wake_up_all(&dmxdev->dvr_buffer.queue);
#endif
		vfree(mem);
	}
	/* TODO */
#ifdef CONFIG_DVB_OSBORN_COMPAT
	/* Match the reference obtained by dvb_device_open(). */
	if (dmxdev->osborn_source)
		dvb_device_put(dvbdev);
#endif
	dvbdev->users--;
	if (dvbdev->users == 1 && dmxdev->exit == 1) {
		mutex_unlock(&dmxdev->mutex);
		wake_up(&dvbdev->wait_queue);
	} else
		mutex_unlock(&dmxdev->mutex);

	return 0;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Push-only MPQ consumes each span before the next user copy. The device
 * mutex keeps writes ordered with markers, EOS and frontend changes.
 */
static ssize_t osborn_dvr_write(struct dmxdev *dev, const char __user *buf, size_t count)
{
	struct dvb_ringbuffer *ring = &dev->dvr_input_buffer;
	size_t done = 0;

	lockdep_assert_held(&dev->mutex);
	if (!dev->osborn_writing || !ring->data || ring->size < 2 ||
	    dev->demux->dvr_input_protected)
		return -EINVAL;
	while (done < count) {
		size_t n = min3(count - done, (size_t)SZ_32K, (size_t)ring->size - 1);
		int ret;

		if (signal_pending(current))
			return done ? (ssize_t)done : -EINTR;
		if (copy_from_user(ring->data, buf + done, n))
			return done ? (ssize_t)done : -EFAULT;
		spin_lock_irq(&dev->dvr_in_lock);
		ring->pread = 0;
		ring->pwrite = n;
		spin_unlock_irq(&dev->dvr_in_lock);
		ret = dev->demux->write_kernel(dev->demux, ring->data, n);
		spin_lock_irq(&dev->dvr_in_lock);
		dvb_ringbuffer_reset(ring);
		spin_unlock_irq(&dev->dvr_in_lock);
		wake_up_interruptible(&ring->queue);
		if (ret < 0)
			return done ? (ssize_t)done : ret;
		done += ret;
		if (ret != n)
			break;
		cond_resched();
	}
	return done;
}
#endif

static ssize_t dvb_dvr_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	int ret;

	if (!dmxdev->demux->write)
		return -EOPNOTSUPP;
	if ((file->f_flags & O_ACCMODE) != O_WRONLY)
		return -EINVAL;
	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	if (dmxdev->exit) {
		mutex_unlock(&dmxdev->mutex);
		return -ENODEV;
	}
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source)
		ret = osborn_dvr_write(dmxdev, buf, count);
	else
#endif
		ret = dmxdev->demux->write(dmxdev->demux, buf, count);
	mutex_unlock(&dmxdev->mutex);
	return ret;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Do not hold the reader/GET_EVENT mutex while waiting for DVR data. */
static ssize_t osborn_dvr_read(struct dmxdev *dev, char __user *buf,
			       size_t count, bool nonblock)
{
	struct dvb_ringbuffer *ring = &dev->dvr_buffer;
	ssize_t avail, ret;

	if (!count)
		return 0;
	for (;;) {
		if (mutex_lock_interruptible(&dev->osborn_read))
			return -ERESTARTSYS;

		spin_lock_irq(&dev->lock);
		ret = ring->error;
		if (ret) {
			ring->error = 0;
			if (ret == -EOVERFLOW && dvb_dmxdev_auto_flush_buffer(dev)) {
				dvb_ringbuffer_flush(ring);
				osborn_dvr_record_reset(dev);
			}
			spin_unlock_irq(&dev->lock);
			break;
		}
		if (!ring->data || READ_ONCE(dev->dvr_reader_shutdown)) {
			ret = READ_ONCE(dev->dvr_reader_shutdown) ? -ENODEV : 0;
			spin_unlock_irq(&dev->lock);
			break;
		}
		avail = dvb_ringbuffer_avail(ring);
		spin_unlock_irq(&dev->lock);

		if (avail > 0) {
			ret = dvb_dmxdev_buffer_read_complete(ring, buf,
							       min_t(size_t, avail, count));
			if (ret > 0) {
				guard(spinlock_irq)(&dev->lock);
				osborn_dvr_record_consumed(dev, ret);
			}
			break;
		}

		mutex_unlock(&dev->osborn_read);
		if (nonblock)
			return -EWOULDBLOCK;
		ret = wait_event_interruptible(ring->queue,
				!READ_ONCE(ring->data) || READ_ONCE(dev->dvr_reader_shutdown) ||
				READ_ONCE(ring->error) || !dvb_ringbuffer_empty(ring));
		if (ret)
			return ret;
	}
	mutex_unlock(&dev->osborn_read);
	if (ret > 0)
		wake_up_all(&ring->queue);
	return ret;
}
#endif

static ssize_t dvb_dvr_read(struct file *file, char __user *buf, size_t count,
			    loff_t *ppos)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;

	if (dmxdev->exit)
		return -ENODEV;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (osborn_dmx_compat()) {
		ssize_t ret;

		if ((file->f_flags & O_ACCMODE) != O_RDONLY)
			return -EACCES;
		if (dmxdev->osborn_source)
			return osborn_dvr_read(dmxdev, buf, count, file->f_flags & O_NONBLOCK);
		if (mutex_lock_interruptible(&dmxdev->osborn_read))
			return -ERESTARTSYS;
		ret = dvb_dmxdev_buffer_read(&dmxdev->dvr_buffer,
					     file->f_flags & O_NONBLOCK, buf, count, ppos);
		mutex_unlock(&dmxdev->osborn_read);
		return ret;
	}
#endif
	return dvb_dmxdev_buffer_read(&dmxdev->dvr_buffer,
				      file->f_flags & O_NONBLOCK,
				      buf, count, ppos);
}

static int dvb_dvr_set_buffer_size(struct dmxdev *dmxdev,
				      unsigned long size)
{
	struct dvb_ringbuffer *buf = &dmxdev->dvr_buffer;
	void *newmem;
	void *oldmem;

	dprintk("%s\n", __func__);

	if (buf->size == size)
		return 0;
	if (!size)
		return -EINVAL;

	newmem = dmx_alloc_output(size);
	if (!newmem)
		return -ENOMEM;

	oldmem = buf->data;

	spin_lock_irq(&dmxdev->lock);
	buf->data = newmem;
	buf->size = size;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	osborn_dvr_record_reset(dmxdev);
#endif
	/* reset and not flush in case the buffer shrinks */
	dvb_ringbuffer_reset(buf);
	spin_unlock_irq(&dmxdev->lock);

	vfree(oldmem);

	return 0;
}

static inline void dvb_dmxdev_filter_state_set(struct dmxdev_filter
					       *dmxdevfilter, int state)
{
	spin_lock_irq(&dmxdevfilter->dev->lock);
	dmxdevfilter->state = state;
	spin_unlock_irq(&dmxdevfilter->dev->lock);
}

static int dvb_dmxdev_set_buffer_size(struct dmxdev_filter *dmxdevfilter,
				      unsigned long size)
{
	struct dvb_ringbuffer *buf = &dmxdevfilter->buffer;
	void *newmem;
	void *oldmem;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->osborn.external ||
	    (osborn_dmx_compat() && size > U32_MAX))
		return -EINVAL;
#endif

	if (buf->size == size)
		return 0;
	if (!size)
		return -EINVAL;
	if (dmxdevfilter->state >= DMXDEV_STATE_GO)
		return -EBUSY;

	newmem = dmx_alloc_output(size);
	if (!newmem)
		return -ENOMEM;

	oldmem = buf->data;

	spin_lock_irq(&dmxdevfilter->dev->lock);
	buf->data = newmem;
	buf->size = size;

	/* reset and not flush in case the buffer shrinks */
	dvb_ringbuffer_reset(buf);
	spin_unlock_irq(&dmxdevfilter->dev->lock);

	vfree(oldmem);

	return 0;
}

static void dvb_dmxdev_filter_timeout(struct timer_list *t)
{
	struct dmxdev_filter *dmxdevfilter = timer_container_of(dmxdevfilter,
								t, timer);

	spin_lock_irq(&dmxdevfilter->dev->lock);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->osborn_events) {
		struct osborn_event_queue *q = dmxdevfilter->osborn_events;

		if (dmxdevfilter->state != DMXDEV_STATE_GO || q->received ||
		    dmxdevfilter->buffer.error) {
			spin_unlock_irq(&dmxdevfilter->dev->lock);
			return;
		}
		q->timed_out = !(q->mask.disable_mask & OSBORN_DMX_EVENT_SECTION_TIMEOUT);
	}
#endif
	dmxdevfilter->buffer.error = -ETIMEDOUT;
	smp_store_release(&dmxdevfilter->state, DMXDEV_STATE_TIMEDOUT);
	spin_unlock_irq(&dmxdevfilter->dev->lock);
	wake_up(&dmxdevfilter->buffer.queue);
}

static void dvb_dmxdev_filter_timer(struct dmxdev_filter *dmxdevfilter)
{
	struct dmx_sct_filter_params *para = &dmxdevfilter->params.sec;

	timer_delete(&dmxdevfilter->timer);
	if (para->timeout) {
		dmxdevfilter->timer.expires =
		    jiffies + 1 + (HZ / 2 + HZ * para->timeout) / 1000;
		add_timer(&dmxdevfilter->timer);
	}
}

static int dvb_dmxdev_section_callback(const u8 *buffer1, size_t buffer1_len,
				       const u8 *buffer2, size_t buffer2_len,
				       struct dmx_section_filter *filter,
				       u32 *buffer_flags)
{
	struct dmxdev_filter *dmxdevfilter = filter->priv;
	int ret;

	if (!dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx) &&
	    dmxdevfilter->buffer.error) {
		wake_up(&dmxdevfilter->buffer.queue);
		return 0;
	}
	spin_lock(&dmxdevfilter->dev->lock);
	if (dmxdevfilter->state != DMXDEV_STATE_GO) {
		spin_unlock(&dmxdevfilter->dev->lock);
		return 0;
	}
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->osborn_events && !dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx)) {
		ret = osborn_section_write(dmxdevfilter, buffer1, buffer1_len,
					   buffer2, buffer2_len);
		spin_unlock(&dmxdevfilter->dev->lock);
		if (ret)
			wake_up_all(&dmxdevfilter->buffer.queue);
		return 0;
	}
#endif
	timer_delete(&dmxdevfilter->timer);
	dprintk("section callback %*ph\n", 6, buffer1);
	if (dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx)) {
		ret = dvb_vb2_fill_buffer(&dmxdevfilter->vb2_ctx,
					  buffer1, buffer1_len,
					  buffer_flags, true);
		if (ret == buffer1_len)
			ret = dvb_vb2_fill_buffer(&dmxdevfilter->vb2_ctx,
						  buffer2, buffer2_len,
						  buffer_flags, true);
	} else {
		ret = dvb_dmxdev_buffer_write(&dmxdevfilter->buffer,
					      buffer1, buffer1_len);
		if (ret == buffer1_len) {
			ret = dvb_dmxdev_buffer_write(&dmxdevfilter->buffer,
						      buffer2, buffer2_len);
		}
	}
	if (ret < 0)
		dmxdevfilter->buffer.error = ret;
	if (dmxdevfilter->params.sec.flags & DMX_ONESHOT)
		smp_store_release(&dmxdevfilter->state, DMXDEV_STATE_DONE);
	spin_unlock(&dmxdevfilter->dev->lock);
	wake_up(&dmxdevfilter->buffer.queue);
	return 0;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dvb_dmxdev_ts_record(const u8 *buffer1, size_t buffer1_len,
			       const u8 *buffer2, size_t buffer2_len,
			       struct dmx_ts_feed *feed, u32 *buffer_flags,
			       struct osborn_index_stamp stamp)
#else
static int dvb_dmxdev_ts_callback(const u8 *buffer1, size_t buffer1_len,
				  const u8 *buffer2, size_t buffer2_len,
				  struct dmx_ts_feed *feed, u32 *buffer_flags)
#endif
{
	struct dmxdev_filter *dmxdevfilter = feed->priv;
	struct dvb_ringbuffer *buffer;
#ifdef CONFIG_DVB_MMAP
	struct dvb_vb2_ctx *ctx;
#endif
	int ret;

	spin_lock(&dmxdevfilter->dev->lock);
	if (osborn_filter_eos(dmxdevfilter) ||
	    dmxdevfilter->params.pes.output == DMX_OUT_DECODER) {
		spin_unlock(&dmxdevfilter->dev->lock);
		return 0;
	}

	if (dmxdevfilter->params.pes.output == DMX_OUT_TAP ||
	    dmxdevfilter->params.pes.output == DMX_OUT_TSDEMUX_TAP) {
		buffer = &dmxdevfilter->buffer;
#ifdef CONFIG_DVB_MMAP
		ctx = &dmxdevfilter->vb2_ctx;
#endif
	} else {
		buffer = &dmxdevfilter->dev->dvr_buffer;
#ifdef CONFIG_DVB_MMAP
		ctx = &dmxdevfilter->dev->dvr_vb2_ctx;
#endif
	}

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->dev->osborn_source &&
	    buffer == &dmxdevfilter->dev->dvr_buffer &&
	    dmxdevfilter->dev->dvr_eos) {
		ret = 0;
		goto unlock;
	}
#endif
	if (dvb_vb2_is_streaming(ctx)) {
		ret = dvb_vb2_fill_buffer(ctx, buffer1, buffer1_len,
					  buffer_flags, false);
		if (ret == buffer1_len)
			ret = dvb_vb2_fill_buffer(ctx, buffer2, buffer2_len,
						  buffer_flags, false);
	} else {
		if (buffer->error) {
			ret = buffer->error;
			goto unlock;
		}
		if (osborn_recording_ring(dmxdevfilter)) {
			if (dmxdevfilter->state != DMXDEV_STATE_GO) {
				ret = 0;
				goto unlock;
			}

#ifdef CONFIG_DVB_OSBORN_COMPAT
			if (dmxdevfilter->osborn_idx)
				ret = dvb_dmxdev_record_write_indexed(dmxdevfilter, buffer1,
								      buffer1_len, buffer2_len,
								      stamp);
			else
#endif
				ret = dvb_dmxdev_record_write(buffer, buffer1, buffer1_len,
							      buffer2, buffer2_len);
#ifdef CONFIG_DVB_OSBORN_COMPAT
		} else if (dmxdevfilter->dev->osborn_source &&
			   buffer == &dmxdevfilter->dev->dvr_buffer) {
			struct dmxdev *dev = dmxdevfilter->dev;

			if (osborn_dvr_index_active(dev) &&
			    dmxdevfilter->osborn_out_format != osborn_dvr_index_format(dev)) {
				osborn_dvr_index_break(dev);
				ret = -EOVERFLOW;
			} else {
				ret = osborn_dvr_record_commit_stamped(dev, buffer1, buffer1_len,
								       buffer2, buffer2_len, stamp);
			}
#endif
		} else {
			ret = dvb_dmxdev_buffer_write(buffer, buffer1, buffer1_len);
			if (ret == buffer1_len)
				ret = dvb_dmxdev_buffer_write(buffer, buffer2, buffer2_len);
		}
	}
	if (ret < 0)
		buffer->error = ret;
unlock:
	spin_unlock(&dmxdevfilter->dev->lock);
	wake_up(&buffer->queue);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->dev->osborn_source && ret < 0)
		return ret;
#endif
	return 0;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dvb_dmxdev_ts_callback(const u8 *buffer1, size_t buffer1_len,
				  const u8 *buffer2, size_t buffer2_len,
				  struct dmx_ts_feed *feed, u32 *buffer_flags)
{
	return dvb_dmxdev_ts_record(buffer1, buffer1_len, buffer2, buffer2_len,
				   feed, buffer_flags, (struct osborn_index_stamp){});
}

/* Keep this one-packet sideband inside the synchronous software callback. */
bool dmxdev_osborn_output_stamped(struct dvb_demux_feed *feed, const u8 *packet,
				 size_t len, u32 stc)
{
	struct dmxdev_filter *filter;

	lockdep_assert_held(&feed->demux->lock);
	if (feed->cb.ts != dvb_dmxdev_ts_callback)
		return false;
	filter = feed->feed.ts.priv;
	if (!filter->dev->osborn_source)
		return false;
	if (len != OSBORN_TS_PACKET_SIZE &&
	    (len != OSBORN_TS_PACKET_SIZE + DVB_OSBORN_TIMESTAMP_LEN ||
	     (filter->params.pes.output != DMX_OUT_TSDEMUX_TAP &&
	      filter->params.pes.output != DMX_OUT_TS_TAP)))
		return false;

	dvb_dmxdev_ts_record(packet, len, NULL, 0, &feed->feed.ts,
			     &feed->buffer_flags,
			     (struct osborn_index_stamp){ .stc = stc, .valid = true });
	return true;
}
#endif

/* Feed registration and teardown are serialized by the device mutex. */
static void dvb_dmxdev_stop_ts_feed(struct dmxdev_feed *feed)
{
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (!list_empty(&feed->dvr_node)) {
		struct dmxdev_filter *filter = feed->ts->priv;
		struct dmxdev *dev = filter->dev;
		struct dmxdev_feed *next;

		osborn_dvr_index_feed(filter, feed->pid, false);
		list_del_init(&feed->dvr_node);
		dev->dvr_feeds_count--;
		next = list_first_entry_or_null(&dev->dvr_feeds, struct dmxdev_feed, dvr_node);
		dev->dvr_feed = next ? next->ts->priv : NULL;
	}
#endif
	feed->ts->stop_filtering(feed->ts);
}

/* stop feed but only mark the specified filter as stopped (state set) */
static int dvb_dmxdev_feed_stop(struct dmxdev_filter *dmxdevfilter)
{
	struct dmxdev_feed *feed;

	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_SET);

	switch (dmxdevfilter->type) {
	case DMXDEV_TYPE_SEC:
		timer_delete_sync(&dmxdevfilter->timer);
		dmxdevfilter->feed.sec->stop_filtering(dmxdevfilter->feed.sec);
		break;
	case DMXDEV_TYPE_PES:
		list_for_each_entry(feed, &dmxdevfilter->feed.ts, next)
			dvb_dmxdev_stop_ts_feed(feed);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* start feed associated with the specified filter */
static int dvb_dmxdev_feed_start(struct dmxdev_filter *filter)
{
	struct dmxdev_feed *feed;
	int ret;

	dvb_dmxdev_filter_state_set(filter, DMXDEV_STATE_GO);

	switch (filter->type) {
	case DMXDEV_TYPE_SEC:
		return filter->feed.sec->start_filtering(filter->feed.sec);
	case DMXDEV_TYPE_PES:
		list_for_each_entry(feed, &filter->feed.ts, next) {
			ret = feed->ts->start_filtering(feed->ts);
			if (ret < 0) {
				dvb_dmxdev_feed_stop(filter);
				return ret;
			}
		}
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

/* restart section feed if it has filters left associated with it,
   otherwise release the feed */
static int dvb_dmxdev_feed_restart(struct dmxdev_filter *filter)
{
	int i;
	struct dmxdev *dmxdev = filter->dev;
	u16 pid = filter->params.sec.pid;

	for (i = 0; i < dmxdev->filternum; i++)
		if (dmxdev->filter[i].state >= DMXDEV_STATE_GO &&
		    dmxdev->filter[i].type == DMXDEV_TYPE_SEC &&
		    dmxdev->filter[i].params.sec.pid == pid) {
			dvb_dmxdev_feed_start(&dmxdev->filter[i]);
			return 0;
		}

	filter->dev->demux->release_section_feed(dmxdev->demux,
						 filter->feed.sec);

	return 0;
}

static int dvb_dmxdev_filter_stop(struct dmxdev_filter *dmxdevfilter)
{
	struct dmxdev_feed *feed;
	struct dmx_demux *demux;

	if (dmxdevfilter->state < DMXDEV_STATE_GO)
		return 0;

	switch (dmxdevfilter->type) {
	case DMXDEV_TYPE_SEC:
		if (!dmxdevfilter->feed.sec)
			break;
		dvb_dmxdev_feed_stop(dmxdevfilter);
		if (dmxdevfilter->filter.sec)
			dmxdevfilter->feed.sec->
			    release_filter(dmxdevfilter->feed.sec,
					   dmxdevfilter->filter.sec);
		dvb_dmxdev_feed_restart(dmxdevfilter);
		dmxdevfilter->feed.sec = NULL;
		break;
	case DMXDEV_TYPE_PES:
#ifdef CONFIG_DVB_OSBORN_COMPAT
		osborn_cancel_insertions(dmxdevfilter, false);
#endif
		dvb_dmxdev_feed_stop(dmxdevfilter);
		demux = dmxdevfilter->dev->demux;
		list_for_each_entry(feed, &dmxdevfilter->feed.ts, next) {
			demux->release_ts_feed(demux, feed->ts);
			feed->ts = NULL;
		}
		break;
	default:
		if (dmxdevfilter->state == DMXDEV_STATE_ALLOCATED)
			return 0;
		return -EINVAL;
	}

	if (osborn_dmx_compat()) {
		spin_lock_irq(&dmxdevfilter->dev->lock);
		dvb_ringbuffer_reset(&dmxdevfilter->buffer);
#ifdef CONFIG_DVB_OSBORN_COMPAT
		osborn_events_reset(dmxdevfilter->osborn_events);
		osborn_record_index_reset(dmxdevfilter, true);
#endif
		spin_unlock_irq(&dmxdevfilter->dev->lock);
		wake_up_all(&dmxdevfilter->buffer.queue);
	} else {
		dvb_ringbuffer_flush(&dmxdevfilter->buffer);
	}
	return 0;
}

static void dvb_dmxdev_delete_pids(struct dmxdev_filter *dmxdevfilter)
{
	struct dmxdev_feed *feed, *tmp;

	/* delete all PIDs */
	list_for_each_entry_safe(feed, tmp, &dmxdevfilter->feed.ts, next) {
		list_del(&feed->next);
		kfree(feed);
	}

	BUG_ON(!list_empty(&dmxdevfilter->feed.ts));
}

static inline int dvb_dmxdev_filter_reset(struct dmxdev_filter *dmxdevfilter)
{
	if (dmxdevfilter->state < DMXDEV_STATE_SET)
		return 0;

	if (dmxdevfilter->type == DMXDEV_TYPE_PES) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
		osborn_cancel_insertions(dmxdevfilter, true);
		if (dmxdevfilter->params.pes.output == DMX_OUT_TS_TAP)
			osborn_dvr_index_unset(dmxdevfilter);
		osborn_record_index_release(dmxdevfilter);
#endif
		dvb_dmxdev_delete_pids(dmxdevfilter);
	}

	dmxdevfilter->type = DMXDEV_TYPE_NONE;
	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_ALLOCATED);
	return 0;
}

static int dvb_dmxdev_start_feed(struct dmxdev *dmxdev,
				 struct dmxdev_filter *filter,
				 struct dmxdev_feed *feed)
{
	ktime_t timeout = ktime_set(0, 0);
	struct dmx_pes_filter_params *para = &filter->params.pes;
	enum dmx_output otype;
	int ret;
	int ts_type;
	enum dmx_ts_pes ts_pes;
	struct dmx_ts_feed *tsfeed;

	feed->ts = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	/* Never silently stream a requested secure or indexed feed as plain TS. */
	if (dmxdev->osborn_source &&
	    (feed->osborn_cipher.operations_count || feed->osborn_index.enable))
		return -EOPNOTSUPP;
#endif
	otype = para->output;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source && otype == DMX_OUT_TS_TAP) {
		osborn_dvr_index_retire_empty(dmxdev);
		if (osborn_dvr_index_active(dmxdev) &&
		    (filter->osborn_out_format != osborn_dvr_index_format(dmxdev) ||
		     para->pes_type != DMX_PES_OTHER || feed->pid >= 0x2000 ||
		     filter->sec_mode.is_secured || dmxdev->osborn_dvr.external ||
		     dvb_vb2_is_streaming(&dmxdev->dvr_vb2_ctx) ||
		     !osborn_dvr_index_insertions_ok(filter)))
			return -EOPNOTSUPP;
	}
#endif

	ts_pes = para->pes_type;

	if (ts_pes < DMX_PES_OTHER)
		ts_type = TS_DECODER;
	else
		ts_type = 0;

	if (otype == DMX_OUT_TS_TAP)
		ts_type |= TS_PACKET;
	else if (otype == DMX_OUT_TSDEMUX_TAP)
		ts_type |= TS_PACKET | TS_DEMUX;
	else if (otype == DMX_OUT_TAP)
		ts_type |= TS_PACKET | TS_DEMUX | TS_PAYLOAD_ONLY;

	ret = dmxdev->demux->allocate_ts_feed(dmxdev->demux, &feed->ts,
					      dvb_dmxdev_ts_callback);
	if (ret < 0)
		return ret;

	tsfeed = feed->ts;
	tsfeed->priv = filter;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (osborn_dmx_compat() && dmxdev->demux->set_tsp_format) {
		tsfeed->osborn_out_format = filter->osborn_out_format;
		tsfeed->osborn_status = osborn_status_change;
		if (dmxdev->osborn_source) {
			tsfeed->buffer.ringbuff = otype == DMX_OUT_TS_TAP ?
				&dmxdev->dvr_buffer : &filter->buffer;
			tsfeed->buffer.priv_handle = otype == DMX_OUT_TS_TAP ?
				dmxdev->osborn_dvr.buf : filter->osborn.buf;
			tsfeed->decoder_buffers = &filter->decoder_buffers;
			ret = tsfeed->data_ready_cb(tsfeed, dvb_dmxdev_ts_event_cb);
			if (ret) {
				dmxdev->demux->release_ts_feed(dmxdev->demux, tsfeed);
				feed->ts = NULL;
				return ret;
			}
		}
	}
#endif

	ret = tsfeed->set(tsfeed, feed->pid, ts_type, ts_pes, timeout);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (!ret && dmxdev->osborn_source) {
		ret = tsfeed->set_tsp_out_format(tsfeed, filter->osborn_out_format);
		if (!ret)
			ret = tsfeed->set_secure_mode(tsfeed, &filter->sec_mode);
		if (!ret)
			ret = tsfeed->set_cipher_ops(tsfeed, &feed->osborn_cipher);
		if (!ret && (ts_pes == DMX_PES_VIDEO0 || ts_pes == DMX_PES_VIDEO1 ||
			     ts_pes == DMX_PES_VIDEO2 || ts_pes == DMX_PES_VIDEO3))
			ret = tsfeed->set_video_codec(tsfeed, filter->video_codec);
		if (!ret && (otype == DMX_OUT_TS_TAP || otype == DMX_OUT_TSDEMUX_TAP))
			ret = tsfeed->set_idx_params(tsfeed, &feed->osborn_index);
	}
#endif
	if (ret < 0) {
		dmxdev->demux->release_ts_feed(dmxdev->demux, tsfeed);
		return ret;
	}

	ret = tsfeed->start_filtering(tsfeed);
	if (ret < 0) {
		dmxdev->demux->release_ts_feed(dmxdev->demux, tsfeed);
		return ret;
	}

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source && otype == DMX_OUT_TS_TAP) {
		if (!dmxdev->dvr_feeds_count) {
			spin_lock_irq(&dmxdev->lock);
			dmxdev->dvr_eos = false;
			dmxdev->dvr_chunk_size = osborn_rec_chunk_size(filter->rec_chunk_size,
				dmxdev->dvr_buffer.size, filter->osborn_out_format);
			spin_unlock_irq(&dmxdev->lock);
		}
		list_add_tail(&feed->dvr_node, &dmxdev->dvr_feeds);
		if (!dmxdev->dvr_feeds_count)
			dmxdev->dvr_feed = filter;
		dmxdev->dvr_feeds_count++;
		osborn_dvr_index_feed(filter, feed->pid, true);
	}
#endif
	return 0;
}

/* The filter is still SET here, so filter_stop() would skip cleanup. */
static void dvb_dmxdev_unwind_feeds(struct dmxdev_filter *filter,
				    struct dmxdev_feed *failed)
{
	struct dmx_demux *demux = filter->dev->demux;
	struct dmxdev_feed *feed;

	/* start_feed() has already released any allocation for this PID. */
	failed->ts = NULL;
	list_for_each_entry(feed, &filter->feed.ts, next) {
		if (feed == failed)
			break;
		dvb_dmxdev_stop_ts_feed(feed);
		demux->release_ts_feed(demux, feed->ts);
		feed->ts = NULL;
	}
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int osborn_mpq_get_caps(struct dmxdev *dev, struct osborn_dmx_caps *caps);

static bool dvb_dmxdev_verify_buffer_size(size_t size, u32 max_size, u32 size_align)
{
	return size <= max_size && (!size_align || !(size % size_align));
}

static bool dvb_filter_verify_buffer_size(struct dmxdev_filter *filter)
{
	struct osborn_dmx_buffer_requirement *req;
	struct osborn_dmx_caps caps;
	size_t size = filter->buffer.size;

	if (osborn_mpq_get_caps(filter->dev, &caps))
		return true;
	if (filter->type == DMXDEV_TYPE_SEC) {
		req = &caps.section;
	} else if (filter->params.pes.output == DMX_OUT_TAP) {
		req = &caps.pes;
	} else if (filter->params.pes.output == DMX_OUT_TS_TAP ||
		   filter->params.pes.output == DMX_OUT_TSDEMUX_TAP) {
		if (filter->params.pes.output == DMX_OUT_TS_TAP)
			size = filter->dev->dvr_buffer.size;
		req = filter->osborn_out_format == OSBORN_DMX_TSP_FORMAT_188 ?
			&caps.recording_188_tsp : &caps.recording_192_tsp;
	} else {
		return true;
	}
	return dvb_dmxdev_verify_buffer_size(size, req->max_size, req->size_alignment);
}
#endif

static int dvb_dmxdev_filter_start(struct dmxdev_filter *filter)
{
	struct dmxdev *dmxdev = filter->dev;
	struct dmxdev_feed *feed;
	void *mem;
	int ret, i;

	if (filter->state < DMXDEV_STATE_SET)
		return -EINVAL;

	if (filter->state >= DMXDEV_STATE_GO)
		dvb_dmxdev_filter_stop(filter);

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (filter->osborn_idx && !osborn_record_index_supported(filter))
		return -EOPNOTSUPP;
	if (!dvb_filter_verify_buffer_size(filter))
		return -EINVAL;
#endif
	if (!filter->buffer.data) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (filter->osborn.external) {
			if (!dmxdev->osborn_source)
				return -EINVAL;
			/* TS_TAP uses the shared DVR ring, never this placeholder. */
			if (filter->type != DMXDEV_TYPE_PES ||
			    filter->params.pes.output != DMX_OUT_TS_TAP)
				return -ENOMEM;
			filter->osborn.external = false;
		}
#endif
		mem = dmx_alloc_output(filter->buffer.size);
		if (!mem)
			return -ENOMEM;
		spin_lock_irq(&filter->dev->lock);
		filter->buffer.data = mem;
		spin_unlock_irq(&filter->dev->lock);
	}

	spin_lock_irq(&dmxdev->lock);
	dvb_ringbuffer_flush(&filter->buffer);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (filter->osborn_events) {
		struct osborn_event_queue *q = filter->osborn_events;

		osborn_events_reset(q);
		osborn_record_index_reset(filter, true);
		q->rec_chunk_size = 0;
		if (dmxdev->osborn_source && filter->type == DMXDEV_TYPE_PES &&
		    filter->params.pes.output == DMX_OUT_TSDEMUX_TAP)
			q->rec_chunk_size = osborn_rec_chunk_size(filter->rec_chunk_size,
				filter->buffer.size, filter->osborn_out_format);
		WRITE_ONCE(q->eos_state, false);
	}
#endif
	spin_unlock_irq(&dmxdev->lock);

	switch (filter->type) {
	case DMXDEV_TYPE_SEC:
	{
		struct dmx_sct_filter_params *para = &filter->params.sec;
		struct dmx_section_filter **secfilter = &filter->filter.sec;
		struct dmx_section_feed **secfeed = &filter->feed.sec;

		*secfilter = NULL;
		*secfeed = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source && filter->feed.section.cipher_ops.operations_count)
			return -EOPNOTSUPP;
#endif


		/* find active filter/feed with same PID */
		for (i = 0; i < dmxdev->filternum; i++) {
			if (dmxdev->filter[i].state >= DMXDEV_STATE_GO &&
			    dmxdev->filter[i].type == DMXDEV_TYPE_SEC &&
			    dmxdev->filter[i].params.sec.pid == para->pid) {
				*secfeed = dmxdev->filter[i].feed.sec;
				break;
			}
		}

		/* if no feed found, try to allocate new one */
		if (!*secfeed) {
			ret = dmxdev->demux->allocate_section_feed(dmxdev->demux,
								   secfeed,
								   dvb_dmxdev_section_callback);
			if (ret < 0 || !*secfeed) {
				pr_err("DVB (%s): could not alloc feed\n",
				       __func__);
				*secfeed = NULL;
				return ret < 0 ? ret : -ENOMEM;
			}

#ifdef CONFIG_DVB_OSBORN_COMPAT
			if (filter->osborn_events) {
				if (dmxdev->osborn_source) {
					ret = (*secfeed)->data_ready_cb(*secfeed,
							dvb_dmxdev_section_event_cb);
					if (ret) {
						dvb_dmxdev_feed_restart(filter);
						*secfeed = NULL;
						return ret;
					}
				}
				(*secfeed)->osborn_crc_error = osborn_section_crc_error;
				(*secfeed)->osborn_status = osborn_status_change;
			}
#endif
			ret = (*secfeed)->set(*secfeed, para->pid,
					      (para->flags & DMX_CHECK_CRC) ? 1 : 0);
#ifdef CONFIG_DVB_OSBORN_COMPAT
			if (!ret && dmxdev->osborn_source)
				ret = (*secfeed)->set_secure_mode(*secfeed, &filter->sec_mode);
			if (!ret && dmxdev->osborn_source)
				ret = (*secfeed)->set_cipher_ops(*secfeed,
							 &filter->feed.section.cipher_ops);
#endif
			if (ret < 0) {
				pr_err("DVB (%s): could not set feed\n",
				       __func__);
				dvb_dmxdev_feed_restart(filter);
				*secfeed = NULL;
				return ret;
			}
		} else {
			dvb_dmxdev_feed_stop(filter);
		}

		ret = (*secfeed)->allocate_filter(*secfeed, secfilter);
		if (ret < 0) {
			dvb_dmxdev_feed_restart(filter);
			*secfeed = NULL;
			dprintk("could not get filter\n");
			return ret;
		}

		(*secfilter)->priv = filter;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdev->osborn_source) {
			(*secfilter)->buffer.ringbuff = &filter->buffer;
			(*secfilter)->buffer.priv_handle = filter->osborn.buf;
		}
#endif

		memcpy(&((*secfilter)->filter_value[3]),
		       &(para->filter.filter[1]), DMX_FILTER_SIZE - 1);
		memcpy(&(*secfilter)->filter_mask[3],
		       &para->filter.mask[1], DMX_FILTER_SIZE - 1);
		memcpy(&(*secfilter)->filter_mode[3],
		       &para->filter.mode[1], DMX_FILTER_SIZE - 1);

		(*secfilter)->filter_value[0] = para->filter.filter[0];
		(*secfilter)->filter_mask[0] = para->filter.mask[0];
		(*secfilter)->filter_mode[0] = para->filter.mode[0];
		(*secfilter)->filter_mask[1] = 0;
		(*secfilter)->filter_mask[2] = 0;

		filter->todo = 0;

		ret = filter->feed.sec->start_filtering(filter->feed.sec);
		if (ret < 0) {
			if (osborn_dmx_compat()) {
				(*secfeed)->release_filter(*secfeed, *secfilter);
				*secfilter = NULL;
				dvb_dmxdev_feed_restart(filter);
				*secfeed = NULL;
			}
			return ret;
		}

#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (filter->osborn_events) {
			spin_lock_irq(&dmxdev->lock);
			filter->osborn_events->received = false;
			smp_store_release(&filter->state, DMXDEV_STATE_GO);
			dvb_dmxdev_filter_timer(filter);
			spin_unlock_irq(&dmxdev->lock);
			return 0;
		}
#endif
		dvb_dmxdev_filter_timer(filter);
		break;
	}
	case DMXDEV_TYPE_PES:
		list_for_each_entry(feed, &filter->feed.ts, next) {
			ret = dvb_dmxdev_start_feed(dmxdev, filter, feed);
			if (ret < 0) {
				if (of_machine_is_compatible("smartisan,osborn"))
					dvb_dmxdev_unwind_feeds(filter, feed);
				else
					dvb_dmxdev_filter_stop(filter);
				return ret;
			}
		}
		break;
	default:
		return -EINVAL;
	}

	dvb_dmxdev_filter_state_set(filter, DMXDEV_STATE_GO);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	osborn_start_insertions(filter);
#endif
	return 0;
}

static int dvb_demux_open(struct inode *inode, struct file *file)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	int i;
	struct dmxdev_filter *dmxdevfilter;

	if (!dmxdev->filter)
		return -EINVAL;

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	if (dmxdev->exit) {
		mutex_unlock(&dmxdev->mutex);
		return -ENODEV;
	}

	for (i = 0; i < dmxdev->filternum; i++)
		if (dmxdev->filter[i].state == DMXDEV_STATE_FREE)
			break;

	if (i == dmxdev->filternum) {
		mutex_unlock(&dmxdev->mutex);
		return -EMFILE;
	}

	dmxdevfilter = &dmxdev->filter[i];
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dmxdevfilter->osborn_events = NULL;
	dmxdevfilter->osborn_idx = NULL;
	if (osborn_dmx_compat()) {
		struct osborn_event_queue *q = kzalloc(sizeof(*q), GFP_KERNEL);

		if (!q) {
			mutex_unlock(&dmxdev->mutex);
			return -ENOMEM;
		}
		q->mask.disable_mask = OSBORN_DMX_EVENT_NEW_ES_DATA;
		q->mask.wakeup_threshold = 1;
		dmxdevfilter->osborn_events = q;
	}
#endif
	mutex_init(&dmxdevfilter->mutex);
	file->private_data = dmxdevfilter;

#ifdef CONFIG_DVB_MMAP
	dmxdev->may_do_mmap = 1;
#else
	dmxdev->may_do_mmap = 0;
#endif

	dvb_ringbuffer_init(&dmxdevfilter->buffer, NULL, 8192);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dmxdevfilter->osborn = (struct osborn_dmx_output){};
	INIT_LIST_HEAD(&dmxdevfilter->osborn_insertions);
	dmxdevfilter->osborn_out_format = OSBORN_DMX_TSP_FORMAT_188;
	dmxdevfilter->sec_mode = (struct osborn_dmx_secure_mode){};
	dmxdevfilter->decoder_buffers = (struct osborn_dmx_decoder_buffers) {
		.buffers_size = DMX_DEFAULT_DECODER_BUFFER_SIZE,
	};
#endif
	dvb_vb2_init(&dmxdevfilter->vb2_ctx, "demux_filter",
		     file->f_flags & O_NONBLOCK);
	dmxdevfilter->type = DMXDEV_TYPE_NONE;
	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_ALLOCATED);
	timer_setup(&dmxdevfilter->timer, dvb_dmxdev_filter_timeout, 0);

	dvbdev->users++;

	mutex_unlock(&dmxdev->mutex);
	return 0;
}

static int dvb_dmxdev_filter_free(struct dmxdev *dmxdev,
				  struct dmxdev_filter *dmxdevfilter)
{
	mutex_lock(&dmxdev->mutex);
	mutex_lock(&dmxdevfilter->mutex);
	if (dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx))
		dvb_vb2_stream_off(&dmxdevfilter->vb2_ctx);
	dvb_vb2_release(&dmxdevfilter->vb2_ctx);


	dvb_dmxdev_filter_stop(dmxdevfilter);
	dvb_dmxdev_filter_reset(dmxdevfilter);

#ifdef CONFIG_DVB_OSBORN_COMPAT
	timer_delete_sync(&dmxdevfilter->timer);
	kfree(dmxdevfilter->osborn_events);
	dmxdevfilter->osborn_events = NULL;
	if (dmxdevfilter->osborn.external)
		osborn_replace_output(dmxdev, &dmxdevfilter->buffer,
				      &dmxdevfilter->osborn,
				      (struct osborn_dmx_output){}, NULL, 8192);
#endif
	if (dmxdevfilter->buffer.data) {
		void *mem = dmxdevfilter->buffer.data;

		spin_lock_irq(&dmxdev->lock);
		dmxdevfilter->buffer.data = NULL;
		spin_unlock_irq(&dmxdev->lock);
		vfree(mem);
	}

	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_FREE);
	wake_up(&dmxdevfilter->buffer.queue);
	mutex_unlock(&dmxdevfilter->mutex);
	mutex_unlock(&dmxdev->mutex);
	return 0;
}

static inline void invert_mode(struct dmx_filter *filter)
{
	int i;

	for (i = 0; i < DMX_FILTER_SIZE; i++)
		filter->mode[i] ^= 0xff;
}

static int dvb_dmxdev_add_pid(struct dmxdev *dmxdev,
			      struct dmxdev_filter *filter, u16 pid)
{
	struct dmxdev_feed *feed;
	int ret = 0;

	if ((filter->type != DMXDEV_TYPE_PES) ||
	    (filter->state < DMXDEV_STATE_SET))
		return -EINVAL;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (filter->osborn_idx) {
		if (filter->state >= DMXDEV_STATE_GO)
			return -EBUSY;
		if (pid >= 0x2000)
			return -EOPNOTSUPP;
	}
#endif
	/* only TS packet filters may have multiple PIDs */
	if ((filter->params.pes.output != DMX_OUT_TSDEMUX_TAP) &&
	    (!list_empty(&filter->feed.ts)))
		return -EINVAL;

	if (osborn_dmx_compat()) {
		list_for_each_entry(feed, &filter->feed.ts, next)
			if (feed->pid == pid)
				return -EEXIST;
	}

	feed = kzalloc(sizeof(struct dmxdev_feed), GFP_KERNEL);
	if (feed == NULL)
		return -ENOMEM;

	feed->pid = pid;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	/* kzalloc leaves cipher operations and indexing disabled for this PID. */
	feed->osborn_cipher.pid = pid;
	feed->osborn_index.pid = pid;
	INIT_LIST_HEAD(&feed->dvr_node);
#endif
	if (filter->state >= DMXDEV_STATE_GO) {
		if (!of_machine_is_compatible("smartisan,osborn")) {
			list_add(&feed->next, &filter->feed.ts);
			return dvb_dmxdev_start_feed(dmxdev, filter, feed);
		}
		ret = dvb_dmxdev_start_feed(dmxdev, filter, feed);
	}

	if (ret)
		kfree(feed);
	else
		list_add(&feed->next, &filter->feed.ts);
	return ret;
}

static int dvb_dmxdev_remove_pid(struct dmxdev *dmxdev,
				  struct dmxdev_filter *filter, u16 pid)
{
	struct dmxdev_feed *feed, *tmp;
	bool osborn = of_machine_is_compatible("smartisan,osborn");

	if ((filter->type != DMXDEV_TYPE_PES) ||
	    (filter->state < DMXDEV_STATE_SET))
		return -EINVAL;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (filter->osborn_idx && filter->state >= DMXDEV_STATE_GO)
		return -EBUSY;
#endif
	if (osborn && (list_empty(&filter->feed.ts) ||
		       list_is_singular(&filter->feed.ts)))
		return -EINVAL;

	list_for_each_entry_safe(feed, tmp, &filter->feed.ts, next) {
		if (feed->pid != pid || (!osborn && !feed->ts))
			continue;
		if (feed->ts) {
			dvb_dmxdev_stop_ts_feed(feed);
			filter->dev->demux->release_ts_feed(filter->dev->demux,
							    feed->ts);
		}
#ifdef CONFIG_DVB_OSBORN_COMPAT
		osborn_record_index_remove_pid(filter, pid);
#endif
		list_del(&feed->next);
		kfree(feed);
	}

	return 0;
}

static int dvb_dmxdev_filter_set(struct dmxdev *dmxdev,
				 struct dmxdev_filter *dmxdevfilter,
				 struct dmx_sct_filter_params *params)
{
	if (osborn_dmx_compat())
		pr_debug("%s: PID=0x%04x, flags=%02x, timeout=%d\n",
			 __func__, params->pid, params->flags, params->timeout);
	else
		dprintk("%s: PID=0x%04x, flags=%02x, timeout=%d\n",
			__func__, params->pid, params->flags, params->timeout);

	dvb_dmxdev_filter_stop(dmxdevfilter);
	if (osborn_dmx_compat())
		dvb_dmxdev_filter_reset(dmxdevfilter);

	dmxdevfilter->type = DMXDEV_TYPE_SEC;
	memcpy(&dmxdevfilter->params.sec,
	       params, sizeof(struct dmx_sct_filter_params));
	invert_mode(&dmxdevfilter->params.sec.filter);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dmxdevfilter->feed.sec = NULL;
	dmxdevfilter->feed.section.cipher_ops = (struct osborn_dmx_cipher_operations) {
		.pid = params->pid,
	};
#endif
	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_SET);

	if (params->flags & DMX_IMMEDIATE_START)
		return dvb_dmxdev_filter_start(dmxdevfilter);

	return 0;
}

static int dvb_dmxdev_pes_filter_set(struct dmxdev *dmxdev,
				     struct dmxdev_filter *dmxdevfilter,
				     struct dmx_pes_filter_params *params, u32 video_codec,
				     u32 rec_chunk_size)
{
	int ret;

	dvb_dmxdev_filter_stop(dmxdevfilter);
	dvb_dmxdev_filter_reset(dmxdevfilter);

	if ((unsigned int)params->pes_type > DMX_PES_OTHER)
		return -EINVAL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dmxdevfilter->video_codec = video_codec;
	dmxdevfilter->rec_chunk_size = rec_chunk_size;
	if (dmxdev->osborn_source && params->output == DMX_OUT_DECODER)
		return -EOPNOTSUPP;
#endif

	dmxdevfilter->type = DMXDEV_TYPE_PES;
	memcpy(&dmxdevfilter->params, params,
	       sizeof(struct dmx_pes_filter_params));
	INIT_LIST_HEAD(&dmxdevfilter->feed.ts);

	dvb_dmxdev_filter_state_set(dmxdevfilter, DMXDEV_STATE_SET);

	ret = dvb_dmxdev_add_pid(dmxdev, dmxdevfilter,
				 dmxdevfilter->params.pes.pid);
	if (ret < 0)
		return ret;

	if (params->flags & DMX_IMMEDIATE_START)
		return dvb_dmxdev_filter_start(dmxdevfilter);

	return 0;
}

static ssize_t dvb_dmxdev_read_sec(struct dmxdev_filter *dfil,
				   struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	int result, hcount;
	int done = 0;

	if (dfil->todo <= 0) {
		hcount = 3 + dfil->todo;
		if (hcount > count)
			hcount = count;
		result = dvb_dmxdev_buffer_read(&dfil->buffer,
						file->f_flags & O_NONBLOCK,
						buf, hcount, ppos);
		if (result < 0) {
			dfil->todo = 0;
			return result;
		}
		if (copy_from_user(dfil->secheader - dfil->todo, buf, result))
			return -EFAULT;
		buf += result;
		done = result;
		count -= result;
		dfil->todo -= result;
		if (dfil->todo > -3)
			return done;
		dfil->todo = ((dfil->secheader[1] << 8) | dfil->secheader[2]) & 0xfff;
		if (!count)
			return done;
	}
	if (count > dfil->todo)
		count = dfil->todo;
	result = dvb_dmxdev_buffer_read(&dfil->buffer,
					file->f_flags & O_NONBLOCK,
					buf, count, ppos);
	if (result < 0)
		return result;
	dfil->todo -= result;
	return (result + done);
}

/*
 * Wait before parsing the section header, so a second reader cannot
 * change filter->todo halfway through a read. Recheck the ring after
 * taking the mutex again: DMX_STOP can now reset it while we sleep.
 */
static ssize_t osborn_filter_read(struct dmxdev_filter *filter,
				  struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct dvb_ringbuffer *ring = &filter->buffer;
	ssize_t done = 0, ret = 0;
	bool nonblock = file->f_flags & O_NONBLOCK;
	size_t len;

	while (done < count && ring->data) {
		enum dmxdev_state state = smp_load_acquire(&filter->state);

		if (READ_ONCE(ring->error)) {
			/* Report a short read first, then the pending error. */
			if (done)
				break;
			ret = xchg(&ring->error, 0);
			break;
		}

		if (dvb_ringbuffer_empty(ring)) {
			if (osborn_filter_eos(filter))
				break;
			if (nonblock) {
				ret = -EWOULDBLOCK;
				break;
			}
			if (state == DMXDEV_STATE_DONE)
				break;
			if (state != DMXDEV_STATE_GO) {
				ret = -ENODEV;
				break;
			}

			mutex_unlock(&filter->mutex);
			ret = wait_event_interruptible(ring->queue,
				!dvb_ringbuffer_empty(ring) || READ_ONCE(ring->error) ||
				osborn_filter_eos(filter) ||
				READ_ONCE(filter->state) != DMXDEV_STATE_GO);
			mutex_lock(&filter->mutex);
			if (ret < 0)
				break;
			continue;
		}

		/* Never sleep in buffer_read while holding the filter mutex. */
		len = min_t(size_t, count - done, dvb_ringbuffer_avail(ring));
		if (filter->type == DMXDEV_TYPE_SEC) {
			if (done)
				break;
#ifdef CONFIG_DVB_OSBORN_COMPAT
			if (filter->osborn_events) {
				size_t pos = ring->pread, consumed;

				ret = dvb_dmxdev_read_sec(filter, file, buf, len, ppos);
				/* A failed copy_from_user of the header can still advance pread. */
				consumed = (ring->size + ring->pread - pos) % ring->size;
				spin_lock_irq(&filter->dev->lock);
				osborn_events_consume(filter->osborn_events, consumed, ring->size);
				spin_unlock_irq(&filter->dev->lock);
				return ret;
			}
#endif
			return dvb_dmxdev_read_sec(filter, file, buf, len, ppos);
		}

#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (filter->osborn_events && filter->osborn_events->rec_chunk_size)
			ret = __dvb_dmxdev_buffer_read(ring, true, buf + done, len, true);
		else
#endif
			ret = dvb_dmxdev_buffer_read(ring, true, buf + done, len, ppos);
		if (ret <= 0)
			break;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (filter->osborn_events && filter->osborn_events->rec_chunk_size) {
			spin_lock_irq(&filter->dev->lock);
			osborn_events_consume(filter->osborn_events, ret, ring->size);
			spin_unlock_irq(&filter->dev->lock);
		}
#endif
		done += ret;
	}

	return done ? done : ret;
}

static ssize_t
dvb_demux_read(struct file *file, char __user *buf, size_t count,
	       loff_t *ppos)
{
	struct dmxdev_filter *dmxdevfilter = file->private_data;
	ssize_t ret;

	if (mutex_lock_interruptible(&dmxdevfilter->mutex))
		return -ERESTARTSYS;

	if (osborn_dmx_compat())
		ret = osborn_filter_read(dmxdevfilter, file, buf, count, ppos);
	else if (dmxdevfilter->type == DMXDEV_TYPE_SEC)
		ret = dvb_dmxdev_read_sec(dmxdevfilter, file, buf, count, ppos);
	else
		ret = dvb_dmxdev_buffer_read(&dmxdevfilter->buffer,
					     file->f_flags & O_NONBLOCK,
					     buf, count, ppos);

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (ret > 0) {
		dvb_dmxdev_notify_data_read(dmxdevfilter, ret);
		if (dmxdevfilter->dev->playback_mode == OSBORN_DMX_PB_MODE_PULL)
			wake_up_all(&dmxdevfilter->buffer.queue);
	}
	if (dmxdevfilter->osborn_events && ret == -EOVERFLOW &&
	    dvb_dmxdev_auto_flush_buffer(dmxdevfilter->dev)) {
		spin_lock_irq(&dmxdevfilter->dev->lock);
		dvb_ringbuffer_flush(&dmxdevfilter->buffer);
		osborn_events_reset(dmxdevfilter->osborn_events);
		osborn_record_index_reset(dmxdevfilter, false);
		dmxdevfilter->todo = 0;
		spin_unlock_irq(&dmxdevfilter->dev->lock);
	}
#endif
	mutex_unlock(&dmxdevfilter->mutex);
	return ret;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int osborn_mpq_set_source(struct dmxdev *dev, u32 source)
{
	struct dmx_demux *dmx = dev->demux;
	struct dmx_frontend *memory;

	/* A software channel can only select its own corresponding DVR. */
	if (!dev->osborn_source || source != dev->osborn_source)
		return -EINVAL;
	memory = get_fe(dmx, DMX_MEMORY_FE);
	if (!memory)
		return -ENODEV;
	if (dmx->frontend == memory)
		return 0;
	if (dmx->frontend)
		return -EBUSY;

	return dmx->connect_frontend(dmx, memory);
}

/* MPQ reports zero cipher operations. A clear command is valid for a
 * configured PID, but a nonempty request must never reach the clear path.
 */
static int osborn_mpq_clear_cipher(struct dmxdev_filter *filter,
				   struct osborn_dmx_cipher_operations *ops)
{
	struct dmxdev_feed *feed;
	int ret;

	if (!filter->dev->osborn_source || ops->operations_count)
		return -EINVAL;
	if (filter->state < DMXDEV_STATE_SET || filter->state > DMXDEV_STATE_GO)
		return -EPERM;
	if (filter->type == DMXDEV_TYPE_SEC && filter->params.sec.pid == ops->pid) {
		struct dmx_section_feed *sec = filter->feed.sec;

		if (filter->state == DMXDEV_STATE_GO && sec && sec->set_cipher_ops) {
			ret = sec->set_cipher_ops(sec, ops);
			if (ret)
				return ret;
		}
		filter->feed.section.cipher_ops = *ops;
		return 0;
	}
	if (filter->type == DMXDEV_TYPE_PES) {
		list_for_each_entry(feed, &filter->feed.ts, next) {
			if (feed->pid == ops->pid) {
				if (filter->state == DMXDEV_STATE_GO && feed->ts &&
				    feed->ts->set_cipher_ops) {
					ret = feed->ts->set_cipher_ops(feed->ts, ops);
					if (ret)
						return ret;
				}
				feed->osborn_cipher = *ops;
				return 0;
			}
		}
	}
	return -EINVAL;
}

static int osborn_mpq_get_caps(struct dmxdev *dev, struct osborn_dmx_caps *caps)
{
	struct osborn_dmx_buffer_requirement output = {
		.max_size = U32_MAX,
		.max_buffer_num = 1,
		.flags = OSBORN_DMX_BUFFER_EXTERNAL_SUPPORT |
			 OSBORN_DMX_BUFFER_INTERNAL_SUPPORT | OSBORN_DMX_BUFFER_CACHED,
	};

	if (!dev->osborn_source)
		return -EINVAL;
	/* Indexing is limited to ordinary 188-byte TSDEMUX recording. */
	memset(caps, 0, sizeof(*caps));
	caps->caps = OSBORN_DMX_CAP_TS_INSERTION | OSBORN_DMX_CAP_AUTO_BUFFER_FLUSH |
		     OSBORN_DMX_CAP_VIDEO_INDEXING;
	caps->recording_max_video_pids_indexed = OSBORN_INDEX_PIDS;
	caps->num_demux_devices = OSBORN_MPQ_DEMUX_COUNT;
	caps->num_memory_inputs = OSBORN_MPQ_DEMUX_COUNT;
	caps->num_pid_filters = dev->filternum;
	caps->num_section_filters = dev->filternum;
	caps->num_section_filters_per_pid = dev->filternum;
	caps->section_filter_length = DMX_FILTER_SIZE;
	caps->section = output;
	caps->pes = output;
	caps->recording_188_tsp = output;
	caps->recording_192_tsp = output;
	/* Playback uses write(2), without a userspace input ring. */
	return 0;
}
#endif

static int dvb_demux_do_ioctl(struct file *file,
			      unsigned int cmd, void *parg)
{
	struct dmxdev_filter *dmxdevfilter = file->private_data;
	struct dmxdev *dmxdev = dmxdevfilter->dev;
	unsigned long arg = (unsigned long)parg;
	int ret = 0;

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	switch (cmd) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
	case OSBORN_DMX_SET_SECURE_MODE:
	case OSBORN_DMX_SET_CIPHER:
	case OSBORN_DMX_SET_INDEXING_PARAMS:
	case OSBORN_DMX_SET_TS_INSERTION:
	case OSBORN_DMX_ABORT_TS_INSERTION:
	case OSBORN_DMX_GET_EVENT:
	case OSBORN_DMX_SET_EVENTS_MASK:
	case OSBORN_DMX_GET_EVENTS_MASK:
	case OSBORN_DMX_GET_CAPS:
	case OSBORN_DMX_SET_SOURCE:
	case OSBORN_DMX_SET_TS_PACKET_FORMAT:
	case OSBORN_DMX_SET_TS_OUT_FORMAT:
	case OSBORN_DMX_SET_PLAYBACK_MODE:
	case OSBORN_DMX_GET_SCRAMBLING_BITS:
	case OSBORN_DMX_SET_PES_FILTER:
	case OSBORN_DMX_GET_BUFFER_STATUS:
	case OSBORN_DMX_RELEASE_DATA:
	case OSBORN_DMX_FLUSH_BUFFER:
	case OSBORN_DMX_SET_BUFFER_MODE:
	case OSBORN_DMX_SET_BUFFER:
		if (!osborn_dmx_compat()) {
			ret = -ENOTTY;
			break;
		}
		if (!mutex_trylock(&dmxdevfilter->mutex)) {
			ret = -EBUSY;
			break;
		}
		if (cmd == OSBORN_DMX_SET_SECURE_MODE) {
			struct osborn_dmx_secure_mode *mode = parg;

			if (!dmxdev->osborn_source)
				ret = -ENOTTY;
			else if (dmxdevfilter->state == DMXDEV_STATE_GO)
				ret = -EBUSY;
			else if (mode->is_secured)
				ret = -EOPNOTSUPP;
			else
				dmxdevfilter->sec_mode = *mode;
		} else if (cmd == OSBORN_DMX_SET_CIPHER) {
			ret = osborn_mpq_clear_cipher(dmxdevfilter, parg);
		} else if (cmd == OSBORN_DMX_SET_INDEXING_PARAMS) {
			if (dmxdevfilter->type == DMXDEV_TYPE_PES &&
			    dmxdevfilter->params.pes.output == DMX_OUT_TS_TAP)
				ret = osborn_dvr_index_configure(dmxdevfilter, parg);
			else
				ret = osborn_record_index_configure(dmxdevfilter, parg);
		} else if (cmd == OSBORN_DMX_SET_TS_INSERTION) {
			if (dmxdevfilter->osborn_idx)
				ret = -EOPNOTSUPP;
			else if (osborn_filter_eos(dmxdevfilter))
				ret = -EPIPE;
			else
				ret = osborn_set_insertion(dmxdevfilter, parg);
		} else if (cmd == OSBORN_DMX_ABORT_TS_INSERTION) {
			ret = osborn_abort_insertion(dmxdevfilter, parg);
		} else if (cmd == OSBORN_DMX_GET_CAPS) {
			ret = osborn_mpq_get_caps(dmxdev, parg);
		} else if (cmd == OSBORN_DMX_SET_SOURCE) {
			if (dmxdevfilter->state == DMXDEV_STATE_GO)
				ret = -EBUSY;
			else
				ret = osborn_mpq_set_source(dmxdev, *(u32 *)parg);
		} else if (cmd == OSBORN_DMX_SET_TS_PACKET_FORMAT) {
			if (!dmxdev->demux->set_tsp_format)
				ret = -EINVAL;
			else if (dmxdevfilter->state >= DMXDEV_STATE_GO)
				ret = -EBUSY;
			else
				ret = dmxdev->demux->set_tsp_format(dmxdev->demux,
								    *(u32 *)parg);
		} else if (cmd == OSBORN_DMX_SET_TS_OUT_FORMAT) {
			u32 format = *(u32 *)parg;

			if (dmxdevfilter->state >= DMXDEV_STATE_GO)
				ret = -EBUSY;
			else if (format > OSBORN_DMX_TSP_FORMAT_192_HEAD)
				ret = -EINVAL;
			else if ((dmxdevfilter->osborn_idx &&
				  format != dmxdevfilter->osborn_out_format) ||
				 !osborn_dvr_index_format_allowed(dmxdevfilter, format))
				ret = -EOPNOTSUPP;
			else if (!dmxdev->demux->set_tsp_format)
				ret = -EOPNOTSUPP;
			else
				dmxdevfilter->osborn_out_format = format;
		} else if (cmd == OSBORN_DMX_SET_PLAYBACK_MODE) {
			u32 mode = *(u32 *)parg;

			/* The software demux is push-only, with no MPQ flow control. */
			if (mode > OSBORN_DMX_PB_MODE_PULL)
				ret = -EINVAL;
			else if (mode == OSBORN_DMX_PB_MODE_PULL)
				ret = -EPERM;
			else if (dmxdevfilter->state == DMXDEV_STATE_GO)
				ret = -EBUSY;
			else if (dmxdev->osborn_source) {
				ret = dmxdev->demux->set_playback_mode(dmxdev->demux, mode,
								       NULL, NULL);
				if (!ret)
					dmxdev->playback_mode = mode;
			}
		} else if (cmd == OSBORN_DMX_GET_SCRAMBLING_BITS) {
			ret = osborn_scrambling_bits(dmxdevfilter, parg);
		} else if (cmd == OSBORN_DMX_SET_PES_FILTER) {
			struct osborn_dmx_pes_filter_params *p = parg;

			/* Codec metadata does not imply decoder or indexing support. */
			if ((unsigned int)p->pes.output > DMX_OUT_TSDEMUX_TAP ||
			    (unsigned int)p->pes.input > DMX_IN_DVR ||
			    p->video_codec > OSBORN_DMX_VIDEO_CODEC_VC1)
				ret = -EINVAL;
			else if (p->pes.output == DMX_OUT_DECODER ||
				 (p->rec_chunk_size && (!dmxdev->osborn_source ||
						       (p->pes.output != DMX_OUT_TS_TAP &&
						p->pes.output != DMX_OUT_TSDEMUX_TAP))) ||
				 (p->video_codec && !dmxdev->osborn_source))
				ret = -EOPNOTSUPP;
			else
				ret = dvb_dmxdev_pes_filter_set(dmxdev, dmxdevfilter,
								&p->pes, p->video_codec,
								p->rec_chunk_size);
		} else if (cmd == OSBORN_DMX_GET_EVENT || cmd == OSBORN_DMX_SET_EVENTS_MASK ||
			   cmd == OSBORN_DMX_GET_EVENTS_MASK) {
			spin_lock_irq(&dmxdev->lock);
			ret = osborn_event_ioctl(dmxdevfilter, cmd, parg);
			spin_unlock_irq(&dmxdev->lock);
		} else {
			ret = osborn_ring_ioctl(dmxdev, dmxdevfilter, cmd, parg);
		}
		mutex_unlock(&dmxdevfilter->mutex);
		break;
#endif
	case DMX_START:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		if (dmxdevfilter->state < DMXDEV_STATE_SET)
			ret = -EINVAL;
		else
			ret = dvb_dmxdev_filter_start(dmxdevfilter);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_STOP:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_dmxdev_filter_stop(dmxdevfilter);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_SET_FILTER:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_dmxdev_filter_set(dmxdev, dmxdevfilter, parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_SET_PES_FILTER:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_dmxdev_pes_filter_set(dmxdev, dmxdevfilter, parg, 0, 0);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_SET_BUFFER_SIZE:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_dmxdev_set_buffer_size(dmxdevfilter, arg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_GET_PES_PIDS:
		if (!dmxdev->demux->get_pes_pids) {
			ret = -EINVAL;
			break;
		}
		dmxdev->demux->get_pes_pids(dmxdev->demux, parg);
		break;

	case DMX_GET_STC:
		if (!dmxdev->demux->get_stc) {
			ret = -EINVAL;
			break;
		}
		ret = dmxdev->demux->get_stc(dmxdev->demux,
					     ((struct dmx_stc *)parg)->num,
					     &((struct dmx_stc *)parg)->stc,
					     &((struct dmx_stc *)parg)->base);
		break;

	case DMX_ADD_PID:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			ret = -ERESTARTSYS;
			break;
		}
		ret = dvb_dmxdev_add_pid(dmxdev, dmxdevfilter, *(u16 *)parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_REMOVE_PID:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			ret = -ERESTARTSYS;
			break;
		}
		ret = dvb_dmxdev_remove_pid(dmxdev, dmxdevfilter, *(u16 *)parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

#ifdef CONFIG_DVB_MMAP
	case DMX_REQBUFS:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdevfilter->osborn_idx) {
			mutex_unlock(&dmxdevfilter->mutex);
			ret = -EOPNOTSUPP;
			break;
		}
#endif
		ret = dvb_vb2_reqbufs(&dmxdevfilter->vb2_ctx, parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_QUERYBUF:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_vb2_querybuf(&dmxdevfilter->vb2_ctx, parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_EXPBUF:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_vb2_expbuf(&dmxdevfilter->vb2_ctx, parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_QBUF:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (dmxdevfilter->osborn_idx) {
			mutex_unlock(&dmxdevfilter->mutex);
			ret = -EOPNOTSUPP;
			break;
		}
#endif
		ret = dvb_vb2_qbuf(&dmxdevfilter->vb2_ctx, parg);
		if (ret == 0 && !dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx))
			ret = dvb_vb2_stream_on(&dmxdevfilter->vb2_ctx);
		mutex_unlock(&dmxdevfilter->mutex);
		break;

	case DMX_DQBUF:
		if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
			mutex_unlock(&dmxdev->mutex);
			return -ERESTARTSYS;
		}
		ret = dvb_vb2_dqbuf(&dmxdevfilter->vb2_ctx, parg);
		mutex_unlock(&dmxdevfilter->mutex);
		break;
#endif
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&dmxdev->mutex);
	return ret;
}

static long dvb_demux_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	return dvb_usercopy(file, cmd, arg, dvb_demux_do_ioctl);
}

#if defined(CONFIG_DVB_OSBORN_COMPAT) && defined(CONFIG_COMPAT)
struct osborn_ts_insertion32 {
	u32 identifier, repetition_time;
	compat_uptr_t ts_packets;
	compat_size_t size;
};

#define OSBORN_DMX_SET_TS_INSERTION32 _IOW('o', 70, struct osborn_ts_insertion32)

static long osborn_demux_compat_ioctl(struct file *file, unsigned int cmd,
				       unsigned long arg)
{
	struct osborn_ts_insertion32 in;
	struct osborn_dmx_set_ts_insertion out = {};

	if (cmd == OSBORN_DMX_SET_TS_INSERTION && osborn_dmx_compat())
		return -ENOIOCTLCMD;
	if (cmd != OSBORN_DMX_SET_TS_INSERTION32 || !osborn_dmx_compat())
		return dvb_demux_ioctl(file, cmd, arg);
	if (copy_from_user(&in, compat_ptr(arg), sizeof(in)))
		return -EFAULT;
	out.identifier = in.identifier;
	out.repetition_time = in.repetition_time;
	out.ts_packets = compat_ptr(in.ts_packets);
	out.size = in.size;
	return dvb_demux_do_ioctl(file, OSBORN_DMX_SET_TS_INSERTION, &out);
}
#endif

static __poll_t dvb_demux_poll(struct file *file, poll_table *wait)
{
	struct dmxdev_filter *dmxdevfilter = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dmxdevfilter->buffer.queue, wait);

	if ((!dmxdevfilter) || dmxdevfilter->dev->exit)
		return EPOLLERR;
	if (dvb_vb2_is_streaming(&dmxdevfilter->vb2_ctx))
		return dvb_vb2_poll(&dmxdevfilter->vb2_ctx, file, wait);

	if (dmxdevfilter->state != DMXDEV_STATE_GO &&
	    dmxdevfilter->state != DMXDEV_STATE_DONE &&
	    dmxdevfilter->state != DMXDEV_STATE_TIMEDOUT)
		return 0;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdevfilter->osborn_events) {
		spin_lock_irq(&dmxdevfilter->dev->lock);
		if (dmxdevfilter->buffer.error)
			mask |= EPOLLIN | EPOLLRDNORM | EPOLLERR;
		if (dmxdevfilter->osborn_events->eos_state ||
		    !dvb_ringbuffer_empty(&dmxdevfilter->buffer))
			mask |= EPOLLIN | EPOLLRDNORM;
		if (dmxdevfilter->buffer.error == -EOVERFLOW ||
		    osborn_events_ready(dmxdevfilter))
			mask |= EPOLLPRI;
		spin_unlock_irq(&dmxdevfilter->dev->lock);
		return mask;
	}
#endif
	if (dmxdevfilter->buffer.error)
		mask |= (EPOLLIN | EPOLLRDNORM | EPOLLPRI | EPOLLERR);

	if (!dvb_ringbuffer_empty(&dmxdevfilter->buffer))
		mask |= (EPOLLIN | EPOLLRDNORM | EPOLLPRI);

	return mask;
}

#ifdef CONFIG_DVB_MMAP
static int dvb_demux_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct dmxdev_filter *dmxdevfilter = file->private_data;
	struct dmxdev *dmxdev = dmxdevfilter->dev;
	int ret;

	if (!dmxdev->may_do_mmap)
		return -ENOTTY;

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	if (mutex_lock_interruptible(&dmxdevfilter->mutex)) {
		mutex_unlock(&dmxdev->mutex);
		return -ERESTARTSYS;
	}
	ret = dvb_vb2_mmap(&dmxdevfilter->vb2_ctx, vma);

	mutex_unlock(&dmxdevfilter->mutex);
	mutex_unlock(&dmxdev->mutex);

	return ret;
}
#endif

static int dvb_demux_release(struct inode *inode, struct file *file)
{
	struct dmxdev_filter *dmxdevfilter = file->private_data;
	struct dmxdev *dmxdev = dmxdevfilter->dev;
	int ret;

	ret = dvb_dmxdev_filter_free(dmxdev, dmxdevfilter);

	mutex_lock(&dmxdev->mutex);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source)
		dvb_device_put(dmxdev->dvbdev);
#endif
	dmxdev->dvbdev->users--;
	if (dmxdev->dvbdev->users == 1 && dmxdev->exit == 1) {
		mutex_unlock(&dmxdev->mutex);
		wake_up(&dmxdev->dvbdev->wait_queue);
	} else
		mutex_unlock(&dmxdev->mutex);

	return ret;
}

static const struct file_operations dvb_demux_fops = {
	.owner = THIS_MODULE,
	.read = dvb_demux_read,
	.unlocked_ioctl = dvb_demux_ioctl,
#if defined(CONFIG_DVB_OSBORN_COMPAT) && defined(CONFIG_COMPAT)
	.compat_ioctl = osborn_demux_compat_ioctl,
#else
	.compat_ioctl = dvb_demux_ioctl,
#endif
	.open = dvb_demux_open,
	.release = dvb_demux_release,
	.poll = dvb_demux_poll,
	.llseek = default_llseek,
#ifdef CONFIG_DVB_MMAP
	.mmap = dvb_demux_mmap,
#elif defined(CONFIG_DVB_OSBORN_COMPAT)
	.mmap = osborn_demux_mmap,
#endif
};

static const struct dvb_device dvbdev_demux = {
	.priv = NULL,
	.users = 1,
	.writers = 1,
#if defined(CONFIG_MEDIA_CONTROLLER_DVB)
	.name = "dvb-demux",
#endif
	.fops = &dvb_demux_fops
};

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dvb_dvr_push_oob_cmd(struct dmxdev *dev, struct osborn_dmx_oob_command *cmd)
{
	int i, ret = 0;
	bool eos, shared;
	u32 type;

	lockdep_assert_held(&dev->mutex);
	if (dev->exit)
		return -ENODEV;
	if (cmd->type != OSBORN_DMX_OOB_CMD_EOS && cmd->type != OSBORN_DMX_OOB_CMD_MARKER)
		return -EINVAL;

	eos = cmd->type == OSBORN_DMX_OOB_CMD_EOS;
	shared = dev->dvr_feeds_count;
	type = eos ? OSBORN_DMX_EVENT_EOS : OSBORN_DMX_EVENT_MARKER;

	/* Preflight the destination before mutating any individual feed. */
	if (shared) {
		guard(spinlock_irq)(&dev->lock);
		if (!dev->dvr_events || !dev->dvr_buffer.data ||
		    dev->osborn_dvr.external || dvb_vb2_is_streaming(&dev->dvr_vb2_ctx) ||
		    dev->playback_mode != OSBORN_DMX_PB_MODE_PUSH)
			return -EOPNOTSUPP;
		if (dev->dvr_eos && !eos)
			return -EPIPE;
		shared = !dev->dvr_eos;
		if (shared && osborn_dvr_events_full(dev->dvr_events))
			return -ENOSPC;
	}

	for (i = 0; i < dev->filternum; i++) {
		struct dmxdev_filter *f = &dev->filter[i];

		if (f->state != DMXDEV_STATE_GO)
			continue;
		if (f->type == DMXDEV_TYPE_PES && f->params.pes.output == DMX_OUT_TS_TAP)
			continue; /* A single event represents all shared recording feeds. */
		if (f->osborn_events) {
			struct osborn_event_queue *q = f->osborn_events;
			guard(spinlock_irq)(&dev->lock);
			if (!q->eos_state && !(q->mask.disable_mask & type) &&
			    q->count == OSBORN_DMX_EVENT_QUEUE_SIZE - 1)
				return -ENOSPC;
		}
	}

	for (i = 0; i < dev->filternum; i++) {
		struct dmxdev_filter *f = &dev->filter[i];
		int err;

		if (f->state != DMXDEV_STATE_GO)
			continue;
		if (f->type == DMXDEV_TYPE_SEC) {
			struct dmx_section_feed *sec = f->feed.sec;
			int j;

			/* One command fans out to all filters sharing this feed. */
			for (j = 0; j < i; j++)
				if (dev->filter[j].state == DMXDEV_STATE_GO &&
				    dev->filter[j].type == DMXDEV_TYPE_SEC &&
				    dev->filter[j].feed.sec == sec)
					break;
			if (j != i)
				continue;
			err = sec->oob_command(sec, cmd);
		} else if (f->type == DMXDEV_TYPE_PES) {
			struct dmxdev_feed *feed;

			if (f->params.pes.output == DMX_OUT_TS_TAP)
				continue;
			/* Multiple PIDs share one event queue. */
			feed = list_first_entry_or_null(&f->feed.ts, struct dmxdev_feed, next);
			if (!feed || !feed->ts)
				continue;
			if (cmd->type == OSBORN_DMX_OOB_CMD_EOS)
				osborn_cancel_insertions(f, false);
			err = feed->ts->oob_command(feed->ts, cmd);
		} else {
			continue;
		}
		if (!ret)
			ret = err;
	}
	if (ret || !shared)
		return ret;

	scoped_guard(spinlock_irq, &dev->lock) {
		ret = osborn_dvr_event_add(dev->dvr_events, type,
					    eos ? 0 : cmd->params.marker.id, dev->dvr_produced,
					    dev->dvr_chunk_size);
		if (!ret && eos) {
			dev->dvr_eos = true;
			osborn_dvr_index_break(dev);
		}
	}
	if (!ret) {
		if (eos)
			dvb_dmx_osborn_reset_input(dev->demux);
		wake_up_all(&dev->dvr_buffer.queue);
	}
	return ret;
}
#endif

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Controls and data ranges are reported against the same committed output. */
static bool osborn_dvr_ready(struct dmxdev *dev)
{
	lockdep_assert_held(&dev->lock);
	return dev->dvr_buffer.data &&
	       osborn_dvr_indexed_ready(dev->dvr_events, dev->dvr_consumed, dev->dvr_produced,
					 dev->dvr_chunk_size, dev->dvr_notified,
					 osborn_dvr_index_packet_size(dev),
					 osborn_dvr_index_events(dev));
}

static int dvb_dvr_get_event(struct dmxdev *dev, struct osborn_dmx_filter_event *event)
{
	struct dvb_ringbuffer *ring = &dev->dvr_buffer;
	int ret = -ENODATA;

	if (!mutex_trylock(&dev->osborn_read))
		return -EBUSY;
	scoped_guard(spinlock_irq, &dev->lock) {
		memset(event, 0, sizeof(*event));
		if (ring->error == -EOVERFLOW) {
			event->type = OSBORN_DMX_EVENT_BUFFER_OVERFLOW;
			if (dvb_dmxdev_auto_flush_buffer(dev)) {
				dvb_ringbuffer_flush(ring);
				osborn_dvr_record_reset(dev);
			}
			ring->error = 0;
			ret = 0;
		} else if (ring->data) {
			ret = osborn_dvr_indexed_get(dev->dvr_events, dev->dvr_consumed,
						     dev->dvr_produced, dev->dvr_chunk_size,
						     ring->pread, ring->size, &dev->dvr_notified,
						     event, osborn_dvr_index_packet_size(dev),
						     osborn_dvr_index_events(dev));
		}
	}
	mutex_unlock(&dev->osborn_read);
	return ret;
}
#endif

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Internal PUSH input only: nothing can inject bytes into this ring except write(). */
static int osborn_dvr_input_ioctl(struct dmxdev *dev, unsigned int cmd, void *arg)
{
	struct dvb_ringbuffer *ring = &dev->dvr_input_buffer;
	struct osborn_dmx_buffer_status *status = arg;
	unsigned long size = (unsigned long)arg;
	void *data;

	lockdep_assert_held(&dev->mutex);
	if (dev->exit)
		return -ENODEV;
	if (!dev->osborn_source || !dev->osborn_writing || !ring->data)
		return -EOPNOTSUPP;

	switch (cmd) {
	case OSBORN_DMX_GET_BUFFER_STATUS:
		spin_lock_irq(&dev->dvr_in_lock);
		*status = (struct osborn_dmx_buffer_status) {
			.error = ring->error,
			.fullness = dvb_ringbuffer_avail(ring),
			.free_bytes = dvb_ringbuffer_free(ring),
			.read_offset = ring->pread,
			.write_offset = ring->pwrite,
			.size = ring->size,
		};
		ring->error = 0;
		spin_unlock_irq(&dev->dvr_in_lock);
		return 0;
	case OSBORN_DMX_SET_BUFFER_MODE:
		if (*(u32 *)arg > OSBORN_DMX_BUFFER_MODE_EXTERNAL)
			return -EINVAL;
		return *(u32 *)arg == OSBORN_DMX_BUFFER_MODE_INTERNAL ? 0 : -EOPNOTSUPP;
	case DMX_SET_BUFFER_SIZE:
		/* Reserve a ring sentinel and bound the software staging allocation. */
		if (size < 2 || size > SZ_8M)
			return -EINVAL;
		if (size == ring->size)
			return 0;
		data = vmalloc_user(size);
		if (!data)
			return -ENOMEM;
		osborn_dvr_replace_input(dev, data, size);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}
#endif

static int dvb_dvr_do_ioctl(struct file *file,
			    unsigned int cmd, void *parg)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	unsigned long arg = (unsigned long)parg;
	int ret;

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	switch (cmd) {
#ifdef CONFIG_DVB_OSBORN_COMPAT
	case OSBORN_DMX_GET_EVENT:
		if (!dmxdev->osborn_source || (file->f_flags & O_ACCMODE) != O_RDONLY)
			ret = -ENOTTY;
		else
			ret = dvb_dvr_get_event(dmxdev, parg);
		break;
	case OSBORN_DMX_PUSH_OOB_COMMAND:
		if (!dmxdev->osborn_source)
			ret = -ENOTTY;
		else if ((file->f_flags & O_ACCMODE) != O_WRONLY || !dmxdev->osborn_writing)
			ret = -EINVAL;
		else
			ret = dvb_dvr_push_oob_cmd(dmxdev, parg);
		break;
	case OSBORN_DMX_GET_BUFFER_STATUS:
	case OSBORN_DMX_RELEASE_DATA:
	case OSBORN_DMX_FLUSH_BUFFER:
	case OSBORN_DMX_SET_BUFFER_MODE:
	case OSBORN_DMX_SET_BUFFER:
		if (!osborn_dmx_compat()) {
			ret = -ENOTTY;
			break;
		}
		fallthrough;
#endif
	case DMX_SET_BUFFER_SIZE:
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (osborn_dmx_compat()) {
			if ((file->f_flags & O_ACCMODE) == O_WRONLY) {
				ret = osborn_dvr_input_ioctl(dmxdev, cmd, parg);
				break;
			}
			if ((file->f_flags & O_ACCMODE) != O_RDONLY) {
				ret = -EOPNOTSUPP;
				break;
			}
			if (!mutex_trylock(&dmxdev->osborn_read)) {
				ret = -EBUSY;
				break;
			}
			if (cmd != DMX_SET_BUFFER_SIZE)
				ret = osborn_ring_ioctl(dmxdev, NULL, cmd, parg);
			else if (dmxdev->osborn_dvr.external || arg > U32_MAX)
				ret = -EINVAL;
			else
				ret = dvb_dvr_set_buffer_size(dmxdev, arg);
			mutex_unlock(&dmxdev->osborn_read);
			break;
		}
#endif
		ret = dvb_dvr_set_buffer_size(dmxdev, arg);
		break;

#ifdef CONFIG_DVB_MMAP
	case DMX_REQBUFS:
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (osborn_dvr_index_active(dmxdev)) {
			ret = -EOPNOTSUPP;
			break;
		}
#endif
		ret = dvb_vb2_reqbufs(&dmxdev->dvr_vb2_ctx, parg);
		break;

	case DMX_QUERYBUF:
		ret = dvb_vb2_querybuf(&dmxdev->dvr_vb2_ctx, parg);
		break;

	case DMX_EXPBUF:
		ret = dvb_vb2_expbuf(&dmxdev->dvr_vb2_ctx, parg);
		break;

	case DMX_QBUF:
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (osborn_dvr_index_active(dmxdev)) {
			ret = -EOPNOTSUPP;
			break;
		}
#endif
		ret = dvb_vb2_qbuf(&dmxdev->dvr_vb2_ctx, parg);
		if (ret == 0 && !dvb_vb2_is_streaming(&dmxdev->dvr_vb2_ctx))
			ret = dvb_vb2_stream_on(&dmxdev->dvr_vb2_ctx);
		break;

	case DMX_DQBUF:
		ret = dvb_vb2_dqbuf(&dmxdev->dvr_vb2_ctx, parg);
		break;
#endif
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&dmxdev->mutex);
	return ret;
}

static long dvb_dvr_ioctl(struct file *file,
			 unsigned int cmd, unsigned long arg)
{
	return dvb_usercopy(file, cmd, arg, dvb_dvr_do_ioctl);
}

static __poll_t dvb_dvr_poll(struct file *file, poll_table *wait)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	__poll_t mask = 0;

	dprintk("%s\n", __func__);

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source) {
		bool writer = (file->f_flags & O_ACCMODE) == O_WRONLY;
		struct dvb_ringbuffer *ring = writer ? &dmxdev->dvr_input_buffer :
						      &dmxdev->dvr_buffer;

		poll_wait(file, &ring->queue, wait);
		if (READ_ONCE(dmxdev->dvr_reader_shutdown))
			return EPOLLERR;

		if (writer) {
			spin_lock_irq(&dmxdev->dvr_in_lock);
			if (ring->error)
				mask |= EPOLLOUT | EPOLLRDNORM | EPOLLPRI | EPOLLERR;
			if (ring->data && dvb_ringbuffer_free(ring) > 0)
				mask |= EPOLLOUT | EPOLLRDNORM | EPOLLPRI;
			spin_unlock_irq(&dmxdev->dvr_in_lock);
			return mask;
		}
		spin_lock_irq(&dmxdev->lock);
		if (ring->error)
			mask |= EPOLLIN | EPOLLRDNORM | EPOLLERR;
		if (ring->error == -EOVERFLOW || osborn_dvr_ready(dmxdev))
			mask |= EPOLLPRI;
		if (!dvb_ringbuffer_empty(ring))
			mask |= EPOLLIN | EPOLLRDNORM;
		spin_unlock_irq(&dmxdev->lock);
		return mask;
	}
#endif
	poll_wait(file, &dmxdev->dvr_buffer.queue, wait);

	if (dmxdev->exit)
		return EPOLLERR;
	if (dvb_vb2_is_streaming(&dmxdev->dvr_vb2_ctx))
		return dvb_vb2_poll(&dmxdev->dvr_vb2_ctx, file, wait);

	if (((file->f_flags & O_ACCMODE) == O_RDONLY) ||
	    dmxdev->may_do_mmap) {
		if (dmxdev->dvr_buffer.error)
			mask |= (EPOLLIN | EPOLLRDNORM | EPOLLPRI | EPOLLERR);

		if (!dvb_ringbuffer_empty(&dmxdev->dvr_buffer))
			mask |= (EPOLLIN | EPOLLRDNORM | EPOLLPRI);
	} else
		mask |= (EPOLLOUT | EPOLLWRNORM | EPOLLPRI);

	return mask;
}

#ifdef CONFIG_DVB_MMAP
static int dvb_dvr_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct dvb_device *dvbdev = file->private_data;
	struct dmxdev *dmxdev = dvbdev->priv;
	int ret;

	if (!dmxdev->may_do_mmap)
		return -ENOTTY;

	if (dmxdev->exit)
		return -ENODEV;

	if (mutex_lock_interruptible(&dmxdev->mutex))
		return -ERESTARTSYS;

	ret = dvb_vb2_mmap(&dmxdev->dvr_vb2_ctx, vma);
	mutex_unlock(&dmxdev->mutex);
	return ret;
}
#endif

static const struct file_operations dvb_dvr_fops = {
	.owner = THIS_MODULE,
	.read = dvb_dvr_read,
	.write = dvb_dvr_write,
	.unlocked_ioctl = dvb_dvr_ioctl,
	.open = dvb_dvr_open,
	.release = dvb_dvr_release,
	.poll = dvb_dvr_poll,
	.llseek = default_llseek,
#ifdef CONFIG_DVB_MMAP
	.mmap = dvb_dvr_mmap,
#elif defined(CONFIG_DVB_OSBORN_COMPAT)
	.mmap = osborn_dvr_mmap,
	.compat_ioctl = dvb_dvr_ioctl,
#endif
};

static const struct dvb_device dvbdev_dvr = {
	.priv = NULL,
	.readers = 1,
	.users = 1,
#if defined(CONFIG_MEDIA_CONTROLLER_DVB)
	.name = "dvb-dvr",
#endif
	.fops = &dvb_dvr_fops
};

#ifdef CONFIG_DVB_OSBORN_COMPAT
/* Hold the control mutex to pin feeds, but do not wait on a blocked reader.
 * Observe ring state without consuming data, clearing errors or raising events.
 */
static int osborn_filters_show(struct seq_file *s, void *unused)
{
	static const char * const outputs[] = { "DEC", "PES", "DVR", "REC" };
	struct dmxdev *dev = s->private;
	int i, active = 0;

	if (mutex_lock_interruptible(&dev->mutex))
		return -ERESTARTSYS;
	for (i = 0; i < dev->filternum; i++) {
		struct dmxdev_filter *filter = &dev->filter[i];
		struct dvb_ringbuffer *ring = &filter->buffer;
		struct osborn_dmx_scrambling_bits bits = {};
		const char *type;
		ssize_t size, avail;
		int error, scramble;

		if (READ_ONCE(filter->state) < DMXDEV_STATE_GO)
			continue;
		if (filter->type == DMXDEV_TYPE_SEC) {
			type = "SEC";
			bits.pid = filter->params.sec.pid;
		} else if (filter->type == DMXDEV_TYPE_PES) {
			unsigned int output = filter->params.pes.output;

			if (output >= ARRAY_SIZE(outputs))
				continue;
			type = outputs[output];
			bits.pid = filter->params.pes.pid;
			if (output == DMX_OUT_TS_TAP)
				ring = &dev->dvr_buffer;
		} else {
			continue;
		}

		active++;
		scramble = osborn_scrambling_bits(filter, &bits) ? -1 : bits.value;
		spin_lock_irq(&dev->lock);
		size = ring->size;
		avail = dvb_ringbuffer_avail(ring);
		error = ring->error;
		spin_unlock_irq(&dev->lock);

		/* The MPQ memory plugin only accepts non-secure feeds. */
		seq_printf(s, "filter_%02d - type: %s, PID: %04u ", i, type, bits.pid);
		seq_printf(s, "size: %08zd, fullness: %08zd, error: %d, ",
			   size, avail, error);
		seq_printf(s, "scramble: %d, secured: 0\n", scramble);
	}
	if (!active)
		seq_puts(s, "No active filters\n");
	mutex_unlock(&dev->mutex);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_filters);

static int osborn_pes_show(struct seq_file *s, void *unused)
{
	struct dvb_demux *demux = s->private;
	int i;

	/* Feed allocation holds the demux mutex, packet delivery its spinlock. */
	if (mutex_lock_interruptible(&demux->mutex))
		return -ERESTARTSYS;
	for (i = 0; i < demux->feednum; i++) {
		struct dvb_demux_feed *feed = &demux->feed[i];
		u32 packets, tei, gaps;
		u16 pid, len;

		spin_lock_irq(&demux->lock);
		if (feed->state != DMX_STATE_GO || feed->type != DMX_TYPE_TS ||
		    !(feed->ts_type & TS_PAYLOAD_ONLY)) {
			spin_unlock_irq(&demux->lock);
			continue;
		}
		pid = feed->pid;
		len = feed->peslen;
		packets = feed->pes_ts_packets_num;
		tei = feed->pes_tei_counter;
		gaps = feed->pes_cont_err_counter;
		spin_unlock_irq(&demux->lock);
		seq_printf(s, "PID: %04u length: %u packets: %u TEI: %u CC errors: %u\n",
			   pid, len, packets, tei, gaps);
	}
	mutex_unlock(&demux->mutex);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_pes);

/* Accumulate ns so short CRC checks contribute to the exported us count. */
static int osborn_time_get(void *data, u64 *value)
{
	*value = div_u64(atomic64_read((atomic64_t *)data), NSEC_PER_USEC);
	return 0;
}

static int osborn_time_set(void *data, u64 value)
{
	if (value > U32_MAX)
		return -ERANGE;
	atomic64_set((atomic64_t *)data, value * NSEC_PER_USEC);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(osborn_time_fops, osborn_time_get, osborn_time_set, "%llu\n");

static void osborn_dmx_debug_init(struct dmxdev *dev)
{
	struct dvb_demux *demux = container_of(dev->demux, struct dvb_demux, dmx);
	struct dentry *dir;
	char name[24];

	snprintf(name, sizeof(name), "demux%u", dev->osborn_source - OSBORN_DMX_SOURCE_DVR0);
	dir = debugfs_create_dir(name, NULL);
	if (IS_ERR_OR_NULL(dir))
		return;
	demux->dmx.debugfs_demux_dir = dir;
	debugfs_create_file("filters", 0444, dir, dev, &osborn_filters_fops);
	debugfs_create_file("pes_stats", 0444, dir, demux, &osborn_pes_fops);
	debugfs_create_file("total_crc_time", 0644, dir, &demux->osborn_crc_ns,
			    &osborn_time_fops);
	debugfs_create_file("total_processing_time", 0644, dir, &demux->osborn_process_ns,
			    &osborn_time_fops);
}
#endif

int dvb_dmxdev_init(struct dmxdev *dmxdev, struct dvb_adapter *dvb_adapter)
{
	int i, ret;

	if (dmxdev->demux->open(dmxdev->demux) < 0)
		return -EUSERS;

	dmxdev->filter = vmalloc(array_size(sizeof(struct dmxdev_filter),
					    dmxdev->filternum));
	if (!dmxdev->filter) {
		ret = -ENOMEM;
		goto err_close_demux;
	}

	mutex_init(&dmxdev->mutex);
	dvb_ringbuffer_init(&dmxdev->dvr_buffer, NULL, 8192);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	mutex_init(&dmxdev->osborn_read);
	dmxdev->playback_mode = OSBORN_DMX_PB_MODE_PUSH;
	INIT_LIST_HEAD(&dmxdev->dvr_feeds);
	dmxdev->dvr_feeds_count = 0;
	dmxdev->dvr_chunk_size = OSBORN_DMX_REC_BUFF_CHUNK_MIN_SIZE;
	dmxdev->dvr_notified = 0;
	dmxdev->dvr_events = NULL;
	dmxdev->dvr_index = NULL;
	dmxdev->dvr_eos = false;
	dmxdev->dvr_reader_shutdown = false;
	dmxdev->dvr_produced = 0;
	dmxdev->dvr_consumed = 0;
	dmxdev->dvr_feed = NULL;
	dmxdev->demux->dvr_input_protected = false;
	spin_lock_init(&dmxdev->dvr_in_lock);
	dvb_ringbuffer_init(&dmxdev->dvr_input_buffer, NULL, 8192);
	if (dvb_adapter != &osborn_mpq_adapter)
		dmxdev->osborn_source = 0;
	dmxdev->osborn_writing = false;
	dmxdev->osborn_dvr = (struct osborn_dmx_output){};
	dmxdev->auto_flush_supported = false;
	if (dmxdev->osborn_source) {
		struct osborn_dmx_caps caps;

		if (!osborn_mpq_get_caps(dmxdev, &caps))
			dmxdev->auto_flush_supported =
				!!(caps.caps & OSBORN_DMX_CAP_AUTO_BUFFER_FLUSH);
	}
#endif
	spin_lock_init(&dmxdev->lock);
	for (i = 0; i < dmxdev->filternum; i++) {
		dmxdev->filter[i].dev = dmxdev;
		dmxdev->filter[i].buffer.data = NULL;
		dvb_dmxdev_filter_state_set(&dmxdev->filter[i],
					    DMXDEV_STATE_FREE);
	}

	ret = dvb_register_device(dvb_adapter, &dmxdev->dvbdev, &dvbdev_demux, dmxdev,
			    DVB_DEVICE_DEMUX, dmxdev->filternum);
	if (ret < 0)
		goto err_register_dvbdev;

	ret = dvb_register_device(dvb_adapter, &dmxdev->dvr_dvbdev, &dvbdev_dvr,
			    dmxdev, DVB_DEVICE_DVR, dmxdev->filternum);
	if (ret < 0)
		goto err_register_dvr_dvbdev;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source)
		osborn_dmx_debug_init(dmxdev);
#endif
	return 0;

err_register_dvr_dvbdev:
	dvb_unregister_device(dmxdev->dvbdev);
err_register_dvbdev:
	vfree(dmxdev->filter);
	dmxdev->filter = NULL;
err_close_demux:
	dmxdev->demux->close(dmxdev->demux);
	return ret;
}

EXPORT_SYMBOL(dvb_dmxdev_init);

void dvb_dmxdev_release(struct dmxdev *dmxdev)
{
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source) {
		struct dvb_demux *demux = container_of(dmxdev->demux, struct dvb_demux, dmx);

		debugfs_remove_recursive(demux->dmx.debugfs_demux_dir);
		demux->dmx.debugfs_demux_dir = NULL;
	}
#endif
	mutex_lock(&dmxdev->mutex);
	dmxdev->exit = 1;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source)
		WRITE_ONCE(dmxdev->dvr_reader_shutdown, true);
#endif
	mutex_unlock(&dmxdev->mutex);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dmxdev->osborn_source) {
		wake_up_all(&dmxdev->dvr_buffer.queue);
		wake_up_all(&dmxdev->dvr_input_buffer.queue);
	}
#endif

	if (dmxdev->dvbdev->users > 1) {
		wait_event(dmxdev->dvbdev->wait_queue,
				dmxdev->dvbdev->users == 1);
	}
	if (dmxdev->dvr_dvbdev->users > 1) {
		wait_event(dmxdev->dvr_dvbdev->wait_queue,
				dmxdev->dvr_dvbdev->users == 1);
	}

	dvb_unregister_device(dmxdev->dvbdev);
	dvb_unregister_device(dmxdev->dvr_dvbdev);

#ifdef CONFIG_DVB_OSBORN_COMPAT
	kvfree(dmxdev->dvr_index);
#endif
	vfree(dmxdev->filter);
	dmxdev->filter = NULL;
	dmxdev->demux->close(dmxdev->demux);
}

EXPORT_SYMBOL(dvb_dmxdev_release);
