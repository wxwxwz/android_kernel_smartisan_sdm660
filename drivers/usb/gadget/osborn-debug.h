/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __USB_OSBORN_GADGET_DEBUG_H
#define __USB_OSBORN_GADGET_DEBUG_H

#if defined(CONFIG_USB_OSBORN_CONFIG_COMPAT) && defined(CONFIG_DEBUG_FS)
#include <linux/debugfs.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/seq_file.h>

#define OSBORN_LOG_SIZE 1024
#define OSBORN_LOG_LEN 80

static unsigned int enable_event_log = 1;
module_param(enable_event_log, uint, 0644);
static DEFINE_SPINLOCK(osborn_gadget_lock);
static char osborn_events[OSBORN_LOG_SIZE][OSBORN_LOG_LEN];
static unsigned int osborn_next;
static struct dentry *osborn_log_root;

static void osborn_gadget_event(const char *name, int status)
{
	unsigned long flags;
	u64 seconds;
	u32 ns;

	if (!READ_ONCE(osborn_log_root) || !READ_ONCE(enable_event_log))
		return;
	spin_lock_irqsave(&osborn_gadget_lock, flags);
	seconds = div_u64_rem(ktime_get_ns(), NSEC_PER_SEC, &ns);
	scnprintf(osborn_events[osborn_next], OSBORN_LOG_LEN,
		  "[%5llu.%06u]: %s %d", seconds, (u32)(ns / NSEC_PER_USEC), name, status);
	osborn_next = (osborn_next + 1) % OSBORN_LOG_SIZE;
	spin_unlock_irqrestore(&osborn_gadget_lock, flags);
}

static int osborn_events_show(struct seq_file *s, void *unused)
{
	char (*snapshot)[OSBORN_LOG_LEN];
	unsigned long flags;
	unsigned int first, i;

	snapshot = kvmalloc(sizeof(osborn_events), GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;
	spin_lock_irqsave(&osborn_gadget_lock, flags);
	first = osborn_next;
	memcpy(snapshot, osborn_events, sizeof(osborn_events));
	spin_unlock_irqrestore(&osborn_gadget_lock, flags);
	for (i = 0; i < OSBORN_LOG_SIZE; i++) {
		const char *event = snapshot[(first + i) % OSBORN_LOG_SIZE];

		if (*event)
			seq_printf(s, "%s\n", event);
	}
	kvfree(snapshot);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_events);

static void osborn_gadget_log_init(void)
{
	struct dentry *root, *file;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	root = debugfs_create_dir("debug", NULL);
	if (IS_ERR_OR_NULL(root))
		return;
	file = debugfs_create_file("read_buf", 0400, root, NULL, &osborn_events_fops);
	if (IS_ERR_OR_NULL(file)) {
		debugfs_remove_recursive(root);
		return;
	}
	WRITE_ONCE(osborn_log_root, root);
}

static void osborn_gadget_log_exit(void)
{
	struct dentry *root = osborn_log_root;

	WRITE_ONCE(osborn_log_root, NULL);
	debugfs_remove_recursive(root);
}
#else
static inline void osborn_gadget_event(const char *name, int status) {}
static inline void osborn_gadget_log_init(void) {}
static inline void osborn_gadget_log_exit(void) {}
#endif
#endif
