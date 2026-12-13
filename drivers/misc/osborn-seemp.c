// SPDX-License-Identifier: GPL-2.0-only
/*
 * Smartisan Osborn SEEMP userspace event compatibility.
 * Based on the original seemp_core driver and event encoder.
 * Copyright (c) 2014-2015, 2017, The Linux Foundation. All rights reserved.
 */

#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/osborn_seemp.h>
#include <uapi/linux/seemp_api.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <uapi/linux/seemp_param_id.h>

static unsigned int seemp_readers;
static bool seemp_observer(struct file *file);

#define SEEMP_RESERVE		_IOR('z', 1, int)
#define SEEMP_RELEASE		_IO('z', 2)
#define SEEMP_RING_SIZE		_IOR('z', 3, int)
#define SEEMP_BLOCK_SIZE	_IOR('z', 4, int)
#define SEEMP_SET_MASK		_IO('z', 5)
#define SEEMP_SET_MAPPING	_IO('z', 6)
#define SEEMP_CHECK_FILTER	_IOR('z', 7, int)

#define SEEMP_MASK_BYTES	256
#define SEEMP_RING_BYTES	SZ_4M
#define SEEMP_RECORDS		(SEEMP_RING_BYTES / sizeof(struct seemp_record))

/* Fixed 32/64-bit wire format. The first message byte is an encoding tag. */
struct seemp_record {
	u8 status;
	u16 len;
	u8 version;
	s32 pid, uid, tid;
	s32 sec, nsec;
	char ts[20];
	char appname[16];
	u32 api_id;
	char msg[192];
} __packed;

static_assert(sizeof(struct seemp_record) == 256);
static_assert(offsetof(struct seemp_record, api_id) == 60);

struct seemp_range {
	u32 start;
	u32 count;
};

struct seemp_ring {
	struct seemp_record *records;
	u32 head;
	u32 used;
	struct seemp_range reserved;
	struct file *owner;
	bool copying;
};

static struct seemp_ring ring;
static DEFINE_MUTEX(seemp_lock);
static DECLARE_WAIT_QUEUE_HEAD(seemp_wait);
static u32 *seemp_hashes;
static unsigned int seemp_sources;
static u8 seemp_mask[SEEMP_MASK_BYTES];

static int seemp_param(const char *name, size_t len)
{
	static const char * const names[NUM_PARAM_IDS] = {
		[PARAM_ID_LEN] = "len", [PARAM_ID_OOM_ADJ] = "oom_adj",
		[PARAM_ID_APP_UID] = "app_uid", [PARAM_ID_APP_PID] = "app_pid",
		[PARAM_ID_VALUE] = "value", [PARAM_ID_SIZE] = "size",
		[PARAM_ID_FD] = "fd", [PARAM_ID_RATE] = "rate",
		[PARAM_ID_SENSOR] = "sensor", [PARAM_ID_WINDOW_TYPE] = "window_type",
		[PARAM_ID_WINDOW_FLAG] = "window_flag",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(names); i++)
		if (strlen(names[i]) == len && !memcmp(name, names[i], len))
			return i;
	return -1;
}

static void seemp_section(char *start, char *end)
{
	char *eq = memchr(start, '=', end - start);
	size_t len = end - start;
	s16 value;
	int id;

	if (eq && eq + 1 < end && eq[1] != ' ' && end - eq - 1 <= 31 &&
	    !memchr(eq + 1, '=', end - eq - 1)) {
		id = seemp_param(start, eq - start);
		if (id >= 0) {
			len = end - eq - 1;
			start[-1] = eq - start;
			put_unaligned_le16(id, start);
			if (len >= 2 && len <= 6 && eq[1] != '+' && end[-1] != '\n' &&
			    !kstrtos16(eq + 1, 10, &value)) {
				*eq = len;
				put_unaligned_le16(value, eq + 1);
			} else {
				*eq = 0x80 | len;
			}
			return;
		}
	}

	/* Long unrecognised fields carry the high length bits in bytes 0..2. */
	start[-1] = (len < 32 ? 0xc0 : 0xe0) | (len & 31);
	if (len >= 32) {
		if (len & 32)
			start[0] |= 0x80;
		if (len & 64)
			start[1] |= 0x80;
		if (len & 128)
			start[2] |= 0x80;
	}
}

static void seemp_encode(struct seemp_record *record)
{
	char *start = record->msg + 1;
	char *end;
	bool more;

	record->msg[sizeof(record->msg) - 1] = 0;
	do {
		end = start + strcspn(start, ",");
		more = *end == ',';
		*end = 0;
		seemp_section(start, end);
		start = end + 1;
	} while (more);
	record->len = end - record->msg;
}

