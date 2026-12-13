/*
 *  compress_offload.h - compress offload header definations
 *
 *  Copyright (C) 2011 Intel Corporation
 *  Authors:	Vinod Koul <vinod.koul@linux.intel.com>
 *		Pierre-Louis Bossart <pierre-louis.bossart@linux.intel.com>
 *  ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; version 2 of the License.
 *
 *  This program is distributed in the hope that it will be useful, but
 *  WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  59 Temple Place, Suite 330, Boston, MA 02111-1307 USA.
 *
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *
 */
#ifndef OSBORN44_COMPRESS_OFFLOAD_H
#define OSBORN44_COMPRESS_OFFLOAD_H

/* Wire definitions only. A decoder or ioctl still requires driver support. */
#include <linux/types.h>
#include <linux/ioctl.h>
#include <sound/asound.h>
#include <sound/osborn_compress_params.h>


#define OSBORN44_SNDRV_COMPRESS_VERSION SNDRV_PROTOCOL_VERSION(0, 1, 2)
/**
 * struct osborn44_snd_compressed_buffer - compressed buffer
 * @fragment_size: size of buffer fragment in bytes
 * @fragments: number of such fragments
 */
struct osborn44_snd_compressed_buffer {
	__u32 fragment_size;
	__u32 fragments;
} __attribute__((packed, aligned(4)));

/**
 * struct osborn44_snd_compr_params - compressed stream params
 * @buffer: buffer description
 * @codec: codec parameters
 * @no_wake_mode: dont wake on fragment elapsed
 */
struct osborn44_snd_compr_params {
	struct osborn44_snd_compressed_buffer buffer;
	struct osborn44_snd_codec codec;
	__u8 no_wake_mode;
} __attribute__((packed, aligned(4)));

/**
 * struct osborn44_snd_compr_tstamp - timestamp descriptor
 * @byte_offset: Byte offset in ring buffer to DSP
 * @copied_total: Total number of bytes copied from/to ring buffer to/by DSP
 * @pcm_frames: Frames decoded or encoded by DSP. This field will evolve by
 *	large steps and should only be used to monitor encoding/decoding
 *	progress. It shall not be used for timing estimates.
 * @pcm_io_frames: Frames rendered or received by DSP into a mixer or an audio
 * output/input. This field should be used for A/V sync or time estimates.
 * @sampling_rate: sampling rate of audio
 */
struct osborn44_snd_compr_tstamp {
	__u32 byte_offset;
	__u64 copied_total;
	__u32 pcm_frames;
	__u32 pcm_io_frames;
	__u32 sampling_rate;
	__u64 timestamp;
} __attribute__((packed, aligned(4)));

/**
 * struct osborn44_snd_compr_avail - avail descriptor
 * @avail: Number of bytes available in ring buffer for writing/reading
 * @tstamp: timestamp information
 */
struct osborn44_snd_compr_avail {
	__u64 avail;
	struct osborn44_snd_compr_tstamp tstamp;
} __attribute__((packed, aligned(4)));

enum osborn44_snd_compr_direction {
	OSBORN44_SND_COMPRESS_PLAYBACK = 0,
	OSBORN44_SND_COMPRESS_CAPTURE
};

/**
 * struct osborn44_snd_compr_caps - caps descriptor
 * @codecs: pointer to array of codecs
 * @direction: direction supported. Of type osborn44_snd_compr_direction
 * @min_fragment_size: minimum fragment supported by DSP
 * @max_fragment_size: maximum fragment supported by DSP
 * @min_fragments: min fragments supported by DSP
 * @max_fragments: max fragments supported by DSP
 * @num_codecs: number of codecs supported
 * @reserved: reserved field
 */
struct osborn44_snd_compr_caps {
	__u32 num_codecs;
	__u32 direction;
	__u32 min_fragment_size;
	__u32 max_fragment_size;
	__u32 min_fragments;
	__u32 max_fragments;
	__u32 codecs[OSBORN44_MAX_NUM_CODECS];
	__u32 reserved[11];
} __attribute__((packed, aligned(4)));

/**
 * struct osborn44_snd_compr_codec_caps - query capability of codec
 * @codec: codec for which capability is queried
 * @num_descriptors: number of codec descriptors
 * @descriptor: array of codec capability descriptor
 */
struct osborn44_snd_compr_codec_caps {
	__u32 codec;
	__u32 num_descriptors;
	struct osborn44_snd_codec_desc descriptor[OSBORN44_MAX_NUM_CODEC_DESCRIPTORS];
} __attribute__((packed, aligned(4)));

/**
 * struct osborn44_snd_compr_audio_info: compressed input audio information
 * @frame_size: legth of the encoded frame with valid data
 * @reserved: reserved for furture use
 */
struct osborn44_snd_compr_audio_info {
	__u32 frame_size;
	__u32 reserved[15];
} __attribute__((packed, aligned(4)));

