// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <dt-bindings/sound/qcom,q6asm.h>
#include <linux/init.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/control.h>
#include <sound/tlv.h>
#include <linux/spinlock.h>
#include <sound/compress_driver.h>
#include <asm/div64.h>
#include <asm/dma.h>
#include <linux/dma-mapping.h>
#include <sound/pcm_params.h>
#include "../../soc-osborn.h"
#include <uapi/sound/osborn_compress_params.h>
#include "q6asm.h"
#include "q6routing.h"
#include "q6dsp-errno.h"

#define DRV_NAME	"q6asm-fe-dai"

#define PLAYBACK_MIN_NUM_PERIODS    2
#define PLAYBACK_MAX_NUM_PERIODS   8
#define PLAYBACK_MAX_PERIOD_SIZE    65536
#define PLAYBACK_MIN_PERIOD_SIZE    128
#define CAPTURE_MIN_NUM_PERIODS     2
#define CAPTURE_MAX_NUM_PERIODS     8
#define CAPTURE_MAX_PERIOD_SIZE     4096
#define CAPTURE_MIN_PERIOD_SIZE     320
#define SID_MASK_DEFAULT	0xF

/* msm-pcm-q6-v2 uses bytes, not a 480-frame step, for media PCMs. */
#define OSBORN_PCM_MAX_PERIOD_BYTES	122880
#define OSBORN_PCM_MAX_BUFFER_BYTES	(8 * OSBORN_PCM_MAX_PERIOD_BYTES)

/* Default values used if user space does not set */
#define COMPR_PLAYBACK_MIN_FRAGMENT_SIZE (8 * 1024)
#define COMPR_PLAYBACK_MAX_FRAGMENT_SIZE (128 * 1024)
#define COMPR_PLAYBACK_MIN_NUM_FRAGMENTS (4)
#define COMPR_PLAYBACK_MAX_NUM_FRAGMENTS (16 * 4)

#define ALAC_CH_LAYOUT_MONO   ((101 << 16) | 1)
#define ALAC_CH_LAYOUT_STEREO ((101 << 16) | 2)

enum stream_state {
	Q6ASM_STREAM_IDLE = 0,
	Q6ASM_STREAM_STOPPED,
	Q6ASM_STREAM_RUNNING,
};

struct q6asm_dai_rtd {
	struct snd_pcm_substream *substream;
	struct snd_compr_stream *cstream;
	struct snd_codec codec;
	struct snd_dma_buffer dma_buffer;
#ifdef Q6ASM_OSBORN_ION
	struct audio_buffer ion_buffer;
#endif
	spinlock_t lock;
	phys_addr_t phys;
	unsigned int pcm_size;
	unsigned int pcm_count;
	unsigned int pcm_irq_pos;       /* IRQ position */
	unsigned int periods;
	uint64_t bytes_sent;
	uint64_t bytes_received;
	uint64_t copied_total;
	uint16_t bits_per_sample;
	uint16_t source; /* Encoding source bit mask */
	struct audio_client *audio_client;
	uint32_t next_track_stream_id;
	bool next_track;
	uint32_t stream_id;
	uint16_t session_id;
	enum stream_state state;
	uint32_t initial_samples_drop;
	uint32_t trailing_samples_drop;
	bool notify_on_drain;
	bool osborn_drain_armed;
	bool osborn_eos_sent;
	bool osborn_pcm;
	struct snd_soc_component *osborn_component;
	struct osborn44_snd_dec_ddp ddp;
	struct mutex gain_lock;
	unsigned int volume;
	int perf_mode;
	bool query_session_time;
	unsigned long next_time_query;
	u64 rendered_frames;
};

struct q6asm_dai_data {
	struct snd_soc_dai_driver *dais;
	int num_dais;
	long long int sid;
};

static const struct snd_pcm_hardware q6asm_dai_hardware_capture = {
	.info =                 (SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_BATCH |
				SNDRV_PCM_INFO_BLOCK_TRANSFER |
				SNDRV_PCM_INFO_MMAP_VALID |
				SNDRV_PCM_INFO_INTERLEAVED |
				SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_RESUME),
	.formats =              (SNDRV_PCM_FMTBIT_S16_LE |
				SNDRV_PCM_FMTBIT_S24_LE),
	.rates =                SNDRV_PCM_RATE_8000_48000,
	.rate_min =             8000,
	.rate_max =             48000,
	.channels_min =         1,
	.channels_max =         4,
	.buffer_bytes_max =     CAPTURE_MAX_NUM_PERIODS *
				CAPTURE_MAX_PERIOD_SIZE,
	.period_bytes_min =	CAPTURE_MIN_PERIOD_SIZE,
	.period_bytes_max =     CAPTURE_MAX_PERIOD_SIZE,
	.periods_min =          CAPTURE_MIN_NUM_PERIODS,
	.periods_max =          CAPTURE_MAX_NUM_PERIODS,
	.fifo_size =            0,
};

static const struct snd_pcm_hardware q6asm_dai_hardware_playback = {
	.info =                 (SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_BATCH |
				SNDRV_PCM_INFO_BLOCK_TRANSFER |
				SNDRV_PCM_INFO_MMAP_VALID |
				SNDRV_PCM_INFO_INTERLEAVED |
				SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_RESUME),
	.formats =              (SNDRV_PCM_FMTBIT_S16_LE |
				SNDRV_PCM_FMTBIT_S24_LE),
	.rates =                SNDRV_PCM_RATE_8000_192000,
	.rate_min =             8000,
	.rate_max =             192000,
	.channels_min =         1,
	.channels_max =         8,
	.buffer_bytes_max =     (PLAYBACK_MAX_NUM_PERIODS *
				PLAYBACK_MAX_PERIOD_SIZE),
	.period_bytes_min =	PLAYBACK_MIN_PERIOD_SIZE,
	.period_bytes_max =     PLAYBACK_MAX_PERIOD_SIZE,
	.periods_min =          PLAYBACK_MIN_NUM_PERIODS,
	.periods_max =          PLAYBACK_MAX_NUM_PERIODS,
	.fifo_size =            0,
};

#define Q6ASM_FEDAI_DRIVER(num) { \
		.playback = {						\
			.stream_name = "MultiMedia"#num" Playback",	\
			.rates = (SNDRV_PCM_RATE_8000_48000 |		\
				  SNDRV_PCM_RATE_12000 |		\
				  SNDRV_PCM_RATE_24000 |		\
				  SNDRV_PCM_RATE_88200 |		\
				  SNDRV_PCM_RATE_96000 |		\
				  SNDRV_PCM_RATE_176400 |		\
				  SNDRV_PCM_RATE_192000),		\
			.formats = (SNDRV_PCM_FMTBIT_S16_LE |		\
					SNDRV_PCM_FMTBIT_S24_LE),	\
			.channels_min = 1,				\
			.channels_max = 8,				\
			.rate_min =     8000,				\
			.rate_max =	192000,				\
		},							\
		.capture = {						\
			.stream_name = "MultiMedia"#num" Capture",	\
			.rates = (SNDRV_PCM_RATE_8000_48000 |		\
				  SNDRV_PCM_RATE_12000 |		\
				  SNDRV_PCM_RATE_24000),		\
			.formats = (SNDRV_PCM_FMTBIT_S16_LE |		\
				    SNDRV_PCM_FMTBIT_S24_LE),		\
			.channels_min = 1,				\
			.channels_max = 4,				\
			.rate_min =     8000,				\
			.rate_max =	48000,				\
		},							\
		.name = "MultiMedia"#num,				\
		.id = MSM_FRONTEND_DAI_MULTIMEDIA##num,			\
	}

static const struct snd_compr_codec_caps q6asm_compr_caps = {
	.num_descriptors = 1,
	.descriptor[0].max_ch = 2,
	.descriptor[0].sample_rates = {	8000, 11025, 12000, 16000, 22050,
					24000, 32000, 44100, 48000, 88200,
					96000, 176400, 192000 },
	.descriptor[0].num_sample_rates = 13,
	.descriptor[0].bit_rate[0] = 320,
	.descriptor[0].bit_rate[1] = 128,
	.descriptor[0].num_bitrates = 2,
	.descriptor[0].profiles = 0,
	.descriptor[0].modes = SND_AUDIOCHANMODE_MP3_STEREO,
	.descriptor[0].formats = 0,
};

static void event_handler(uint32_t opcode, uint32_t token,
			  void *payload, void *priv)
{
	struct q6asm_dai_rtd *prtd = priv;
	struct snd_pcm_substream *substream = prtd->substream;

	switch (opcode) {
	case ASM_CLIENT_EVENT_CMD_RUN_DONE:
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			q6asm_write_async(prtd->audio_client, prtd->stream_id,
				   prtd->pcm_count, 0, 0, 0);
		break;
	case ASM_CLIENT_EVENT_CMD_EOS_DONE:
		break;
	case ASM_CLIENT_EVENT_DATA_WRITE_DONE: {
		prtd->pcm_irq_pos += prtd->pcm_count;
		snd_pcm_period_elapsed(substream);
		if (prtd->state == Q6ASM_STREAM_RUNNING)
			q6asm_write_async(prtd->audio_client, prtd->stream_id,
					   prtd->pcm_count, 0, 0, 0);

		break;
		}
	case ASM_CLIENT_EVENT_DATA_READ_DONE:
		prtd->pcm_irq_pos += prtd->pcm_count;
		snd_pcm_period_elapsed(substream);
		if (prtd->state == Q6ASM_STREAM_RUNNING)
			q6asm_read(prtd->audio_client, prtd->stream_id);

		break;
	default:
		break;
	}
}

