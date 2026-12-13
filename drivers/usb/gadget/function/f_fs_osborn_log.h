// SPDX-License-Identifier: GPL-2.0
/* Osborn FunctionFS diagnostic reader. Included only by f_fs.c. */
#ifndef __F_FS_OSBORN_LOG_H
#define __F_FS_OSBORN_LOG_H

#if defined(CONFIG_USB_OSBORN_CONFIG_COMPAT) && defined(CONFIG_DEBUG_FS) && \
	defined(CONFIG_TRACEPOINTS)
#include <linux/debugfs.h>
#if defined(CONFIG_OSBORN_CORE_COMPAT) && defined(CONFIG_TRACING)
#include <linux/ipc_logging.h>
#endif
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>

/* All names and keys are __func__ or literal strings in f_fs.c. Never save
 * an endpoint, request, payload, userspace pointer or ffs_data reference.
 */
struct ffs_log_record {
	u64 time;
	const char *name;
	const char *key;
	s64 value;
	unsigned long flags;
	int state, setup, opened;
	unsigned int endpoints;
	bool entering, snapshot;
};

#define FFS_LOG_BYTES (10 * PAGE_SIZE)
#define FFS_LOG_CAPACITY (FFS_LOG_BYTES / sizeof(struct ffs_log_record))

static struct ffs_log_record *ffs_log_ring;
static struct dentry *ffs_log_dir;
static DEFINE_SPINLOCK(ffs_log_lock);
static DECLARE_WAIT_QUEUE_HEAD(ffs_log_wait);
static unsigned int ffs_log_head, ffs_log_count;
static bool ffs_log_stopping;

static void ffs_log_push(struct ffs_log_record record)
{
	unsigned long flags;

	spin_lock_irqsave(&ffs_log_lock, flags);
	record.time = ktime_get_boottime_ns();
	ffs_log_ring[ffs_log_head] = record;
	ffs_log_head = (ffs_log_head + 1) % FFS_LOG_CAPACITY;
	if (ffs_log_count < FFS_LOG_CAPACITY)
		WRITE_ONCE(ffs_log_count, ffs_log_count + 1);
	spin_unlock_irqrestore(&ffs_log_lock, flags);
	wake_up_interruptible(&ffs_log_wait);
}

static bool ffs_log_pop(struct ffs_log_record *record)
{
	unsigned long flags;
	unsigned int tail;

	spin_lock_irqsave(&ffs_log_lock, flags);
	if (!ffs_log_count) {
		spin_unlock_irqrestore(&ffs_log_lock, flags);
		return false;
	}
	tail = (ffs_log_head + FFS_LOG_CAPACITY - ffs_log_count) % FFS_LOG_CAPACITY;
	*record = ffs_log_ring[tail];
	WRITE_ONCE(ffs_log_count, ffs_log_count - 1);
	spin_unlock_irqrestore(&ffs_log_lock, flags);
	return true;
}

static void ffs_log_call(void *data, const char *name, bool entering)
{
	ffs_log_push((struct ffs_log_record) { .name = name, .entering = entering });
}

static void ffs_log_value(void *data, const char *name, const char *key, s64 value)
{
	ffs_log_push((struct ffs_log_record) { .name = name, .key = key, .value = value });
}

static void ffs_log_state(void *data, const char *name, bool entering, int state,
			  int setup, unsigned long flags, int opened, unsigned int eps)
{
	ffs_log_push((struct ffs_log_record) {
		.name = name, .entering = entering, .snapshot = true, .state = state,
		.setup = setup, .flags = flags, .opened = opened, .endpoints = eps,
	});
}

