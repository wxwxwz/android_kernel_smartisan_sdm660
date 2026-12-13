// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2011-2014, The Linux Foundation. All rights reserved.

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

static int msm_pcm_hostless_prepare(struct snd_soc_component *component,
				    struct snd_pcm_substream *substream)
{
	if (!substream)
		return -EINVAL;
	if (cpu_latency_qos_request_active(&substream->latency_pm_qos_req))
		cpu_latency_qos_remove_request(&substream->latency_pm_qos_req);
	return 0;
}

static const struct snd_soc_component_driver msm_soc_hostless_platform = {
	.name = "msm-pcm-hostless",
	.prepare = msm_pcm_hostless_prepare,
};

static int msm_pcm_hostless_probe(struct platform_device *pdev)
{
	return devm_snd_soc_register_component(&pdev->dev, &msm_soc_hostless_platform,
					       NULL, 0);
}

static const struct of_device_id msm_pcm_hostless_dt_match[] = {
	{ .compatible = "qcom,msm-pcm-hostless" },
	{}
};
MODULE_DEVICE_TABLE(of, msm_pcm_hostless_dt_match);

static struct platform_driver msm_pcm_hostless_driver = {
	.driver = {
		.name = "msm-pcm-hostless",
		.of_match_table = msm_pcm_hostless_dt_match,
	},
	.probe = msm_pcm_hostless_probe,
};
module_platform_driver(msm_pcm_hostless_driver);

MODULE_DESCRIPTION("Hostless platform driver");
MODULE_LICENSE("GPL");
