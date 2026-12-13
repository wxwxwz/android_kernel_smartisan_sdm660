/* Copyright (c) 2012-2016, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/module.h>
#include <media/dmxdev.h>
#include <media/mpq_adapter.h>

/* Use the adapter already registered by osborn_mpq_register(). */
static DEFINE_MUTEX(mpq_mutex);
static struct {
	struct mpq_streambuffer *stream_buffer;
	mpq_adapter_stream_if_callback callback;
	void *user_param;
} interfaces[MPQ_ADAPTER_MAX_NUM_OF_INTERFACES];

struct dvb_adapter *mpq_adapter_get(void)
{
	return &osborn_mpq_adapter;
}
EXPORT_SYMBOL(mpq_adapter_get);


int mpq_adapter_register_stream_if(
		enum mpq_adapter_stream_if interface_id,
		struct mpq_streambuffer *stream_buffer)
{
	mpq_adapter_stream_if_callback cb;
	void *param;
	int ret;

	if (!stream_buffer || (unsigned int)interface_id >= MPQ_ADAPTER_MAX_NUM_OF_INTERFACES) {
		ret = -EINVAL;
		goto register_failed;
	}

	if (mutex_lock_interruptible(&mpq_mutex)) {
		ret = -ERESTARTSYS;
		goto register_failed;
	}

	if (interfaces[interface_id].stream_buffer != NULL) {
		/* already registered interface */
		ret = -EINVAL;
		goto register_failed_unlock_mutex;
	}

	interfaces[interface_id].stream_buffer = stream_buffer;
	cb = interfaces[interface_id].callback;
	param = interfaces[interface_id].user_param;
	mutex_unlock(&mpq_mutex);

	/* A callback may query the interface. Never call it under mpq_mutex. */
	if (cb)
		cb(interface_id, param);

	return 0;

register_failed_unlock_mutex:
	mutex_unlock(&mpq_mutex);
register_failed:
	return ret;
}
EXPORT_SYMBOL(mpq_adapter_register_stream_if);


int mpq_adapter_unregister_stream_if(
		enum mpq_adapter_stream_if interface_id)
{
	if ((unsigned int)interface_id >= MPQ_ADAPTER_MAX_NUM_OF_INTERFACES)
		return -EINVAL;

	if (mutex_lock_interruptible(&mpq_mutex))
		return -ERESTARTSYS;

	/* clear the registered interface */
	interfaces[interface_id].stream_buffer = NULL;

	mutex_unlock(&mpq_mutex);

	return 0;
}
EXPORT_SYMBOL(mpq_adapter_unregister_stream_if);


int mpq_adapter_get_stream_if(
		enum mpq_adapter_stream_if interface_id,
		struct mpq_streambuffer **stream_buffer)
{
	if (((unsigned int)interface_id >= MPQ_ADAPTER_MAX_NUM_OF_INTERFACES) ||
		(stream_buffer == NULL))
		return -EINVAL;

	if (mutex_lock_interruptible(&mpq_mutex))
		return -ERESTARTSYS;

	*stream_buffer = interfaces[interface_id].stream_buffer;

	mutex_unlock(&mpq_mutex);

	return 0;
}
EXPORT_SYMBOL(mpq_adapter_get_stream_if);


int mpq_adapter_notify_stream_if(
		enum mpq_adapter_stream_if interface_id,
		mpq_adapter_stream_if_callback callback,
		void *user_param)
{
	if ((unsigned int)interface_id >= MPQ_ADAPTER_MAX_NUM_OF_INTERFACES)
		return -EINVAL;

	if (mutex_lock_interruptible(&mpq_mutex))
		return -ERESTARTSYS;

	interfaces[interface_id].callback = callback;
	interfaces[interface_id].user_param = user_param;

	mutex_unlock(&mpq_mutex);

	return 0;
}
EXPORT_SYMBOL(mpq_adapter_notify_stream_if);
