// SPDX-License-Identifier: GPL-2.0-only
/* Osborn 4.4 userspace handles, backed by the current DMA-BUF system heaps. */
#include <linux/compat.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ion.h>
#include <linux/list_sort.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/msm_ion.h>

#include "osborn_ion.h"

#define CREATE_TRACE_POINTS
#include "osborn-ion-trace.h"

#ifdef CONFIG_DEBUG_FS
struct osborn_client;
static void osborn_debug_add(struct osborn_client *client);
static void osborn_debug_del(struct osborn_client *client);
#endif

/* qcom,ion-heap@25 on both Osborn boards. */
#define OSBORN_SYSTEM_HEAP_MASK BIT(25)

struct ion_alloc32 {
	u32 len, align, mask, flags;
	s32 handle;
};

#define ION_ALLOC32 _IOWR(ION_IOC_MAGIC, 0, struct ion_alloc32)

struct osborn_handle {
	struct dma_buf *buf;
	unsigned int users;
	unsigned int pending;
};

struct osborn_client {
	char name[16];
	struct mutex lock;
	struct idr handles;
#ifdef CONFIG_DEBUG_FS
	struct osborn_client_debug *debug;
#endif
};

static struct dma_buf *osborn_alloc(struct osborn_client *client, size_t len,
				    size_t align, u32 mask, u32 flags)
{
	struct dma_heap *heap;
	struct dma_buf *buf;

	if (!len || len > SIZE_MAX - (PAGE_SIZE - 1))
		return ERR_PTR(-EINVAL);
	len = PAGE_ALIGN(len);
	flags |= ION_FLAG_CACHED_NEEDS_SYNC;
	/*
	 * Never replace protected or contiguous allocations. POOL_FORCE_ALLOC
	 * is already satisfied by the directly allocated system heap pages.
	 */
	if (mask != OSBORN_SYSTEM_HEAP_MASK ||
	    (flags & ~(ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC |
		       ION_FLAG_POOL_FORCE_ALLOC)))
		return ERR_PTR(-EOPNOTSUPP);

	heap = dma_heap_find(flags & ION_FLAG_CACHED ? "system" : "system-uncached");
	if (!heap) {
		trace_ion_alloc_buffer_fail(client->name, "", len, mask, flags, -ENODEV);
		return ERR_PTR(-ENODEV);
	}

	trace_ion_alloc_buffer_start(client->name, ION_SYSTEM_HEAP_NAME, len, mask, flags);
	if (align > PAGE_SIZE)
		buf = ERR_PTR(-EINVAL);
	else if (len / PAGE_SIZE > totalram_pages() / 2)
		buf = ERR_PTR(-ENOMEM);
	else
		buf = osborn_ion_buffer_alloc(heap, len, flags);
	trace_ion_alloc_buffer_end(client->name, ION_SYSTEM_HEAP_NAME, len, mask, flags);
	dma_heap_put(heap);

	/* The original fallback event records each rejected heap, even the last. */
	if (IS_ERR(buf)) {
		pr_debug("ION alloc %#zx bytes align %#zx heap %s client %s failed: %ld\n",
			 len, align, ION_SYSTEM_HEAP_NAME, client->name, PTR_ERR(buf));
		trace_ion_alloc_buffer_fallback(client->name, ION_SYSTEM_HEAP_NAME,
						len, mask, flags, PTR_ERR(buf));
		trace_ion_alloc_buffer_fail(client->name, ION_SYSTEM_HEAP_NAME " ",
					    len, mask, flags, PTR_ERR(buf));
	}
	return buf;
}

static struct dma_buf *osborn_import(int fd)
{
	struct dma_buf *buf = dma_buf_get(fd);

	if (!IS_ERR(buf) && !osborn_ion_system_buffer(buf)) {
		dma_buf_put(buf);
		return ERR_PTR(-EINVAL);
	}
	return buf;
}

