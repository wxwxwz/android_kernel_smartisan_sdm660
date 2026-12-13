// SPDX-License-Identifier: GPL-2.0-only
/* mm/ashmem.c
 *
 * Anonymous Shared Memory Subsystem, ashmem
 *
 * Copyright (C) 2008 Google, Inc.
 *
 * Robert Love <rlove@google.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

/* Osborn U3ProKernel ABI, adapted for the 6.18 MM and shrinker APIs. */
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/personality.h>
#include <linux/seq_file.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "ashmem.h"

struct ashmem_area {
	char name[ASHMEM_NAME_LEN];
	struct list_head ranges;
	struct file *file;
	size_t size;
	unsigned long prot;
};

/* Non-overlapping half-open page intervals ordered by increasing offset. */
struct ashmem_range {
	struct list_head link, lru;
	struct ashmem_area *area;
	unsigned long first, end;
	bool purged;
};

static DEFINE_MUTEX(ashmem_mutex);
static LIST_HEAD(ashmem_lru);
static atomic_long_t lru_pages = ATOMIC_LONG_INIT(0);
static atomic_t punching = ATOMIC_INIT(0);
static atomic_t pin_waiters = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(punch_wait);

static void range_del(struct ashmem_range *r)
{
	if (!r->purged) {
		atomic_long_sub(r->end - r->first, &lru_pages);
		list_del(&r->lru);
	}
	list_del(&r->link);
	kfree(r);
}

static void range_insert(struct ashmem_area *area, struct list_head *after,
			 unsigned long first, unsigned long end, bool purged,
			 struct ashmem_range **spare)
{
	struct ashmem_range *r = *spare;

	*spare = NULL;
	r->area = area;
	r->first = first;
	r->end = end;
	r->purged = purged;
	list_add(&r->link, after);
	if (!purged) {
		list_add_tail(&r->lru, &ashmem_lru);
		atomic_long_add(end - first, &lru_pages);
	}
}

/* One preallocated node suffices for either a split or a union. */
static int change_range(struct ashmem_area *area, unsigned int cmd,
			unsigned long first, unsigned long end,
			struct ashmem_range **spare)
{
	struct list_head *prev = &area->ranges;
	struct ashmem_range *r, *tmp;
	bool purged = false;

	if (first == end)
		return cmd == ASHMEM_GET_PIN_STATUS ? ASHMEM_IS_PINNED : 0;

	list_for_each_entry_safe(r, tmp, &area->ranges, link) {
		if (r->end <= first) {
			prev = &r->link;
			continue;
		}
		if (r->first >= end)
			break;
		if (cmd == ASHMEM_GET_PIN_STATUS)
			return ASHMEM_IS_UNPINNED;

		purged |= r->purged;
		if (cmd == ASHMEM_UNPIN) {
			if (r->first <= first && r->end >= end)
				return 0;
			first = min(first, r->first);
			end = max(end, r->end);
			range_del(r);
		} else if (first <= r->first && end >= r->end) {
			range_del(r);
		} else if (first > r->first) {
			if (end < r->end)
				range_insert(area, &r->link, end, r->end,
					     r->purged, spare);
			if (!r->purged)
				atomic_long_sub(r->end - first, &lru_pages);
			r->end = first;
		} else {
			if (!r->purged)
				atomic_long_sub(end - r->first, &lru_pages);
			r->first = end;
		}
	}
	if (cmd == ASHMEM_UNPIN) {
		range_insert(area, prev, first, end, purged, spare);
		return 0;
	}
	if (cmd == ASHMEM_GET_PIN_STATUS)
		return ASHMEM_IS_PINNED;
	return purged ? ASHMEM_WAS_PURGED : ASHMEM_NOT_PURGED;
}

