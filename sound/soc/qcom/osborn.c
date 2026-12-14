// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 uses the ADSP secondary MI2S port for its MAX98927. */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/qdsp6v2/audio_notifier.h>
#include <sound/info.h>
#include <dt-bindings/sound/qcom,q6afe.h>
#include <dt-bindings/sound/qcom,q6asm.h>
#include <sound/jack.h>
#include <linux/platform_device.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "common.h"
#include "qdsp6/q6afe.h"
#include "usb_offload_utils.h"

struct osborn_audio {
	struct mutex speaker_lock;
	unsigned int speaker_users;
	struct snd_soc_jack jack;
	bool jack_setup;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
};

static int osborn_speaker_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct osborn_audio *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF;
	int ret;

	guard(mutex)(&data->speaker_lock);
	/* RX and TX use separate AFE ports but share the amplifier and BCLK. */
	ret = snd_soc_dai_set_fmt(cpu, fmt | SND_SOC_DAIFMT_BP_FP);
	if (ret)
		return ret;
	if (!data->speaker_users) {
		ret = snd_soc_dai_set_fmt(snd_soc_rtd_to_codec(rtd, 0),
					  fmt | SND_SOC_DAIFMT_BC_FC);
		if (ret)
			return ret;
		ret = snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
					     48000 * 2 * 16, SND_SOC_CLOCK_OUT);
		if (ret)
			return ret;
	}
	data->speaker_users++;
	return 0;
}

static void osborn_speaker_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct osborn_audio *data = snd_soc_card_get_drvdata(rtd->card);
	int ret;

	guard(mutex)(&data->speaker_lock);
	if (WARN_ON_ONCE(!data->speaker_users) || --data->speaker_users)
		return;

	ret = snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
				     Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT, 0,
				     SND_SOC_CLOCK_OUT);
	if (ret)
		dev_warn(rtd->card->dev, "Failed to stop speaker bit clock: %d\n", ret);
}

static int osborn_be_params(struct snd_soc_pcm_runtime *rtd,
				 struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *formats = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_none(formats);
	snd_mask_set_format(formats, SNDRV_PCM_FORMAT_S16_LE);
	return 0;
}

static const struct snd_soc_ops osborn_speaker_ops = {
	.startup = osborn_speaker_startup,
	.shutdown = osborn_speaker_shutdown,
};

static int osborn_codec_init(struct snd_soc_pcm_runtime *rtd)
{
	struct osborn_audio *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
}

static int osborn_usb_init(struct snd_soc_pcm_runtime *rtd)
{
	struct osborn_audio *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
					       &data->usb_offload_jack_setup);
}

static void osborn_usb_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct osborn_audio *data = snd_soc_card_get_drvdata(rtd->card);

	qcom_snd_usb_offload_jack_remove(rtd, &data->usb_offload_jack_setup);
}

static int osborn_codec_sysclk(struct snd_pcm_substream *substream, unsigned int rate)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	int clk = cpu->id == LPI_MI2S_RX_0 ? Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT :
					     Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT;

	return snd_soc_dai_set_sysclk(cpu, clk, rate, SND_SOC_CLOCK_OUT);
}

static int osborn_codec_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	int ret;

	ret = snd_soc_dai_set_fmt(snd_soc_rtd_to_cpu(rtd, 0),
				  SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_BP_FP);
	if (ret)
		return ret;
	return osborn_codec_sysclk(substream, 48000 * 2 * 16);
}

static void osborn_codec_shutdown(struct snd_pcm_substream *substream)
{
	osborn_codec_sysclk(substream, 0);
}

static const struct snd_soc_ops osborn_codec_ops = {
	.startup = osborn_codec_startup,
	.shutdown = osborn_codec_shutdown,
};

#if defined(CONFIG_SND_PROC_FS) && IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON)
/* Keep the legacy state file scoped to this card and its ALSA lifetime. */
struct osborn_card_state {
	struct notifier_block notifier;
	char ssr[32];
	wait_queue_head_t wait;
	struct snd_card *card;
};

static int osborn_state_event(struct notifier_block *nb, unsigned long event,
			      void *unused)
{
	struct osborn_card_state *state =
		container_of(nb, struct osborn_card_state, notifier);

	if (event != AUDIO_NOTIFIER_SERVICE_DOWN && event != AUDIO_NOTIFIER_SERVICE_UP)
		return NOTIFY_DONE;

	snd_card_change_online_state(state->card, event == AUDIO_NOTIFIER_SERVICE_UP);
	return NOTIFY_OK;
}

static ssize_t osborn_state_read(struct snd_info_entry *entry, void *private,
				 struct file *file, char __user *buf,
				 size_t count, loff_t pos)
{
	struct osborn_card_state *state = entry->private_data;
	const char *text = snd_card_is_online_state(state->card) ? "ONLINE\n" : "OFFLINE\n";

	return simple_read_from_buffer(buf, count, &pos, text, strlen(text));
}

static __poll_t osborn_state_poll(struct snd_info_entry *entry, void *private,
				  struct file *file, poll_table *wait)
{
	struct osborn_card_state *state = entry->private_data;

	poll_wait(file, &state->wait, wait);
	if (atomic_xchg(&state->card->offline_change, 0))
		return EPOLLIN | EPOLLPRI | EPOLLRDNORM;
	return 0;
}

static const struct snd_info_entry_ops osborn_state_ops = {
	.read = osborn_state_read,
	.poll = osborn_state_poll,
};