/* One dma_buf reference per unique handle, including in-flight copies. */
static void osborn_drop_locked(struct osborn_client *client, int id,
			       struct osborn_handle *h)
{
	lockdep_assert_held(&client->lock);
	if (!h->users && !h->pending) {
		idr_remove(&client->handles, id);
		dma_buf_put(h->buf);
		kfree(h);
	}
}

/* Consumes the caller's buf reference even on fault or allocation failure. */
static int osborn_publish(struct osborn_client *client, struct dma_buf *buf,
			  int __user *out, bool imported)
{
	struct osborn_handle *h;
	int id, ret;

	if (IS_ERR(buf))
		return PTR_ERR(buf);

	mutex_lock(&client->lock);
	if (imported) {
		idr_for_each_entry(&client->handles, h, id) {
			if (h->buf == buf) {
				dma_buf_put(buf);
				if (h->users + h->pending == UINT_MAX) {
					mutex_unlock(&client->lock);
					return -EOVERFLOW;
				}
				goto found;
			}
		}
	}
	h = kzalloc(sizeof(*h), GFP_KERNEL_ACCOUNT);
	if (!h) {
		ret = -ENOMEM;
		goto fail;
	}
	h->buf = buf;
	id = idr_alloc(&client->handles, h, 1, 0, GFP_KERNEL_ACCOUNT);
	if (id < 0) {
		kfree(h);
		ret = id;
		goto fail;
	}
found:
	/* Do not hold the client mutex across a userspace page fault. */
	h->pending++;
	mutex_unlock(&client->lock);
	ret = put_user(id, out);
	mutex_lock(&client->lock);
	h->pending--;
	if (!ret) {
#ifdef CONFIG_DEBUG_FS
		/* A failed put_user must not charge a newly imported DMA-BUF. */
		if (!h->users)
			osborn_ion_handle_change(h->buf, true);
#endif
		h->users++;
	}
	osborn_drop_locked(client, id, h);
	mutex_unlock(&client->lock);
	return ret;
fail:
	mutex_unlock(&client->lock);
	dma_buf_put(buf);
	return ret;
}

static int osborn_free(struct osborn_client *client, int id)
{
	struct osborn_handle *h;
	int ret = -EINVAL;

	mutex_lock(&client->lock);
	h = idr_find(&client->handles, id);
	if (h && h->users) {
		h->users--;
#ifdef CONFIG_DEBUG_FS
		if (!h->users)
			osborn_ion_handle_change(h->buf, false);
#endif
		osborn_drop_locked(client, id, h);
		ret = 0;
	}
	mutex_unlock(&client->lock);
	return ret;
}

static struct dma_buf *osborn_lookup(struct osborn_client *client, int id)
{
	struct osborn_handle *h;
	struct dma_buf *buf;

	mutex_lock(&client->lock);
	h = idr_find(&client->handles, id);
	if (!h || !h->users) {
		mutex_unlock(&client->lock);
		return ERR_PTR(-EINVAL);
	}
	buf = h->buf;
	get_dma_buf(buf);
	mutex_unlock(&client->lock);
	return buf;
}

static int osborn_share(struct osborn_client *client, int id, int __user *out)
{
	struct dma_buf *buf = osborn_lookup(client, id);
	int fd;

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}
	if (put_user(fd, out)) {
		put_unused_fd(fd);
		dma_buf_put(buf);
		return -EFAULT;
	}
	fd_install(fd, buf->file);
	return 0;
}

#ifdef CONFIG_COMPAT
struct ion_custom32 {
	u32 cmd, arg;
};

struct ion_flush32 {
	s32 handle, fd;
	u32 vaddr, offset, length;
};

#define ION_CUSTOM32 _IOWR(ION_IOC_MAGIC, 6, struct ion_custom32)
#define ION_FLUSH32(nr) _IOWR(ION_IOC_MSM_MAGIC, nr, struct ion_flush32)
#endif

