/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * U3ProKernel 4.4.21 compressed playback ABI. Use private conversion types:
 * e.g. the stock DTS codec numbers overlap upstream ALAC and APE.
 */
#ifndef __SOUND_CORE_OSBORN_COMPRESS_H
#define __SOUND_CORE_OSBORN_COMPRESS_H

#include <linux/of.h>

struct osborn_compr_tstamp {
	u32 byte_offset;
	u64 copied_total;
	u32 pcm_frames;
	u32 pcm_io_frames;
	u32 sampling_rate;
	u64 timestamp;
} __packed __aligned(4);

struct osborn_compr_avail {
	u64 avail;
	struct osborn_compr_tstamp tstamp;
} __packed __aligned(4);

struct osborn_wma {
	u32 super_block_align, bits_per_sample, channelmask;
	u32 encodeopt, encodeopt1, encodeopt2, avg_bit_rate;
};

struct osborn_alac {
	u32 frame_length;
	u8 compatible_version, bit_depth, pb, mb, kb, num_channels;
	u16 max_run;
	u32 max_frame_bytes, avg_bit_rate, sample_rate, channel_layout_tag;
};

struct osborn_ape {
	u16 compatible_version, compression_level;
	u32 format_flags, blocks_per_frame, final_frame_blocks, total_frames;
	u16 bits_per_sample, num_channels;
	u32 sample_rate, seek_table_present;
};

struct osborn_compr_params {
	struct snd_compressed_buffer buffer;
	u32 id, ch_in, ch_out, sample_rate, bit_rate, rate_control;
	u32 profile, level, ch_mode, format, align, compr_passthr;
	union {
		struct snd_dec_flac flac;
		struct osborn_wma wma;
		struct osborn_alac alac;
		struct osborn_ape ape;
		u32 ddp[1 + 2 * 18];
		u32 vorbis_bitstream;
		struct {
			u32 lap, uap, nap;
		} aptx;
	} options;
	u32 flags, reserved[2];
	u8 no_wake_mode;
} __packed __aligned(4);

static_assert(sizeof(struct osborn_compr_params) == 220);
static_assert(sizeof(struct osborn_compr_tstamp) == 32);
static_assert(sizeof(struct osborn_compr_avail) == 40);

#define OSBORN_COMPR_SET_PARAMS _IOW('C', 0x12, struct osborn_compr_params)
#define OSBORN_COMPR_TSTAMP _IOR('C', 0x20, struct osborn_compr_tstamp)
#define OSBORN_COMPR_AVAIL _IOR('C', 0x21, struct osborn_compr_avail)

static bool osborn_compr_playback(struct snd_compr_stream *stream)
{
	struct device *dev = stream->device->card->dev;

	return IS_ENABLED(CONFIG_SND_SOC_OSBORN) && dev &&
		stream->direction == SND_COMPRESS_PLAYBACK &&
		of_device_is_compatible(dev->of_node, "smartisan,osborn-sndcard");
}

static int osborn_compr_wma(struct snd_codec *codec, const struct osborn_wma *wma)
{
	struct snd_dec_wma *dec = &codec->options.wma_d;

	/* The Q6ASM decoder currently opens 16-bit mono or stereo output. */
	if (wma->bits_per_sample != 16 || codec->ch_in > 2 ||
	    wma->channelmask != (codec->ch_in == 1 ? 4 : 3) ||
	    wma->super_block_align > U16_MAX || wma->encodeopt > U16_MAX ||
	    wma->encodeopt1 > U16_MAX)
		return -EOPNOTSUPP;

	switch (codec->format) {
	case 0x161:
		codec->profile = SND_AUDIOPROFILE_WMA9;
		break;
	case 0x162:
		codec->profile = SND_AUDIOPROFILE_WMA9_PRO;
		break;
	case 0x163:
		codec->profile = SND_AUDIOPROFILE_WMA9_LOSSLESS;
		break;
	case 0x166:
		codec->profile = SND_AUDIOPROFILE_WMA10;
		break;
	case 0x167:
		codec->profile = SND_AUDIOPROFILE_WMA10_LOSSLESS;
		break;
	default:
		return -EOPNOTSUPP;
	}
	codec->id = SND_AUDIOCODEC_WMA;
	codec->align = wma->super_block_align;
	codec->bit_rate = wma->avg_bit_rate;
	dec->encoder_option = wma->encodeopt;
	dec->adv_encoder_option = wma->encodeopt1;
	dec->adv_encoder_option2 = wma->encodeopt2;
	return 0;
}