static int q6asm_dai_prepare(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *soc_prtd = snd_soc_substream_to_rtd(substream);
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	struct q6asm_dai_data *pdata;
	struct device *dev = component->dev;
	int ret, i;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	if (!prtd || !prtd->audio_client) {
		dev_err(dev, "%s: private data null or audio client freed\n",
			__func__);
		return -EINVAL;
	}

	/* A re-prepare closes and opens the same DSP stream. */
	guard(mutex)(&prtd->gain_lock);
	prtd->pcm_count = snd_pcm_lib_period_bytes(substream);
	prtd->pcm_irq_pos = 0;
	/* rate and channels are sent to audio driver */
	if (prtd->state == Q6ASM_STREAM_RUNNING) {
		/* clear the previous setup if any  */
		ret = q6asm_cmd(prtd->audio_client, prtd->stream_id, CMD_CLOSE);
		if (ret < 0) {
			dev_err(dev, "Failed to close q6asm stream %d\n", prtd->stream_id);
			return ret;
		}

		ret = q6asm_unmap_memory_regions(substream->stream, prtd->audio_client);
		if (ret < 0) {
			dev_err(dev, "Failed to unmap memory regions for q6asm stream %d\n",
				prtd->stream_id);
			return ret;
		}

		q6routing_stream_close(soc_prtd->dai_link->id,
					 substream->stream);
		prtd->state = Q6ASM_STREAM_STOPPED;
	}

	ret = q6asm_map_memory_regions(substream->stream, prtd->audio_client,
				       prtd->phys,
				       (prtd->pcm_size / prtd->periods),
				       prtd->periods);

	if (ret < 0) {
		dev_err(dev, "Audio Start: Buffer Allocation failed rc = %d\n",
							ret);
		return -ENOMEM;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = q6asm_open_write(prtd->audio_client, prtd->stream_id,
				       FORMAT_LINEAR_PCM,
				       0, prtd->bits_per_sample, false);
	} else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
		ret = q6asm_open_read(prtd->audio_client, prtd->stream_id,
				      FORMAT_LINEAR_PCM,
				      prtd->bits_per_sample);
	}

	if (ret < 0) {
		dev_err(dev, "%s: q6asm_open_write failed\n", __func__);
		goto open_err;
	}

	prtd->session_id = q6asm_get_session_id(prtd->audio_client);
	ret = q6routing_stream_open(soc_prtd->dai_link->id, prtd->perf_mode,
			      prtd->session_id, substream->stream);
	if (ret) {
		dev_err(dev, "%s: stream reg failed ret:%d\n", __func__, ret);
		goto routing_err;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = q6asm_media_format_block_multi_ch_pcm(
				prtd->audio_client, prtd->stream_id,
				runtime->rate, runtime->channels, NULL,
				prtd->bits_per_sample);
	} else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
		ret = q6asm_enc_cfg_blk_pcm_format_support(prtd->audio_client,
							   prtd->stream_id,
							   runtime->rate,
							   runtime->channels,
							   prtd->bits_per_sample);

		if (prtd->osborn_pcm) {
			/* Queue only after format setup succeeded. */
			for (i = 0; !ret && i < runtime->periods; i++)
				ret = q6asm_read(prtd->audio_client, prtd->stream_id);
		} else {
			for (i = 0; i < runtime->periods; i++)
				q6asm_read(prtd->audio_client, prtd->stream_id);
		}
	}
	if (ret < 0) {
		dev_info(dev, "%s: CMD Format or queue failed\n", __func__);
		if (!prtd->osborn_pcm)
			return ret;
		q6routing_stream_close(soc_prtd->dai_link->id, substream->stream);
		goto routing_err;
	}

	if (prtd->osborn_pcm)
		q6asm_path_delay(prtd->audio_client, prtd->stream_id, true);
	prtd->state = Q6ASM_STREAM_RUNNING;
	return 0;

routing_err:
	q6asm_cmd(prtd->audio_client, prtd->stream_id,  CMD_CLOSE);
open_err:
	q6asm_unmap_memory_regions(substream->stream, prtd->audio_client);

	return ret;
}

static int q6asm_dai_trigger(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream, int cmd)
{
	int ret = 0;
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		ret = q6asm_run_nowait(prtd->audio_client, prtd->stream_id,
				       0, 0, 0);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		ret = q6asm_cmd_nowait(prtd->audio_client, prtd->stream_id,
				       CMD_EOS);
		break;
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		ret = q6asm_cmd_nowait(prtd->audio_client, prtd->stream_id,
				       CMD_PAUSE);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static bool osborn_pcm_frontend(int id)
{
	return id == MSM_FRONTEND_DAI_MULTIMEDIA1 ||
	       id == MSM_FRONTEND_DAI_MULTIMEDIA2 ||
	       id == MSM_FRONTEND_DAI_MULTIMEDIA3 ||
	       id == MSM_FRONTEND_DAI_MULTIMEDIA5;
}

static int osborn_pcm_constraints(struct snd_pcm_runtime *runtime)
{
	static const unsigned int rates[] = {
		8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
		88200, 96000, 176400, 192000, 352800, 384000,
	};
	static const struct snd_pcm_hw_constraint_list supported = {
		.list = rates, .count = ARRAY_SIZE(rates),
	};
	int ret;

	runtime->hw.period_bytes_max = OSBORN_PCM_MAX_PERIOD_BYTES;
	runtime->hw.buffer_bytes_max = OSBORN_PCM_MAX_BUFFER_BYTES;
	ret = snd_pcm_hw_constraint_list(runtime, 0, SNDRV_PCM_HW_PARAM_RATE, &supported);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_minmax(runtime, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
					  runtime->hw.periods_min * runtime->hw.period_bytes_min,
					  runtime->hw.buffer_bytes_max);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 32);
	if (ret < 0)
		return ret;
	return snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 32);
}

static int q6asm_dai_open(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *soc_prtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(soc_prtd, 0);
	struct q6asm_dai_rtd *prtd;
	struct q6asm_dai_data *pdata;
	struct device *dev = component->dev;
	int ret = 0;
	int stream_id;

	stream_id = cpu_dai->driver->id;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata) {
		dev_err(dev, "Drv data not found ..\n");
		return -EINVAL;
	}

	prtd = kzalloc(sizeof(struct q6asm_dai_rtd), GFP_KERNEL);
	if (prtd == NULL)
		return -ENOMEM;

	prtd->substream = substream;
	mutex_init(&prtd->gain_lock);
	prtd->osborn_pcm = soc_card_is_osborn(soc_prtd->card) && osborn_pcm_frontend(stream_id);
	prtd->perf_mode = LEGACY_PCM_MODE;
	if (prtd->osborn_pcm) {
		if (stream_id == MSM_FRONTEND_DAI_MULTIMEDIA3)
			prtd->perf_mode = ULTRA_LOW_LATENCY_PCM_MODE;
		else if (stream_id == MSM_FRONTEND_DAI_MULTIMEDIA5)
			prtd->perf_mode = LOW_LATENCY_PCM_MODE;
	}
	prtd->audio_client = q6asm_audio_client_alloc(dev,
				(q6asm_cb)event_handler, prtd, stream_id,
				prtd->perf_mode);
	if (IS_ERR(prtd->audio_client)) {
		dev_info(dev, "%s: Could not allocate memory\n", __func__);
		ret = PTR_ERR(prtd->audio_client);
		kfree(prtd);
		return ret;
	}

	/* DSP expects stream id from 1 */
	prtd->stream_id = 1;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		runtime->hw = q6asm_dai_hardware_playback;
	else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		runtime->hw = q6asm_dai_hardware_capture;

	if (prtd->osborn_pcm) {
		ret = osborn_pcm_constraints(runtime);
		if (ret < 0) {
			q6asm_audio_client_free(prtd->audio_client);
			kfree(prtd);
			return ret;
		}
		goto ready;
	}

	/* Ensure that buffer size is a multiple of period size */
	ret = snd_pcm_hw_constraint_integer(runtime,
					    SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		dev_info(dev, "snd_pcm_hw_constraint_integer failed\n");

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = snd_pcm_hw_constraint_minmax(runtime,
			SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
			PLAYBACK_MIN_NUM_PERIODS * PLAYBACK_MIN_PERIOD_SIZE,
			PLAYBACK_MAX_NUM_PERIODS * PLAYBACK_MAX_PERIOD_SIZE);
		if (ret < 0) {
			dev_err(dev, "constraint for buffer bytes min max ret = %d\n",
				ret);
		}
	}

	ret = snd_pcm_hw_constraint_step(runtime, 0,
		SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 480);
	if (ret < 0) {
		dev_err(dev, "constraint for period bytes step ret = %d\n",
								ret);
	}
	ret = snd_pcm_hw_constraint_step(runtime, 0,
		SNDRV_PCM_HW_PARAM_BUFFER_SIZE, 480);
	if (ret < 0) {
		dev_err(dev, "constraint for buffer bytes step ret = %d\n",
								ret);
	}

	snd_soc_set_runtime_hwparams(substream, &q6asm_dai_hardware_playback);
