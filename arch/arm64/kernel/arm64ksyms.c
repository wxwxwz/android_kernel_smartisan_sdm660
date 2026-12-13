// SPDX-License-Identifier: GPL-2.0-only
/* Osborn cache maintenance ABI. The range end is exclusive. */
#include <linux/export.h>
#include <linux/overflow.h>
#include <asm/cacheflush.h>

void __dma_inv_range(const void *start, const void *end)
{
	if ((unsigned long)start < (unsigned long)end)
		dcache_inval_poc((unsigned long)start, (unsigned long)end);
}
EXPORT_SYMBOL(__dma_inv_range);

void __dma_clean_range(const void *start, const void *end)
{
	if ((unsigned long)start < (unsigned long)end)
		dcache_clean_poc((unsigned long)start, (unsigned long)end);
}
EXPORT_SYMBOL(__dma_clean_range);

void __dma_flush_range(const void *start, const void *end)
{
	if ((unsigned long)start < (unsigned long)end)
		dcache_clean_inval_poc((unsigned long)start, (unsigned long)end);
}
EXPORT_SYMBOL(__dma_flush_range);

void __clean_dcache_area_pou(void *addr, size_t len)
{
	unsigned long start = (unsigned long)addr;
	unsigned long end;

	if (len && !check_add_overflow(start, len, &end))
		dcache_clean_pou(start, end);
}
