// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * dvb_demux.c - DVB kernel demux API
 *
 * Copyright (C) 2000-2001 Ralph  Metzler <ralph@convergence.de>
 *		       & Marcus Metzler <marcus@convergence.de>
 *			 for convergence integrated media GmbH
 */

#define pr_fmt(fmt) "dvb_demux: " fmt

#include <linux/of.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/string.h>
#include <linux/crc32.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <asm/div64.h>

#include <media/dvb_demux.h>

#include "dmxdev-osborn-stamp.h"

static int dvb_demux_tscheck;
module_param(dvb_demux_tscheck, int, 0644);
MODULE_PARM_DESC(dvb_demux_tscheck,
		"enable transport stream continuity and TEI check");

static int dvb_demux_speedcheck;
module_param(dvb_demux_speedcheck, int, 0644);
MODULE_PARM_DESC(dvb_demux_speedcheck,
		"enable transport stream speed check");

static int dvb_demux_feed_err_pkts = 1;
module_param(dvb_demux_feed_err_pkts, int, 0644);
MODULE_PARM_DESC(dvb_demux_feed_err_pkts,
		 "when set to 0, drop packets with the TEI bit set (1 by default)");

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dvb_demux_performancecheck;
module_param(dvb_demux_performancecheck, int, 0644);
MODULE_PARM_DESC(dvb_demux_performancecheck,
		 "Collect Osborn software demux and CRC timings in debugfs");

static u64 osborn_measure_start(struct dvb_demux *demux)
{
	if (demux->osborn && READ_ONCE(dvb_demux_performancecheck))
		return ktime_get_ns();
	return 0;
}
#endif

#define dprintk(fmt, arg...) \
	printk(KERN_DEBUG pr_fmt("%s: " fmt),  __func__, ##arg)

#define dprintk_tscheck(x...) do {			\
	if (dvb_demux_tscheck && printk_ratelimit())	\
		dprintk(x);				\
} while (0)

#ifdef CONFIG_DVB_DEMUX_SECTION_LOSS_LOG
#  define dprintk_sect_loss(x...) dprintk(x)
#else
#  define dprintk_sect_loss(x...)
#endif

#define set_buf_flags(__feed, __flag)			\
	do {						\
		(__feed)->buffer_flags |= (__flag);	\
	} while (0)

/******************************************************************************
 * static inlined helper functions
 ******************************************************************************/

static inline u16 section_length(const u8 *buf)
{
	return 3 + ((buf[1] & 0x0f) << 8) + buf[2];
}

static inline u16 ts_pid(const u8 *buf)
{
	return ((buf[1] & 0x1f) << 8) + buf[2];
}

static inline u8 payload(const u8 *tsp)
{
	if (!(tsp[3] & 0x10))	// no payload?
		return 0;

	if (tsp[3] & 0x20) {	// adaptation field?
		if (tsp[4] > 183)	// corrupted data?
			return 0;
		else
			return 184 - 1 - tsp[4];
	}

	return 184;
}

static u32 dvb_dmx_crc32(struct dvb_demux_feed *f, const u8 *src, size_t len)
{
	return (f->feed.sec.crc_val = crc32_be(f->feed.sec.crc_val, src, len));
}

static void dvb_dmx_memcopy(struct dvb_demux_feed *f, u8 *d, const u8 *s,
			    size_t len)
{
	memcpy(d, s, len);
}

/******************************************************************************
 * Software filter functions
 ******************************************************************************/

