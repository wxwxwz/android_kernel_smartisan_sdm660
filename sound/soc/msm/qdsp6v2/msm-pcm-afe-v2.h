/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2012,2015-2016 The Linux Foundation. All rights reserved. */

#ifndef _MSM_PCM_AFE_H
#define _MSM_PCM_AFE_H

#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <sound/control.h>

struct afe_audio_client;
struct snd_pcm_substream;

struct pcm_afe_info {
	unsigned long dma_addr;
	struct snd_pcm_substream *substream;
	unsigned int pcm_irq_pos;       /* IRQ position */
	struct mutex lock;
	spinlock_t dsp_lock;
	u32 samp_rate;
	u32 channel_mode;
	u8 start;
	u32 dsp_cnt;
	u32 buf_phys;
	s32 mmap_flag;
	int prepared;
	struct hrtimer hrt;
	int poll_time;
	struct afe_audio_client *audio_client;
	wait_queue_head_t read_wait;
	atomic_t rec_bytes_avail;
	bool reset_event;
};

#define MSM_EXT(xname, fp_info, fp_get, fp_put, addr) \
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, \
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE, \
	.name = xname, \
	.info = fp_info, \
	.get = fp_get, .put = fp_put, \
	.private_value = addr, \
	}

#endif /*_MSM_PCM_AFE_H*/
