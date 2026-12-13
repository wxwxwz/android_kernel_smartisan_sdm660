// SPDX-License-Identifier: GPL-2.0-only
#ifndef _LINUX_OSBORN_FS_H
#define _LINUX_OSBORN_FS_H

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>

enum {
	FS_LOG_BLOCK      = BIT(0),
	FS_LOG_F2FS_WRITE = BIT(1),
	FS_LOG_EXT4_WRITE = BIT(2),
	FS_LOG_UFS_RW     = BIT(3),
};

#ifdef CONFIG_OSBORN_DIAGNOSTICS
extern int osborn_fs_dump;

static inline bool osborn_fs_log(unsigned int flag)
{
	return unlikely(READ_ONCE(osborn_fs_dump) & flag);
}
#else
static inline bool osborn_fs_log(unsigned int flag) { return false; }
#endif
#endif