/* vaddr is optional. The operation itself is always relative to the buffer. */
static bool osborn_valid_vma(unsigned long addr, unsigned int len)
{
	struct vm_area_struct *vma;
	bool ok;

	if (!addr)
		return true;
	addr = untagged_addr(addr);
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, addr);
	/* check_vaddr_bounds() also required vm_start < end. */
	ok = vma && len <= vma->vm_end - addr && vma->vm_start < addr + len;
	mmap_read_unlock(current->mm);
	return ok;
}

static long osborn_flush(struct osborn_client *client, unsigned int cmd,
			  void __user *ptr)
{
	struct ion_flush_data data;
	struct dma_buf *buf;
	int ret;

	if (_IOC_SIZE(cmd) > max(sizeof(data), sizeof(struct ion_prefetch_data)))
		return -EINVAL;

	switch (cmd) {
#ifdef CONFIG_COMPAT
	case ION_FLUSH32(0):
	case ION_FLUSH32(1):
	case ION_FLUSH32(2): {
		struct ion_flush32 req;

		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		data.handle = req.handle;
		data.fd = req.fd;
		data.vaddr = compat_ptr(req.vaddr);
		data.offset = req.offset;
		data.length = req.length;
		cmd = _IOWR(ION_IOC_MSM_MAGIC, _IOC_NR(cmd), struct ion_flush_data);
		break;
	}
#endif
	case ION_IOC_CLEAN_CACHES:
	case ION_IOC_INV_CACHES:
	case ION_IOC_CLEAN_INV_CACHES:
		if (copy_from_user(&data, ptr, sizeof(data)))
			return -EFAULT;
		break;
	default:
		return -ENOTTY;
	}

	buf = data.handle > 0 ? osborn_lookup(client, data.handle) :
				osborn_import(data.fd);
	if (IS_ERR(buf))
		return -EINVAL;
	if (!osborn_valid_vma((unsigned long)data.vaddr, data.length))
		ret = -EINVAL;
	else
		ret = osborn_ion_cache_range(buf, cmd, data.offset, data.length);
	dma_buf_put(buf);
	return ret;
}

static long osborn_ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct osborn_client *client = file->private_data;
	void __user *ptr = (void __user *)arg;
	struct ion_fd_data __user *pair = ptr;
	struct ion_handle_data __user *handle = ptr;
	struct dma_buf *buf;
	int value, ret;

	if (_IOC_SIZE(cmd) > sizeof(struct ion_allocation_data))
		return -EINVAL;

	switch (cmd) {
	case ION_IOC_ALLOC: {
		struct ion_allocation_data __user *out = ptr;
		struct ion_allocation_data req;

		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		buf = osborn_alloc(client, req.len, req.align, req.heap_id_mask, req.flags);
		return osborn_publish(client, buf, &out->handle, false);
	}
#ifdef CONFIG_COMPAT
	case ION_ALLOC32: {
		struct ion_alloc32 __user *out = ptr;
		struct ion_alloc32 req;

		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		buf = osborn_alloc(client, req.len, req.align, req.mask, req.flags);
		return osborn_publish(client, buf, &out->handle, false);
	}
#endif
	case ION_IOC_CUSTOM: {
		struct ion_custom_data req;

		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		return osborn_flush(client, req.cmd, (void __user *)req.arg);
	}
#ifdef CONFIG_COMPAT
	case ION_CUSTOM32: {
		struct ion_custom32 req;

		if (copy_from_user(&req, ptr, sizeof(req)))
			return -EFAULT;
		return osborn_flush(client, req.cmd, compat_ptr(req.arg));
	}
	case ION_FLUSH32(0):
	case ION_FLUSH32(1):
	case ION_FLUSH32(2):
#endif
	case ION_IOC_CLEAN_CACHES:
	case ION_IOC_INV_CACHES:
	case ION_IOC_CLEAN_INV_CACHES:
		return osborn_flush(client, cmd, ptr);
	case ION_IOC_FREE:
		if (get_user(value, &handle->handle))
			return -EFAULT;
		return osborn_free(client, value);
	case ION_IOC_MAP:
	case ION_IOC_SHARE:
		if (get_user(value, &pair->handle))
			return -EFAULT;
		return osborn_share(client, value, &pair->fd);
	case ION_IOC_IMPORT:
		if (get_user(value, &pair->fd))
			return -EFAULT;
		return osborn_publish(client, osborn_import(value), &pair->handle, true);
	case ION_IOC_SYNC:
		if (get_user(value, &pair->fd))
			return -EFAULT;
		buf = osborn_import(value);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
		ret = dma_buf_end_cpu_access(buf, DMA_BIDIRECTIONAL);
		dma_buf_put(buf);
		return ret;
	default:
		return -ENOTTY;
	}
}

