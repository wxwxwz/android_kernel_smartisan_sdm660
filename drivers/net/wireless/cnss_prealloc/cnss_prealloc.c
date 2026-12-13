/* Copyright (c) 2012,2014-2015 The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/seq_file.h>
#include <linux/err.h>
#include <linux/stacktrace.h>
#include <linux/spinlock.h>
#include <linux/debugfs.h>
#include <linux/of.h>
#include <net/cnss_prealloc.h>

static DEFINE_SPINLOCK(alloc_lock);
static bool ready;

#if defined(CONFIG_SLUB_DEBUG) && defined(CONFIG_STACKTRACE)
#define WCNSS_MAX_STACK_TRACE 64
#endif

#define PRE_ALLOC_DEBUGFS_DIR		"cnss-prealloc"
#define PRE_ALLOC_DEBUGFS_FILE_OBJ	"status"

static struct dentry *debug_base;

struct wcnss_prealloc {
	int occupied;
	unsigned int size;
	void *ptr;
#ifdef WCNSS_MAX_STACK_TRACE
	unsigned long stack_trace[WCNSS_MAX_STACK_TRACE];
	unsigned int nr_entries;
#endif
};

/* pre-alloced mem for WLAN driver */
static struct wcnss_prealloc wcnss_allocs[] = {
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 8  * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 16 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 32 * 1024, NULL},
	{0, 64 * 1024, NULL},
	{0, 64 * 1024, NULL},
	{0, 64 * 1024, NULL},
	{0, 64 * 1024, NULL},
	{0, 64 * 1024, NULL},
	{0, 128 * 1024, NULL},
	{0, 128 * 1024, NULL},
};

static void wcnss_prealloc_deinit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		kfree(wcnss_allocs[i].ptr);
		wcnss_allocs[i].ptr = NULL;
	}
}

static int __init wcnss_prealloc_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		wcnss_allocs[i].ptr = kmalloc(wcnss_allocs[i].size, GFP_KERNEL);
		if (!wcnss_allocs[i].ptr) {
			wcnss_prealloc_deinit();
			return -ENOMEM;
		}
	}
	guard(spinlock_irqsave)(&alloc_lock);
	ready = true;
	return 0;
}

static void wcnss_prealloc_save_stack_trace(struct wcnss_prealloc *entry)
{
#ifdef WCNSS_MAX_STACK_TRACE
	entry->nr_entries = stack_trace_save(entry->stack_trace, WCNSS_MAX_STACK_TRACE, 2);
#endif
}

void *wcnss_prealloc_get(unsigned int size)
{
	int i;

	guard(spinlock_irqsave)(&alloc_lock);
	if (!ready)
		return NULL;

	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		struct wcnss_prealloc *entry = &wcnss_allocs[i];

		if (entry->occupied || entry->size < size)
			continue;
		entry->occupied = 1;
		wcnss_prealloc_save_stack_trace(entry);
		return entry->ptr;
	}

	return NULL;
}
EXPORT_SYMBOL(wcnss_prealloc_get);

int wcnss_prealloc_put(void *ptr)
{
	int i;

	guard(spinlock_irqsave)(&alloc_lock);
	if (!ready || !ptr)
		return 0;

	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		if (wcnss_allocs[i].ptr == ptr) {
			wcnss_allocs[i].occupied = 0;
			return 1;
		}
	}
	return 0;
}
EXPORT_SYMBOL(wcnss_prealloc_put);

void wcnss_prealloc_check_memory_leak(void)
{
#ifdef WCNSS_MAX_STACK_TRACE
	unsigned long trace[WCNSS_MAX_STACK_TRACE];
	unsigned int nr;
	int i;

	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		struct wcnss_prealloc *entry = &wcnss_allocs[i];

		scoped_guard(spinlock_irqsave, &alloc_lock) {
			nr = entry->occupied ? entry->nr_entries : 0;
			memcpy(trace, entry->stack_trace, nr * sizeof(*trace));
		}
		if (!nr)
			continue;
		pr_err("wcnss_prealloc: outstanding slot %d, size %u\n", i, entry->size);
		stack_trace_print(trace, nr, 1);
	}
#endif
}

int wcnss_pre_alloc_reset(void)
{
	int i, n = 0;

	/* Only used after all clients have stopped. Never force this on SSR. */
	guard(spinlock_irqsave)(&alloc_lock);
	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++) {
		if (wcnss_allocs[i].occupied) {
			wcnss_allocs[i].occupied = 0;
			n++;
		}
	}

	return n;
}

static int prealloc_memory_stats_show(struct seq_file *fp, void *data)
{
	bool occupied[ARRAY_SIZE(wcnss_allocs)];
	unsigned int tsize = 0, tused = 0;
	int i;

	scoped_guard(spinlock_irqsave, &alloc_lock) {
		for (i = 0; i < ARRAY_SIZE(wcnss_allocs); i++)
			occupied[i] = wcnss_allocs[i].occupied;
	}

	seq_puts(fp, "\nSlot_Size(Kb)\t\t[Used : Free]\n");
	for (i = 0; i < ARRAY_SIZE(wcnss_allocs); ) {
		unsigned int size = wcnss_allocs[i].size;
		int start = i, used = 0;

		do {
			used += occupied[i++];
		} while (i < ARRAY_SIZE(wcnss_allocs) && size == wcnss_allocs[i].size);
		tsize += size * (i - start);
		tused += size * used;
		seq_printf(fp, "%u Kb\t\t\t[%d : %d]\n", size / 1024, used, i - start - used);
	}
	seq_printf(fp, "\nMemory Status:\nTotal Memory: %uKb\n", tsize / 1024);
	seq_printf(fp, "Used: %uKb\nFree: %uKb\n", tused / 1024, (tsize - tused) / 1024);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(prealloc_memory_stats);

static int __init wcnss_pre_alloc_init(void)
{
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;

	ret = wcnss_prealloc_init();
	if (ret)
		return ret;

	debug_base = debugfs_create_dir(PRE_ALLOC_DEBUGFS_DIR, NULL);
	if (!IS_ERR_OR_NULL(debug_base))
		debugfs_create_file(PRE_ALLOC_DEBUGFS_FILE_OBJ, 0444, debug_base,
				    NULL, &prealloc_memory_stats_fops);
	return 0;
}

static void __exit wcnss_pre_alloc_exit(void)
{
	debugfs_remove_recursive(debug_base);
	scoped_guard(spinlock_irqsave, &alloc_lock)
		ready = false;
	wcnss_prealloc_check_memory_leak();
	wcnss_pre_alloc_reset();
	wcnss_prealloc_deinit();
}

module_init(wcnss_pre_alloc_init);
module_exit(wcnss_pre_alloc_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("WCNSS Prealloc Driver");