static inline int dvb_dmx_swfilter_payload(struct dvb_demux_feed *feed,
					   const u8 *buf)
{
	int count = payload(buf);
	int p;
	int ccok;
	u8 cc;

	if (count == 0)
		return -1;

	p = 188 - count;

	cc = buf[3] & 0x0f;
	ccok = ((feed->cc + 1) & 0x0f) == cc;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (feed->demux->osborn) {
		if (feed->first_cc)
			ccok = 1;
		feed->first_cc = false;
		if (buf[1] & 0x40) {
			feed->pusi_seen = true;
			feed->peslen = 0;
			feed->pes_tei_counter = 0;
			feed->pes_cont_err_counter = 0;
			feed->pes_ts_packets_num = 0;
		}
		if (!feed->pusi_seen) {
			feed->cc = cc;
			return 0;
		}
	}
#endif
	if (!ccok) {
		set_buf_flags(feed, DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
		dprintk_sect_loss("missed packet: %d instead of %d!\n",
				  cc, (feed->cc + 1) & 0x0f);
	}
	feed->cc = cc;

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (feed->demux->osborn) {
		int ret = feed->cb.ts(&buf[p], count, NULL, 0, &feed->feed.ts,
				      &feed->buffer_flags);

		if (!ret) {
			feed->pes_cont_err_counter += !ccok;
			feed->pes_tei_counter += !!(buf[1] & 0x80);
			feed->pes_ts_packets_num++;
			feed->peslen += count;
		}
		return ret;
	}
#endif
	if (buf[1] & 0x40)	// PUSI ?
		feed->peslen = 0xfffa;

	feed->peslen += count;

	return feed->cb.ts(&buf[p], count, NULL, 0, &feed->feed.ts,
			   &feed->buffer_flags);
}

static int dvb_dmx_swfilter_sectionfilter(struct dvb_demux_feed *feed,
					  struct dvb_demux_filter *f)
{
	u8 neq = 0;
	int i;

	for (i = 0; i < DVB_DEMUX_MASK_MAX; i++) {
		u8 xor = f->filter.filter_value[i] ^ feed->feed.sec.secbuf[i];

		if (f->maskandmode[i] & xor)
			return 0;

		neq |= f->maskandnotmode[i] & xor;
	}

	if (f->doneq && !neq)
		return 0;

	return feed->cb.sec(feed->feed.sec.secbuf, feed->feed.sec.seclen,
			    NULL, 0, &f->filter, &feed->buffer_flags);
}

static inline int dvb_dmx_swfilter_section_feed(struct dvb_demux_feed *feed)
{
	struct dvb_demux *demux = feed->demux;
	struct dvb_demux_filter *f = feed->filter;
	struct dmx_section_feed *sec = &feed->feed.sec;
	int section_syntax_indicator;

	if (!sec->is_filtering)
		return 0;

	if (!f)
		return 0;

	if (sec->check_crc) {
		bool failed;
#ifdef CONFIG_DVB_OSBORN_COMPAT
		u64 start = osborn_measure_start(demux);
#endif

		section_syntax_indicator = ((sec->secbuf[1] & 0x80) != 0);
		failed = section_syntax_indicator &&
			 demux->check_crc32(feed, sec->secbuf, sec->seclen);
#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (start)
			atomic64_add(ktime_get_ns() - start, &demux->osborn_crc_ns);
#endif
		if (failed) {
			set_buf_flags(feed, DMX_BUFFER_FLAG_HAD_CRC32_DISCARD);
#ifdef CONFIG_DVB_OSBORN_COMPAT
			if (demux->osborn && feed->data_ready_cb.sec) {
				struct dmx_data_ready data = { .status = DMX_CRC_ERROR };

				feed->data_ready_cb.sec(&f->filter, &data);
			} else if (demux->osborn && sec->osborn_crc_error) {
				sec->osborn_crc_error(&f->filter);
			}
#endif
			return -1;
		}
	}

	do {
		if (dvb_dmx_swfilter_sectionfilter(feed, f) < 0)
			return -1;
	} while ((f = f->next) && sec->is_filtering);

	sec->seclen = 0;

	return 0;
}

static void dvb_dmx_swfilter_section_new(struct dvb_demux_feed *feed)
{
	struct dmx_section_feed *sec = &feed->feed.sec;

	if (sec->secbufp < sec->tsfeedp) {
		int n = sec->tsfeedp - sec->secbufp;

		/*
		 * Section padding is done with 0xff bytes entirely.
		 * Due to speed reasons, we won't check all of them
		 * but just first and last.
		 */
		if (sec->secbuf[0] != 0xff || sec->secbuf[n - 1] != 0xff) {
			set_buf_flags(feed,
				      DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
			dprintk_sect_loss("section ts padding loss: %d/%d\n",
					  n, sec->tsfeedp);
			dprintk_sect_loss("pad data: %*ph\n", n, sec->secbuf);
		}
	}

	sec->tsfeedp = sec->secbufp = sec->seclen = 0;
	sec->secbuf = sec->secbuf_base;
}

/*
 * Losless Section Demux 1.4.1 by Emard
 * Valsecchi Patrick:
 *  - middle of section A  (no PUSI)
 *  - end of section A and start of section B
 *    (with PUSI pointing to the start of the second section)
 *
 *  In this case, without feed->pusi_seen you'll receive a garbage section
 *  consisting of the end of section A. Basically because tsfeedp
 *  is incemented and the use=0 condition is not raised
 *  when the second packet arrives.
 *
 * Fix:
 * when demux is started, let feed->pusi_seen = false to
 * prevent initial feeding of garbage from the end of
 * previous section. When you for the first time see PUSI=1
 * then set feed->pusi_seen = true
 */
static int dvb_dmx_swfilter_section_copy_dump(struct dvb_demux_feed *feed,
					      const u8 *buf, u8 len)
{
	struct dvb_demux *demux = feed->demux;
	struct dmx_section_feed *sec = &feed->feed.sec;
	u16 limit, seclen;

	if (sec->tsfeedp >= DMX_MAX_SECFEED_SIZE)
		return 0;

	if (sec->tsfeedp + len > DMX_MAX_SECFEED_SIZE) {
		set_buf_flags(feed, DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
		dprintk_sect_loss("section buffer full loss: %d/%d\n",
				  sec->tsfeedp + len - DMX_MAX_SECFEED_SIZE,
				  DMX_MAX_SECFEED_SIZE);
		len = DMX_MAX_SECFEED_SIZE - sec->tsfeedp;
	}

	if (len <= 0)
		return 0;

	demux->memcopy(feed, sec->secbuf_base + sec->tsfeedp, buf, len);
	sec->tsfeedp += len;

	/*
	 * Dump all the sections we can find in the data (Emard)
	 */
	limit = sec->tsfeedp;
	if (limit > DMX_MAX_SECFEED_SIZE)
		return -1;	/* internal error should never happen */

	/* to be sure always set secbuf */
	sec->secbuf = sec->secbuf_base + sec->secbufp;

	while (sec->secbufp + 2 < limit) {
		seclen = section_length(sec->secbuf);
		if (seclen <= 0 || seclen > DMX_MAX_SECTION_SIZE
		    || seclen + sec->secbufp > limit)
			return 0;
		sec->seclen = seclen;
		sec->crc_val = ~0;
		/* dump [secbuf .. secbuf+seclen) */
		if (feed->pusi_seen) {
			dvb_dmx_swfilter_section_feed(feed);
		} else {
			set_buf_flags(feed,
				      DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
			dprintk_sect_loss("pusi not seen, discarding section data\n");
		}
		sec->secbufp += seclen;	/* secbufp and secbuf moving together is */
		sec->secbuf += seclen;	/* redundant but saves pointer arithmetic */
	}

	return 0;
}

static int dvb_dmx_swfilter_section_one_packet(struct dvb_demux_feed *feed,
					   const u8 *buf)
{
	u8 p, count;
	int ccok, dc_i = 0;
	u8 cc;

	count = payload(buf);

	if (count == 0)		/* count == 0 if no payload or out of range */
		return -1;

	p = 188 - count;	/* payload start */

	cc = buf[3] & 0x0f;
	ccok = ((feed->cc + 1) & 0x0f) == cc;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (feed->demux->osborn) {
		if (buf[1] & 0x80)
			return -EINVAL;
		if (feed->first_cc)
			ccok = 1;
		feed->first_cc = false;
	}
#endif

	if (buf[3] & 0x20) {
		/* adaption field present, check for discontinuity_indicator */
		if ((buf[4] > 0) && (buf[5] & 0x80))
			dc_i = 1;
	}

	if (!ccok || dc_i) {
		if (dc_i) {
			set_buf_flags(feed,
				      DMX_BUFFER_FLAG_DISCONTINUITY_INDICATOR);
			dprintk_sect_loss("%d frame with disconnect indicator\n",
				cc);
		} else {
			set_buf_flags(feed,
				      DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
			dprintk_sect_loss("discontinuity: %d instead of %d. %d bytes lost\n",
				cc, (feed->cc + 1) & 0x0f, count + 4);
		}
		/*
		 * those bytes under some circumstances will again be reported
		 * in the following dvb_dmx_swfilter_section_new
		 */

		/*
		 * Discontinuity detected. Reset pusi_seen to
		 * stop feeding of suspicious data until next PUSI=1 arrives
		 *
		 * FIXME: does it make sense if the MPEG-TS is the one
		 *	reporting discontinuity?
		 */

		feed->pusi_seen = false;
		dvb_dmx_swfilter_section_new(feed);
	}
	feed->cc = cc;

	if (buf[1] & 0x40) {
		/* PUSI=1 (is set), section boundary is here */
		if (count > 1 && buf[p] < count) {
			const u8 *before = &buf[p + 1];
			u8 before_len = buf[p];
			const u8 *after = &before[before_len];
			u8 after_len = count - 1 - before_len;

			dvb_dmx_swfilter_section_copy_dump(feed, before,
							   before_len);
			/* before start of new section, set pusi_seen */
			feed->pusi_seen = true;
			dvb_dmx_swfilter_section_new(feed);
			dvb_dmx_swfilter_section_copy_dump(feed, after,
							   after_len);
		} else if (count > 0) {
			set_buf_flags(feed,
				      DMX_BUFFER_FLAG_DISCONTINUITY_DETECTED);
			dprintk_sect_loss("PUSI=1 but %d bytes lost\n", count);
		}
	} else {
		/* PUSI=0 (is not set), no section boundary */
		dvb_dmx_swfilter_section_copy_dump(feed, &buf[p], count);
	}

	return 0;
}

int dvb_dmx_swfilter_section_packet(struct dvb_demux_feed *feed, const u8 *buf,
				    int should_lock)
{
	struct dvb_demux *demux;
	int ret;

	if (!feed || !buf || feed->type != DMX_TYPE_SEC || buf[0] != 0x47)
		return -EINVAL;

	demux = feed->demux;
	if (should_lock) {
		unsigned long flags;

		spin_lock_irqsave(&demux->lock, flags);
		ret = dvb_dmx_swfilter_section_one_packet(feed, buf);
		spin_unlock_irqrestore(&demux->lock, flags);
		return ret;
	}

	lockdep_assert_held(&demux->lock);
	return dvb_dmx_swfilter_section_one_packet(feed, buf);
}
EXPORT_SYMBOL(dvb_dmx_swfilter_section_packet);

static void dvb_dmx_swfilter_output_packet(struct dvb_demux_feed *feed,
					    const u8 *buf, const u8 *stamp)
{
#ifdef CONFIG_DVB_OSBORN_COMPAT
	u32 format = feed->feed.ts.osborn_out_format;

	if (feed->demux->osborn && format != OSBORN_DMX_TSP_FORMAT_188) {
		u8 packet[188 + DVB_OSBORN_TIMESTAMP_LEN];
		bool head = format == OSBORN_DMX_TSP_FORMAT_192_HEAD;
		u8 *ts = head ? packet : packet + 188;

		if (stamp)
			memcpy(ts, stamp, DVB_OSBORN_TIMESTAMP_LEN);
		else
			memset(ts, 0, DVB_OSBORN_TIMESTAMP_LEN);
		memcpy(packet + (head ? DVB_OSBORN_TIMESTAMP_LEN : 0), buf, 188);
		/* Reserve the complete record in the ring before publishing it. */
		if (stamp && !feed->osborn_secured &&
		    dmxdev_osborn_output_stamped(feed, packet, sizeof(packet),
						get_unaligned_le24(stamp) << 8))
			return;
		feed->cb.ts(packet, sizeof(packet), NULL, 0, &feed->feed.ts,
			    &feed->buffer_flags);
		return;
	}

	/* The software DVR uses the factory TCR format: LE24 at 27MHz/256. */
	if (stamp && feed->demux->osborn && !feed->osborn_secured &&
	    dmxdev_osborn_output_stamped(feed, buf, 188,
					get_unaligned_le24(stamp) << 8))
		return;
#endif
	feed->cb.ts(buf, 188, NULL, 0, &feed->feed.ts, &feed->buffer_flags);
}

static inline void dvb_dmx_swfilter_packet_type(struct dvb_demux_feed *feed,
						const u8 *buf, const u8 *stamp)
{
	switch (feed->type) {
	case DMX_TYPE_TS:
		if (!feed->feed.ts.is_filtering)
			break;
		if (feed->ts_type & TS_PACKET) {
			if (feed->ts_type & TS_PAYLOAD_ONLY)
				dvb_dmx_swfilter_payload(feed, buf);
			else
				dvb_dmx_swfilter_output_packet(feed, buf, stamp);
		}
		/* Used only on full-featured devices */
		if (feed->ts_type & TS_DECODER)
			if (feed->demux->write_to_decoder)
				feed->demux->write_to_decoder(feed, buf, 188);
		break;

	case DMX_TYPE_SEC:
		if (!feed->feed.sec.is_filtering)
			break;
		if (dvb_dmx_swfilter_section_packet(feed, buf, 0) < 0)
			feed->feed.sec.seclen = feed->feed.sec.secbufp = 0;
		break;

	default:
		break;
	}
}

#define DVR_FEED(f)							\
	(((f)->type == DMX_TYPE_TS) &&					\
	((f)->feed.ts.is_filtering) &&					\
	(((f)->ts_type & (TS_PACKET | TS_DEMUX)) == TS_PACKET))

#ifdef CONFIG_DVB_OSBORN_COMPAT
static inline u8 ts_scrambling_ctrl(const u8 *buf)
{
	return (buf[3] >> 6) & 3;
}

/* Called with demux->lock held. Transitions between two nonzero
 * scrambling values only update GET_SCRAMBLING_BITS.
 */
static void osborn_update_scrambling(struct dvb_demux_feed *feed, u16 pid, u8 value)
{
	struct dvb_demux_filter *f;
	u8 old = feed->scrambling_bits;

	WRITE_ONCE(feed->scrambling_bits, value);
	if (!!old == !!value)
		return;

	if (feed->type == DMX_TYPE_SEC) {
		struct dmx_section_feed *sec = &feed->feed.sec;

		if (sec->osborn_status && sec->is_filtering)
			for (f = feed->filter; f; f = f->next)
				sec->osborn_status(f->filter.priv, pid, old, value);
	} else if (feed->type == DMX_TYPE_TS) {
		struct dmx_ts_feed *ts = &feed->feed.ts;

		if (ts->osborn_status && ts->is_filtering)
			ts->osborn_status(ts->priv, pid, old, value);
	}
}

static int osborn_ts_scrambling(struct dmx_ts_feed *ts, u8 *value)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(spinlock_irqsave)(&feed->demux->lock);
	if (feed->state != DMX_STATE_GO || !value)
		return -EINVAL;
	*value = feed->scrambling_bits;
	return 0;
}

static int osborn_sec_scrambling(struct dmx_section_feed *sec, u8 *value)
{
	struct dvb_demux_feed *feed = container_of(sec, struct dvb_demux_feed, feed.sec);

	guard(spinlock_irqsave)(&feed->demux->lock);
	if (feed->state != DMX_STATE_GO || !value)
		return -EINVAL;
	*value = feed->scrambling_bits;
	return 0;
}
#endif

static void dvb_dmx_swfilter_packet(struct dvb_demux *demux, const u8 *buf,
				    const u8 *stamp)
{
	struct dvb_demux_feed *feed;
	u16 pid = ts_pid(buf);
	int dvr_done = 0;

	if (dvb_demux_speedcheck) {
		ktime_t cur_time;
		u64 speed_bytes, speed_timedelta;

		demux->speed_pkts_cnt++;

		/* show speed every SPEED_PKTS_INTERVAL packets */
		if (!(demux->speed_pkts_cnt % SPEED_PKTS_INTERVAL)) {
			cur_time = ktime_get();

			if (ktime_to_ns(demux->speed_last_time) != 0) {
				speed_bytes = (u64)demux->speed_pkts_cnt
					* 188 * 8;
				/* convert to 1024 basis */
				speed_bytes = 1000 * div64_u64(speed_bytes,
						1024);
				speed_timedelta = ktime_ms_delta(cur_time,
							demux->speed_last_time);
				if (speed_timedelta)
					dprintk("TS speed %llu Kbits/sec \n",
						div64_u64(speed_bytes,
							  speed_timedelta));
			}

			demux->speed_last_time = cur_time;
			demux->speed_pkts_cnt = 0;
		}
	}

	if (buf[1] & 0x80) {
		list_for_each_entry(feed, &demux->feed_list, list_head) {
			if ((feed->pid != pid) && (feed->pid != 0x2000))
				continue;
			set_buf_flags(feed, DMX_BUFFER_FLAG_TEI);
		}
		dprintk_tscheck("TEI detected. PID=0x%x data1=0x%x\n",
				pid, buf[1]);
		/* data in this packet can't be trusted - drop it unless
		 * module option dvb_demux_feed_err_pkts is set */
		if (!dvb_demux_feed_err_pkts)
			return;
	} else /* if TEI bit is set, pid may be wrong- skip pkt counter */
		if (demux->cnt_storage && dvb_demux_tscheck) {
			/* check pkt counter */
			if (pid < MAX_PID) {
				if (buf[3] & 0x10)
					demux->cnt_storage[pid] =
						(demux->cnt_storage[pid] + 1) & 0xf;

				if ((buf[3] & 0xf) != demux->cnt_storage[pid]) {
					list_for_each_entry(feed, &demux->feed_list, list_head) {
						if ((feed->pid != pid) && (feed->pid != 0x2000))
							continue;
						set_buf_flags(feed,
							      DMX_BUFFER_PKT_COUNTER_MISMATCH);
					}

					dprintk_tscheck("TS packet counter mismatch. PID=0x%x expected 0x%x got 0x%x\n",
							pid, demux->cnt_storage[pid],
							buf[3] & 0xf);
					demux->cnt_storage[pid] = buf[3] & 0xf;
				}
			}
			/* end check */
		}

	list_for_each_entry(feed, &demux->feed_list, list_head) {
		if ((feed->pid != pid) && (feed->pid != 0x2000))
			continue;

#ifdef CONFIG_DVB_OSBORN_COMPAT
		if (demux->osborn && feed->state == DMX_STATE_GO)
			osborn_update_scrambling(feed, pid, ts_scrambling_ctrl(buf));
#endif
		/* copy each packet only once to the dvr device, even
		 * if a PID is in multiple filters (e.g. video + PCR) */
		if ((DVR_FEED(feed)) && (dvr_done++))
			continue;

		if (feed->pid == pid)
			dvb_dmx_swfilter_packet_type(feed, buf, stamp);
		else if (feed->pid == 0x2000)
			dvb_dmx_swfilter_output_packet(feed, buf, stamp);
	}
}

void dvb_dmx_swfilter_packets(struct dvb_demux *demux, const u8 *buf,
			      size_t count)
{
	unsigned long flags;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	u64 start = osborn_measure_start(demux);
#endif

	spin_lock_irqsave(&demux->lock, flags);

	while (count--) {
		if (buf[0] == 0x47)
			dvb_dmx_swfilter_packet(demux, buf, NULL);
		buf += 188;
	}

	spin_unlock_irqrestore(&demux->lock, flags);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (start)
		atomic64_add(ktime_get_ns() - start, &demux->osborn_process_ns);
#endif
}

EXPORT_SYMBOL(dvb_dmx_swfilter_packets);

static inline int find_next_packet(const u8 *buf, int pos, size_t count,
				   const int pktsize)
{
	int start = pos, lost;

	while (pos < count) {
		if (buf[pos] == 0x47 ||
		    (pktsize == 204 && buf[pos] == 0xB8))
			break;
		pos++;
	}

	lost = pos - start;
	if (lost) {
		/* This garbage is part of a valid packet? */
		int backtrack = pos - pktsize;
		if (backtrack >= 0 && (buf[backtrack] == 0x47 ||
		    (pktsize == 204 && buf[backtrack] == 0xB8)))
			return backtrack;
	}

	return pos;
}

/* Filter all pktsize= 188 or 204 sized packets and skip garbage. */
static inline void _dvb_dmx_swfilter(struct dvb_demux *demux, const u8 *buf,
		size_t count, const int pktsize)
{
	int p = 0, i, j;
	const u8 *q;
	unsigned long flags;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	u64 start = osborn_measure_start(demux);
#endif

	spin_lock_irqsave(&demux->lock, flags);

	if (demux->tsbufp >= pktsize)
		demux->tsbufp = 0;
	if (demux->tsbufp) { /* tsbuf[0] is now 0x47. */
		i = demux->tsbufp;
		j = pktsize - i;
		if (count < j) {
			memcpy(&demux->tsbuf[i], buf, count);
			demux->tsbufp += count;
			goto bailout;
		}
		memcpy(&demux->tsbuf[i], buf, j);
		if (demux->tsbuf[0] == 0x47) /* double check */
			dvb_dmx_swfilter_packet(demux, demux->tsbuf, NULL);
		demux->tsbufp = 0;
		p += j;
	}

	while (1) {
		p = find_next_packet(buf, p, count, pktsize);
		if (p >= count)
			break;
		if (count - p < pktsize)
			break;

		q = &buf[p];

		if (pktsize == 204 && (*q == 0xB8)) {
			memcpy(demux->tsbuf, q, 188);
			demux->tsbuf[0] = 0x47;
			q = demux->tsbuf;
		}
		dvb_dmx_swfilter_packet(demux, q, NULL);
		p += pktsize;
	}

	i = count - p;
	if (i) {
		memcpy(demux->tsbuf, &buf[p], i);
		demux->tsbufp = i;
		if (pktsize == 204 && demux->tsbuf[0] == 0xB8)
			demux->tsbuf[0] = 0x47;
	}

bailout:
	spin_unlock_irqrestore(&demux->lock, flags);
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (start)
		atomic64_add(ktime_get_ns() - start, &demux->osborn_process_ns);
#endif
}

void dvb_dmx_swfilter(struct dvb_demux *demux, const u8 *buf, size_t count)
{
	_dvb_dmx_swfilter(demux, buf, count, 188);
}
EXPORT_SYMBOL(dvb_dmx_swfilter);

void dvb_dmx_swfilter_204(struct dvb_demux *demux, const u8 *buf, size_t count)
{
	_dvb_dmx_swfilter(demux, buf, count, 204);
}
EXPORT_SYMBOL(dvb_dmx_swfilter_204);

void dvb_dmx_swfilter_raw(struct dvb_demux *demux, const u8 *buf, size_t count)
{
	unsigned long flags;

	spin_lock_irqsave(&demux->lock, flags);

	demux->feed->cb.ts(buf, count, NULL, 0, &demux->feed->feed.ts,
			   &demux->feed->buffer_flags);

	spin_unlock_irqrestore(&demux->lock, flags);
}
EXPORT_SYMBOL(dvb_dmx_swfilter_raw);

static struct dvb_demux_filter *dvb_dmx_filter_alloc(struct dvb_demux *demux)
{
	int i;

	for (i = 0; i < demux->filternum; i++)
		if (demux->filter[i].state == DMX_STATE_FREE)
			break;

	if (i == demux->filternum)
		return NULL;

	demux->filter[i].state = DMX_STATE_ALLOCATED;

	return &demux->filter[i];
}

static struct dvb_demux_feed *dvb_dmx_feed_alloc(struct dvb_demux *demux)
{
	int i;

	for (i = 0; i < demux->feednum; i++)
		if (demux->feed[i].state == DMX_STATE_FREE)
			break;

	if (i == demux->feednum)
		return NULL;

	demux->feed[i].state = DMX_STATE_ALLOCATED;

	return &demux->feed[i];
}

static int dvb_demux_feed_find(struct dvb_demux_feed *feed)
{
	struct dvb_demux_feed *entry;

	list_for_each_entry(entry, &feed->demux->feed_list, list_head)
		if (entry == feed)
			return 1;

	return 0;
}

static void dvb_demux_feed_add(struct dvb_demux_feed *feed)
{
	spin_lock_irq(&feed->demux->lock);
	if (dvb_demux_feed_find(feed)) {
		pr_err("%s: feed already in list (type=%x state=%x pid=%x)\n",
		       __func__, feed->type, feed->state, feed->pid);
		goto out;
	}

	list_add(&feed->list_head, &feed->demux->feed_list);
out:
	spin_unlock_irq(&feed->demux->lock);
}

static void dvb_demux_feed_del(struct dvb_demux_feed *feed)
{
	spin_lock_irq(&feed->demux->lock);
	if (!(dvb_demux_feed_find(feed))) {
		pr_err("%s: feed not in list (type=%x state=%x pid=%x)\n",
		       __func__, feed->type, feed->state, feed->pid);
		goto out;
	}

	list_del(&feed->list_head);
out:
	spin_unlock_irq(&feed->demux->lock);
}

static int dmx_ts_feed_set(struct dmx_ts_feed *ts_feed, u16 pid, int ts_type,
			   enum dmx_ts_pes pes_type, ktime_t timeout)
{
	struct dvb_demux_feed *feed = (struct dvb_demux_feed *)ts_feed;
	struct dvb_demux *demux = feed->demux;

	if (pid > DMX_MAX_PID)
		return -EINVAL;

	if (mutex_lock_interruptible(&demux->mutex))
		return -ERESTARTSYS;

	if (ts_type & TS_DECODER) {
		if (pes_type >= DMX_PES_OTHER) {
			mutex_unlock(&demux->mutex);
			return -EINVAL;
		}

		if (demux->pesfilter[pes_type] &&
		    demux->pesfilter[pes_type] != feed) {
			mutex_unlock(&demux->mutex);
			return -EINVAL;
		}

		demux->pesfilter[pes_type] = feed;
		demux->pids[pes_type] = pid;
	}

	dvb_demux_feed_add(feed);

	feed->pid = pid;
	feed->timeout = timeout;
	feed->ts_type = ts_type;
	feed->pes_type = pes_type;

	feed->state = DMX_STATE_READY;
	mutex_unlock(&demux->mutex);

	return 0;
}

static int dmx_ts_feed_start_filtering(struct dmx_ts_feed *ts_feed)
{
	struct dvb_demux_feed *feed = (struct dvb_demux_feed *)ts_feed;
	struct dvb_demux *demux = feed->demux;
	int ret;

	if (mutex_lock_interruptible(&demux->mutex))
		return -ERESTARTSYS;

	if (feed->state != DMX_STATE_READY || feed->type != DMX_TYPE_TS) {
		mutex_unlock(&demux->mutex);
		return -EINVAL;
	}

	if (!demux->start_feed) {
		mutex_unlock(&demux->mutex);
		return -ENODEV;
	}

#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (demux->osborn) {
		feed->osborn_out_format = ts_feed->osborn_out_format;
		if (feed->osborn_secured || feed->osborn_index_enabled) {
			mutex_unlock(&demux->mutex);
			return -EOPNOTSUPP;
		}
	}
#endif
	if ((ret = demux->start_feed(feed)) < 0) {
		mutex_unlock(&demux->mutex);
		return ret;
	}

	spin_lock_irq(&demux->lock);
	ts_feed->is_filtering = 1;
	feed->state = DMX_STATE_GO;
	spin_unlock_irq(&demux->lock);
	mutex_unlock(&demux->mutex);

	return 0;
}

static int dmx_ts_feed_stop_filtering(struct dmx_ts_feed *ts_feed)
{
	struct dvb_demux_feed *feed = (struct dvb_demux_feed *)ts_feed;
	struct dvb_demux *demux = feed->demux;
	int ret;

	mutex_lock(&demux->mutex);

	if (feed->state < DMX_STATE_GO) {
		mutex_unlock(&demux->mutex);
		return -EINVAL;
	}

	if (!demux->stop_feed) {
		mutex_unlock(&demux->mutex);
		return -ENODEV;
	}

	ret = demux->stop_feed(feed);

	spin_lock_irq(&demux->lock);
	ts_feed->is_filtering = 0;
	feed->state = DMX_STATE_ALLOCATED;
	spin_unlock_irq(&demux->lock);
	mutex_unlock(&demux->mutex);

	return ret;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dmx_ts_set_video_codec(struct dmx_ts_feed *ts, u32 codec)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO || codec > OSBORN_DMX_VIDEO_CODEC_VC1)
		return -EINVAL;
	feed->video_codec = codec;
	return 0;
}

static int dmx_ts_set_tsp_out_format(struct dmx_ts_feed *ts, u32 format)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO || format > OSBORN_DMX_TSP_FORMAT_192_HEAD)
		return -EINVAL;
	ts->osborn_out_format = format;
	return 0;
}