static int osborn_ion_open(struct inode *inode, struct file *file)
{
	struct osborn_client *client = kzalloc(sizeof(*client), GFP_KERNEL_ACCOUNT);

	if (!client)
		return -ENOMEM;
	snprintf(client->name, sizeof(client->name), "%u", task_tgid_nr(current));
	mutex_init(&client->lock);
	idr_init(&client->handles);
#ifdef CONFIG_DEBUG_FS
	osborn_debug_add(client);
#endif
	file->private_data = client;
	return nonseekable_open(inode, file);
}

static int osborn_ion_release(struct inode *inode, struct file *file)
{
	struct osborn_client *client = file->private_data;
	struct osborn_handle *h;
	int id;

#ifdef CONFIG_DEBUG_FS
	osborn_debug_del(client);
#endif
	idr_for_each_entry(&client->handles, h, id) {
#ifdef CONFIG_DEBUG_FS
		osborn_ion_handle_change(h->buf, false);
#endif
		dma_buf_put(h->buf);
		kfree(h);
	}
	idr_destroy(&client->handles);
	kfree(client);
	return 0;
}

static const struct file_operations osborn_ion_fops = {
	.owner = THIS_MODULE,
	.open = osborn_ion_open,
	.release = osborn_ion_release,
	.unlocked_ioctl = osborn_ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice osborn_ion_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &osborn_ion_fops,
};

#ifdef CONFIG_DEBUG_FS
struct osborn_client_debug {
	struct list_head node;
	struct osborn_client *client;
	struct dentry *file;
	unsigned int serial;
	char comm[TASK_COMM_LEN];
};

static struct dentry *osborn_clients_dir;
static DEFINE_MUTEX(osborn_clients_lock);
static LIST_HEAD(osborn_clients);