static long pin_ioctl(struct ashmem_area *area, unsigned int cmd, void __user *arg)
{
	struct ashmem_range *spare = NULL;
	struct ashmem_pin pin;
	size_t size, len;
	int ret;

	if (copy_from_user(&pin, arg, sizeof(pin)))
		return -EFAULT;
	if (!PAGE_ALIGNED(pin.offset | pin.len))
		return -EINVAL;
	if (cmd != ASHMEM_GET_PIN_STATUS) {
		spare = kmalloc(sizeof(*spare), GFP_KERNEL);
		if (!spare)
			return -ENOMEM;
	}

	/* Stop new punches until the waiting pin operations have run. */
	atomic_inc(&pin_waiters);
	for (;;) {
		mutex_lock(&ashmem_mutex);
		if (!atomic_read(&punching))
			break;
		mutex_unlock(&ashmem_mutex);
		ret = wait_event_killable(punch_wait, !atomic_read(&punching));
		if (ret) {
			atomic_dec(&pin_waiters);
			kfree(spare);
			return ret;
		}
	}
	atomic_dec(&pin_waiters);
	size = PAGE_ALIGN(area->size);
	ret = -EINVAL;
	if (area->file && pin.offset <= size && pin.len <= size - pin.offset) {
		len = pin.len ? pin.len : size - pin.offset;
		ret = change_range(area, cmd, pin.offset >> PAGE_SHIFT,
				   (pin.offset + len) >> PAGE_SHIFT, &spare);
	}
	mutex_unlock(&ashmem_mutex);
	kfree(spare);
	return ret;
}

static unsigned long ashmem_count(struct shrinker *s, struct shrink_control *sc)
{
	return atomic_long_read(&lru_pages);
}

static unsigned long ashmem_scan(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long scanned = 0, freed = 0;
	struct ashmem_range *r;
	struct file *file;
	unsigned long pages;
	loff_t start;
	int err;

	if (!(sc->gfp_mask & __GFP_FS) || !(sc->gfp_mask & __GFP_IO))
		return SHRINK_STOP;
	while (scanned < sc->nr_to_scan) {
		if (!mutex_trylock(&ashmem_mutex))
			return freed ?: SHRINK_STOP;
		if (atomic_read(&pin_waiters) || list_empty(&ashmem_lru)) {
			mutex_unlock(&ashmem_mutex);
			break;
		}
		r = list_first_entry(&ashmem_lru, struct ashmem_range, lru);
		file = get_file(r->area->file);
		start = (loff_t)r->first << PAGE_SHIFT;
		pages = r->end - r->first;
		list_del(&r->lru);
		atomic_long_sub(pages, &lru_pages);
		/* Even a failed punch may have discarded part of the range. */
		r->purged = true;
		atomic_inc(&punching);
		mutex_unlock(&ashmem_mutex);

		/* Last close can now free both the area and its ranges. */
		err = file->f_op->fallocate(file, FALLOC_FL_PUNCH_HOLE |
					    FALLOC_FL_KEEP_SIZE, start,
					    (loff_t)pages << PAGE_SHIFT);
		if (atomic_dec_and_test(&punching))
			wake_up_all(&punch_wait);
		fput(file);
		scanned += pages;
		if (!err)
			freed += pages;
	}
	return freed;
}

static struct file_operations backing_ops __ro_after_init;
static const struct file_operations *shmem_ops __ro_after_init;

/* Mappings must be created via the ashmem descriptor and its protection mask. */
static int backing_mmap(struct file *file, struct vm_area_struct *vma)
{
	return -EPERM;
}

static unsigned long backing_area(struct file *file, unsigned long addr,
				  unsigned long len, unsigned long off,
				  unsigned long flags)
{
	return mm_get_unmapped_area(current->mm, file, addr, len, off, flags);
}

