/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_OSBORN_H
#define __SOC_OSBORN_H

#include <linux/of.h>
#include <sound/soc.h>

static inline bool soc_card_is_osborn(const struct snd_soc_card *card)
{
	return IS_ENABLED(CONFIG_SND_SOC_OSBORN) && card->dev &&
		of_device_is_compatible(card->dev->of_node, "smartisan,osborn-sndcard");
}

#endif
