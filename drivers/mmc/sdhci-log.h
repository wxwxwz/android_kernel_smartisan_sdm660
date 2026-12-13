/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MMC_SDHCI_LOG_H
#define MMC_SDHCI_LOG_H

#ifdef CONFIG_MMC_RING_BUFFER
#include <linux/types.h>

struct mmc_host;

void cmdq_log_task_desc_history(struct mmc_host *host, u32 tag,
				const u8 *desc, bool is_dcmd);
void mmc_record_sdhci(struct mmc_host *host, const char *label, const u32 *values,
		      unsigned int count, bool freeze);

/* Only read registers on hosts that opt in. Copy the label as drivers may unload. */
#define sdhci_record(host, freeze, label, ...)				\
	do {								\
		if ((host)->flags & SDHCI_OSBORN_TRACE) {		\
			const u32 values[] = { __VA_ARGS__ };		\
									\
			mmc_record_sdhci((host)->mmc, label, values,	\
					  ARRAY_SIZE(values), freeze);	\
		}							\
	} while (0)
#else
#define sdhci_record(...) do { } while (0)
#endif

#endif
