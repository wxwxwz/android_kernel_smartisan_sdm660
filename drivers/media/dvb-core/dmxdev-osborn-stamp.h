/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DVB_DMXDEV_OSBORN_STAMP_H
#define _DVB_DMXDEV_OSBORN_STAMP_H

#include <linux/types.h>

struct osborn_index_stamp {
	u32 stc;
	bool valid;
};

#ifdef CONFIG_DVB_OSBORN_COMPAT
struct dvb_demux_feed;

bool dmxdev_osborn_output_stamped(struct dvb_demux_feed *feed, const u8 *packet,
				 size_t len, u32 stc);
#endif

#endif