ready:
	runtime->private_data = prtd;
	runtime->dma_bytes = runtime->hw.buffer_bytes_max;

	if (pdata->sid < 0)
		prtd->phys = substream->dma_buffer.addr;
	else
		prtd->phys = substream->dma_buffer.addr | (pdata->sid << 32);

	return 0;
}

static int q6asm_dai_close(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *soc_prtd = snd_soc_substream_to_rtd(substream);
	struct q6asm_dai_rtd *prtd = runtime->private_data;

	if (prtd->audio_client) {
		if (prtd->state == Q6ASM_STREAM_RUNNING) {
			q6asm_cmd(prtd->audio_client, prtd->stream_id,
				  CMD_CLOSE);
			q6asm_unmap_memory_regions(substream->stream,
					   prtd->audio_client);
		}
		q6asm_audio_client_free(prtd->audio_client);
		prtd->audio_client = NULL;
	}
	q6routing_stream_close(soc_prtd->dai_link->id,
						substream->stream);
	if (soc_card_is_osborn(soc_prtd->card))
		runtime->private_data = NULL;
	kfree(prtd);
	return 0;
}

static snd_pcm_sframes_t osborn_delay_frames(u32 usec, u32 rate)
{
	u64 frames;

	if (usec == U32_MAX || !rate)
		return 0;
	/* Match msm_pcm_delay_blk's two rounding steps and two-frame offset. */
	frames = div_u64((u64)(usec / 1000) * rate, 1000);
	frames += div_u64((u64)(usec % 1000) * rate, USEC_PER_SEC);
	return min_t(u64, frames + 2, LONG_MAX);
}

static snd_pcm_sframes_t q6asm_dai_delay(struct snd_soc_component *component,
					struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	u32 usec;

	if (!prtd || !prtd->osborn_pcm || prtd->state != Q6ASM_STREAM_RUNNING)
		return 0;
	usec = q6asm_path_delay(prtd->audio_client, prtd->stream_id, false);
	return osborn_delay_frames(usec, runtime->rate);
}

static snd_pcm_uframes_t q6asm_dai_pointer(struct snd_soc_component *component,
					   struct snd_pcm_substream *substream)
{

	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;

	if (prtd->pcm_irq_pos >= prtd->pcm_size)
		prtd->pcm_irq_pos = 0;

	return bytes_to_frames(runtime, (prtd->pcm_irq_pos));
}

static int q6asm_dai_hw_params(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;

	prtd->pcm_size = params_buffer_bytes(params);
	prtd->periods = params_periods(params);

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		prtd->bits_per_sample = 16;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		prtd->bits_per_sample = 24;
		break;
	}

	return 0;
}

/* Serialize idle submission and the final WRITE_DONE on the same lock. */
static int osborn_compr_submit_eos(struct q6asm_dai_rtd *prtd)
{
	int ret;

	lockdep_assert_held(&prtd->lock);
	if (prtd->osborn_eos_sent || prtd->copied_total != prtd->bytes_sent)
		return 0;
	if (prtd->bytes_sent != prtd->bytes_received)
		return -EIO;

	ret = q6asm_cmd_nowait(prtd->audio_client, prtd->stream_id, CMD_EOS);
	if (ret < 0)
		return ret;
	/* apr_send_pkt() returns the transmitted packet length on success. */
	prtd->osborn_eos_sent = true;
	return 0;
}

static void osborn_compr_cancel_drain(struct q6asm_dai_rtd *prtd)
{
	lockdep_assert_held(&prtd->lock);
	prtd->notify_on_drain = false;
	prtd->osborn_drain_armed = false;
	prtd->osborn_eos_sent = false;
}

static int osborn_compr_start_drain(struct q6asm_dai_rtd *prtd)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&prtd->lock, flags);
	if (prtd->notify_on_drain) {
		ret = -EBUSY;
	} else if (prtd->copied_total > prtd->bytes_sent ||
		   prtd->bytes_sent > prtd->bytes_received) {
		ret = -EIO;
	} else {
		prtd->notify_on_drain = true;
		prtd->osborn_drain_armed = true;
		ret = osborn_compr_submit_eos(prtd);
		if (ret)
			osborn_compr_cancel_drain(prtd);
	}
	spin_unlock_irqrestore(&prtd->lock, flags);
	return ret;
}

/* Atomic callback: do not take the compressed device mutex from here. */
static void osborn_compr_drain_error(struct q6asm_dai_rtd *prtd)
{
	struct snd_compr_stream *stream = prtd->cstream;

	osborn_compr_cancel_drain(prtd);
	WRITE_ONCE(stream->partial_drain, false);
	cmpxchg(&stream->runtime->state, SNDRV_PCM_STATE_DRAINING,
		SNDRV_PCM_STATE_XRUN);
	wake_up(&stream->runtime->sleep);
}

static void compress_event_handler(uint32_t opcode, uint32_t token,
				   void *payload, void *priv)
{
	struct q6asm_dai_rtd *prtd = priv;
	struct snd_compr_stream *substream = prtd->cstream;
	unsigned long flags;
	u32 wflags = 0;
	uint64_t avail;
	uint32_t bytes_written, bytes_to_write;
	bool is_last_buffer = false;

	switch (opcode) {
	case ASM_CLIENT_EVENT_CMD_RUN_DONE:
		spin_lock_irqsave(&prtd->lock, flags);
		if (!prtd->bytes_sent && !prtd->osborn_drain_armed) {
			q6asm_stream_remove_initial_silence(prtd->audio_client,
						    prtd->stream_id,
						    prtd->initial_samples_drop);

			q6asm_write_async(prtd->audio_client, prtd->stream_id,
					  prtd->pcm_count, 0, 0, 0);
			prtd->bytes_sent += prtd->pcm_count;
		}

		spin_unlock_irqrestore(&prtd->lock, flags);
		break;

	case ASM_CLIENT_EVENT_CMD_EOS_DONE:
		spin_lock_irqsave(&prtd->lock, flags);
		if (prtd->notify_on_drain &&
		    (!prtd->osborn_drain_armed || prtd->osborn_eos_sent)) {
			if (substream->partial_drain) {
				/*
				 * Close old stream and make it stale, switch
				 * the active stream now!
				 */
				q6asm_cmd_nowait(prtd->audio_client,
						 prtd->stream_id,
						 CMD_CLOSE);
				/*
				 * vaild stream ids start from 1, So we are
				 * toggling this between 1 and 2.
				 */
				prtd->stream_id = (prtd->stream_id == 1 ? 2 : 1);
			}

			osborn_compr_cancel_drain(prtd);
			snd_compr_drain_notify(prtd->cstream);

		}
		spin_unlock_irqrestore(&prtd->lock, flags);
		break;

	case ASM_CLIENT_EVENT_DATA_WRITE_DONE:
		spin_lock_irqsave(&prtd->lock, flags);

		bytes_written = token >> ASM_WRITE_TOKEN_LEN_SHIFT;
		if (prtd->osborn_drain_armed &&
		    (prtd->copied_total > prtd->bytes_sent ||
		     bytes_written > prtd->bytes_sent - prtd->copied_total)) {
			osborn_compr_drain_error(prtd);
			spin_unlock_irqrestore(&prtd->lock, flags);
			break;
		}
		prtd->copied_total += bytes_written;
		snd_compr_fragment_elapsed(substream);

		if (prtd->state != Q6ASM_STREAM_RUNNING) {
			spin_unlock_irqrestore(&prtd->lock, flags);
			break;
		}

		avail = prtd->bytes_received - prtd->bytes_sent;
		if (avail > prtd->pcm_count) {
			bytes_to_write = prtd->pcm_count;
		} else {
			if (substream->partial_drain || prtd->notify_on_drain)
				is_last_buffer = true;
			bytes_to_write = avail;
		}

		if (bytes_to_write) {
			if (substream->partial_drain && is_last_buffer) {
				wflags |= ASM_LAST_BUFFER_FLAG;
				q6asm_stream_remove_trailing_silence(prtd->audio_client,
						     prtd->stream_id,
						     prtd->trailing_samples_drop);
			}

			if (q6asm_write_async(prtd->audio_client, prtd->stream_id,
					      bytes_to_write, 0, 0, wflags) < 0 &&
			    prtd->osborn_drain_armed) {
				osborn_compr_drain_error(prtd);
				spin_unlock_irqrestore(&prtd->lock, flags);
				break;
			}

			prtd->bytes_sent += bytes_to_write;
		}

		if (prtd->osborn_drain_armed) {
			if (osborn_compr_submit_eos(prtd))
				osborn_compr_drain_error(prtd);
		} else if (prtd->notify_on_drain && is_last_buffer) {
			q6asm_cmd_nowait(prtd->audio_client,
					 prtd->stream_id, CMD_EOS);
		}

		spin_unlock_irqrestore(&prtd->lock, flags);
		break;

	default:
		break;
	}
}

static int q6asm_osborn_next_options(struct snd_compr_stream *stream,
				      struct snd_codec *codec);

static int q6asm_dai_compr_open(struct snd_soc_component *component,
				struct snd_compr_stream *stream)
{
	struct snd_soc_pcm_runtime *rtd = stream->private_data;
	struct snd_compr_runtime *runtime = stream->runtime;
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct q6asm_dai_data *pdata;
	struct device *dev = component->dev;
	struct q6asm_dai_rtd *prtd;
	int stream_id, size, ret;

