/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MMC_RING_BUFFER__
#define __MMC_RING_BUFFER__

#include <linux/compiler_attributes.h>
#include <linux/mm.h>

#define MMC_TRACE_RBUF_SZ_ORDER		2
#define MMC_TRACE_RBUF_SZ		(PAGE_SIZE << MMC_TRACE_RBUF_SZ_ORDER)
#define MMC_TRACE_EVENT_SZ		256
#define MMC_TRACE_RBUF_NUM_EVENTS	(MMC_TRACE_RBUF_SZ / MMC_TRACE_EVENT_SZ)

struct mmc_host;
struct seq_file;

#ifdef CONFIG_MMC_RING_BUFFER
void mmc_trace_init(struct mmc_host *host);
void mmc_trace_free(struct mmc_host *host);
void mmc_stop_tracing(struct mmc_host *host);
__printf(2, 3) void mmc_trace_write(struct mmc_host *host, const char *fmt, ...);
void mmc_dump_trace_buffer(struct mmc_host *host, struct seq_file *s);
#else
static inline void mmc_trace_init(struct mmc_host *host) {}
static inline void mmc_trace_free(struct mmc_host *host) {}
static inline void mmc_stop_tracing(struct mmc_host *host) {}
static inline __printf(2, 3)
void mmc_trace_write(struct mmc_host *host, const char *fmt, ...) {}
static inline void mmc_dump_trace_buffer(struct mmc_host *host, struct seq_file *s) {}
#endif

#define MMC_TRACE(mmc, fmt, ...) mmc_trace_write(mmc, fmt, ##__VA_ARGS__)

#endif /* __MMC_RING_BUFFER__ */