static int dmx_ts_set_secure_mode(struct dmx_ts_feed *ts, struct osborn_dmx_secure_mode *mode)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO)
		return -EBUSY;
	if (mode->is_secured)
		return -EOPNOTSUPP;
	feed->osborn_secured = false;
	return 0;
}

static int dmx_ts_set_idx_params(struct dmx_ts_feed *ts,
				 struct osborn_dmx_indexing_params *params)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (params->pid != feed->pid)
		return -EINVAL;
	/* The software backend does not yet have a pattern index queue. */
	if (params->enable)
		return -EOPNOTSUPP;
	feed->idx_params = *params;
	feed->osborn_index_enabled = false;
	return 0;
}

static int dmx_ts_feed_decoder_buff_status(struct dmx_ts_feed *ts,
					   struct osborn_dmx_buffer_status *status)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state != DMX_STATE_GO || !(feed->ts_type & TS_DECODER))
		return -EINVAL;
	if (!feed->demux->decoder_buffer_status)
		return -ENODEV;
	return feed->demux->decoder_buffer_status(feed, status);
}

static int dmx_ts_feed_reuse_decoder_buffer(struct dmx_ts_feed *ts, int cookie)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state != DMX_STATE_GO || !(feed->ts_type & TS_DECODER))
		return -EINVAL;
	if (!feed->demux->reuse_decoder_buffer)
		return -ENODEV;
	return feed->demux->reuse_decoder_buffer(feed, cookie);
}