/* The mutex covers publication only. User faults and encoding happen outside. */
static bool seemp_publish(struct seemp_ring *r, const struct seemp_record *record)
{
	struct seemp_record *slot;

	if (r->used == SEEMP_RECORDS)
		return false;
	slot = &r->records[(r->head + r->used) % SEEMP_RECORDS];
	/* A mapped reader can still see the previous generation of this slot. */
	WRITE_ONCE(slot->status, 0);
	smp_wmb();
	memcpy((u8 *)slot + 1, (const u8 *)record + 1, sizeof(*slot) - 1);
	smp_store_release(&slot->status, 1);
	WRITE_ONCE(r->used, r->used + 1);
	return true;
}

static void seemp_finish(struct seemp_ring *r, struct file *file, bool consume)
{
	if (r->owner != file)
		return;

	if (consume) {
		r->head = (r->head + r->reserved.count) % SEEMP_RECORDS;
		WRITE_ONCE(r->used, r->used - r->reserved.count);
	}
	r->reserved.count = 0;
	r->owner = NULL;
	r->copying = false;
}

static int seemp_open(struct inode *inode, struct file *file)
{
	bool reader = seemp_observer(file);
	int ret;

	ret = nonseekable_open(inode, file);
	if (ret)
		return ret;
	mutex_lock(&seemp_lock);
	if (!ring.records)
		ring.records = vmalloc_user(SEEMP_RING_BYTES);
	if (!ring.records) {
		ret = -ENOMEM;
	} else if (reader) {
		file->private_data = &ring;
		WRITE_ONCE(seemp_readers, seemp_readers + 1);
	}
	mutex_unlock(&seemp_lock);
	return ret;
}

static int seemp_close(struct inode *inode, struct file *file)
{
	mutex_lock(&seemp_lock);
	if (file->private_data == &ring)
		WRITE_ONCE(seemp_readers, seemp_readers - 1);
	seemp_finish(&ring, file, false);
	mutex_unlock(&seemp_lock);
	return 0;
}

static void seemp_submit(struct seemp_record *record, bool kernel_event)
{
	struct timespec64 now;
	struct tm tm;
	bool queued;

	/* Never accept another task's identity from an application. */
	record->status = 0;
	record->version = 1;
	record->pid = task_tgid_vnr(current);
	record->tid = task_pid_vnr(current);
	record->uid = from_kuid_munged(&init_user_ns, current_uid());
	get_task_comm(record->appname, current);
	ktime_get_real_ts64(&now);
	record->sec = now.tv_sec;
	record->nsec = now.tv_nsec;
	time64_to_tm(now.tv_sec, 0, &tm);
	snprintf(record->ts, sizeof(record->ts), "%04ld-%02d-%02d %02d:%02d:%02d",
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		 tm.tm_hour, tm.tm_min, tm.tm_sec);
	seemp_encode(record);
	mutex_lock(&seemp_lock);
	queued = (!kernel_event || seemp_readers) && seemp_publish(&ring, record);
	mutex_unlock(&seemp_lock);
	if (queued)
		wake_up_interruptible(&seemp_wait);
}

/* Called before import_ubuf, as on the factory sendto path. Do not
 * allocate or wait for a free slot and never access packet contents.
 */
void osborn_seemp_sendto(int fd, size_t len)
{
	struct seemp_record record;

	if (!READ_ONCE(seemp_readers) || READ_ONCE(ring.used) == SEEMP_RECORDS)
		return;
	memset(&record, 0, sizeof(record));
	record.api_id = SEEMP_API_kernel__sendto;
	snprintf(record.msg + 1, sizeof(record.msg) - 1, "len=%u,fd=%d",
		 (unsigned int)len, fd);
	seemp_submit(&record, true);
}

static ssize_t seemp_write(struct file *file, const char __user *buf, size_t count,
			   loff_t *offset)
{
	struct seemp_record record;

	if (count != sizeof(record))
		return -EINVAL;
	if (copy_from_user(&record, buf, sizeof(record)))
		return -EFAULT;
	seemp_submit(&record, false);

	/* Stock returns zero both on success and on a full, best-effort ring. */
	return 0;
}

