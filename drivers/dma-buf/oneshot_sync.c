// SPDX-License-Identifier: GPL-2.0-only
/* Independent points for the Osborn oneshot timeline. */
#include <linux/compat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/oneshot_sync.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

#include "oneshot_internal.h"

struct oneshot_sync_timeline {
	struct kref ref;
	spinlock_t lock;
	struct list_head pending;
	atomic_t next_id;
	char name[64];
};

struct oneshot_point {
	struct dma_fence base;
	spinlock_t lock;
	struct oneshot_sync_timeline *timeline;
	struct list_head node;
	struct sync_file *original;
};

static void oneshot_free_timeline(struct kref *ref)
{
	kfree(container_of(ref, struct oneshot_sync_timeline, ref));
}

static const char *oneshot_driver_name(struct dma_fence *f)
{
	return "oneshot";
}

static const char *oneshot_timeline_name(struct dma_fence *f)
{
	return container_of(f, struct oneshot_point, base)->timeline->name;
}

static void oneshot_release(struct dma_fence *f)
{
	struct oneshot_point *pt = container_of(f, struct oneshot_point, base);

	kref_put(&pt->timeline->ref, oneshot_free_timeline);
	dma_fence_free(f);
}

static const struct dma_fence_ops oneshot_ops = {
	.get_driver_name = oneshot_driver_name,
	.get_timeline_name = oneshot_timeline_name,
	.release = oneshot_release,
};

struct oneshot_sync_timeline *oneshot_timeline_create(const char *name)
{
	struct oneshot_sync_timeline *tl;

	tl = kzalloc(sizeof(*tl), GFP_KERNEL_ACCOUNT);
	if (!tl)
		return NULL;

	kref_init(&tl->ref);
	spin_lock_init(&tl->lock);
	INIT_LIST_HEAD(&tl->pending);
	strscpy(tl->name, name ?: "oneshot-timeline", sizeof(tl->name));
	return tl;
}
EXPORT_SYMBOL_GPL(oneshot_timeline_create);

struct sync_file *oneshot_fence_create(struct oneshot_sync_timeline *tl,
				       const char *name)
{
	struct oneshot_point *pt;
	struct sync_file *sync;
	unsigned long flags;

	if (!tl)
		return NULL;
	pt = kzalloc(sizeof(*pt), GFP_KERNEL_ACCOUNT);
	if (!pt)
		return NULL;

	pt->timeline = tl;
	kref_get(&tl->ref);
	spin_lock_init(&pt->lock);
	/* Sharing the DMA context would let MERGE discard an earlier point. */
	dma_fence_init(&pt->base, &oneshot_ops, &pt->lock,
		       dma_fence_context_alloc(1), atomic_inc_return(&tl->next_id));
	sync = sync_file_create(&pt->base);
	if (!sync) {
		dma_fence_put(&pt->base);
		return NULL;
	}
	if (name)
		strscpy(sync->user_name, name, sizeof(sync->user_name));
	pt->original = sync;
	/* The initial fence reference belongs to the pending list. */
	spin_lock_irqsave(&tl->lock, flags);
	list_add_tail(&pt->node, &tl->pending);
	spin_unlock_irqrestore(&tl->lock, flags);
	return sync;
}
EXPORT_SYMBOL_GPL(oneshot_fence_create);

static int oneshot_complete(struct oneshot_sync_timeline *tl,
			    struct sync_file *sync, bool closing)
{
	struct oneshot_point *pt;
	unsigned long flags;
	bool notify;

	if (!sync || !sync->fence || sync->fence->ops != &oneshot_ops)
		return -EINVAL;
	pt = container_of(sync->fence, struct oneshot_point, base);
	if (!closing && pt->timeline != tl)
		return -EINVAL;
	tl = pt->timeline;

	spin_lock_irqsave(&tl->lock, flags);
	if (pt->original != sync) {
		spin_unlock_irqrestore(&tl->lock, flags);
		return -EINVAL;
	}
	if (closing)
		pt->original = NULL;
	notify = !list_empty(&pt->node);
	if (notify)
		list_del_init(&pt->node);
	spin_unlock_irqrestore(&tl->lock, flags);

	if (notify) {
		dma_fence_signal(&pt->base);
		dma_fence_put(&pt->base);
	}
	return 0;
}

int oneshot_fence_signal(struct oneshot_sync_timeline *tl, struct sync_file *sync)
{
	return oneshot_complete(tl, sync, false);
}
EXPORT_SYMBOL_GPL(oneshot_fence_signal);

void oneshot_file_closed(struct sync_file *sync)
{
	/* The original fd going away must also release merged waiters. */
	oneshot_complete(NULL, sync, true);
}

void oneshot_timeline_destroy(struct oneshot_sync_timeline *tl)
{
	struct oneshot_point *pt;
	unsigned long flags;

	if (!tl)
		return;
	spin_lock_irqsave(&tl->lock, flags);
	while (!list_empty(&tl->pending)) {
		pt = list_first_entry(&tl->pending, struct oneshot_point, node);
		list_del_init(&pt->node);
		spin_unlock_irqrestore(&tl->lock, flags);
		dma_fence_set_error(&pt->base, -ENOENT);
		dma_fence_signal(&pt->base);
		dma_fence_put(&pt->base);
		spin_lock_irqsave(&tl->lock, flags);
	}
	spin_unlock_irqrestore(&tl->lock, flags);
	kref_put(&tl->ref, oneshot_free_timeline);
}
EXPORT_SYMBOL_GPL(oneshot_timeline_destroy);

#ifdef CONFIG_ONESHOT_SYNC_USER
static int oneshot_open(struct inode *inode, struct file *file)
{
	char name[TASK_COMM_LEN + sizeof("-oneshot")];
	char comm[TASK_COMM_LEN];

	get_task_comm(comm, current);
	snprintf(name, sizeof(name), "%s-oneshot", comm);
	file->private_data = oneshot_timeline_create(name);
	return file->private_data ? 0 : -ENOMEM;
}

static int oneshot_close(struct inode *inode, struct file *file)
{
	oneshot_timeline_destroy(file->private_data);
	return 0;
}

static long oneshot_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct oneshot_sync_timeline *tl = file->private_data;
	struct oneshot_sync_create_fence req;
	void __user *ptr = (void __user *)arg;
	struct sync_file *sync;
	int fd;

	switch (cmd) {
	case ONESHOT_SYNC_IOC_SIGNAL_FENCE:
		if (get_user(fd, (int __user *)ptr))
			return -EFAULT;
		return oneshot_signal_fd(tl, fd);
	case ONESHOT_SYNC_IOC_CREATE_FENCE:
		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		req.name[sizeof(req.name) - 1] = 0;
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0)
			return fd;
		sync = oneshot_fence_create(tl, req.name);
		if (!sync) {
			put_unused_fd(fd);
			return -ENOMEM;
		}
		req.fence_fd = fd;
		if (copy_to_user(ptr, &req, sizeof(req))) {
			fput(sync->file);
			put_unused_fd(fd);
			return -EFAULT;
		}
		fd_install(fd, sync->file);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations oneshot_fops = {
	.owner = THIS_MODULE,
	.open = oneshot_open,
	.release = oneshot_close,
	.unlocked_ioctl = oneshot_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice oneshot_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "oneshot_sync",
	.fops = &oneshot_fops,
};

static int __init oneshot_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	return misc_register(&oneshot_dev);
}
late_initcall(oneshot_init);
#endif