	stream_id = cpu_dai->driver->id;
	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata) {
		dev_err(dev, "Drv data not found ..\n");
		return -EINVAL;
	}

	prtd = kzalloc(sizeof(*prtd), GFP_KERNEL);
	if (!prtd)
		return -ENOMEM;

	/* DSP expects stream id from 1 */
	prtd->stream_id = 1;

	prtd->cstream = stream;
	prtd->query_session_time = of_device_is_compatible(rtd->card->dev->of_node,
							   "smartisan,osborn-sndcard");
	prtd->next_time_query = jiffies;
	prtd->audio_client = q6asm_audio_client_alloc(dev,
					(q6asm_cb)compress_event_handler,
					prtd, stream_id, LEGACY_PCM_MODE);
	if (IS_ERR(prtd->audio_client)) {
		dev_err(dev, "Could not allocate memory\n");
		ret = PTR_ERR(prtd->audio_client);
		goto free_prtd;
	}

	size = COMPR_PLAYBACK_MAX_FRAGMENT_SIZE *
			COMPR_PLAYBACK_MAX_NUM_FRAGMENTS;
#ifdef Q6ASM_OSBORN_ION
	if (soc_card_is_osborn(rtd->card) && pdata->sid >= 0) {
		struct audio_buffer *ab = &prtd->ion_buffer;
		size_t len;

		ret = msm_audio_ion_alloc("Audio_Dec_Client", &ab->client, &ab->handle,
					  size, &ab->phys, &len, &ab->data);
		if (ret)
			goto free_client;
		ab->size = size;
		prtd->phys = ab->phys;
		prtd->dma_buffer.addr = lower_32_bits(ab->phys);
		prtd->dma_buffer.area = ab->data;
		prtd->dma_buffer.bytes = size;
	} else
#endif
	{
		ret = snd_dma_alloc_pages(SNDRV_DMA_TYPE_DEV, dev, size, &prtd->dma_buffer);
		if (ret) {
			dev_err(dev, "Cannot allocate buffer(s)\n");
			goto free_client;
		}
		prtd->phys = prtd->dma_buffer.addr;
		if (pdata->sid >= 0)
			prtd->phys |= pdata->sid << 32;
	}

	snd_compr_set_runtime_buffer(stream, &prtd->dma_buffer);
	spin_lock_init(&prtd->lock);
	runtime->private_data = prtd;
	if (prtd->query_session_time) {
		prtd->osborn_component = component;
		stream->osborn_next_options = q6asm_osborn_next_options;
	}

	return 0;

free_client:
	q6asm_audio_client_free(prtd->audio_client);
free_prtd:
	kfree(prtd);

	return ret;
}

static int q6asm_dai_compr_free(struct snd_soc_component *component,
				struct snd_compr_stream *stream)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	struct snd_soc_pcm_runtime *rtd = stream->private_data;

	if (prtd->audio_client) {
		if (prtd->state == Q6ASM_STREAM_RUNNING) {
			q6asm_cmd(prtd->audio_client, prtd->stream_id,
				  CMD_CLOSE);
			if (prtd->next_track_stream_id) {
				q6asm_cmd(prtd->audio_client,
					  prtd->next_track_stream_id,
					  CMD_CLOSE);
			}

			q6asm_unmap_memory_regions(stream->direction,
					   prtd->audio_client);
		}
		if (runtime->buffer == prtd->dma_buffer.area)
			runtime->buffer = NULL;
		snd_compr_set_runtime_buffer(stream, NULL);
#ifdef Q6ASM_OSBORN_ION
		if (prtd->ion_buffer.handle)
			msm_audio_ion_free(prtd->ion_buffer.client, prtd->ion_buffer.handle);
		else
#endif
			snd_dma_free_pages(&prtd->dma_buffer);
		stream->osborn_next_options = NULL;
		q6asm_audio_client_free(prtd->audio_client);
		prtd->audio_client = NULL;
	}
	q6routing_stream_close(rtd->dai_link->id, stream->direction);
	kfree(prtd);

	return 0;
}

static int __q6asm_dai_compr_set_codec_params(struct snd_soc_component *component,
					      struct snd_compr_stream *stream,
					      struct snd_codec *codec,
					      int stream_id)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	struct q6asm_flac_cfg flac_cfg;
	struct q6asm_wma_cfg wma_cfg;
	struct q6asm_alac_cfg alac_cfg;
	struct q6asm_ape_cfg ape_cfg;
	unsigned int wma_v9 = 0;
	struct device *dev = component->dev;
	int ret;
	union snd_codec_options *codec_options;
	struct snd_dec_flac *flac;
	struct snd_dec_wma *wma;
	struct snd_dec_alac *alac;
	struct snd_dec_ape *ape;

	codec_options = &codec->options;

	switch (codec->id) {
	case SND_AUDIOCODEC_PCM: {
		struct snd_compr_osborn *mix = stream->device->osborn;
		u16 word = prtd->bits_per_sample;

		if (!prtd->osborn_component || !mix)
			return -EINVAL;
		if (codec->format == SNDRV_PCM_FORMAT_S24_LE)
			word = 32;
		ret = q6asm_osborn_pcm_v4(prtd->audio_client, stream_id, codec->sample_rate,
					  codec->ch_in, prtd->bits_per_sample, word,
					  mix->mapped ? mix->map : NULL);
		if (ret)
			return ret;
		break;
	}
	case OSBORN44_SND_AUDIOCODEC_DSD:
	case OSBORN44_SND_AUDIOCODEC_APTX:
		if (!prtd->osborn_component)
			return -EINVAL;
		if (codec->id == OSBORN44_SND_AUDIOCODEC_DSD)
			ret = q6asm_osborn_dsd(prtd->audio_client, stream_id,
					       codec->ch_in, codec->sample_rate);
		else
			ret = q6asm_osborn_aptx(prtd->audio_client, stream_id,
						codec->sample_rate, &codec_options->generic);
		if (ret)
			return ret;
		break;
	case SND_AUDIOCODEC_AAC:
	case SND_AUDIOCODEC_VORBIS:
		if (!prtd->osborn_component)
			return -EINVAL;
		ret = q6asm_osborn_format(prtd->audio_client, stream_id, codec->id,
					  codec->id == SND_AUDIOCODEC_AAC ?
					  codec->format : codec_options->generic.bw,
					  codec->ch_in, codec->sample_rate);
		if (ret)
			return ret;
		break;
	case SND_AUDIOCODEC_FLAC:

		memset(&flac_cfg, 0x0, sizeof(struct q6asm_flac_cfg));
		flac = &codec_options->flac_d;

		flac_cfg.ch_cfg = codec->ch_in;
		flac_cfg.sample_rate = codec->sample_rate;
		flac_cfg.stream_info_present = 1;
		flac_cfg.sample_size = flac->sample_size;
		flac_cfg.min_blk_size = flac->min_blk_size;
		flac_cfg.max_blk_size = flac->max_blk_size;
		flac_cfg.max_frame_size = flac->max_frame_size;
		flac_cfg.min_frame_size = flac->min_frame_size;

		ret = q6asm_stream_media_format_block_flac(prtd->audio_client,
							   stream_id,
							   &flac_cfg);
		if (ret < 0) {
			dev_err(dev, "FLAC CMD Format block failed:%d\n", ret);
			return -EIO;
		}
		break;

	case SND_AUDIOCODEC_WMA:
		wma = &codec_options->wma_d;

		memset(&wma_cfg, 0x0, sizeof(struct q6asm_wma_cfg));

		wma_cfg.sample_rate =  codec->sample_rate;
		wma_cfg.num_channels = codec->ch_in;
		wma_cfg.bytes_per_sec = codec->bit_rate / 8;
		wma_cfg.block_align = codec->align;
		wma_cfg.bits_per_sample = prtd->bits_per_sample;
		wma_cfg.enc_options = wma->encoder_option;
		wma_cfg.adv_enc_options = wma->adv_encoder_option;
		wma_cfg.adv_enc_options2 = wma->adv_encoder_option2;

		if (wma_cfg.num_channels == 1)
			wma_cfg.channel_mask = 4; /* Mono Center */
		else if (wma_cfg.num_channels == 2)
			wma_cfg.channel_mask = 3; /* Stereo FL/FR */
		else
			return -EINVAL;

		/* check the codec profile */
		switch (codec->profile) {
		case SND_AUDIOPROFILE_WMA9:
			wma_cfg.fmtag = 0x161;
			wma_v9 = 1;
			break;

		case SND_AUDIOPROFILE_WMA10:
			wma_cfg.fmtag = 0x166;
			break;

		case SND_AUDIOPROFILE_WMA9_PRO:
			wma_cfg.fmtag = 0x162;
			break;

		case SND_AUDIOPROFILE_WMA9_LOSSLESS:
			wma_cfg.fmtag = 0x163;
			break;

		case SND_AUDIOPROFILE_WMA10_LOSSLESS:
			wma_cfg.fmtag = 0x167;
			break;

		default:
			dev_err(dev, "Unknown WMA profile:%x\n",
				codec->profile);
			return -EIO;
		}

		if (wma_v9)
			ret = q6asm_stream_media_format_block_wma_v9(
					prtd->audio_client, stream_id,
					&wma_cfg);
		else
			ret = q6asm_stream_media_format_block_wma_v10(
					prtd->audio_client, stream_id,
					&wma_cfg);
		if (ret < 0) {
			dev_err(dev, "WMA9 CMD failed:%d\n", ret);
			return -EIO;
		}
		break;

	case SND_AUDIOCODEC_ALAC:
		memset(&alac_cfg, 0x0, sizeof(alac_cfg));
		alac = &codec_options->alac_d;

		alac_cfg.sample_rate = codec->sample_rate;
		alac_cfg.avg_bit_rate = codec->bit_rate;
		alac_cfg.bit_depth = prtd->bits_per_sample;
		alac_cfg.num_channels = codec->ch_in;

		alac_cfg.frame_length = alac->frame_length;
		alac_cfg.pb = alac->pb;
		alac_cfg.mb = alac->mb;
		alac_cfg.kb = alac->kb;
		alac_cfg.max_run = alac->max_run;
		alac_cfg.compatible_version = alac->compatible_version;
		alac_cfg.max_frame_bytes = alac->max_frame_bytes;

		switch (codec->ch_in) {
		case 1:
			alac_cfg.channel_layout_tag = ALAC_CH_LAYOUT_MONO;
			break;
		case 2:
			alac_cfg.channel_layout_tag = ALAC_CH_LAYOUT_STEREO;
			break;
		}
		ret = q6asm_stream_media_format_block_alac(prtd->audio_client,
							   stream_id,
							   &alac_cfg);
		if (ret < 0) {
			dev_err(dev, "ALAC CMD Format block failed:%d\n", ret);
			return -EIO;
		}
		break;

	case SND_AUDIOCODEC_APE:
		memset(&ape_cfg, 0x0, sizeof(ape_cfg));
		ape = &codec_options->ape_d;

		ape_cfg.sample_rate = codec->sample_rate;
		ape_cfg.num_channels = codec->ch_in;
		ape_cfg.bits_per_sample = prtd->bits_per_sample;

		ape_cfg.compatible_version = ape->compatible_version;
		ape_cfg.compression_level = ape->compression_level;
		ape_cfg.format_flags = ape->format_flags;
		ape_cfg.blocks_per_frame = ape->blocks_per_frame;
		ape_cfg.final_frame_blocks = ape->final_frame_blocks;
		ape_cfg.total_frames = ape->total_frames;
		ape_cfg.seek_table_present = ape->seek_table_present;

		ret = q6asm_stream_media_format_block_ape(prtd->audio_client,
							  stream_id,
							  &ape_cfg);
		if (ret < 0) {
			dev_err(dev, "APE CMD Format block failed:%d\n", ret);
			return -EIO;
		}
		break;

	default:
		break;
	}

	if (codec != &prtd->codec)
		prtd->codec = *codec;
	return 0;
}