static ssize_t ffs_log_read(struct file *file, char __user *buf, size_t count,
			    loff_t *pos)
{
	struct ffs_log_record r;
	char line[192];
	size_t done = 0;
	int len, ret;

	if (!count)
		return 0;
	if (count < sizeof(line))
		return -EINVAL;

	/* Both files consume a single FIFO. log_cont waits only for the first
	 * record, and must leave promptly when the last instance is removed.
	 */
	while (done < PAGE_SIZE && count - done >= sizeof(line)) {
		if (READ_ONCE(ffs_log_stopping))
			break;
		if (!ffs_log_pop(&r)) {
			if (done || !file->private_data)
				break;
			if (file->f_flags & O_NONBLOCK)
				return -EAGAIN;
			ret = wait_event_interruptible(ffs_log_wait,
					READ_ONCE(ffs_log_count) || READ_ONCE(ffs_log_stopping));
			if (ret)
				return ret;
			continue;
		}
		if (r.key)
			len = scnprintf(line, sizeof(line), "[%llu] %s %s=%lld\n",
					r.time, r.name, r.key, r.value);
		else if (r.snapshot)
			len = scnprintf(line, sizeof(line),
					"[%llu] %s %s state=%d setup_state=%d flags=%lx opened=%d eps=%u\n",
					r.time, r.name, r.entering ? "enter" : "exit",
					r.state, r.setup, r.flags, r.opened, r.endpoints);
		else
			len = scnprintf(line, sizeof(line), "[%llu] %s %s\n",
					r.time, r.name, r.entering ? "enter" : "exit");
		if (copy_to_user(buf + done, line, len))
			return done ? (ssize_t)done : -EFAULT;
		done += len;
	}
	return done;
}

static const struct debugfs_short_fops ffs_log_fops = {
	.read = ffs_log_read,
};

/* Serialized by ffs_dev_lock with first and last instance creation. */
static void ffs_osborn_log_init(void)
{
	struct dentry *dir;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	ffs_log_ring = vzalloc(FFS_LOG_BYTES);
	if (!ffs_log_ring)
		return;
	ffs_log_head = 0;
	ffs_log_count = 0;
	WRITE_ONCE(ffs_log_stopping, false);
#if defined(CONFIG_OSBORN_CORE_COMPAT) && defined(CONFIG_TRACING)
	dir = ipc_log_debugfs_root();
	if (IS_ERR_OR_NULL(dir))
		goto free;
	/* The core owns the shared parent for the lifetime of the kernel. */
	ffs_log_dir = debugfs_create_dir("f_fs", dir);
	if (IS_ERR_OR_NULL(ffs_log_dir))
		goto free;
	dir = ffs_log_dir;
#else
	ffs_log_dir = debugfs_create_dir("ipc_logging", NULL);
	if (IS_ERR_OR_NULL(ffs_log_dir))
		goto free;
	dir = debugfs_create_dir("f_fs", ffs_log_dir);
	if (IS_ERR_OR_NULL(dir))
		goto remove;
#endif
	if (register_trace_osborn_ffs_call(ffs_log_call, NULL))
		goto remove;
	if (register_trace_osborn_ffs_value(ffs_log_value, NULL))
		goto undo_call;
	if (register_trace_osborn_ffs_state(ffs_log_state, NULL))
		goto undo_value;
	debugfs_create_file("log", 0444, dir, NULL, &ffs_log_fops);
	debugfs_create_file("log_cont", 0444, dir, ffs_log_ring, &ffs_log_fops);
	return;

undo_value:
	unregister_trace_osborn_ffs_value(ffs_log_value, NULL);
undo_call:
	unregister_trace_osborn_ffs_call(ffs_log_call, NULL);
	tracepoint_synchronize_unregister();
remove:
	debugfs_remove_recursive(ffs_log_dir);
free:
	vfree(ffs_log_ring);
	ffs_log_ring = NULL;
}

static void ffs_osborn_log_exit(void)
{
	if (!ffs_log_ring)
		return;

	WRITE_ONCE(ffs_log_stopping, true);
	wake_up_interruptible_all(&ffs_log_wait);
	debugfs_remove_recursive(ffs_log_dir);
	unregister_trace_osborn_ffs_state(ffs_log_state, NULL);
	unregister_trace_osborn_ffs_value(ffs_log_value, NULL);
	unregister_trace_osborn_ffs_call(ffs_log_call, NULL);
	tracepoint_synchronize_unregister();
	vfree(ffs_log_ring);
	ffs_log_ring = NULL;
}
#else
static inline void ffs_osborn_log_init(void) { }
static inline void ffs_osborn_log_exit(void) { }
#endif
#endif