static int osborn_ion_client_show(struct seq_file *s, void *unused)
{
	struct osborn_client *client = s->private;
	struct osborn_handle *h;
	int id;

	seq_printf(s, "%16s: %16s : %16s : %12s\n",
		   "heap_name", "size_in_bytes", "handle refcount", "buffer");
	guard(mutex)(&client->lock);
	idr_for_each_entry(&client->handles, h, id) {
		if (!h->users)
			continue;
		/* The DMA-BUF inode identifies imports without a kernel address. */
		seq_printf(s, "%16s: %16zx : %16u : %12lu\n",
			   ION_SYSTEM_HEAP_NAME, h->buf->size, h->users,
			   file_inode(h->buf->file)->i_ino);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_ion_client);

static void osborn_debug_add(struct osborn_client *client)
{
	struct osborn_client_debug *d, *other;
	char name[sizeof(client->name) + 11];

	/* Diagnostics must not make /dev/ion unavailable. */
	if (!smp_load_acquire(&osborn_clients_dir))
		return;
	d = kzalloc(sizeof(*d), GFP_KERNEL_ACCOUNT);
	if (!d)
		return;
	d->client = client;
	get_task_comm(d->comm, current->group_leader);

	guard(mutex)(&osborn_clients_lock);
	list_for_each_entry(other, &osborn_clients, node) {
		if (strcmp(other->client->name, client->name))
			continue;
		if (other->serial == UINT_MAX) {
			kfree(d);
			return;
		}
		d->serial = max(d->serial, other->serial + 1);
	}
	snprintf(name, sizeof(name), "%s-%u", client->name, d->serial);
	d->file = debugfs_create_file(name, 0400, osborn_clients_dir,
				      client, &osborn_ion_client_fops);
	if (IS_ERR_OR_NULL(d->file)) {
		kfree(d);
		return;
	}
	client->debug = d;
	list_add_tail(&d->node, &osborn_clients);
}

static void osborn_debug_del(struct osborn_client *client)
{
	struct osborn_client_debug *d = client->debug;

	if (!d)
		return;
	/*
	 * The debugfs proxy drains active show/seek operations and prevents
	 * new ones. Do not hold either mutex while removing the file.
	 * single_release() does not dereference the client.
	 */
	debugfs_remove(d->file);
	mutex_lock(&osborn_clients_lock);
	list_del(&d->node);
	mutex_unlock(&osborn_clients_lock);
	kfree(d);
}

static void osborn_ion_show_clients(struct seq_file *s)
{
	struct osborn_client_debug *d;

	seq_printf(s, "%16s %16s %16s\n", "client", "pid", "size");
	guard(mutex)(&osborn_clients_lock);
	list_for_each_entry(d, &osborn_clients, node) {
		struct osborn_client *client = d->client;
		struct osborn_handle *h;
		u64 size = 0;
		int id;

		guard(mutex)(&client->lock);
		idr_for_each_entry(&client->handles, h, id)
			if (h->users)
				size += h->buf->size;
		if (size)
			seq_printf(s, "%16s %16s %16llu\n",
				   d->comm, client->name, size);
	}
}

/* System buffers are scattered. Group shared handles by DMA-BUF inode. */
struct mem_map_data {
	struct list_head node;
	unsigned long ino;
	size_t size;
	char client_name[sizeof_field(struct osborn_client, name)];
};

static int mem_map_cmp(void *priv, const struct list_head *a, const struct list_head *b)
{
	const struct mem_map_data *x = list_entry(a, struct mem_map_data, node);
	const struct mem_map_data *y = list_entry(b, struct mem_map_data, node);

	if (x->ino != y->ino)
		return x->ino > y->ino;
	return x->size > y->size;
}

static int ion_debug_mem_map_create(struct list_head *mem_map)
{
	struct osborn_client_debug *d;

	guard(mutex)(&osborn_clients_lock);
	list_for_each_entry(d, &osborn_clients, node) {
		struct osborn_client *client = d->client;
		struct osborn_handle *h;
		int id;

		guard(mutex)(&client->lock);
		idr_for_each_entry(&client->handles, h, id) {
			struct mem_map_data *data;

			if (!h->users)
				continue;
			data = kmalloc(sizeof(*data), GFP_KERNEL_ACCOUNT);
			if (!data)
				return -ENOMEM;
			data->ino = file_inode(h->buf->file)->i_ino;
			data->size = h->buf->size;
			strscpy(data->client_name, client->name);
			list_add_tail(&data->node, mem_map);
		}
	}

	return 0;
}

static void ion_heap_print_debug(struct seq_file *s)
{
	struct mem_map_data *data, *tmp;
	LIST_HEAD(mem_map);

	if (seq_has_overflowed(s))
		return;
	if (ion_debug_mem_map_create(&mem_map))
		seq_puts(s, "ERROR: out of memory. Partial memory map\n");
	list_sort(NULL, &mem_map, mem_map_cmp);
	seq_printf(s, "%16s %16s %16s\n", "client", "buffer inode", "size");
	list_for_each_entry_safe(data, tmp, &mem_map, node) {
		seq_printf(s, "%16s %16lu %16zu\n", data->client_name,
			   data->ino, data->size);
		list_del(&data->node);
		kfree(data);
	}
}

static int osborn_ion_heap_show(struct seq_file *s, void *unused)
{
	struct osborn_ion_totals stats;

	osborn_ion_show_clients(s);
	osborn_ion_read_totals(&stats);
	seq_printf(s, "%16s %16llu\n", "total orphaned",
		   stats.allocated - stats.held);
	seq_printf(s, "%16s %16llu\n", "total", stats.allocated);
	ion_heap_print_debug(s);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_ion_heap);

/* Built-in only. The debugfs tree outlives every client. */
static void __init osborn_ion_debugfs_init(void)
{
	struct dentry *root = debugfs_create_dir("ion", NULL);
	struct dentry *heaps, *clients;

	if (IS_ERR_OR_NULL(root))
		return;
	heaps = debugfs_create_dir("heaps", root);
	if (IS_ERR_OR_NULL(heaps) ||
	    IS_ERR_OR_NULL(debugfs_create_file(ION_SYSTEM_HEAP_NAME, 0400, heaps,
					       NULL, &osborn_ion_heap_fops))) {
		debugfs_remove_recursive(root);
		return;
	}
	clients = debugfs_create_dir("clients", root);
	if (!IS_ERR_OR_NULL(clients))
		smp_store_release(&osborn_clients_dir, clients);
}
#endif

/*
 * Kernel clients never share an IDR with a userspace file. The embedded entry
 * is used for debugfs accounting. Each client owns one DMA-BUF reference per
 * unique buffer, regardless of the number of outstanding kernel handles.
 */
struct ion_client {
	struct osborn_client ctx;
};

struct ion_handle {
	struct osborn_handle entry;
	struct ion_client *client;
	struct iosys_map map;
	unsigned int map_count;
	int id;
};

static bool osborn_ready;

struct ion_client *msm_ion_client_create(const char *name)
{
	struct ion_client *client;

	if (!name || !*name)
		return ERR_PTR(-EINVAL);
	if (!of_machine_is_compatible("smartisan,osborn"))
		return ERR_PTR(-ENODEV);
	/* Pair with the release after misc registration and debugfs setup. */
	if (!smp_load_acquire(&osborn_ready))
		return ERR_PTR(-EPROBE_DEFER);
	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return ERR_PTR(-ENOMEM);
	strscpy(client->ctx.name, name);
	strreplace(client->ctx.name, '/', '_');
	mutex_init(&client->ctx.lock);
	idr_init(&client->ctx.handles);
#ifdef CONFIG_DEBUG_FS
	osborn_debug_add(&client->ctx);
#endif
	return client;
}
EXPORT_SYMBOL_GPL(msm_ion_client_create);

static bool ion_handle_validate(struct ion_client *client, struct ion_handle *handle)
{
	lockdep_assert_held(&client->ctx.lock);
	return !IS_ERR_OR_NULL(handle) && handle->client == client &&
		idr_find(&client->ctx.handles, handle->id) == &handle->entry;
}

static struct ion_handle *ion_handle_get_check_overflow(struct ion_handle *handle)
{
	lockdep_assert_held(&handle->client->ctx.lock);
	if (handle->entry.users == UINT_MAX)
		return ERR_PTR(-EOVERFLOW);
	handle->entry.users++;
	return handle;
}

static struct ion_handle *ion_handle_get_by_id_nolock(struct ion_client *client, int id)
{
	struct osborn_handle *entry;

	lockdep_assert_held(&client->ctx.lock);
	entry = idr_find(&client->ctx.handles, id);
	if (!entry)
		return ERR_PTR(-EINVAL);
	return ion_handle_get_check_overflow(container_of(entry, struct ion_handle, entry));
}

struct ion_handle *ion_handle_get_by_id(struct ion_client *client, int id)
{
	guard(mutex)(&client->ctx.lock);
	return ion_handle_get_by_id_nolock(client, id);
}
EXPORT_SYMBOL_GPL(ion_handle_get_by_id);

/* Consumes buf even when the import aliases an existing handle. */
static struct ion_handle *ion_handle_add(struct ion_client *client, struct dma_buf *buf,
					 bool imported)
{
	struct osborn_client *ctx = &client->ctx;
	struct osborn_handle *entry;
	struct ion_handle *handle;
	int id;

	if (IS_ERR(buf))
		return ERR_CAST(buf);

	guard(mutex)(&ctx->lock);
	if (imported) {
		idr_for_each_entry(&ctx->handles, entry, id) {
			if (entry->buf != buf)
				continue;
			dma_buf_put(buf);
			return ion_handle_get_by_id_nolock(client, id);
		}
	}
	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		dma_buf_put(buf);
		return ERR_PTR(-ENOMEM);
	}
	handle->client = client;
	handle->entry.buf = buf;
	handle->entry.users = 1;
	id = idr_alloc(&ctx->handles, &handle->entry, 1, 0, GFP_KERNEL);
	if (id < 0) {
		kfree(handle);
		dma_buf_put(buf);
		return ERR_PTR(id);
	}
	handle->id = id;
#ifdef CONFIG_DEBUG_FS
	osborn_ion_handle_change(buf, true);
#endif
	return handle;
}