static int dvbdmx_ts_insertion_insert_buffer(struct dmx_ts_feed *ts, char *data, size_t size)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(spinlock_irqsave)(&feed->demux->lock);
	if (!ts->is_filtering)
		return 0;
	if (!data || !size || size > INT_MAX || feed->osborn_secured ||
	    !(feed->ts_type & TS_PACKET) || (feed->ts_type & TS_PAYLOAD_ONLY))
		return -EINVAL;
	return feed->cb.ts((u8 *)data, size, NULL, 0, ts, &feed->buffer_flags);
}

static int dvbdmx_ts_flush_buffer(struct dmx_ts_feed *ts, size_t length)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);
	struct dvb_demux *demux = feed->demux;

	guard(mutex)(&demux->mutex);
	spin_lock_irq(&demux->lock);
	feed->pusi_seen = false;
	feed->first_cc = true;
	feed->peslen = 0;
	feed->pes_tei_counter = 0;
	feed->pes_cont_err_counter = 0;
	feed->pes_ts_packets_num = 0;
	spin_unlock_irq(&demux->lock);
	if ((feed->ts_type & TS_DECODER) && demux->flush_decoder_buffer)
		return demux->flush_decoder_buffer(feed, length);
	return 0;
}

static int dmx_ts_feed_data_ready_cb(struct dmx_ts_feed *ts, dmx_ts_data_ready_cb callback)
{
	struct dvb_demux_feed *feed = container_of(ts, struct dvb_demux_feed, feed.ts);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO)
		return -EINVAL;
	feed->data_ready_cb.ts = callback;
	return 0;
}