static int ashmem_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ashmem_area *area = file->private_data;
	char name[ASHMEM_FULL_NAME_LEN];
	unsigned long pages;
	vm_flags_t allowed;
	struct file *backing;
	int err = -EINVAL;

	mutex_lock(&ashmem_mutex);
	pages = PAGE_ALIGN(area->size) >> PAGE_SHIFT;
	if (vma->vm_pgoff >= pages || vma_pages(vma) > pages - vma->vm_pgoff)
		goto out;

	allowed = calc_vm_prot_bits(area->prot, 0);
	if (vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC) & ~allowed) {
		err = -EPERM;
		goto out;
	}
	if (!(allowed & VM_READ))
		vm_flags_clear(vma, VM_MAYREAD);
	if (!(allowed & VM_WRITE))
		vm_flags_clear(vma, VM_MAYWRITE);
	if (!(allowed & VM_EXEC))
		vm_flags_clear(vma, VM_MAYEXEC);
	if (!area->file) {
		if (area->name[0])
			snprintf(name, sizeof(name), ASHMEM_NAME_PREFIX "%s", area->name);
		else
			strscpy(name, ASHMEM_NAME_DEF);
		backing = shmem_file_setup(name, area->size, vma->vm_flags);
		if (IS_ERR(backing)) {
			err = PTR_ERR(backing);
			goto out;
		}
		backing->f_op = &backing_ops;
		area->file = backing;
	}
	/* Use the original shmem mapping handler on the real backing inode.
	 * This also avoids charging a second, temporary dev/zero mapping.
	 */
	if (vma->vm_flags & VM_SHARED) {
		err = shmem_ops->mmap(area->file, vma);
		if (err)
			goto out;
	} else {
		vma_set_anonymous(vma);
	}
	vma_set_file(vma, area->file);
	err = 0;
out:
	mutex_unlock(&ashmem_mutex);
	return err;
}

static ssize_t ashmem_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
	struct ashmem_area *area = iocb->ki_filp->private_data;
	struct file *backing;
	ssize_t ret;

	mutex_lock(&ashmem_mutex);
	backing = area->file;
	ret = area->size ? -EBADF : 0;
	mutex_unlock(&ashmem_mutex);
	/* The outer file pins the backing file through the entire read. */
	if (backing)
		ret = vfs_iter_read(backing, iter, &iocb->ki_pos, 0);
	return ret;
}

static loff_t ashmem_llseek(struct file *file, loff_t offset, int whence)
{
	struct ashmem_area *area = file->private_data;
	loff_t ret;

	mutex_lock(&ashmem_mutex);
	if (area->file)
		ret = fixed_size_llseek(file, offset, whence, area->size);
	else
		ret = area->size ? -EBADF : -EINVAL;
	mutex_unlock(&ashmem_mutex);
	return ret;
}

static long ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ashmem_area *area = file->private_data;
	void __user *ptr = (void __user *)arg;
	char name[ASHMEM_NAME_LEN];
	struct shrink_control sc = { .gfp_mask = GFP_KERNEL };
	unsigned long ino;
	long ret = 0;

	switch (cmd) {
	case ASHMEM_SET_NAME:
		ret = strncpy_from_user(name, ptr, sizeof(name));
		if (ret < 0)
			return ret;
		if (ret >= sizeof(name))
			return -EINVAL;
		ret = 0;
		break;
	case ASHMEM_PIN:
	case ASHMEM_UNPIN:
	case ASHMEM_GET_PIN_STATUS:
		return pin_ioctl(area, cmd, ptr);
	case ASHMEM_PURGE_ALL_CACHES:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		sc.nr_to_scan = ashmem_count(NULL, &sc);
		ashmem_scan(NULL, &sc);
		return sc.nr_to_scan;
	}

	mutex_lock(&ashmem_mutex);
	switch (cmd) {
	case ASHMEM_SET_NAME:
		if (area->file)
			ret = -EINVAL;
		else
			strscpy(area->name, name);
		break;
	case ASHMEM_GET_NAME:
		strscpy(name, area->name[0] ? area->name : ASHMEM_NAME_DEF);
		mutex_unlock(&ashmem_mutex);
		return copy_to_user(ptr, name, strlen(name) + 1) ? -EFAULT : 0;
	case ASHMEM_SET_SIZE:
		if (area->file || arg > (MAX_LFS_FILESIZE & PAGE_MASK))
			ret = -EINVAL;
		else
			area->size = arg;
		break;
	case ASHMEM_GET_SIZE:
		ret = area->size;
		break;
	case ASHMEM_SET_PROT_MASK:
		if ((arg & PROT_READ) && (current->personality & READ_IMPLIES_EXEC))
			arg |= PROT_EXEC;
		if (arg & ~area->prot)
			ret = -EINVAL;
		else
			area->prot = arg;
		break;
	case ASHMEM_GET_PROT_MASK:
		ret = area->prot;
		break;
	case ASHMEM_GET_FILE_ID:
		if (!area->file) {
			ret = -EINVAL;
			break;
		}
		ino = file_inode(area->file)->i_ino;
		mutex_unlock(&ashmem_mutex);
#ifdef CONFIG_COMPAT
		if (in_compat_syscall())
			return put_user((u32)ino, (u32 __user *)ptr);
#endif
		return put_user(ino, (unsigned long __user *)ptr);
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&ashmem_mutex);
	return ret;
}