struct ion_handle *ion_alloc(struct ion_client *client, size_t len, size_t align,
			     unsigned int heap_id_mask, unsigned int flags)
{
	struct dma_buf *buf;

	buf = osborn_alloc(&client->ctx, len, align, heap_id_mask, flags);
	return ion_handle_add(client, buf, false);
}
EXPORT_SYMBOL_GPL(ion_alloc);

struct ion_handle *ion_import_dma_buf(struct ion_client *client, int fd)
{
	return ion_handle_add(client, osborn_import(fd), true);
}
EXPORT_SYMBOL_GPL(ion_import_dma_buf);

static void ion_handle_destroy(struct ion_handle *handle)
{
	lockdep_assert_held(&handle->client->ctx.lock);
	idr_remove(&handle->client->ctx.handles, handle->id);
	if (handle->map_count)
		dma_buf_vunmap_unlocked(handle->entry.buf, &handle->map);
#ifdef CONFIG_DEBUG_FS
	osborn_ion_handle_change(handle->entry.buf, false);
#endif
	dma_buf_put(handle->entry.buf);
	kfree(handle);
}

static int ion_handle_put_nolock(struct ion_handle *handle)
{
	lockdep_assert_held(&handle->client->ctx.lock);
	if (--handle->entry.users)
		return 0;
	ion_handle_destroy(handle);
	return 1;
}

