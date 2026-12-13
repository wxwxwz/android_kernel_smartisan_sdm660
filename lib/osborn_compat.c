// SPDX-License-Identifier: GPL-2.0-only
/* The Osborn ARM64 port used the generic Jenkins implementation. */
#include <linux/export.h>
#include <linux/jhash.h>
#include <linux/mm.h>
#include <linux/vmstat.h>
#include <linux/osborn_compat.h>

unsigned long global_page_state_snapshot(enum zone_stat_item item)
{
	long count;
#ifdef CONFIG_SMP
	struct zone *zone;
	int cpu;
#endif

	if ((unsigned int)item >= NR_VM_ZONE_STAT_ITEMS)
		return 0;
	count = atomic_long_read(&vm_zone_stat[item]);
#ifdef CONFIG_SMP
	for_each_online_cpu(cpu)
		for_each_populated_zone(zone)
			count += READ_ONCE(per_cpu_ptr(zone->per_cpu_zonestats, cpu)->vm_stat_diff[item]);
#endif
	return max(count, 0L);
}
EXPORT_SYMBOL_GPL(global_page_state_snapshot);

u32 arch_fast_hash(const void *data, u32 len, u32 seed)
{
	return jhash(data, len, seed);
}
EXPORT_SYMBOL_GPL(arch_fast_hash);

u32 arch_fast_hash2(const u32 *data, u32 words, u32 seed)
{
	return jhash2(data, words, seed);
}
EXPORT_SYMBOL_GPL(arch_fast_hash2);

/* Keep the index paired with the slot observed during the same traversal. */
unsigned int radix_tree_gang_lookup_index(const struct radix_tree_root *root,
					   void **results, unsigned long *indices,
					   unsigned long first, unsigned int max_items)
{
	struct radix_tree_iter iter;
	void __rcu **slot;
	unsigned int nr = 0;

	if (!max_items)
		return 0;
	radix_tree_for_each_slot(slot, root, &iter, first) {
		void *item = rcu_dereference_raw(*slot);

		if (!item)
			continue;
		if (radix_tree_is_internal_node(item)) {
			slot = radix_tree_iter_retry(&iter);
			continue;
		}
		results[nr] = item;
		if (indices)
			indices[nr] = iter.index;
		if (++nr == max_items)
			break;
	}
	return nr;
}
EXPORT_SYMBOL(radix_tree_gang_lookup_index);
