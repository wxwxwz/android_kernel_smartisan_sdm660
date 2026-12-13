/*
 *  drivers/input/misc/keychord.c
 *
 * Copyright (C) 2008 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
*/

#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/sizes.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/spinlock.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/keychord.h>
#include <linux/sched.h>

#define KEYCHORD_NAME		"keychord"
#define BUFFER_SIZE			16

MODULE_AUTHOR("Mike Lockwood <lockwood@android.com>");
MODULE_DESCRIPTION("Key chord input driver");
MODULE_LICENSE("GPL");

#define NEXT_KEYCHORD(kc) ((struct input_keychord *) \
		((char *)kc + sizeof(struct input_keychord) + \
		kc->count * sizeof(kc->keycodes[0])))

struct keychord_device {
	struct input_handler	input_handler;
	int			registered;

	/* list of keychords to monitor */
	struct input_keychord	*keychords;
	int			keychord_count;

	/* bitmask of keys contained in our keychords */
	unsigned long keybit[BITS_TO_LONGS(KEY_CNT)];
	/* current state of the keys */
	unsigned long keystate[BITS_TO_LONGS(KEY_CNT)];
	/* number of keys that are currently pressed */
	int key_down;

	/* second input_device_id is needed for null termination */
	struct input_device_id  device_ids[2];

	spinlock_t		lock;
	wait_queue_head_t	waitq;
	struct mutex		config_lock;
	unsigned char		head;
	unsigned char		tail;
	__u16			buff[BUFFER_SIZE];
};

static int check_keychord(struct keychord_device *kdev,
		struct input_keychord *keychord)
{
	int i;

	if (keychord->count != kdev->key_down)
		return 0;

	for (i = 0; i < keychord->count; i++) {
		if (!test_bit(keychord->keycodes[i], kdev->keystate))
			return 0;
	}

	/* we have a match */
	return 1;
}

static void keychord_event(struct input_handle *handle, unsigned int type,
			   unsigned int code, int value)
{
	struct keychord_device *kdev = handle->private;
	struct input_keychord *keychord;
	unsigned long flags;
	int i, got_chord = 0;

	if (type != EV_KEY || code >= KEY_CNT || value == 2)
		return;

	spin_lock_irqsave(&kdev->lock, flags);
	/* do nothing if key state did not change */
	if (!test_bit(code, kdev->keystate) == !value)
		goto done;
	__change_bit(code, kdev->keystate);
	if (value)
		kdev->key_down++;
	else
		kdev->key_down--;

	/* don't notify on key up */
	if (!value)
		goto done;
	/* ignore this event if it is not one of the keys we are monitoring */
	if (!test_bit(code, kdev->keybit))
		goto done;

	keychord = kdev->keychords;
	if (!keychord)
		goto done;

	/* check to see if the keyboard state matches any keychords */
	for (i = 0; i < kdev->keychord_count; i++) {
		if (check_keychord(kdev, keychord)) {
			kdev->buff[kdev->head] = keychord->id;
			kdev->head = (kdev->head + 1) % BUFFER_SIZE;
			if (kdev->head == kdev->tail)
				kdev->tail = (kdev->tail + 1) % BUFFER_SIZE;
			got_chord = 1;
			break;
		}
		/* skip to next keychord */
		keychord = NEXT_KEYCHORD(keychord);
	}

done:
	spin_unlock_irqrestore(&kdev->lock, flags);

	if (got_chord)
		wake_up_interruptible(&kdev->waitq);
}

static int keychord_connect(struct input_handler *handler,
					  struct input_dev *dev,
					  const struct input_device_id *id)
{
	int i, ret;
	struct input_handle *handle;
	struct keychord_device *kdev =
		container_of(handler, struct keychord_device, input_handler);

	/*
	 * ignore this input device if it does not contain any keycodes
	 * that we are monitoring
	 */
	for (i = 0; i < KEY_CNT; i++) {
		if (test_bit(i, kdev->keybit) && test_bit(i, dev->keybit))
			break;
	}
	if (i == KEY_CNT)
		return -ENODEV;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = KEYCHORD_NAME;
	handle->private = kdev;

	ret = input_register_handle(handle);
	if (ret)
		goto err_input_register_handle;

	ret = input_open_device(handle);
	if (ret)
		goto err_input_open_device;

	pr_info("keychord: using input dev %s for fevent\n", dev->name);

	return 0;

err_input_open_device:
	input_unregister_handle(handle);
err_input_register_handle:
	kfree(handle);
	return ret;
}

static void keychord_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static bool keychord_pending(struct keychord_device *d)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&d->lock, flags);
	pending = d->head != d->tail;
	spin_unlock_irqrestore(&d->lock, flags);
	return pending;
}