static int q6asm_osborn_next_options(struct snd_compr_stream *stream,
				      struct snd_codec *codec)
{
	struct q6asm_dai_rtd *prtd = stream->runtime->private_data;
	u32 target;

	if (!prtd || !prtd->osborn_component || !prtd->audio_client ||
	    prtd->state != Q6ASM_STREAM_RUNNING)
		return -ENODEV;
	if (prtd->codec.id != codec->id || prtd->codec.profile != codec->profile)
		return -EINVAL;

	switch (codec->id) {
	case OSBORN44_SND_AUDIOCODEC_MP2:
	case OSBORN44_SND_AUDIOCODEC_AC3:
	case OSBORN44_SND_AUDIOCODEC_EAC3:
	case OSBORN44_SND_AUDIOCODEC_DTS:
	case 0x01: /* SND_AUDIOCODEC_PCM */
	case SND_AUDIOCODEC_MP3:
		/* These decoders need no next-track media format block. */
		return 0;
	case SND_AUDIOCODEC_AAC:
	case SND_AUDIOCODEC_VORBIS:
	case SND_AUDIOCODEC_WMA:
	case SND_AUDIOCODEC_FLAC:
	case SND_AUDIOCODEC_ALAC:
	case SND_AUDIOCODEC_APE:
		break;
	default:
		return -EOPNOTSUPP;
	}

	/* ACK opens the second stream on ENCODER_DELAY metadata. */
	if (stream->next_track && prtd->next_track_stream_id) {
		prtd->codec = *codec;
		return 0;
	}
	target = READ_ONCE(prtd->stream_id);
	if (stream->next_track)
		target = target == 1 ? 2 : 1;
	return __q6asm_dai_compr_set_codec_params(prtd->osborn_component, stream,
						  codec, target);
}

static bool q6asm_osborn_single_track(u32 codec)
{
	return codec == OSBORN44_SND_AUDIOCODEC_DTS ||
	       codec == OSBORN44_SND_AUDIOCODEC_DSD ||
	       codec == OSBORN44_SND_AUDIOCODEC_APTX;
}

static int q6asm_dai_compr_set_params(struct snd_soc_component *component,
				      struct snd_compr_stream *stream,
				      struct snd_compr_params *params)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	struct snd_soc_pcm_runtime *rtd = stream->private_data;
	int dir = stream->direction;
	struct q6asm_dai_data *pdata;
	struct device *dev = component->dev;
	int ret;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	if (!prtd || !prtd->audio_client) {
		dev_err(dev, "private data null or audio client freed\n");
		return -EINVAL;
	}

	/* The copy path maps a preallocated DMA area, not a core buffer. */
	if (runtime->fragments < COMPR_PLAYBACK_MIN_NUM_FRAGMENTS ||
	    runtime->fragments > COMPR_PLAYBACK_MAX_NUM_FRAGMENTS ||
	    runtime->fragment_size < COMPR_PLAYBACK_MIN_FRAGMENT_SIZE ||
	    runtime->fragment_size > COMPR_PLAYBACK_MAX_FRAGMENT_SIZE ||
	    runtime->fragments > prtd->dma_buffer.bytes / runtime->fragment_size)
		return -EINVAL;

	prtd->periods = runtime->fragments;
	prtd->pcm_count = runtime->fragment_size;
	prtd->pcm_size = runtime->fragments * runtime->fragment_size;
	prtd->bits_per_sample = 16;
	if (params->codec.id == SND_AUDIOCODEC_PCM) {
		if (!prtd->osborn_component)
			return -EINVAL;
		switch (params->codec.format) {
		case SNDRV_PCM_FORMAT_S24_LE:
		case SNDRV_PCM_FORMAT_S24_3LE:
			prtd->bits_per_sample = 24;
			break;
		case SNDRV_PCM_FORMAT_S32_LE:
			prtd->bits_per_sample = 32;
			break;
		}
	}

	if (dir == SND_COMPRESS_PLAYBACK) {
		ret = q6asm_open_write(prtd->audio_client, prtd->stream_id, params->codec.id,
				params->codec.profile, prtd->bits_per_sample,
				!q6asm_osborn_single_track(params->codec.id));

		if (ret < 0) {
			dev_err(dev, "q6asm_open_write failed\n");
			goto open_err;
		}
	}

	if (soc_card_is_osborn(rtd->card)) {
		ret = osborn_wait_for_be(rtd);
		if (ret < 0)
			goto routing_err;
	}
	prtd->session_id = q6asm_get_session_id(prtd->audio_client);
	ret = q6routing_stream_open(rtd->dai_link->id, LEGACY_PCM_MODE,
			      prtd->session_id, dir);
	if (ret) {
		dev_err(dev, "Stream reg failed ret:%d\n", ret);
		goto routing_err;
	}

	ret = __q6asm_dai_compr_set_codec_params(component, stream,
						 &params->codec,
						 prtd->stream_id);
	if (ret) {
		dev_err(dev, "codec param setup failed ret:%d\n", ret);
		goto q6_err;
	}

	ret = q6asm_map_memory_regions(dir, prtd->audio_client, prtd->phys,
				       (prtd->pcm_size / prtd->periods),
				       prtd->periods);

	if (ret < 0) {
		dev_err(dev, "Buffer Mapping failed ret:%d\n", ret);
		ret = -ENOMEM;
		goto q6_err;
	}

	prtd->state = Q6ASM_STREAM_RUNNING;

	return 0;

q6_err:
	q6routing_stream_close(rtd->dai_link->id, dir);
routing_err:
	q6asm_cmd(prtd->audio_client, prtd->stream_id, CMD_CLOSE);

open_err:
	return ret;
}