int ion_handle_put(struct ion_handle *handle)
{
	struct ion_client *client = handle->client;

	guard(mutex)(&client->ctx.lock);
	return ion_handle_put_nolock(handle);
}
EXPORT_SYMBOL_GPL(ion_handle_put);

void ion_free(struct ion_client *client, struct ion_handle *handle)
{
	guard(mutex)(&client->ctx.lock);
	if (ion_handle_validate(client, handle))
		ion_handle_put_nolock(handle);
}
EXPORT_SYMBOL_GPL(ion_free);

void ion_client_destroy(struct ion_client *client)
{
	struct osborn_handle *entry;
	int id = 0;

#ifdef CONFIG_DEBUG_FS
	osborn_debug_del(&client->ctx);
#endif
	scoped_guard(mutex, &client->ctx.lock) {
		while ((entry = idr_get_next(&client->ctx.handles, &id)))
			ion_handle_destroy(container_of(entry, struct ion_handle, entry));
		idr_destroy(&client->ctx.handles);
	}
	kfree(client);
}
EXPORT_SYMBOL_GPL(ion_client_destroy);

int ion_handle_get_flags(struct ion_client *client, struct ion_handle *handle,
			 unsigned long *flags)
{
	guard(mutex)(&client->ctx.lock);
	if (!flags || !ion_handle_validate(client, handle))
		return -EINVAL;
	*flags = osborn_ion_buffer_flags(handle->entry.buf);
	return 0;
}
EXPORT_SYMBOL_GPL(ion_handle_get_flags);