static int osborn_compr_convert(struct snd_compr_params *params,
				const struct osborn_compr_params *old)
{
	static const u32 rates[] = {
		8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100,
		48000, 64000, 88200, 96000, 128000, 176400, 192000,
	};
	const struct osborn_alac *alac = &old->options.alac;
	const struct osborn_ape *ape = &old->options.ape;
	struct snd_codec *codec = &params->codec;
	unsigned int i;

	/* No RAW/DSD passthrough or per-buffer timestamp headers on Q6ASM. */
	if (old->compr_passthr || old->flags)
		return -EOPNOTSUPP;
	if (old->id == 0x21) {
		/* DSD64 and DSD128 use the bit rate in the legacy sample-rate field. */
		if (old->sample_rate != 2822400 && old->sample_rate != 5644800)
			return -EINVAL;
	} else {
		for (i = 0; i < ARRAY_SIZE(rates); i++)
			if (old->sample_rate == rates[i])
				break;
		if (i == ARRAY_SIZE(rates))
			return -EINVAL;
	}
	if (!old->ch_in || !old->ch_out || old->ch_in > 8 || old->ch_out > 8)
		return -EINVAL;

	params->buffer = old->buffer;
	params->no_wake_mode = old->no_wake_mode;
	codec->id = old->id;
	codec->ch_in = old->ch_in;
	codec->ch_out = old->ch_out;
	codec->sample_rate = old->sample_rate;
	codec->bit_rate = old->bit_rate;
	codec->rate_control = old->rate_control;
	codec->profile = old->profile;
	codec->level = old->level;
	codec->ch_mode = old->ch_mode;
	codec->format = old->format;
	codec->align = old->align;

	switch (old->id) {
	case 0x21: /* DSD decoder, not compressed passthrough */
		break;
	case 0x22: /* Classic aptX */
		if (old->sample_rate != 44100 && old->sample_rate != 48000)
			return -EINVAL;
		/* Preserve the wire order privately without enlarging the ACK union. */
		memcpy(&codec->options.generic, &old->options.aptx, sizeof(old->options.aptx));
		break;
	case 0x09: /* Vorbis decoder */
		if (old->options.vorbis_bitstream > 1)
			return -EINVAL;
		codec->options.generic.bw = old->options.vorbis_bitstream;
		break;
	case 0x01: /* Linear PCM over the compressed playback device */
	case 0x06: /* AAC */
	case 0x12: /* MP2 */
	case 0x14: /* AC3 */
	case 0x17: /* DTS decoder, distinct from legacy DTS LBR and passthrough */
	case 0x18: /* EAC3 */
	case 0x02: /* MP3 */
		break;
	case 0x07: /* WMA */
	case 0x16: /* WMA Pro */
		return osborn_compr_wma(codec, &old->options.wma);
	case 0x0a: /* FLAC */
		codec->options.flac_d = old->options.flac;
		codec->options.flac_d.reserved = 0;
		break;
	case 0x19: /* ALAC */
		if (alac->bit_depth != 16 || old->ch_in > 2 ||
		    alac->channel_layout_tag != ((101 << 16) | old->ch_in))
			return -EOPNOTSUPP;
		codec->id = SND_AUDIOCODEC_ALAC;
		codec->bit_rate = alac->avg_bit_rate;
		codec->options.alac_d = (struct snd_dec_alac) {
			.frame_length = alac->frame_length,
			.compatible_version = alac->compatible_version,
			.pb = alac->pb, .mb = alac->mb, .kb = alac->kb,
			.max_run = alac->max_run,
			.max_frame_bytes = alac->max_frame_bytes,
		};
		break;
	case 0x20: /* Monkey's Audio */
		if (ape->bits_per_sample != 16)
			return -EOPNOTSUPP;
		codec->id = SND_AUDIOCODEC_APE;
		codec->options.ape_d = (struct snd_dec_ape) {
			.compatible_version = ape->compatible_version,
			.compression_level = ape->compression_level,
			.format_flags = ape->format_flags,
			.blocks_per_frame = ape->blocks_per_frame,
			.final_frame_blocks = ape->final_frame_blocks,
			.total_frames = ape->total_frames,
			.seek_table_present = ape->seek_table_present,
		};
		break;
	default:
		return -EOPNOTSUPP;
	}
	return 0;
}

static struct snd_compr_params *osborn_compr_get_params(void __user *arg,
						       struct osborn_compr_params *old)
{
	struct snd_compr_params *p;
	int ret;

	if (copy_from_user(old, arg, sizeof(*old)))
		return ERR_PTR(-EFAULT);
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return ERR_PTR(-ENOMEM);
	ret = osborn_compr_convert(p, old);
	if (ret) {
		kfree(p);
		return ERR_PTR(ret);
	}
	return p;
}

static void osborn_compr_time(struct osborn_compr_tstamp *dst,
			      const struct snd_compr_tstamp64 *src)
{
	dst->byte_offset = src->byte_offset;
	dst->copied_total = src->copied_total;
	dst->pcm_frames = src->pcm_frames;
	dst->pcm_io_frames = src->pcm_io_frames;
	dst->sampling_rate = src->sampling_rate;
	/* msm_compr_pointer left the separate timestamp field zero. */
	dst->timestamp = 0;
}

static int osborn_compr_status(struct snd_compr_stream *stream, unsigned int cmd,
				void __user *arg)
{
	struct snd_compr_avail64 snapshot = {};
	struct osborn_compr_avail old;
	int ret;

	if (!osborn_compr_playback(stream))
		return -ENOTTY;
	if (cmd == OSBORN_COMPR_TSTAMP) {
		ret = snd_compr_update_tstamp(stream, &snapshot.tstamp);
		if (ret)
			return ret;
		osborn_compr_time(&old.tstamp, &snapshot.tstamp);
		return copy_to_user(arg, &old.tstamp, sizeof(old.tstamp)) ? -EFAULT : 0;
	}

	if (stream->runtime->state == SNDRV_PCM_STATE_OPEN)
		return -EBADFD;
	if (stream->runtime->state == SNDRV_PCM_STATE_XRUN)
		return -EPIPE;
	old.avail = snd_compr_calc_avail(stream, &snapshot);
	osborn_compr_time(&old.tstamp, &snapshot.tstamp);
	return copy_to_user(arg, &old, sizeof(old)) ? -EFAULT : 0;
}
#endif
