// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2012-2015, The Linux Foundation. All rights reserved. */
#include <linux/debugfs.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "ipc_logging_private.h"

/* Built-in lifetime. Clients only own their subdirectories. */
struct dentry *ipc_log_debugfs_root(void)
{
	static DEFINE_MUTEX(lock);
	static struct dentry *root;
	struct dentry *dir;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return ERR_PTR(-ENODEV);
	guard(mutex)(&lock);
	if (root)
		return root;
	dir = debugfs_create_dir("ipc_logging", NULL);
	if (!IS_ERR_OR_NULL(dir))
		root = dir;
	return dir;
}
EXPORT_SYMBOL_GPL(ipc_log_debugfs_root);

void check_and_create_debugfs(void)
{
	ipc_log_debugfs_root();
}
EXPORT_SYMBOL(check_and_create_debugfs);

static ssize_t osborn_ipc_read(struct file *file, char __user *buf,
			       size_t count, loff_t *off, bool continuous)
{
	struct ipc_log_context *ctx = file->private_data;
	char *tmp __free(kfree) = NULL;
	int ret;

	if (!count)
		return 0;
	if (count < MAX_MSG_DECODED_SIZE)
		return -ENOMEM;
	count = min_t(size_t, count, PAGE_SIZE);
	tmp = kmalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	for (;;) {
		if (READ_ONCE(ctx->stopping))
			return 0;
		ret = ipc_log_extract(ctx, tmp, count);
		if (ret || !continuous)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(ctx->wait,
				READ_ONCE(ctx->stopping) || READ_ONCE(ctx->unread));
		if (ret)
			return ret;
	}
	if (ret > 0) {
		if (copy_to_user(buf, tmp, ret))
			return -EFAULT;
		if (off)
			*off += ret;
	}
	return ret;
}

static ssize_t osborn_ipc_log_read(struct file *file, char __user *buf,
				   size_t count, loff_t *off)
{
	return osborn_ipc_read(file, buf, count, off, false);
}

static ssize_t osborn_ipc_cont_read(struct file *file, char __user *buf,
				    size_t count, loff_t *off)
{
	return osborn_ipc_read(file, buf, count, off, true);
}

static const struct debugfs_short_fops osborn_ipc_log_fops = {
	.read = osborn_ipc_log_read,
};

static const struct debugfs_short_fops osborn_ipc_cont_fops = {
	.read = osborn_ipc_cont_read,
};

void create_ctx_debugfs(struct ipc_log_context *ctx, const char *name)
{
	struct dentry *root, *dir, *file;

	if (!ctx || !name)
		return;
	guard(mutex)(&ctx->debugfs_lock);
	if (ctx->dent || READ_ONCE(ctx->stopping))
		return;

	root = ipc_log_debugfs_root();
	if (IS_ERR_OR_NULL(root))
		return;
	dir = debugfs_create_dir(name, root);
	if (IS_ERR_OR_NULL(dir))
		return;

	file = debugfs_create_file("log", 0444, dir, ctx, &osborn_ipc_log_fops);
	if (IS_ERR_OR_NULL(file))
		goto rollback;
	file = debugfs_create_file("log_cont", 0444, dir, ctx, &osborn_ipc_cont_fops);
	if (IS_ERR_OR_NULL(file))
		goto rollback;
	ctx->dent = dir;
	return;

rollback:
	debugfs_remove(dir);
}
EXPORT_SYMBOL(create_ctx_debugfs);

void ipc_log_ctx_debugfs_remove(struct ipc_log_context *ctx)
{
	/* The core has already woken sleepers. debugfs drains active reads. */
	guard(mutex)(&ctx->debugfs_lock);
	debugfs_remove(ctx->dent);
	ctx->dent = NULL;
}

static int __init osborn_ipc_init(void)
{
	check_and_create_debugfs();
	return 0;
}
late_initcall(osborn_ipc_init);
