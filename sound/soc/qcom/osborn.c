// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 uses the ADSP secondary MI2S port for its MAX98927. */
#include <linux/module.h>
#include <dt-bindings/sound/qcom,q6afe.h>
#include <sound/jack.h>
#include <linux/platform_device.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "common.h"
#include "qdsp6/q6afe.h"
#include "usb_offload_utils.h"

static int osborn_speaker_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF;
	int ret;

	ret = snd_soc_dai_set_fmt(cpu, fmt | SND_SOC_DAIFMT_BP_FP);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_fmt(snd_soc_rtd_to_codec(rtd, 0), fmt | SND_SOC_DAIFMT_BC_FC);
	if (ret)
		return ret;
	return snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
				      48000 * 2 * 16, SND_SOC_CLOCK_OUT);
}

static void osborn_speaker_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0), Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			       0, SND_SOC_CLOCK_OUT);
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

struct osborn_audio {
	struct snd_soc_jack jack;
	bool jack_setup;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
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
	snd_soc_card_set_drvdata(card, data);
	card->owner = THIS_MODULE;
	card->driver_name = "osborn";
	card->dev = &pdev->dev;
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;
	for_each_card_prelinks(card, i, link) {
		if (!link->no_pcm)
			continue;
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
