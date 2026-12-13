// SPDX-License-Identifier: GPL-2.0-only
/* U3ProKernel eCryptfs file notifications for sleeping observers. */
#include <linux/module.h>
#include <linux/srcu.h>
#include "ecryptfs_kernel.h"

static DEFINE_MUTEX(events_mutex);
DEFINE_STATIC_SRCU(events_srcu);
static struct ecryptfs_events events;
static struct ecryptfs_events __rcu *events_ptr;
static int handle;

int ecryptfs_register_to_events(const struct ecryptfs_events *ops)
{
	if (!ops)
		return -EINVAL;
	/* Never silently accept a request to replace software encryption. */
	if (ops->is_hw_crypt_cb || ops->encrypt_cb || ops->decrypt_cb ||
	    ops->is_cipher_supported_cb || ops->get_salt_key_size_cb)
		return -EOPNOTSUPP;
	if (!ops->open_cb)
		return -EINVAL;

	guard(mutex)(&events_mutex);
	if (rcu_access_pointer(events_ptr))
		return -EPERM;
	if (handle == INT_MAX)
		return -EOVERFLOW;
	handle++;
	events = *ops;
	rcu_assign_pointer(events_ptr, &events);
	return handle;
}
EXPORT_SYMBOL_GPL(ecryptfs_register_to_events);

static void clear_events(void)
{
	lockdep_assert_held(&events_mutex);
	RCU_INIT_POINTER(events_ptr, NULL);
	synchronize_srcu(&events_srcu);
	memset(&events, 0, sizeof(events));
}

void ecryptfs_free_events(void)
{
	guard(mutex)(&events_mutex);
	clear_events();
}

int ecryptfs_unregister_from_events(int user_handle)
{
	guard(mutex)(&events_mutex);
	if (!rcu_access_pointer(events_ptr))
		return -EINVAL;
	if (user_handle != handle)
		return ECRYPTFS_INVALID_EVENTS_HANDLE;
	clear_events();
	return 0;
}
EXPORT_SYMBOL_GPL(ecryptfs_unregister_from_events);

int ecryptfs_notify_open(struct inode *inode, struct file *file)
{
	struct ecryptfs_inode_info *info = ecryptfs_inode_to_private(inode);
	const struct ecryptfs_events *ops;
	int idx, ret = 0;

	if (!rcu_access_pointer(events_ptr))
		return 0;
	idx = srcu_read_lock(&events_srcu);
	ops = srcu_dereference(events_ptr, &events_srcu);
	if (ops) {
		if (file)
			ret = vfs_fsync(file, false);
		WRITE_ONCE(info->events_handle, handle);
		ops->open_cb(ecryptfs_inode_to_lower(inode), &info->crypt_stat);
	}
	srcu_read_unlock(&events_srcu, idx);
	return ret;
}

/* Only the observer of this lower-file lifetime may receive its release. */
void ecryptfs_notify_release(struct inode *inode)
{
	struct ecryptfs_inode_info *info = ecryptfs_inode_to_private(inode);
	const struct ecryptfs_events *ops;
	int idx;

	lockdep_assert_held(&info->lower_file_mutex);
	if (info->events_handle == ECRYPTFS_INVALID_EVENTS_HANDLE)
		return;
	idx = srcu_read_lock(&events_srcu);
	ops = srcu_dereference(events_ptr, &events_srcu);
	if (ops && info->events_handle == handle && ops->release_cb)
		ops->release_cb(ecryptfs_inode_to_lower(inode));
	info->events_handle = ECRYPTFS_INVALID_EVENTS_HANDLE;
	srcu_read_unlock(&events_srcu, idx);
}

bool ecryptfs_is_page_in_metadata(const void *data, pgoff_t offset)
{
	const struct ecryptfs_crypt_stat *cs = data;

	return cs && !(cs->flags & ECRYPTFS_METADATA_IN_XATTR) &&
	       offset < cs->metadata_size / PAGE_SIZE;
}
EXPORT_SYMBOL_GPL(ecryptfs_is_page_in_metadata);

bool ecryptfs_is_data_equal(const void *data1, const void *data2)
{
	return data1 == data2;
}
EXPORT_SYMBOL_GPL(ecryptfs_is_data_equal);

size_t ecryptfs_get_key_size(const void *data)
{
	const struct ecryptfs_crypt_stat *cs = data;

	return cs ? cs->key_size : 0;
}
EXPORT_SYMBOL_GPL(ecryptfs_get_key_size);

bool ecryptfs_cipher_match(const void *data, const unsigned char *cipher,
			   size_t cipher_size)
{
	const struct ecryptfs_crypt_stat *cs = data;
	char full[ECRYPTFS_FULL_CIPHER_SIZE];
	size_t len;

	if (!cs || !cipher || !cipher_size || cipher_size > sizeof(full))
		return false;
	ecryptfs_get_full_cipher(cs->cipher, cs->cipher_mode, full);
	len = strlen(full);
	return len == strnlen(cipher, cipher_size) && !memcmp(full, cipher, len);
}
EXPORT_SYMBOL_GPL(ecryptfs_cipher_match);