static int osborn_ddp_send(struct q6asm_dai_rtd *prtd, u32 stream_id,
			   const struct osborn44_snd_dec_ddp *ddp)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ddp->params_length; i++) {
		ret = q6asm_osborn_ddp(prtd->audio_client, stream_id,
				       ddp->params_id[i], ddp->params_value[i]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int q6asm_dai_compr_set_metadata(struct snd_soc_component *component,
					struct snd_compr_stream *stream,
					struct snd_compr_metadata *metadata)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	int ret = 0;

	switch (metadata->key) {
	case SNDRV_COMPRESS_ENCODER_PADDING:
		prtd->trailing_samples_drop = metadata->value[0];
		break;
	case SNDRV_COMPRESS_ENCODER_DELAY:
		prtd->initial_samples_drop = metadata->value[0];
		if (prtd->next_track_stream_id) {
			ret = q6asm_open_write(prtd->audio_client,
					       prtd->next_track_stream_id,
					       prtd->codec.id,
					       prtd->codec.profile,
					       prtd->bits_per_sample,
				       true);
			if (ret < 0) {
				dev_err(component->dev, "q6asm_open_write failed\n");
				return ret;
			}
			ret = __q6asm_dai_compr_set_codec_params(component, stream,
								 &prtd->codec,
								 prtd->next_track_stream_id);
			if (!ret && prtd->osborn_component && prtd->ddp.params_length)
				ret = osborn_ddp_send(prtd, prtd->next_track_stream_id,
						      &prtd->ddp);
			if (ret < 0) {
				q6asm_cmd(prtd->audio_client, prtd->next_track_stream_id,
					  CMD_CLOSE);
				return ret;
			}

			ret = q6asm_stream_remove_initial_silence(prtd->audio_client,
						    prtd->next_track_stream_id,
						    prtd->initial_samples_drop);
			if (ret < 0) {
				q6asm_cmd(prtd->audio_client, prtd->next_track_stream_id,
					  CMD_CLOSE);
				return ret;
			}
			prtd->next_track_stream_id = 0;

		}

		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int q6asm_dai_compr_trigger(struct snd_soc_component *component,
				   struct snd_compr_stream *stream, int cmd)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	unsigned long flags;
	int ret = 0;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		ret = q6asm_run_nowait(prtd->audio_client, prtd->stream_id,
				       0, 0, 0);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		spin_lock_irqsave(&prtd->lock, flags);
		if (!prtd->osborn_eos_sent)
			ret = q6asm_cmd_nowait(prtd->audio_client, prtd->stream_id,
					       CMD_EOS);
		if (prtd->osborn_drain_armed)
			osborn_compr_cancel_drain(prtd);
		spin_unlock_irqrestore(&prtd->lock, flags);
		break;
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		ret = q6asm_cmd_nowait(prtd->audio_client, prtd->stream_id,
				       CMD_PAUSE);
		break;
	case SND_COMPR_TRIGGER_NEXT_TRACK:
		if (q6asm_osborn_single_track(prtd->codec.id))
			return -EOPNOTSUPP;
		prtd->next_track = true;
		prtd->next_track_stream_id = (prtd->stream_id == 1 ? 2 : 1);
		break;
	case SND_COMPR_TRIGGER_DRAIN:
	case SND_COMPR_TRIGGER_PARTIAL_DRAIN:
		if (prtd->osborn_component &&
		    READ_ONCE(runtime->state) == SNDRV_PCM_STATE_DRAINING)
			return osborn_compr_start_drain(prtd);
		spin_lock_irqsave(&prtd->lock, flags);
		prtd->notify_on_drain = true;
		spin_unlock_irqrestore(&prtd->lock, flags);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int q6asm_dai_compr_pointer(struct snd_soc_component *component,
				   struct snd_compr_stream *stream,
				   struct snd_compr_tstamp64 *tstamp)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	unsigned long flags;
	u64 total, usec;
	u32 stream_id;
	bool query;
	int ret;

	spin_lock_irqsave(&prtd->lock, flags);
	total = prtd->copied_total;
	tstamp->copied_total = total;
	tstamp->byte_offset = prtd->pcm_size ? do_div(total, prtd->pcm_size) : 0;
	tstamp->sampling_rate = prtd->codec.sample_rate;
	stream_id = prtd->stream_id;
	query = prtd->query_session_time && prtd->bytes_sent &&
		(runtime->state == SNDRV_PCM_STATE_RUNNING ||
		 runtime->state == SNDRV_PCM_STATE_PAUSED ||
		 runtime->state == SNDRV_PCM_STATE_DRAINING);
	spin_unlock_irqrestore(&prtd->lock, flags);

	/* Poll and write also ask for the pointer. Bound DSP traffic and keep
	 * byte accounting active on firmware without an AVSYNC response.
	 */
	if (query && time_after_eq(jiffies, prtd->next_time_query)) {
		ret = q6asm_get_session_time(prtd->audio_client, stream_id, &usec);
		if (ret) {
			prtd->next_time_query = jiffies + HZ;
			dev_dbg_ratelimited(component->dev, "AVSYNC query failed: %d\n", ret);
		} else {
			prtd->rendered_frames = mul_u64_u32_div(usec, tstamp->sampling_rate,
							       USEC_PER_SEC);
			prtd->next_time_query = jiffies + 1;
		}
	}
	tstamp->pcm_io_frames = prtd->rendered_frames;
	return 0;
}

static int q6asm_compr_copy(struct snd_soc_component *component,
			    struct snd_compr_stream *stream, char __user *buf,
			    size_t count)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	unsigned long flags;
	u32 wflags = 0;
	uint64_t avail, bytes_in_flight = 0;
	void *dstn;
	size_t copy;
	u32 app_pointer;
	uint64_t bytes_received;
	uint64_t temp_bytes_received;

	bytes_received = prtd->bytes_received;
	temp_bytes_received = bytes_received;

	/**
	 * Make sure that next track data pointer is aligned at 32 bit boundary
	 * This is a Mandatory requirement from DSP data buffers alignment
	 */
	if (prtd->next_track) {
		bytes_received = ALIGN(prtd->bytes_received, prtd->pcm_count);
		temp_bytes_received = bytes_received;
	}

	app_pointer = do_div(temp_bytes_received, prtd->pcm_size);
	dstn = prtd->dma_buffer.area + app_pointer;

	if (count < prtd->pcm_size - app_pointer) {
		if (copy_from_user(dstn, buf, count))
			return -EFAULT;
	} else {
		copy = prtd->pcm_size - app_pointer;
		if (copy_from_user(dstn, buf, copy))
			return -EFAULT;
		if (copy_from_user(prtd->dma_buffer.area, buf + copy,
				   count - copy))
			return -EFAULT;
	}

	spin_lock_irqsave(&prtd->lock, flags);

	bytes_in_flight = prtd->bytes_received - prtd->copied_total;

	if (prtd->next_track) {
		prtd->next_track = false;
		prtd->copied_total = ALIGN(prtd->copied_total, prtd->pcm_count);
		prtd->bytes_sent = ALIGN(prtd->bytes_sent, prtd->pcm_count);
	}

	prtd->bytes_received = bytes_received + count;

	/* Kick off the data to dsp if its starving!! */
	if (prtd->state == Q6ASM_STREAM_RUNNING && (bytes_in_flight == 0)) {
		uint32_t bytes_to_write = prtd->pcm_count;

		avail = prtd->bytes_received - prtd->bytes_sent;

		if (avail < prtd->pcm_count)
			bytes_to_write = avail;

		q6asm_write_async(prtd->audio_client, prtd->stream_id,
				  bytes_to_write, 0, 0, wflags);
		prtd->bytes_sent += bytes_to_write;
	}

	spin_unlock_irqrestore(&prtd->lock, flags);

	return count;
}

static int q6asm_dai_compr_mmap(struct snd_soc_component *component,
				struct snd_compr_stream *stream,
				struct vm_area_struct *vma)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6asm_dai_rtd *prtd = runtime->private_data;
	struct device *dev = component->dev;

#ifdef Q6ASM_OSBORN_ION
	if (prtd->ion_buffer.handle)
		return msm_audio_ion_mmap(&prtd->ion_buffer, vma);
#endif
	return dma_mmap_coherent(dev, vma,
			prtd->dma_buffer.area, prtd->dma_buffer.addr,
			prtd->dma_buffer.bytes);
}

static int q6asm_dai_compr_get_caps(struct snd_soc_component *component,
				    struct snd_compr_stream *stream,
				    struct snd_compr_caps *caps)
{
	caps->direction = SND_COMPRESS_PLAYBACK;
	caps->min_fragment_size = COMPR_PLAYBACK_MIN_FRAGMENT_SIZE;
	caps->max_fragment_size = COMPR_PLAYBACK_MAX_FRAGMENT_SIZE;
	caps->min_fragments = COMPR_PLAYBACK_MIN_NUM_FRAGMENTS;
	caps->max_fragments = COMPR_PLAYBACK_MAX_NUM_FRAGMENTS;
	caps->num_codecs = 5;
	caps->codecs[0] = SND_AUDIOCODEC_MP3;
	caps->codecs[1] = SND_AUDIOCODEC_FLAC;
	caps->codecs[2] = SND_AUDIOCODEC_WMA;
	caps->codecs[3] = SND_AUDIOCODEC_ALAC;
	caps->codecs[4] = SND_AUDIOCODEC_APE;
	if (stream->osborn_next_options) {
		static const u32 codecs[] = {
			OSBORN44_SND_AUDIOCODEC_MP3, OSBORN44_SND_AUDIOCODEC_AAC,
			OSBORN44_SND_AUDIOCODEC_AC3, OSBORN44_SND_AUDIOCODEC_EAC3,
			OSBORN44_SND_AUDIOCODEC_MP2, OSBORN44_SND_AUDIOCODEC_PCM,
			OSBORN44_SND_AUDIOCODEC_WMA, OSBORN44_SND_AUDIOCODEC_WMA_PRO,
			OSBORN44_SND_AUDIOCODEC_FLAC, OSBORN44_SND_AUDIOCODEC_VORBIS,
			OSBORN44_SND_AUDIOCODEC_ALAC, OSBORN44_SND_AUDIOCODEC_APE,
			OSBORN44_SND_AUDIOCODEC_DTS, OSBORN44_SND_AUDIOCODEC_DSD,
			OSBORN44_SND_AUDIOCODEC_APTX,
		};

		caps->num_codecs = ARRAY_SIZE(codecs);
		memcpy(caps->codecs, codecs, sizeof(codecs));
	}

