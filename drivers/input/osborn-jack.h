/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _INPUT_OSBORN_JACK_H
#define _INPUT_OSBORN_JACK_H

#include <linux/input.h>
#include <uapi/linux/osborn_input.h>

/* Only the analog card advertises the extra bit. Never grow input_dev. */
static inline unsigned int osborn_switch_max(const struct input_dev *dev)
{
#if defined(CONFIG_SND_SOC_OSBORN) && BITS_PER_LONG == 64
	static_assert(BITS_TO_LONGS(OSBORN44_SW_CNT) == BITS_TO_LONGS(SW_CNT));
	if (test_bit(OSBORN44_SW_UNSUPPORT_INSERT, dev->swbit) &&
	    test_bit(OSBORN44_SW_HPHL_OVERCURRENT, dev->swbit) &&
	    test_bit(OSBORN44_SW_HPHR_OVERCURRENT, dev->swbit) &&
	    dev->phys && !strcmp(dev->phys, "ALSA"))
		return OSBORN44_SW_MAX;
#endif
	return SW_MAX;
}

#endif
