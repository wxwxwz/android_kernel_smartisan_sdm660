/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_OSBORN_H
#define __SOC_OSBORN_H

#include <linux/of.h>
#include <linux/workqueue.h>
#include <sound/soc.h>

static inline bool soc_card_is_osborn(const struct snd_soc_card *card)
{
	return IS_ENABLED(CONFIG_SND_SOC_OSBORN) && card->dev &&
		of_device_is_compatible(card->dev->of_node, "smartisan,osborn-sndcard");
}


/* Owned by the compressed set_params caller under the card mutex. */
struct osborn_be_work {
	struct work_struct work;
	struct snd_soc_pcm_runtime *fe;
	int stream;
	int err_ops;
	bool async;
	void (*prepare)(struct osborn_be_work *job);
};

/* Q6 routing consumes the BE format when opening the ADM path. */
static inline int osborn_wait_for_be(struct snd_soc_pcm_runtime *fe)
{
	struct osborn_be_work *job = fe->osborn_be;

	if (!job)
		return 0;
	if (job->async)
		flush_work(&job->work);
	else
		job->prepare(job);
	fe->osborn_be = NULL;
	return job->err_ops;
}
#endif