static ssize_t keychord_read(struct file *file, char __user *buffer,
			     size_t count, loff_t *ppos)
{
	struct keychord_device *d = file->private_data;
	unsigned long flags;
	u16 id;
	int ret;

	if (count < sizeof(id))
		return -EINVAL;
	for (;;) {
		spin_lock_irqsave(&d->lock, flags);
		if (d->head != d->tail) {
			id = d->buff[d->tail];
			d->tail = (d->tail + 1) % BUFFER_SIZE;
			spin_unlock_irqrestore(&d->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&d->lock, flags);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(d->waitq, keychord_pending(d));
		if (ret)
			return ret;
	}
	if (copy_to_user(buffer, &id, sizeof(id)))
		return -EFAULT;
	return sizeof(id);
}

static int keychord_parse(struct input_keychord *kc, size_t left,
			  unsigned long *keys)
{
	int n = 0, i;
	size_t size;

	while (left) {
		DECLARE_BITMAP(seen, KEY_CNT) = {};

		if (left < sizeof(*kc) || kc->version != KEYCHORD_VERSION ||
		    !kc->count || kc->count > KEY_CNT)
			return -EINVAL;
		size = struct_size(kc, keycodes, kc->count);
		if (size > left)
			return -EINVAL;
		for (i = 0; i < kc->count; i++) {
			if (kc->keycodes[i] >= KEY_CNT ||
			    __test_and_set_bit(kc->keycodes[i], seen))
				return -EINVAL;
			__set_bit(kc->keycodes[i], keys);
		}
		left -= size;
		kc = NEXT_KEYCHORD(kc);
		n++;
	}
	return n;
}

static ssize_t keychord_write(struct file *file, const char __user *buffer,
			      size_t count, loff_t *ppos)
{
	struct keychord_device *d = file->private_data;
	struct input_keychord *list;
	DECLARE_BITMAP(keys, KEY_CNT) = {};
	unsigned long flags;
	int n, ret;

	/* Bound the linear scan in the IRQ event callback. */
	if (!count || count > SZ_16K)
		return -EINVAL;
	list = memdup_user(buffer, count);
	if (IS_ERR(list))
		return PTR_ERR(list);
	n = keychord_parse(list, count, keys);
	if (n < 0) {
		kfree(list);
		return n;
	}

	mutex_lock(&d->config_lock);
	if (d->registered)
		input_unregister_handler(&d->input_handler);
	kfree(d->keychords);
	d->keychords = list;
	d->keychord_count = n;
	bitmap_copy(d->keybit, keys, KEY_CNT);
	bitmap_zero(d->keystate, KEY_CNT);
	d->key_down = 0;
	spin_lock_irqsave(&d->lock, flags);
	d->head = d->tail = 0;
	spin_unlock_irqrestore(&d->lock, flags);
	ret = input_register_handler(&d->input_handler);
	d->registered = !ret;
	mutex_unlock(&d->config_lock);
	if (ret)
		return ret;
	return count;
}

static __poll_t keychord_poll(struct file *file, poll_table *wait)
{
	struct keychord_device *kdev = file->private_data;

	poll_wait(file, &kdev->waitq, wait);

	if (keychord_pending(kdev))
		return POLLIN | POLLRDNORM;

	return 0;
}

static int keychord_open(struct inode *inode, struct file *file)
{
	struct keychord_device *kdev;

	kdev = kzalloc(sizeof(struct keychord_device), GFP_KERNEL);
	if (!kdev)
		return -ENOMEM;

	mutex_init(&kdev->config_lock);
	spin_lock_init(&kdev->lock);
	init_waitqueue_head(&kdev->waitq);

	kdev->input_handler.event = keychord_event;
	kdev->input_handler.connect = keychord_connect;
	kdev->input_handler.disconnect = keychord_disconnect;
	kdev->input_handler.name = KEYCHORD_NAME;
	kdev->input_handler.id_table = kdev->device_ids;

	kdev->device_ids[0].flags = INPUT_DEVICE_ID_MATCH_EVBIT;
	__set_bit(EV_KEY, kdev->device_ids[0].evbit);

	file->private_data = kdev;

	return 0;
}

static int keychord_release(struct inode *inode, struct file *file)
{
	struct keychord_device *kdev = file->private_data;

	if (kdev->registered)
		input_unregister_handler(&kdev->input_handler);
	kfree(kdev->keychords);
	kfree(kdev);

	return 0;
}

static const struct file_operations keychord_fops = {
	.owner		= THIS_MODULE,
	.open		= keychord_open,
	.release	= keychord_release,
	.read		= keychord_read,
	.write		= keychord_write,
	.poll		= keychord_poll,
};

static struct miscdevice keychord_misc = {
	.fops		= &keychord_fops,
	.name		= KEYCHORD_NAME,
	.minor		= MISC_DYNAMIC_MINOR,
};

static int __init keychord_init(void)
{
	return misc_register(&keychord_misc);
}

static void __exit keychord_exit(void)
{
	misc_deregister(&keychord_misc);
}

module_init(keychord_init);
module_exit(keychord_exit);