static void osborn_state_free(struct snd_info_entry *entry)
{
	struct osborn_card_state *state = entry->private_data;

	audio_notifier_deregister(state->ssr);
	RCU_INIT_POINTER(state->card->offline_poll_wait, NULL);
	/* Drain potential codec wakeups before notifying epoll of teardown. */
	synchronize_rcu();
	wake_up_pollfree(&state->wait);
	synchronize_rcu();
	kfree(state);
}

static int osborn_state_init(struct snd_soc_card *card)
{
	struct osborn_card_state *state;
	struct snd_info_entry *entry;
	int ret;

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;

	init_waitqueue_head(&state->wait);
	state->card = card->snd_card;
	state->notifier.notifier_call = osborn_state_event;
	snprintf(state->ssr, sizeof(state->ssr), "osborn-card-%d", state->card->number);
	ret = audio_notifier_register(state->ssr, AUDIO_NOTIFIER_ADSP_DOMAIN, &state->notifier);
	if (ret) {
		kfree(state);
		return ret;
	}

	entry = snd_info_create_card_entry(card->snd_card, "state", NULL);
	if (!entry) {
		audio_notifier_deregister(state->ssr);
		kfree(state);
		return -ENOMEM;
	}
	rcu_assign_pointer(state->card->offline_poll_wait, &state->wait);
	entry->private_data = state;
	entry->private_free = osborn_state_free;
	entry->content = SNDRV_INFO_CONTENT_DATA;
	entry->size = 16;
	entry->c.ops = &osborn_state_ops;
	return 0;
}
#endif

/* These stream widgets already connect to the Q6ASM MM_DL/MM_UL AIFs. */
static int osborn_media_dapm_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dapm_widget *widget;

	/* Factory FE probe marked the stream ends, not the whole DPCM link. */
	if (!rtd->dai_link->capture_only) {
		widget = snd_soc_dai_get_widget_playback(dai);
		if (widget)
			widget->ignore_suspend = 1;
	}
	if (!rtd->dai_link->playback_only) {
		widget = snd_soc_dai_get_widget_capture(dai);
		if (widget)
			widget->ignore_suspend = 1;
	}

	return 0;
}

/* Original SDM660 media links trigger only after their back ends. */
static void osborn_media_link(struct snd_soc_dai_link *link)
{
	if (!link->dynamic || link->id < MSM_FRONTEND_DAI_MULTIMEDIA1 ||
	    link->id > MSM_FRONTEND_DAI_MULTIMEDIA8)
		return;

	link->init = osborn_media_dapm_init;
	link->trigger[SNDRV_PCM_STREAM_PLAYBACK] = SND_SOC_DPCM_TRIGGER_POST;
	link->trigger[SNDRV_PCM_STREAM_CAPTURE] = SND_SOC_DPCM_TRIGGER_POST;
	link->ignore_pmdown_time = link->id != MSM_FRONTEND_DAI_MULTIMEDIA7;

	switch (link->id) {
	case MSM_FRONTEND_DAI_MULTIMEDIA3:
		link->stream_name = "ULL";
		link->playback_only = 1;
		break;
	case MSM_FRONTEND_DAI_MULTIMEDIA4:
		link->stream_name = "Compress1";
		link->async_ops = ASYNC_DPCM_SND_SOC_HW_PARAMS;
		link->playback_only = 1;
		break;
	case MSM_FRONTEND_DAI_MULTIMEDIA7:
		link->stream_name = "Compress2";
		link->playback_only = 1;
		break;
	}
}

static int osborn_audio_probe(struct platform_device *pdev)
{
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	struct osborn_audio *data;
	int i, ret;

	card = devm_kzalloc(&pdev->dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;
	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	mutex_init(&data->speaker_lock);
	snd_soc_card_set_drvdata(card, data);
	card->owner = THIS_MODULE;
	card->driver_name = "osborn";
#if defined(CONFIG_SND_PROC_FS) && IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON)
	card->late_probe = osborn_state_init;
#endif
	card->dev = &pdev->dev;
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;
	for_each_card_prelinks(card, i, link) {
		if (!link->no_pcm) {
			osborn_media_link(link);
			continue;
		}
		switch (link->id) {
		case SECONDARY_MI2S_RX:
		case SECONDARY_MI2S_TX:
			link->be_hw_params_fixup = osborn_be_params;
			link->ops = &osborn_speaker_ops;
			break;
		case USB_RX:
			link->init = osborn_usb_init;
			link->exit = osborn_usb_exit;
			break;
		case LPI_MI2S_RX_0:
			link->be_hw_params_fixup = osborn_be_params;
			link->init = osborn_codec_init;
			fallthrough;
		case LPI_MI2S_TX_3:
			link->be_hw_params_fixup = osborn_be_params;
			link->ops = &osborn_codec_ops;
			link->async_ops = ASYNC_DPCM_SND_SOC_HW_PARAMS |
					  ASYNC_DPCM_SND_SOC_PREPARE;
			break;
		default:
			return -EINVAL;
		}
	}
	return devm_snd_soc_register_card(&pdev->dev, card);
}

static const struct of_device_id osborn_audio_match[] = {
	{ .compatible = "smartisan,osborn-sndcard" },
	{}
};
MODULE_DEVICE_TABLE(of, osborn_audio_match);

static struct platform_driver osborn_audio_driver = {
	.probe = osborn_audio_probe,
	.driver = {
		.name = "osborn-audio",
		.of_match_table = osborn_audio_match,
	},
};
module_platform_driver(osborn_audio_driver);

MODULE_DESCRIPTION("Smartisan Osborn ADSP audio card");
MODULE_LICENSE("GPL");