static int dmx_section_feed_data_ready_cb(struct dmx_section_feed *sec,
					  dmx_section_data_ready_cb callback)
{
	struct dvb_demux_feed *feed = container_of(sec, struct dvb_demux_feed, feed.sec);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO)
		return -EINVAL;
	feed->data_ready_cb.sec = callback;
	return 0;
}

static int dmx_section_set_secure_mode(struct dmx_section_feed *sec,
				       struct osborn_dmx_secure_mode *mode)
{
	struct dvb_demux_feed *feed = container_of(sec, struct dvb_demux_feed, feed.sec);

	guard(mutex)(&feed->demux->mutex);
	if (feed->state == DMX_STATE_GO)
		return -EBUSY;
	feed->osborn_secured = !!mode->is_secured;
	return 0;
}

static int dvbdmx_set_cipher_ops(struct dvb_demux_feed *feed,
				 struct osborn_dmx_cipher_operations *ops)
{
	struct dvb_demux *demux = feed->demux;
	int ret = 0;

	if (mutex_lock_interruptible(&demux->mutex))
		return -ERESTARTSYS;
	if (ops->pid != feed->pid ||
	    ops->operations_count > OSBORN_DMX_MAX_CIPHER_OPERATIONS_COUNT)
		ret = -EINVAL;
	else if (ops->operations_count && (!feed->osborn_secured || !demux->set_cipher_op))
		ret = -EOPNOTSUPP;
	else if (feed->state == DMX_STATE_GO && demux->set_cipher_op)
		ret = demux->set_cipher_op(feed, ops);
	if (!ret)
		feed->cipher_ops = *ops;
	mutex_unlock(&demux->mutex);
	return ret;
}

static int dmx_section_set_cipher_ops(struct dmx_section_feed *sec,
				      struct osborn_dmx_cipher_operations *ops)
{
	return dvbdmx_set_cipher_ops(container_of(sec, struct dvb_demux_feed, feed.sec), ops);
}

static int dmx_ts_set_cipher_ops(struct dmx_ts_feed *ts, struct osborn_dmx_cipher_operations *ops)
{
	return dvbdmx_set_cipher_ops(container_of(ts, struct dvb_demux_feed, feed.ts), ops);
}

static int dvbdmx_feed_oob_cmd(struct dvb_demux_feed *feed,
			       struct osborn_dmx_oob_command *cmd)
{
	struct dvb_demux_filter *f;
	struct dmx_data_ready data = {};
	int ret = 0;

	guard(mutex)(&feed->demux->mutex);
	if (feed->state != DMX_STATE_GO)
		return -EINVAL;
	if (feed->osborn_secured) {
		if (!feed->demux->oob_command)
			return -EOPNOTSUPP;
		return feed->demux->oob_command(feed, cmd);
	}
	switch (cmd->type) {
	case OSBORN_DMX_OOB_CMD_EOS:
		data.status = DMX_OK_EOS;
		break;
	case OSBORN_DMX_OOB_CMD_MARKER:
		data.status = DMX_OK_MARKER;
		data.marker.id = cmd->params.marker.id;
		break;
	default:
		return -EINVAL;
	}

	if (feed->type == DMX_TYPE_TS) {
		if (!feed->data_ready_cb.ts)
			return -EOPNOTSUPP;
		return feed->data_ready_cb.ts(&feed->feed.ts, &data);
	}

	if (!feed->data_ready_cb.sec)
		return -EOPNOTSUPP;
	for (f = feed->filter; f; f = f->next) {
		int err = feed->data_ready_cb.sec(&f->filter, &data);

		if (!ret)
			ret = err;
	}
	return ret;
}

static int dvbdmx_section_feed_oob_cmd(struct dmx_section_feed *sec,
				       struct osborn_dmx_oob_command *cmd)
{
	return dvbdmx_feed_oob_cmd(container_of(sec, struct dvb_demux_feed, feed.sec), cmd);
}

static int dvbdmx_ts_feed_oob_cmd(struct dmx_ts_feed *ts, struct osborn_dmx_oob_command *cmd)
{
	return dvbdmx_feed_oob_cmd(container_of(ts, struct dvb_demux_feed, feed.ts), cmd);
}
#endif

static int dvbdmx_allocate_ts_feed(struct dmx_demux *dmx,
				   struct dmx_ts_feed **ts_feed,
				   dmx_ts_cb callback)
{
	struct dvb_demux *demux = (struct dvb_demux *)dmx;
	struct dvb_demux_feed *feed;

	if (mutex_lock_interruptible(&demux->mutex))
		return -ERESTARTSYS;

	if (!(feed = dvb_dmx_feed_alloc(demux))) {
		mutex_unlock(&demux->mutex);
		return -EBUSY;
	}

	feed->type = DMX_TYPE_TS;
	feed->cb.ts = callback;
	feed->demux = demux;
	feed->pid = 0xffff;
	feed->peslen = 0xfffa;
	feed->buffer_flags = 0;

	(*ts_feed) = &feed->feed.ts;
	(*ts_feed)->parent = dmx;
	(*ts_feed)->priv = NULL;
	(*ts_feed)->is_filtering = 0;
	(*ts_feed)->start_filtering = dmx_ts_feed_start_filtering;
	(*ts_feed)->stop_filtering = dmx_ts_feed_stop_filtering;
	(*ts_feed)->set = dmx_ts_feed_set;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	feed->ts_type = 0;
	feed->pes_type = DMX_PES_OTHER;
	feed->data_ready_cb.ts = NULL;
	feed->cipher_ops = (struct osborn_dmx_cipher_operations){};
	(*ts_feed)->buffer = (struct data_buffer){};
	(*ts_feed)->decoder_buffers = NULL;
	feed->video_codec = OSBORN_DMX_VIDEO_CODEC_MPEG2;
	feed->idx_params = (struct osborn_dmx_indexing_params){};
	feed->osborn_secured = false;
	feed->osborn_index_enabled = false;
	(*ts_feed)->set_video_codec = dmx_ts_set_video_codec;
	(*ts_feed)->set_idx_params = dmx_ts_set_idx_params;
	(*ts_feed)->set_tsp_out_format = dmx_ts_set_tsp_out_format;
	(*ts_feed)->set_secure_mode = dmx_ts_set_secure_mode;
	(*ts_feed)->get_decoder_buff_status = dmx_ts_feed_decoder_buff_status;
	(*ts_feed)->reuse_decoder_buffer = dmx_ts_feed_reuse_decoder_buffer;
	(*ts_feed)->notify_data_read = NULL;
	(*ts_feed)->ts_insertion_init = NULL;
	(*ts_feed)->ts_insertion_terminate = NULL;
	(*ts_feed)->ts_insertion_insert_buffer = dvbdmx_ts_insertion_insert_buffer;
	(*ts_feed)->flush_buffer = dvbdmx_ts_flush_buffer;
	(*ts_feed)->data_ready_cb = dmx_ts_feed_data_ready_cb;
	(*ts_feed)->oob_command = dvbdmx_ts_feed_oob_cmd;
	(*ts_feed)->set_cipher_ops = dmx_ts_set_cipher_ops;
	(*ts_feed)->get_scrambling_bits = osborn_ts_scrambling;
	(*ts_feed)->osborn_status = NULL;
	(*ts_feed)->osborn_out_format = OSBORN_DMX_TSP_FORMAT_188;
	feed->first_cc = true;
	/* The MPQ start_feed hook suppresses a partial first PES. */
	feed->pusi_seen = demux->osborn;
	feed->scrambling_bits = 0;
	if (demux->osborn) {
		feed->cc = 0;
		feed->peslen = 0;
		feed->pes_tei_counter = 0;
		feed->pes_cont_err_counter = 0;
		feed->pes_ts_packets_num = 0;
		feed->osborn_out_format = OSBORN_DMX_TSP_FORMAT_188;
	}
#endif

	if (!(feed->filter = dvb_dmx_filter_alloc(demux))) {
		feed->state = DMX_STATE_FREE;
		mutex_unlock(&demux->mutex);
		return -EBUSY;
	}

	feed->filter->type = DMX_TYPE_TS;
	feed->filter->feed = feed;
	feed->filter->state = DMX_STATE_READY;

	mutex_unlock(&demux->mutex);

	return 0;
}