	return 0;
}

static int q6asm_dai_compr_get_codec_caps(struct snd_soc_component *component,
					  struct snd_compr_stream *stream,
					  struct snd_compr_codec_caps *codec)
{
	if (stream->osborn_next_options) {
		static const u32 rates[] = {
			8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
			64000, 88200, 96000, 128000, 176400, 192000,
			352800, 384000, 2822400, 5644800,
		};
		struct snd_codec_desc *desc;

		switch (codec->codec) {
		case OSBORN44_SND_AUDIOCODEC_MP3:
			desc = &codec->descriptor[0];
			desc->modes = OSBORN44_SND_AUDIOCHANMODE_MP3_STEREO;
			break;
		case OSBORN44_SND_AUDIOCODEC_AAC:
			desc = &codec->descriptor[1];
			desc->formats = OSBORN44_SND_AUDIOSTREAMFORMAT_MP4ADTS |
					OSBORN44_SND_AUDIOSTREAMFORMAT_RAW;
			break;
		case OSBORN44_SND_AUDIOCODEC_AC3:
		case OSBORN44_SND_AUDIOCODEC_EAC3:
		case OSBORN44_SND_AUDIOCODEC_FLAC:
		case OSBORN44_SND_AUDIOCODEC_VORBIS:
		case OSBORN44_SND_AUDIOCODEC_ALAC:
		case OSBORN44_SND_AUDIOCODEC_APE:
		case OSBORN44_SND_AUDIOCODEC_DTS:
		case OSBORN44_SND_AUDIOCODEC_DSD:
		case OSBORN44_SND_AUDIOCODEC_APTX:
			return 0;
		default:
			return -EINVAL;
		}
		codec->num_descriptors = 2;
		desc->max_ch = 2;
		memcpy(desc->sample_rates, rates, sizeof(rates));
		desc->num_sample_rates = ARRAY_SIZE(rates);
		desc->bit_rate[0] = 320;
		desc->bit_rate[1] = 128;
		desc->num_bitrates = 2;
		return 0;
	}

	switch (codec->codec) {
	case SND_AUDIOCODEC_MP3:
		*codec = q6asm_compr_caps;
		break;
	default:
		break;
	}

	return 0;
}

static int osborn_compr_gain(struct q6asm_dai_rtd *prtd, u32 left, u32 right)
{
	struct snd_compr_osborn *mix = prtd->cstream->device->osborn;

	return q6asm_osborn_compr_gain(prtd->audio_client, READ_ONCE(prtd->stream_id),
				       prtd->codec.ch_in, left, right,
				       mix->mapped ? mix->map : NULL);
}

static int q6asm_compr_trigger(struct snd_soc_component *component,
			       struct snd_compr_stream *stream, int cmd)
{
	struct snd_compr_osborn *mix = stream->device->osborn;
	int ret;

	if (mix && cmd == SNDRV_PCM_TRIGGER_START) {
		ret = osborn_compr_gain(stream->runtime->private_data, mix->gain[0],
					 mix->gain[1]);
		if (ret < 0)
			dev_warn(component->dev, "Initial compressed gain failed: %d\n", ret);
	}
	return q6asm_dai_compr_trigger(component, stream, cmd);
}

static const struct snd_compress_ops q6asm_dai_compress_ops = {
	.open		= q6asm_dai_compr_open,
	.free		= q6asm_dai_compr_free,
	.set_params	= q6asm_dai_compr_set_params,
	.set_metadata	= q6asm_dai_compr_set_metadata,
	.pointer	= q6asm_dai_compr_pointer,
	.trigger	= q6asm_compr_trigger,
	.get_caps	= q6asm_dai_compr_get_caps,
	.get_codec_caps	= q6asm_dai_compr_get_codec_caps,
	.mmap		= q6asm_dai_compr_mmap,
	.copy		= q6asm_compr_copy,
};

#if IS_ENABLED(CONFIG_SND_SOC_OSBORN)
static const DECLARE_TLV_DB_LINEAR(osborn_pcm_gain_tlv, 0, 0x2000);

static int osborn_pcm_volume(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *control, bool write)
{
	struct snd_pcm_volume *info = snd_kcontrol_chip(kctl);
	struct snd_pcm_substream *substream;
	struct q6asm_dai_rtd *prtd;
	unsigned int idx = snd_ctl_get_ioffidx(kctl, &control->id);
	long *value = &control->value.integer.value[0];
	int ret;

	if (write && (*value < 0 || *value > 0x2000))
		return -EINVAL;
	/* The open mutex pins runtime and the client through the synchronous APR call. */
	guard(mutex)(&info->pcm->open_mutex);
	substream = info->pcm->streams[info->stream].substream;
	while (substream && substream->number != idx)
		substream = substream->next;
	if (!substream)
		return -ENODEV;
	prtd = substream->runtime ? substream->runtime->private_data : NULL;
	if (!prtd) {
		if (!write)
			*value = 0;
		return 0;
	}
	if (!prtd->osborn_pcm || !prtd->audio_client)
		return -ENODEV;
	guard(mutex)(&prtd->gain_lock);
	if (!write) {
		*value = prtd->volume;
		return 0;
	}
	if (prtd->state != Q6ASM_STREAM_RUNNING)
		return -EBADFD;
	ret = q6asm_osborn_set_volume(prtd->audio_client, prtd->stream_id, *value);
	if (ret)
		return ret;
	ret = prtd->volume != *value;
	prtd->volume = *value;
	return ret;
}

static int osborn_pcm_volume_get(struct snd_kcontrol *kctl,
				 struct snd_ctl_elem_value *control)
{
	return osborn_pcm_volume(kctl, control, false);
}

static int osborn_pcm_volume_put(struct snd_kcontrol *kctl,
				 struct snd_ctl_elem_value *control)
{
	return osborn_pcm_volume(kctl, control, true);
}
#endif

static int q6asm_dai_pcm_new(struct snd_soc_component *component,
			     struct snd_soc_pcm_runtime *rtd)
{
	struct snd_pcm *pcm = rtd->pcm;
	size_t size = q6asm_dai_hardware_playback.buffer_bytes_max;

	if (soc_card_is_osborn(rtd->card) && osborn_pcm_frontend(rtd->dai_link->id)) {
		size = OSBORN_PCM_MAX_BUFFER_BYTES;
#if IS_ENABLED(CONFIG_SND_SOC_OSBORN)
		if (pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream) {
			struct snd_pcm_volume *info;
			int ret;

			ret = snd_pcm_add_volume_ctls(pcm, SNDRV_PCM_STREAM_PLAYBACK,
						      NULL, 1, rtd->dai_link->id, &info);
			if (ret < 0)
				return ret;
			info->kctl->put = osborn_pcm_volume_put;
			info->kctl->get = osborn_pcm_volume_get;
			info->kctl->tlv.p = osborn_pcm_gain_tlv;
		}
#endif
	}
	return snd_pcm_set_fixed_buffer_all(pcm, SNDRV_DMA_TYPE_DEV,
					    component->dev, size);
}

static const struct snd_soc_dapm_widget q6asm_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("MM_DL1", "MultiMedia1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL2", "MultiMedia2 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL3", "MultiMedia3 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL4", "MultiMedia4 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL5", "MultiMedia5 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL6", "MultiMedia6 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL7", "MultiMedia7 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("MM_DL8", "MultiMedia8 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL1", "MultiMedia1 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL2", "MultiMedia2 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL3", "MultiMedia3 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL4", "MultiMedia4 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL5", "MultiMedia5 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL6", "MultiMedia6 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL7", "MultiMedia7 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("MM_UL8", "MultiMedia8 Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_component_driver q6asm_fe_dai_component = {
	.name			= DRV_NAME,
	.open			= q6asm_dai_open,
	.hw_params		= q6asm_dai_hw_params,
	.close			= q6asm_dai_close,
	.prepare		= q6asm_dai_prepare,
	.trigger		= q6asm_dai_trigger,
	.pointer		= q6asm_dai_pointer,
	.delay			= q6asm_dai_delay,
	.delay_blk		= 1,
	.pcm_construct		= q6asm_dai_pcm_new,
	.compress_ops		= &q6asm_dai_compress_ops,
	.dapm_widgets		= q6asm_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(q6asm_dapm_widgets),
	.legacy_dai_naming	= 1,
};

static struct snd_soc_dai_driver q6asm_fe_dais_template[] = {
	Q6ASM_FEDAI_DRIVER(1),
	Q6ASM_FEDAI_DRIVER(2),
	Q6ASM_FEDAI_DRIVER(3),
	Q6ASM_FEDAI_DRIVER(4),
	Q6ASM_FEDAI_DRIVER(5),
	Q6ASM_FEDAI_DRIVER(6),
	Q6ASM_FEDAI_DRIVER(7),
	Q6ASM_FEDAI_DRIVER(8),
};

static int osborn_map_info(struct snd_kcontrol *ctl, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 8;
	info->value.integer.min = 0;
	info->value.integer.max = U32_MAX;
	return 0;
}

static int osborn_map_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	struct snd_compr *compr = snd_kcontrol_chip(ctl);
	unsigned int i;

	guard(mutex)(&compr->lock);
	for (i = 0; i < ARRAY_SIZE(compr->osborn->map); i++)
		value->value.integer.value[i] = compr->osborn->map[i];
	return 0;
}