static int seemp_reserve(struct file *file, void __user *arg)
{
	struct seemp_range range;
	int ret;

	for (;;) {
		mutex_lock(&seemp_lock);
		if (ring.owner) {
			mutex_unlock(&seemp_lock);
			return -EBUSY;
		}
		if (ring.used)
			break;
		mutex_unlock(&seemp_lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(seemp_wait, READ_ONCE(ring.used));
		if (ret)
			return ret;
	}
	range.start = ring.head;
	range.count = ring.used;
	ring.owner = file;
	ring.copying = true;
	ring.reserved = range;
	mutex_unlock(&seemp_lock);

	/* A second thread sharing this fd may try RELEASE while copy faults. */
	ret = copy_to_user(arg, &range, sizeof(range)) ? -EFAULT : 0;
	mutex_lock(&seemp_lock);
	ring.copying = false;
	if (ret)
		seemp_finish(&ring, file, false);
	mutex_unlock(&seemp_lock);
	return ret;
}

static long seemp_set_filter(unsigned int cmd, u32 __user *arg)
{
	u8 mask[SEEMP_MASK_BYTES];
	u32 count, *hashes;
	int ret = 0;

	if (get_user(count, arg))
		return -EFAULT;
	if (!count || count > sizeof(mask) * 8)
		return -EINVAL;

	if (cmd == SEEMP_SET_MAPPING) {
		hashes = memdup_user(arg + 1, count * sizeof(*hashes));
		if (IS_ERR(hashes))
			return PTR_ERR(hashes);
		mutex_lock(&seemp_lock);
		kfree(seemp_hashes);
		seemp_hashes = hashes;
		seemp_sources = count;
		memset(seemp_mask, 0xff, sizeof(seemp_mask));
		mutex_unlock(&seemp_lock);
		return 0;
	}

	/* Stock reads the inverted bitmap from the start of the argument. */
	if (copy_from_user(mask, arg, DIV_ROUND_UP(count, 8)))
		return -EFAULT;
	mutex_lock(&seemp_lock);
	if (count != seemp_sources)
		ret = -EPERM;
	else
		memcpy(seemp_mask, mask, DIV_ROUND_UP(count, 8));
	mutex_unlock(&seemp_lock);
	return ret;
}

static bool seemp_observer(struct file *file)
{
	return (file->f_mode & FMODE_READ) && capable(CAP_SYSLOG) &&
		file_ns_capable(file, &init_user_ns, CAP_SYSLOG);
}

static long seemp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *ptr = (void __user *)arg;
	int i, ret = 0;

	switch (cmd) {
	case SEEMP_RING_SIZE:
		return put_user(SEEMP_RING_BYTES, (u32 __user *)ptr);
	case SEEMP_BLOCK_SIZE:
		return put_user(sizeof(struct seemp_record), (u32 __user *)ptr);
	case SEEMP_CHECK_FILTER:
		mutex_lock(&seemp_lock);
		for (i = 0; i < seemp_sources; i++) {
			if (seemp_hashes[i] == (u32)arg) {
				ret = !(seemp_mask[i / 8] & BIT(i % 8));
				break;
			}
		}
		mutex_unlock(&seemp_lock);
		return ret;
	case SEEMP_RESERVE:
		return seemp_observer(file) ? seemp_reserve(file, ptr) : -EPERM;
	case SEEMP_RELEASE:
		if (!seemp_observer(file))
			return -EPERM;
		mutex_lock(&seemp_lock);
		if (ring.copying || (ring.owner && ring.owner != file))
			ret = -EBUSY;
		else
			seemp_finish(&ring, file, true);
		mutex_unlock(&seemp_lock);
		return ret;
	case SEEMP_SET_MASK:
	case SEEMP_SET_MAPPING:
		if (!seemp_observer(file) || !(file->f_mode & FMODE_WRITE))
			return -EPERM;
		return seemp_set_filter(cmd, ptr);
	default:
		return -ENOTTY;
	}
}

static int seemp_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!seemp_observer(file) || (vma->vm_flags & (VM_WRITE | VM_EXEC)))
		return -EPERM;
	if (vma->vm_pgoff || vma->vm_end - vma->vm_start > SEEMP_RING_BYTES)
		return -EINVAL;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(vma, VM_DONTDUMP | VM_DONTCOPY | VM_DONTEXPAND);
	return remap_vmalloc_range(vma, ring.records, 0);
}

static const struct file_operations seemp_fops = {
	.owner = THIS_MODULE,
	.open = seemp_open,
	.release = seemp_close,
	.write = seemp_write,
	.unlocked_ioctl = seemp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = seemp_mmap,
};

static struct miscdevice seemp_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "seemplog",
	.fops = &seemp_fops,
	.mode = 0600,
};

static int __init seemp_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	return misc_register(&seemp_device);
}

static void __exit seemp_exit(void)
{
	misc_deregister(&seemp_device);
	vfree(ring.records);
	kfree(seemp_hashes);
}
module_init(seemp_init);
module_exit(seemp_exit);
MODULE_DESCRIPTION("Smartisan Osborn SEEMP user event log");
MODULE_LICENSE("GPL");