static int dvbdmx_release_ts_feed(struct dmx_demux *dmx,
				  struct dmx_ts_feed *ts_feed)
{
	struct dvb_demux *demux = (struct dvb_demux *)dmx;
	struct dvb_demux_feed *feed = (struct dvb_demux_feed *)ts_feed;

	mutex_lock(&demux->mutex);

	if (feed->state == DMX_STATE_FREE) {
		mutex_unlock(&demux->mutex);
		return -EINVAL;
	}

	feed->state = DMX_STATE_FREE;
	feed->filter->state = DMX_STATE_FREE;

	dvb_demux_feed_del(feed);

	feed->pid = 0xffff;
	ts_feed->priv = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	ts_feed->buffer = (struct data_buffer){};
	ts_feed->decoder_buffers = NULL;
	feed->data_ready_cb.ts = NULL;
#endif

	if (feed->ts_type & TS_DECODER && feed->pes_type < DMX_PES_OTHER)
		demux->pesfilter[feed->pes_type] = NULL;

	mutex_unlock(&demux->mutex);
	return 0;
}

/******************************************************************************
 * dmx_section_feed API calls
 ******************************************************************************/

static int dmx_section_feed_allocate_filter(struct dmx_section_feed *feed,
					    struct dmx_section_filter **filter)
{
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdemux = dvbdmxfeed->demux;
	struct dvb_demux_filter *dvbdmxfilter;

	if (mutex_lock_interruptible(&dvbdemux->mutex))
		return -ERESTARTSYS;

	dvbdmxfilter = dvb_dmx_filter_alloc(dvbdemux);
	if (!dvbdmxfilter) {
		mutex_unlock(&dvbdemux->mutex);
		return -EBUSY;
	}

	spin_lock_irq(&dvbdemux->lock);
	*filter = &dvbdmxfilter->filter;
	(*filter)->parent = feed;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	(*filter)->buffer = (struct data_buffer){};
#endif
	(*filter)->priv = NULL;
	dvbdmxfilter->feed = dvbdmxfeed;
	dvbdmxfilter->type = DMX_TYPE_SEC;
	dvbdmxfilter->state = DMX_STATE_READY;
	dvbdmxfilter->next = dvbdmxfeed->filter;
	dvbdmxfeed->filter = dvbdmxfilter;
	spin_unlock_irq(&dvbdemux->lock);

	mutex_unlock(&dvbdemux->mutex);
	return 0;
}

static int dmx_section_feed_set(struct dmx_section_feed *feed,
				u16 pid, int check_crc)
{
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdmx = dvbdmxfeed->demux;

	if (pid > 0x1fff)
		return -EINVAL;

	if (mutex_lock_interruptible(&dvbdmx->mutex))
		return -ERESTARTSYS;

	dvb_demux_feed_add(dvbdmxfeed);

	dvbdmxfeed->pid = pid;
	dvbdmxfeed->feed.sec.check_crc = check_crc;

	dvbdmxfeed->state = DMX_STATE_READY;
	mutex_unlock(&dvbdmx->mutex);
	return 0;
}

static void prepare_secfilters(struct dvb_demux_feed *dvbdmxfeed)
{
	int i;
	struct dvb_demux_filter *f;
	struct dmx_section_filter *sf;
	u8 mask, mode, doneq;

	if (!(f = dvbdmxfeed->filter))
		return;
	do {
		sf = &f->filter;
		doneq = false;
		for (i = 0; i < DVB_DEMUX_MASK_MAX; i++) {
			mode = sf->filter_mode[i];
			mask = sf->filter_mask[i];
			f->maskandmode[i] = mask & mode;
			doneq |= f->maskandnotmode[i] = mask & ~mode;
		}
		f->doneq = doneq ? true : false;
	} while ((f = f->next));
}

static int dmx_section_feed_start_filtering(struct dmx_section_feed *feed)
{
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdmx = dvbdmxfeed->demux;
	int ret;

	if (mutex_lock_interruptible(&dvbdmx->mutex))
		return -ERESTARTSYS;

	if (feed->is_filtering) {
		mutex_unlock(&dvbdmx->mutex);
		return -EBUSY;
	}

	if (!dvbdmxfeed->filter) {
		mutex_unlock(&dvbdmx->mutex);
		return -EINVAL;
	}

	dvbdmxfeed->feed.sec.tsfeedp = 0;
	dvbdmxfeed->feed.sec.secbuf = dvbdmxfeed->feed.sec.secbuf_base;
	dvbdmxfeed->feed.sec.secbufp = 0;
	dvbdmxfeed->feed.sec.seclen = 0;
	dvbdmxfeed->pusi_seen = false;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dvbdmx->osborn && (dvbdmxfeed->osborn_secured ||
				dvbdmxfeed->osborn_index_enabled ||
				dvbdmxfeed->osborn_out_format != OSBORN_DMX_TSP_FORMAT_188)) {
		mutex_unlock(&dvbdmx->mutex);
		return -EOPNOTSUPP;
	}
	dvbdmxfeed->first_cc = true;
	dvbdmxfeed->scrambling_bits = 0;
#endif

	if (!dvbdmx->start_feed) {
		mutex_unlock(&dvbdmx->mutex);
		return -ENODEV;
	}

	prepare_secfilters(dvbdmxfeed);

	if ((ret = dvbdmx->start_feed(dvbdmxfeed)) < 0) {
		mutex_unlock(&dvbdmx->mutex);
		return ret;
	}

	spin_lock_irq(&dvbdmx->lock);
	feed->is_filtering = 1;
	dvbdmxfeed->state = DMX_STATE_GO;
	spin_unlock_irq(&dvbdmx->lock);

	mutex_unlock(&dvbdmx->mutex);
	return 0;
}

static int dmx_section_feed_stop_filtering(struct dmx_section_feed *feed)
{
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdmx = dvbdmxfeed->demux;
	int ret;

	mutex_lock(&dvbdmx->mutex);

	if (!dvbdmx->stop_feed) {
		mutex_unlock(&dvbdmx->mutex);
		return -ENODEV;
	}

	if (dvbdmxfeed->state < DMX_STATE_GO) {
		mutex_unlock(&dvbdmx->mutex);
		return -EINVAL;
	}

	ret = dvbdmx->stop_feed(dvbdmxfeed);

	spin_lock_irq(&dvbdmx->lock);
	dvbdmxfeed->state = DMX_STATE_READY;
	feed->is_filtering = 0;
	spin_unlock_irq(&dvbdmx->lock);

	mutex_unlock(&dvbdmx->mutex);
	return ret;
}

static int dmx_section_feed_release_filter(struct dmx_section_feed *feed,
					   struct dmx_section_filter *filter)
{
	struct dvb_demux_filter *dvbdmxfilter = (struct dvb_demux_filter *)filter, *f;
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdmx = dvbdmxfeed->demux;

	mutex_lock(&dvbdmx->mutex);

	if (dvbdmxfilter->feed != dvbdmxfeed) {
		mutex_unlock(&dvbdmx->mutex);
		return -EINVAL;
	}

	if (feed->is_filtering) {
		/* release dvbdmx->mutex as far as it is
		   acquired by stop_filtering() itself */
		mutex_unlock(&dvbdmx->mutex);
		feed->stop_filtering(feed);
		mutex_lock(&dvbdmx->mutex);
	}

	spin_lock_irq(&dvbdmx->lock);
	f = dvbdmxfeed->filter;

	if (f == dvbdmxfilter) {
		dvbdmxfeed->filter = dvbdmxfilter->next;
	} else {
		while (f->next != dvbdmxfilter)
			f = f->next;
		f->next = f->next->next;
	}