int ion_handle_get_size(struct ion_client *client, struct ion_handle *handle, size_t *size)
{
	guard(mutex)(&client->ctx.lock);
	if (!size || !ion_handle_validate(client, handle))
		return -EINVAL;
	*size = handle->entry.buf->size;
	return 0;
}
EXPORT_SYMBOL_GPL(ion_handle_get_size);

/* The system heap always provides a normal RAM mapping. Keep one DMA-BUF
 * vmap reference per handle, including nested kernel mappings.
 */
void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle)
{
	int ret;

	guard(mutex)(&client->ctx.lock);
	if (!ion_handle_validate(client, handle))
		return ERR_PTR(-EINVAL);
	if (handle->map_count == UINT_MAX)
		return ERR_PTR(-EOVERFLOW);
	if (!handle->map_count) {
		ret = dma_buf_vmap_unlocked(handle->entry.buf, &handle->map);
		if (ret)
			return ERR_PTR(ret);
	}
	handle->map_count++;
	return handle->map.vaddr;
}
EXPORT_SYMBOL_GPL(ion_map_kernel);

void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle)
{
	guard(mutex)(&client->ctx.lock);
	if (!ion_handle_validate(client, handle) || !handle->map_count)
		return;
	if (!--handle->map_count)
		dma_buf_vunmap_unlocked(handle->entry.buf, &handle->map);
}
EXPORT_SYMBOL_GPL(ion_unmap_kernel);

struct dma_buf *ion_share_dma_buf(struct ion_client *client, struct ion_handle *handle)
{
	guard(mutex)(&client->ctx.lock);
	if (!ion_handle_validate(client, handle))
		return ERR_PTR(-EINVAL);
	get_dma_buf(handle->entry.buf);
	return handle->entry.buf;
}
EXPORT_SYMBOL_GPL(ion_share_dma_buf);

int ion_share_dma_buf_fd(struct ion_client *client, struct ion_handle *handle)
{
	struct dma_buf *buf = ion_share_dma_buf(client, handle);
	int fd;

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	fd = dma_buf_fd(buf, O_CLOEXEC);
	if (fd < 0)
		dma_buf_put(buf);
	return fd;
}
EXPORT_SYMBOL_GPL(ion_share_dma_buf_fd);

int msm_ion_do_cache_offset_op(struct ion_client *client, struct ion_handle *handle,
			       void *vaddr, unsigned int offset, unsigned long len,
			       unsigned int cmd)
{
	struct dma_buf *buf;
	int ret;

	/* The caller's virtual address is never used as a kernel mapping. */
	if (len > UINT_MAX)
		return -EINVAL;
	buf = ion_share_dma_buf(client, handle);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	ret = osborn_ion_cache_range(buf, cmd, offset, len);
	dma_buf_put(buf);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_ion_do_cache_offset_op);

int msm_ion_do_cache_op(struct ion_client *client, struct ion_handle *handle,
			void *vaddr, unsigned long len, unsigned int cmd)
{
	return msm_ion_do_cache_offset_op(client, handle, vaddr, 0, len, cmd);
}
EXPORT_SYMBOL_GPL(msm_ion_do_cache_op);

static int __init osborn_ion_init(void)
{
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	ret = misc_register(&osborn_ion_dev);
#ifdef CONFIG_DEBUG_FS
	if (!ret)
		osborn_ion_debugfs_init();
#endif
	if (!ret) {
		/* Publish the initialized client registry to kernel callers. */
		smp_store_release(&osborn_ready, true);
	}
	return ret;
}
late_initcall(osborn_ion_init);
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");
MODULE_LICENSE("GPL");
