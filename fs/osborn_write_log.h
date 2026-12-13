/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _FS_OSBORN_WRITE_LOG_H
#define _FS_OSBORN_WRITE_LOG_H

#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/osborn_fs.h>
#include <linux/slab.h>
#include <linux/string.h>

/*
 * Suppress writes under logd even when another task performs the I/O.
 * Follow the open dentry rather than selecting an arbitrary inode alias.
 * Never emit pathnames, and avoid reclaim in the diagnostic path.
 */
static inline bool osborn_log_write(const struct file *file, unsigned int flag)
{
	char *buf, *path;
	bool emit;

	if (!osborn_fs_log(flag))
		return false;

	buf = kmalloc(PATH_MAX, GFP_NOWAIT | __GFP_NOWARN);
	if (!buf)
		return false;

	path = dentry_path_raw(file->f_path.dentry, buf, PATH_MAX);
	emit = !IS_ERR(path) && !strstr(path, "logd");
	kfree_sensitive(buf);
	return emit;
}

#endif