	filter->priv = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	filter->buffer = (struct data_buffer){};
#endif
	dvbdmxfilter->state = DMX_STATE_FREE;
	spin_unlock_irq(&dvbdmx->lock);
	mutex_unlock(&dvbdmx->mutex);
	return 0;
}

static int dvbdmx_allocate_section_feed(struct dmx_demux *demux,
					struct dmx_section_feed **feed,
					dmx_section_cb callback)
{
	struct dvb_demux *dvbdmx = (struct dvb_demux *)demux;
	struct dvb_demux_feed *dvbdmxfeed;

	if (mutex_lock_interruptible(&dvbdmx->mutex))
		return -ERESTARTSYS;

	if (!(dvbdmxfeed = dvb_dmx_feed_alloc(dvbdmx))) {
		mutex_unlock(&dvbdmx->mutex);
		return -EBUSY;
	}

	dvbdmxfeed->type = DMX_TYPE_SEC;
	dvbdmxfeed->cb.sec = callback;
	dvbdmxfeed->demux = dvbdmx;
	dvbdmxfeed->pid = 0xffff;
	dvbdmxfeed->buffer_flags = 0;
	dvbdmxfeed->feed.sec.secbuf = dvbdmxfeed->feed.sec.secbuf_base;
	dvbdmxfeed->feed.sec.secbufp = dvbdmxfeed->feed.sec.seclen = 0;
	dvbdmxfeed->feed.sec.tsfeedp = 0;
	dvbdmxfeed->filter = NULL;

	(*feed) = &dvbdmxfeed->feed.sec;
	(*feed)->is_filtering = 0;
	(*feed)->parent = demux;
	(*feed)->priv = NULL;

	(*feed)->set = dmx_section_feed_set;
	(*feed)->allocate_filter = dmx_section_feed_allocate_filter;
	(*feed)->start_filtering = dmx_section_feed_start_filtering;
	(*feed)->stop_filtering = dmx_section_feed_stop_filtering;
	(*feed)->release_filter = dmx_section_feed_release_filter;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dvbdmxfeed->data_ready_cb.sec = NULL;
	dvbdmxfeed->cipher_ops = (struct osborn_dmx_cipher_operations){};
	(*feed)->data_ready_cb = dmx_section_feed_data_ready_cb;
	(*feed)->notify_data_read = NULL;
	(*feed)->set_secure_mode = dmx_section_set_secure_mode;
	(*feed)->set_cipher_ops = dmx_section_set_cipher_ops;
	(*feed)->oob_command = dvbdmx_section_feed_oob_cmd;
	(*feed)->flush_buffer = NULL;
	(*feed)->get_scrambling_bits = osborn_sec_scrambling;
	dvbdmxfeed->osborn_secured = false;
	dvbdmxfeed->osborn_index_enabled = false;
	dvbdmxfeed->osborn_out_format = OSBORN_DMX_TSP_FORMAT_188;
	dvbdmxfeed->scrambling_bits = 0;
	(*feed)->osborn_crc_error = NULL;
	(*feed)->osborn_status = NULL;
#endif

	mutex_unlock(&dvbdmx->mutex);
	return 0;
}

static int dvbdmx_release_section_feed(struct dmx_demux *demux,
				       struct dmx_section_feed *feed)
{
	struct dvb_demux_feed *dvbdmxfeed = (struct dvb_demux_feed *)feed;
	struct dvb_demux *dvbdmx = (struct dvb_demux *)demux;

	mutex_lock(&dvbdmx->mutex);

	if (dvbdmxfeed->state == DMX_STATE_FREE) {
		mutex_unlock(&dvbdmx->mutex);
		return -EINVAL;
	}
	feed->priv = NULL;
	dvbdmxfeed->state = DMX_STATE_FREE;

	dvb_demux_feed_del(dvbdmxfeed);

	dvbdmxfeed->pid = 0xffff;

	mutex_unlock(&dvbdmx->mutex);
	return 0;
}

/******************************************************************************
 * dvb_demux kernel data API calls
 ******************************************************************************/

static int dvbdmx_open(struct dmx_demux *demux)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	if (dvbdemux->users >= MAX_DVB_DEMUX_USERS)
		return -EUSERS;

	dvbdemux->users++;
	return 0;
}

static int dvbdmx_close(struct dmx_demux *demux)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	if (dvbdemux->users == 0)
		return -ENODEV;

	dvbdemux->users--;
	//FIXME: release any unneeded resources if users==0
	return 0;
}

#ifdef CONFIG_DVB_OSBORN_COMPAT
static int dvbdmx_set_tsp_format(struct dmx_demux *dmx, u32 format)
{
	struct dvb_demux *demux = container_of(dmx, struct dvb_demux, dmx);
	static const u16 sizes[] = { 188, 192, 192, 204 };

	if (format >= ARRAY_SIZE(sizes))
		return -EINVAL;
	mutex_lock(&demux->mutex);
	spin_lock_irq(&demux->lock);
	if (demux->tsp_format != format) {
		demux->tsbufp = 0;
		demux->ts192_pos = 0;
		demux->tsp_format = format;
		demux->ts_packet_size = sizes[format];
	}
	spin_unlock_irq(&demux->lock);
	mutex_unlock(&demux->mutex);
	return 0;
}

static int dvbdmx_get_tsp_size(struct dmx_demux *dmx)
{
	struct dvb_demux *demux = container_of(dmx, struct dvb_demux, dmx);

	return READ_ONCE(demux->ts_packet_size);
}

/* DVR writes may split the 4-byte timestamp or the TS payload anywhere. */
static void osborn_dmx_swfilter_192(struct dvb_demux *demux, const u8 *data,
				    size_t count)
{
	size_t head = demux->tsp_format == OSBORN_DMX_TSP_FORMAT_192_HEAD ?
		      DVB_OSBORN_TIMESTAMP_LEN : 0;
	u8 *pkt = demux->ts192;
	size_t pos = demux->ts192_pos;

	while (count) {
		size_t n = min(count, sizeof(demux->ts192) - pos);

		memcpy(pkt + pos, data, n);
		data += n;
		count -= n;
		pos += n;
		if (pos < sizeof(demux->ts192))
			break;
		if (pkt[head] == 0x47) {
			unsigned long flags;

			spin_lock_irqsave(&demux->lock, flags);
			dvb_dmx_swfilter_packet(demux, pkt + head,
						head ? pkt : pkt + 188);
			spin_unlock_irqrestore(&demux->lock, flags);
			pos = 0;
		} else {
			const u8 *sync = memchr(pkt + head + 1, 0x47, pos - head - 1);
			size_t skip = sync ? sync - pkt - head : pos - head;

			pos -= skip;
			memmove(pkt, pkt + skip, pos);
		}
	}
	demux->ts192_pos = pos;
}

static int dvbdmx_write_cancel(struct dmx_demux *dmx)
{
	struct dvb_demux *demux = container_of(dmx, struct dvb_demux, dmx);
	struct dvb_demux_feed *feed;

	guard(spinlock_irqsave)(&demux->lock);
	WRITE_ONCE(demux->sw_filter_abort, true);
	demux->tsbufp = 0;
	demux->ts192_pos = 0;
	if (demux->decoder_fullness_abort)
		list_for_each_entry(feed, &demux->feed_list, list_head)
			if (feed->state == DMX_STATE_GO && feed->type == DMX_TYPE_TS &&
			    (feed->ts_type & TS_DECODER))
				demux->decoder_fullness_abort(feed);
	return 0;
}

/* The MPQ software frontend is persistent across reader/writer sessions. */
void dvb_dmx_osborn_reset_input(struct dmx_demux *dmx)
{
	struct dvb_demux *demux = container_of(dmx, struct dvb_demux, dmx);

	if (!demux->osborn)
		return;
	guard(spinlock_irqsave)(&demux->lock);
	demux->tsbufp = 0;
	demux->ts192_pos = 0;
	WRITE_ONCE(demux->sw_filter_abort, false);
}

static int dvbdmx_set_playback_mode(struct dmx_demux *dmx, u32 mode,
				    dmx_ts_fullness ts, dmx_section_fullness sec)
{
	struct dvb_demux *demux = container_of(dmx, struct dvb_demux, dmx);

	if (mode != OSBORN_DMX_PB_MODE_PUSH)
		return -EOPNOTSUPP;
	guard(mutex)(&demux->mutex);
	demux->playback_mode = mode;
	demux->buffer_ctrl.ts = ts;
	demux->buffer_ctrl.sec = sec;
	return 0;
}
#endif