/**
 * enum osborn44_sndrv_compress_encoder
 * @OSBORN44_SNDRV_COMPRESS_ENCODER_PADDING: no of samples appended by the encoder at the
 * end of the track
 * @OSBORN44_SNDRV_COMPRESS_ENCODER_DELAY: no of samples inserted by the encoder at the
 * beginning of the track
 */
enum osborn44_sndrv_compress_encoder {
	OSBORN44_SNDRV_COMPRESS_ENCODER_PADDING = 1,
	OSBORN44_SNDRV_COMPRESS_ENCODER_DELAY = 2,
	OSBORN44_SNDRV_COMPRESS_MIN_BLK_SIZE = 3,
	OSBORN44_SNDRV_COMPRESS_MAX_BLK_SIZE = 4,
};

/**
 * struct osborn44_snd_compr_metadata - compressed stream metadata
 * @key: key id
 * @value: key value
 */
struct osborn44_snd_compr_metadata {
	 __u32 key;
	 __u32 value[8];
} __attribute__((packed, aligned(4)));

/**
 * compress path ioctl definitions
 * OSBORN44_SNDRV_COMPRESS_GET_CAPS: Query capability of DSP
 * OSBORN44_SNDRV_COMPRESS_GET_CODEC_CAPS: Query capability of a codec
 * OSBORN44_SNDRV_COMPRESS_SET_PARAMS: Set codec and stream parameters
 * Note: only codec params can be changed runtime and stream params cant be
 * OSBORN44_SNDRV_COMPRESS_GET_PARAMS: Query codec params
 * OSBORN44_SNDRV_COMPRESS_TSTAMP: get the current timestamp value
 * OSBORN44_SNDRV_COMPRESS_AVAIL: get the current buffer avail value.
 * This also queries the tstamp properties
 * OSBORN44_SNDRV_COMPRESS_PAUSE: Pause the running stream
 * OSBORN44_SNDRV_COMPRESS_RESUME: resume a paused stream
 * OSBORN44_SNDRV_COMPRESS_START: Start a stream
 * OSBORN44_SNDRV_COMPRESS_STOP: stop a running stream, discarding ring buffer content
 * and the buffers currently with DSP
 * OSBORN44_SNDRV_COMPRESS_DRAIN: Play till end of buffers and stop after that
 * OSBORN44_SNDRV_COMPRESS_SET_NEXT_TRACK_PARAM: send codec specific data for the next
 * track in gapless
 * OSBORN44_SNDRV_COMPRESS_IOCTL_VERSION: Query the API version
 */
#define OSBORN44_SNDRV_COMPRESS_IOCTL_VERSION	_IOR('C', 0x00, int)
#define OSBORN44_SNDRV_COMPRESS_GET_CAPS		_IOWR('C', 0x10, struct osborn44_snd_compr_caps)
#define OSBORN44_SNDRV_COMPRESS_GET_CODEC_CAPS	_IOWR('C', 0x11,\
						struct osborn44_snd_compr_codec_caps)
#define OSBORN44_SNDRV_COMPRESS_SET_PARAMS	_IOW('C', 0x12, struct osborn44_snd_compr_params)
#define OSBORN44_SNDRV_COMPRESS_GET_PARAMS	_IOR('C', 0x13, struct osborn44_snd_codec)
#define OSBORN44_SNDRV_COMPRESS_SET_METADATA	_IOW('C', 0x14,\
						 struct osborn44_snd_compr_metadata)
#define OSBORN44_SNDRV_COMPRESS_GET_METADATA	_IOWR('C', 0x15,\
						 struct osborn44_snd_compr_metadata)
#define OSBORN44_SNDRV_COMPRESS_TSTAMP		_IOR('C', 0x20, struct osborn44_snd_compr_tstamp)
#define OSBORN44_SNDRV_COMPRESS_AVAIL		_IOR('C', 0x21, struct osborn44_snd_compr_avail)
#define OSBORN44_SNDRV_COMPRESS_PAUSE		_IO('C', 0x30)
#define OSBORN44_SNDRV_COMPRESS_RESUME		_IO('C', 0x31)
#define OSBORN44_SNDRV_COMPRESS_START		_IO('C', 0x32)
#define OSBORN44_SNDRV_COMPRESS_STOP		_IO('C', 0x33)
#define OSBORN44_SNDRV_COMPRESS_DRAIN		_IO('C', 0x34)
#define OSBORN44_SNDRV_COMPRESS_NEXT_TRACK	_IO('C', 0x35)
#define OSBORN44_SNDRV_COMPRESS_PARTIAL_DRAIN	_IO('C', 0x36)
#define OSBORN44_SNDRV_COMPRESS_SET_NEXT_TRACK_PARAM\
					_IOW('C', 0x80, union osborn44_snd_codec_options)
/*
 * TODO
 * 1. add mmap support
 *
 */
#define OSBORN44_SND_COMPR_TRIGGER_DRAIN 7 /*FIXME move this to pcm.h */
#define OSBORN44_SND_COMPR_TRIGGER_NEXT_TRACK 8
#define OSBORN44_SND_COMPR_TRIGGER_PARTIAL_DRAIN 9
#endif