#ifdef CONFIG_COMPAT
static long ashmem_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case COMPAT_ASHMEM_SET_SIZE:
		return ashmem_ioctl(file, ASHMEM_SET_SIZE, (u32)arg);
	case COMPAT_ASHMEM_SET_PROT_MASK:
		return ashmem_ioctl(file, ASHMEM_SET_PROT_MASK, (u32)arg);
	case COMPAT_ASHMEM_GET_FILE_ID:
		cmd = ASHMEM_GET_FILE_ID;
		break;
	}
	return ashmem_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int ashmem_open(struct inode *inode, struct file *file)
{
	struct ashmem_area *area = kzalloc(sizeof(*area), GFP_KERNEL);

	if (!area)
		return -ENOMEM;
	INIT_LIST_HEAD(&area->ranges);
	area->prot = PROT_READ | PROT_WRITE | PROT_EXEC;
	file->private_data = area;
	return 0;
}

static int ashmem_release(struct inode *inode, struct file *file)
{
	struct ashmem_area *area = file->private_data;
	struct ashmem_range *r, *tmp;

	mutex_lock(&ashmem_mutex);
	list_for_each_entry_safe(r, tmp, &area->ranges, link)
		range_del(r);
	mutex_unlock(&ashmem_mutex);
	if (area->file)
		fput(area->file);
	kfree(area);
	return 0;
}

static void ashmem_fdinfo(struct seq_file *seq, struct file *file)
{
	struct ashmem_area *area = file->private_data;

	mutex_lock(&ashmem_mutex);
	seq_printf(seq, "size:\t%zu\n", area->size);
	if (area->name[0]) {
		seq_puts(seq, "name:\t");
		seq_escape(seq, area->name, "\n\r\t\\");
		seq_putc(seq, '\n');
	}
	mutex_unlock(&ashmem_mutex);
}

static const struct file_operations ashmem_fops = {
	.open = ashmem_open,
	.release = ashmem_release,
	.read_iter = ashmem_read_iter,
	.llseek = ashmem_llseek,
	.mmap = ashmem_mmap,
	.unlocked_ioctl = ashmem_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ashmem_compat_ioctl,
#endif
	.show_fdinfo = ashmem_fdinfo,
};

static struct miscdevice ashmem_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ashmem",
	.fops = &ashmem_fops,
};

static int __init ashmem_osborn_init(void)
{
	struct shrinker *s;
	struct file *probe;
	int err;

	probe = shmem_file_setup(ASHMEM_NAME_DEF, 0, 0);
	if (IS_ERR(probe))
		return PTR_ERR(probe);
	shmem_ops = probe->f_op;
	backing_ops = *shmem_ops;
	fput(probe);
	if (!shmem_ops->mmap || !shmem_ops->fallocate || shmem_ops->mmap_prepare)
		return -EOPNOTSUPP;
	backing_ops.mmap = backing_mmap;
	backing_ops.get_unmapped_area = backing_area;

	s = shrinker_alloc(0, "ashmem");
	if (!s)
		return -ENOMEM;
	s->count_objects = ashmem_count;
	s->scan_objects = ashmem_scan;
	s->seeks = DEFAULT_SEEKS * 4;
	shrinker_register(s);
	err = misc_register(&ashmem_dev);
	if (err)
		shrinker_free(s);
	return err;
}
device_initcall(ashmem_osborn_init);
