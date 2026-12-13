/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MMC_OSBORN_H
#define MMC_OSBORN_H

#include <linux/mmc/host.h>
#include <linux/spinlock.h>

#define EXT_CSD_BARRIER_CTRL		31
#define EXT_CSD_CACHE_FLUSH_POLICY	240
#define EXT_CSD_BARRIER_SUPPORT		486
#define EXT_CSD_MAX_PACKED_WRITES	500
#define EXT_CSD_MAX_PACKED_READS	501

struct mmc_osborn_pack_stats {
	u64 writes;
	u64 reads;
	u64 other;
	u64 cqe;
	u64 excluded;
	u64 random;
	u64 eligible;
	unsigned int consecutive;
	sector_t next;
};

struct mmc_osborn_card {
	struct mmc_ios cached_ios;
	u8 bkops_en;
	u8 raw_ext_csd_cmdq;
	u8 raw_ext_csd_cache_ctrl;
	u8 raw_ext_csd_bus_width;
	u8 raw_ext_csd_hs_timing;
	bool cached_ext_csd_valid;
	unsigned long clk_scaling_lowest;
	unsigned long clk_scaling_highest;
	u8 max_packed_writes;
	u8 max_packed_reads;
	u8 barrier_support;
	bool barrier_enabled;
	u8 cache_flush_policy;

	spinlock_t lock;
	bool enabled;
	struct mmc_osborn_pack_stats stats;
};

static inline void mmc_osborn_decode(struct mmc_osborn_card *p, u8 rev,
				     const u8 *ext_csd)
{
	if (rev >= 6) {
		p->max_packed_writes = ext_csd[EXT_CSD_MAX_PACKED_WRITES];
		p->max_packed_reads = ext_csd[EXT_CSD_MAX_PACKED_READS];
	}
	if (rev >= 7) {
		p->barrier_support = ext_csd[EXT_CSD_BARRIER_SUPPORT];
		p->cache_flush_policy = ext_csd[EXT_CSD_CACHE_FLUSH_POLICY];
	}
}
#endif
