// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2011-2014, The Linux Foundation. All rights reserved.

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

/* A dummy driver useful only to advertise hardware parameters */
static struct snd_soc_dai_driver msm_stub_dais[] = {
	{
		.name = "msm-stub-rx",
		.playback = { /* Support maximum range */
			.stream_name = "Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
	},
	{
		.name = "msm-stub-tx",
		.capture = { /* Support maximum range */
			.stream_name = "Record",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_48000,
			.formats = (SNDRV_PCM_FMTBIT_S16_LE |
				    SNDRV_PCM_FMTBIT_S24_LE),
		},
	},
};

static const struct snd_soc_component_driver soc_msm_stub = {
	.name = "msm-stub-codec",
};

static int msm_stub_dev_probe(struct platform_device *pdev)
{
	return devm_snd_soc_register_component(&pdev->dev, &soc_msm_stub,
					       msm_stub_dais, ARRAY_SIZE(msm_stub_dais));
}

static const struct of_device_id msm_stub_codec_dt_match[] = {
	{ .compatible = "qcom,msm-stub-codec" },
	{}
};
MODULE_DEVICE_TABLE(of, msm_stub_codec_dt_match);

static struct platform_driver msm_stub_driver = {
	.driver = {
		.name = "msm-stub-codec",
		.of_match_table = msm_stub_codec_dt_match,
	},
	.probe = msm_stub_dev_probe,
};
module_platform_driver(msm_stub_driver);

MODULE_DESCRIPTION("Generic MSM CODEC driver");
MODULE_LICENSE("GPL");
