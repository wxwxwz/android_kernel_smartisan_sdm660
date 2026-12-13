/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OSBORN_BLOCK_PERF_H
#define OSBORN_BLOCK_PERF_H

#if defined(CONFIG_OSBORN_DIAGNOSTICS) && defined(CONFIG_DEBUG_FS)
extern bool osborn_perf_enabled;
void osborn_bio_start(struct bio *bio);
void osborn_bio_finish(struct bio *bio);

static inline void osborn_bio_perf(struct bio *bio, bool done)
{
	if (unlikely(READ_ONCE(osborn_perf_enabled))) {
		if (done)
			osborn_bio_finish(bio);
		else
			osborn_bio_start(bio);
	}
}
#else
static inline void osborn_bio_perf(struct bio *bio, bool done) {}
#endif
#endif