static int osborn_map_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	struct snd_compr *compr = snd_kcontrol_chip(ctl);
	unsigned int i;

	guard(mutex)(&compr->lock);
	for (i = 0; i < ARRAY_SIZE(compr->osborn->map); i++)
		compr->osborn->map[i] = (u8)value->value.integer.value[i];
	compr->osborn->mapped = true;
	return 0;
}

static int osborn_gain_info(struct snd_kcontrol *ctl, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 2;
	info->value.integer.min = 0;
	info->value.integer.max = 0x2000;
	return 0;
}

static int osborn_gain_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	struct snd_compr *compr = snd_kcontrol_chip(ctl);

	guard(mutex)(&compr->lock);
	value->value.integer.value[0] = compr->osborn->gain[0];
	value->value.integer.value[1] = compr->osborn->gain[1];
	return 0;
}

static int osborn_gain_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	struct snd_compr *compr = snd_kcontrol_chip(ctl);
	struct snd_compr_osborn *mix = compr->osborn;
	const long *v = value->value.integer.value;
	struct q6asm_dai_rtd *prtd;
	int ret;

	if (v[0] < 0 || v[0] > 0x2000 || v[1] < 0 || v[1] > 0x2000)
		return -EINVAL;

	guard(mutex)(&compr->lock);
	if (mix->playback) {
		prtd = mix->playback->runtime->private_data;
		if (prtd && prtd->state == Q6ASM_STREAM_RUNNING) {
			ret = osborn_compr_gain(prtd, v[0], v[1]);
			if (ret < 0)
				return ret;
		}
	}
	mix->gain[0] = v[0];
	mix->gain[1] = v[1];
	return 0;
}

static int osborn_dec_info(struct snd_kcontrol *ctl, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 128;
	info->value.integer.min = 0;
	info->value.integer.max = U32_MAX;
	return 0;
}

static int osborn_dec_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	/* The factory mixer is a command interface with no readback. */
	memset(value->value.integer.value, 0, sizeof(value->value.integer.value));
	return 0;
}

static int osborn_dec_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *value)
{
	struct snd_compr *compr = snd_kcontrol_chip(ctl);
	struct osborn44_snd_dec_ddp ddp = {};
	const long *v = value->value.integer.value;
	struct snd_compr_stream *stream;
	struct q6asm_dai_rtd *prtd;
	unsigned int i;
	int ret;

	guard(mutex)(&compr->lock);
	stream = compr->osborn->playback;
	if (!stream || !stream->runtime)
		return -EINVAL;
	prtd = stream->runtime->private_data;
	if (!prtd || !prtd->osborn_component || !prtd->audio_client)
		return -EINVAL;
	if (prtd->codec.id != OSBORN44_SND_AUDIOCODEC_AC3 &&
	    prtd->codec.id != OSBORN44_SND_AUDIOCODEC_EAC3)
		return 0;

	/* Count followed by interleaved id/value pairs. Compat longs can
	 * contain sign-extended 32-bit words. Validate all before sending.
	 */
	if (v[0] < 0 || v[0] > OSBORN44_SND_DEC_DDP_MAX_PARAMS)
		return -EINVAL;
	ddp.params_length = v[0];
	for (i = 0; i < ddp.params_length; i++) {
		s64 id = v[1 + i * 2], param = v[2 + i * 2];

		if (id < S32_MIN || id > U32_MAX || param < S32_MIN || param > U32_MAX)
			return -EINVAL;
		ddp.params_id[i] = id;
		ddp.params_value[i] = param;
	}
	ret = osborn_ddp_send(prtd, READ_ONCE(prtd->stream_id), &ddp);
	if (!ret)
		prtd->ddp = ddp;
	return ret;
}

static int q6asm_dai_compress_new(struct snd_soc_pcm_runtime *rtd)
{
	char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
	struct snd_kcontrol_new ctl = {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = name,
		.info = osborn_dec_info,
		.get = osborn_dec_get,
		.put = osborn_dec_put,
	};
	int ret;

	ret = snd_soc_new_compress(rtd);
	if (ret || !soc_card_is_osborn(rtd->card) ||
	    rtd->compr->direction != SND_COMPRESS_PLAYBACK)
		return ret;
	rtd->compr->osborn = devm_kzalloc(rtd->card->dev, sizeof(*rtd->compr->osborn),
					  GFP_KERNEL);
	if (!rtd->compr->osborn)
		return -ENOMEM;
	rtd->compr->osborn->gain[0] = 0x2000;
	rtd->compr->osborn->gain[1] = 0x2000;
	snprintf(name, sizeof(name), "Audio Stream %d Dec Params", rtd->compr->device);
	ret = snd_ctl_add(rtd->card->snd_card, snd_ctl_new1(&ctl, rtd->compr));
	if (ret)
		return ret;

	snprintf(name, sizeof(name), "Compress Playback %d Volume", rtd->compr->device);
	ctl.access = SNDRV_CTL_ELEM_ACCESS_TLV_READ | SNDRV_CTL_ELEM_ACCESS_READWRITE;
	ctl.tlv.p = osborn_pcm_gain_tlv;
	ctl.info = osborn_gain_info;
	ctl.get = osborn_gain_get;
	ctl.put = osborn_gain_put;
	ret = snd_ctl_add(rtd->card->snd_card, snd_ctl_new1(&ctl, rtd->compr));
	if (ret)
		return ret;

	snprintf(name, sizeof(name), "Playback Channel Map%d", rtd->compr->device);
	ctl.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
	ctl.tlv.p = NULL;
	ctl.info = osborn_map_info;
	ctl.get = osborn_map_get;
	ctl.put = osborn_map_put;
	return snd_ctl_add(rtd->card->snd_card, snd_ctl_new1(&ctl, rtd->compr));
}

static const struct snd_soc_dai_ops q6asm_dai_ops = {
	.compress_new = q6asm_dai_compress_new,
};

static int of_q6asm_parse_dai_data(struct device *dev,
				    struct q6asm_dai_data *pdata)
{
	struct snd_soc_dai_driver *dai_drv;
	struct snd_soc_pcm_stream empty_stream;
	struct device_node *node;
	int ret, id, dir, idx = 0;


	pdata->num_dais = of_get_child_count(dev->of_node);
	if (!pdata->num_dais) {
		dev_err(dev, "No dais found in DT\n");
		return -EINVAL;
	}

	pdata->dais = devm_kcalloc(dev, pdata->num_dais, sizeof(*dai_drv),
				   GFP_KERNEL);
	if (!pdata->dais)
		return -ENOMEM;

	memset(&empty_stream, 0, sizeof(empty_stream));

	for_each_child_of_node(dev->of_node, node) {
		ret = of_property_read_u32(node, "reg", &id);
		if (ret || id >= MAX_SESSIONS || id < 0) {
			dev_err(dev, "valid dai id not found:%d\n", ret);
			continue;
		}

		dai_drv = &pdata->dais[idx++];
		*dai_drv = q6asm_fe_dais_template[id];

		ret = of_property_read_u32(node, "direction", &dir);
		if (ret)
			continue;

		if (dir == Q6ASM_DAI_RX)
			dai_drv->capture = empty_stream;
		else if (dir == Q6ASM_DAI_TX)
			dai_drv->playback = empty_stream;

		if (of_property_read_bool(node, "is-compress-dai"))
			dai_drv->ops = &q6asm_dai_ops;
	}

	return 0;
}

static int q6asm_dai_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct of_phandle_args args;
	struct q6asm_dai_data *pdata;
	int rc;

	pdata = devm_kzalloc(dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	rc = of_parse_phandle_with_fixed_args(node, "iommus", 1, 0, &args);
	if (rc < 0)
		pdata->sid = -1;
	else {
		pdata->sid = args.args[0] & SID_MASK_DEFAULT;
		of_node_put(args.np);
	}

	dev_set_drvdata(dev, pdata);

	rc = of_q6asm_parse_dai_data(dev, pdata);
	if (rc)
		return rc;

#ifdef Q6ASM_OSBORN_ION
	/* Register the mapping owner first so ASoC tears down streams first. */
	if (pdata->sid >= 0 && of_machine_is_compatible("smartisan,osborn")) {
		rc = msm_audio_smmu_init(dev, pdata->sid);
		if (rc)
			return rc;
	}
#endif
	return devm_snd_soc_register_component(dev, &q6asm_fe_dai_component,
					       pdata->dais, pdata->num_dais);
}

#ifdef CONFIG_OF
static const struct of_device_id q6asm_dai_device_id[] = {
	{ .compatible = "qcom,q6asm-dais" },
	{},
};
MODULE_DEVICE_TABLE(of, q6asm_dai_device_id);
#endif

static struct platform_driver q6asm_dai_platform_driver = {
	.driver = {
		.name = "q6asm-dai",
		.of_match_table = of_match_ptr(q6asm_dai_device_id),
	},
	.probe = q6asm_dai_probe,
};
module_platform_driver(q6asm_dai_platform_driver);

MODULE_DESCRIPTION("Q6ASM dai driver");
MODULE_LICENSE("GPL v2");