static int dvbdmx_write_kernel(struct dmx_demux *demux, const u8 *buf, size_t count)
{
	struct dvb_demux *dvbdemux = container_of(demux, struct dvb_demux, dmx);

	if (!buf || count > INT_MAX)
		return -EINVAL;
	if (mutex_lock_interruptible(&dvbdemux->mutex))
		return -ERESTARTSYS;
	if (!demux->frontend || demux->frontend->source != DMX_MEMORY_FE) {
		mutex_unlock(&dvbdemux->mutex);
		return -EINVAL;
	}
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (demux->dvr_input_protected || READ_ONCE(dvbdemux->sw_filter_abort)) {
		mutex_unlock(&dvbdemux->mutex);
		return -EINVAL;
	}
	if (dvbdemux->osborn && dvbdemux->ts_packet_size == 192) {
		u64 start = osborn_measure_start(dvbdemux);

		osborn_dmx_swfilter_192(dvbdemux, buf, count);
		if (start)
			atomic64_add(ktime_get_ns() - start, &dvbdemux->osborn_process_ns);
	} else if (dvbdemux->osborn && dvbdemux->ts_packet_size == 204)
		dvb_dmx_swfilter_204(dvbdemux, buf, count);
	else
#endif
		dvb_dmx_swfilter(dvbdemux, buf, count);
	mutex_unlock(&dvbdemux->mutex);
	return count;
}

/* Preserve the user pointer contract for existing non-MPQ adapters. */
static int dvbdmx_write(struct dmx_demux *demux, const char __user *buf, size_t count)
{
	void *p;
	int ret;

	if (!demux->frontend || demux->frontend->source != DMX_MEMORY_FE)
		return -EINVAL;
	p = memdup_user(buf, count);
	if (IS_ERR(p))
		return PTR_ERR(p);
	ret = dvbdmx_write_kernel(demux, p, count);
	kfree(p);
	if (ret >= 0 && signal_pending(current))
		return -EINTR;
	return ret;
}

static int dvbdmx_add_frontend(struct dmx_demux *demux,
			       struct dmx_frontend *frontend)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;
	struct list_head *head = &dvbdemux->frontend_list;

	list_add(&(frontend->connectivity_list), head);

	return 0;
}

static int dvbdmx_remove_frontend(struct dmx_demux *demux,
				  struct dmx_frontend *frontend)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;
	struct list_head *pos, *n, *head = &dvbdemux->frontend_list;

	list_for_each_safe(pos, n, head) {
		if (DMX_FE_ENTRY(pos) == frontend) {
			list_del(pos);
			return 0;
		}
	}

	return -ENODEV;
}

static struct list_head *dvbdmx_get_frontends(struct dmx_demux *demux)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	if (list_empty(&dvbdemux->frontend_list))
		return NULL;

	return &dvbdemux->frontend_list;
}

static int dvbdmx_connect_frontend(struct dmx_demux *demux,
				   struct dmx_frontend *frontend)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	if (demux->frontend)
		return -EINVAL;

	mutex_lock(&dvbdemux->mutex);

	demux->frontend = frontend;
	mutex_unlock(&dvbdemux->mutex);
	return 0;
}

static int dvbdmx_disconnect_frontend(struct dmx_demux *demux)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	mutex_lock(&dvbdemux->mutex);

	demux->frontend = NULL;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	if (dvbdemux->osborn) {
		/* A new writer must not inherit the previous partial packet. */
		spin_lock_irq(&dvbdemux->lock);
		WRITE_ONCE(dvbdemux->sw_filter_abort, false);
		dvbdemux->ts192_pos = 0;
		dvbdemux->tsbufp = 0;
		spin_unlock_irq(&dvbdemux->lock);
	}
#endif
	mutex_unlock(&dvbdemux->mutex);
	return 0;
}

static int dvbdmx_get_pes_pids(struct dmx_demux *demux, u16 * pids)
{
	struct dvb_demux *dvbdemux = (struct dvb_demux *)demux;

	memcpy(pids, dvbdemux->pids, 5 * sizeof(u16));
	return 0;
}

int dvb_dmx_init(struct dvb_demux *dvbdemux)
{
	int i;
	struct dmx_demux *dmx = &dvbdemux->dmx;

	dvbdemux->cnt_storage = NULL;
	dvbdemux->users = 0;
	dvbdemux->filter = vmalloc(array_size(sizeof(struct dvb_demux_filter),
					      dvbdemux->filternum));

	if (!dvbdemux->filter)
		return -ENOMEM;

	dvbdemux->feed = vmalloc(array_size(sizeof(struct dvb_demux_feed),
					    dvbdemux->feednum));
	if (!dvbdemux->feed) {
		vfree(dvbdemux->filter);
		dvbdemux->filter = NULL;
		return -ENOMEM;
	}
	for (i = 0; i < dvbdemux->filternum; i++) {
		dvbdemux->filter[i].state = DMX_STATE_FREE;
		dvbdemux->filter[i].index = i;
	}
	for (i = 0; i < dvbdemux->feednum; i++) {
		dvbdemux->feed[i].state = DMX_STATE_FREE;
		dvbdemux->feed[i].index = i;
	}

	dvbdemux->cnt_storage = vmalloc(MAX_PID + 1);
	if (!dvbdemux->cnt_storage)
		pr_warn("Couldn't allocate memory for TS/TEI check. Disabling it\n");

	INIT_LIST_HEAD(&dvbdemux->frontend_list);

	for (i = 0; i < DMX_PES_OTHER; i++) {
		dvbdemux->pesfilter[i] = NULL;
		dvbdemux->pids[i] = 0xffff;
	}

	INIT_LIST_HEAD(&dvbdemux->feed_list);

	dvbdemux->playing = 0;
	dvbdemux->recording = 0;
	dvbdemux->tsbufp = 0;

	if (!dvbdemux->check_crc32)
		dvbdemux->check_crc32 = dvb_dmx_crc32;

	if (!dvbdemux->memcopy)
		dvbdemux->memcopy = dvb_dmx_memcopy;

	dmx->frontend = NULL;
	dmx->priv = dvbdemux;
	dmx->open = dvbdmx_open;
	dmx->close = dvbdmx_close;
	dmx->write = dvbdmx_write;
	dmx->allocate_ts_feed = dvbdmx_allocate_ts_feed;
	dmx->release_ts_feed = dvbdmx_release_ts_feed;
	dmx->allocate_section_feed = dvbdmx_allocate_section_feed;
	dmx->release_section_feed = dvbdmx_release_section_feed;

	dmx->add_frontend = dvbdmx_add_frontend;
	dmx->remove_frontend = dvbdmx_remove_frontend;
	dmx->get_frontends = dvbdmx_get_frontends;
	dmx->connect_frontend = dvbdmx_connect_frontend;
	dmx->disconnect_frontend = dvbdmx_disconnect_frontend;
	dmx->get_pes_pids = dvbdmx_get_pes_pids;
#ifdef CONFIG_DVB_OSBORN_COMPAT
	dvbdemux->osborn = of_machine_is_compatible("smartisan,osborn");
	dmx->debugfs_demux_dir = NULL;
	dmx->dvr_input = (struct data_buffer){};
	dmx->dvr_input_protected = false;
	dmx->write_kernel = dvbdmx_write_kernel;
	dmx->write_cancel = dvbdmx_write_cancel;
	dmx->set_playback_mode = dvbdmx_set_playback_mode;
	dmx->map_buffer = NULL;
	dmx->unmap_buffer = NULL;
	dvbdemux->sw_filter_abort = false;
	dvbdemux->playback_mode = OSBORN_DMX_PB_MODE_PUSH;
	dvbdemux->buffer_ctrl.ts = NULL;
	dvbdemux->buffer_ctrl.sec = NULL;
	dvbdemux->set_cipher_op = NULL;
	dvbdemux->oob_command = NULL;
	dvbdemux->decoder_fullness_abort = NULL;
	dvbdemux->decoder_buffer_status = NULL;
	dvbdemux->reuse_decoder_buffer = NULL;
	dvbdemux->flush_decoder_buffer = NULL;
	atomic64_set(&dvbdemux->osborn_crc_ns, 0);
	atomic64_set(&dvbdemux->osborn_process_ns, 0);
	dvbdemux->tsp_format = OSBORN_DMX_TSP_FORMAT_188;
	dvbdemux->ts_packet_size = 188;
	dvbdemux->ts192_pos = 0;
	dmx->set_tsp_format = dvbdmx_set_tsp_format;
	dmx->get_tsp_size = dvbdmx_get_tsp_size;
#endif

	mutex_init(&dvbdemux->mutex);
	spin_lock_init(&dvbdemux->lock);

	return 0;
}

EXPORT_SYMBOL(dvb_dmx_init);

void dvb_dmx_release(struct dvb_demux *dvbdemux)
{
	vfree(dvbdemux->cnt_storage);
	vfree(dvbdemux->filter);
	vfree(dvbdemux->feed);
}

EXPORT_SYMBOL(dvb_dmx_release);
