/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLK_LATENCY_H
#define _LINUX_BLK_LATENCY_H

#include <linux/array_size.h>
#include <linux/types.h>

#define BLK_IO_LAT_HIST_DISABLE	0
#define BLK_IO_LAT_HIST_ENABLE	1
#define BLK_IO_LAT_HIST_ZERO	2

/* Each upper bound is exclusive. The last bucket includes 10000 us. */
static const u64 latency_x_axis_us[] = {
	100, 200, 300, 400, 500, 600, 700, 800, 900, 1000, 1200, 1400,
	1600, 1800, 2000, 2500, 3000, 4000, 5000, 6000, 7000, 9000, 10000
};

struct io_latency_state {
	u64 latency_y_axis_read[ARRAY_SIZE(latency_x_axis_us) + 1];
	u64 latency_reads_elems;
	u64 latency_y_axis_write[ARRAY_SIZE(latency_x_axis_us) + 1];
	u64 latency_writes_elems;
};

/* The caller serializes updates, resets and snapshots. */
static inline void blk_update_latency_hist(struct io_latency_state *s,
					   int read, u64 delta_us)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(latency_x_axis_us); i++)
		if (delta_us < latency_x_axis_us[i])
			break;
	if (read) {
		s->latency_y_axis_read[i]++;
		s->latency_reads_elems++;
	} else {
		s->latency_y_axis_write[i]++;
		s->latency_writes_elems++;
	}
}

void blk_zero_latency_hist(struct io_latency_state *s);
ssize_t blk_latency_hist_show(struct io_latency_state *s, char *buf);

#endif
