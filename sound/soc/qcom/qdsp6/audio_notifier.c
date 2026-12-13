// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2016, The Linux Foundation. All rights reserved.

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/qdsp6v2/audio_notifier.h>
#include <linux/qdsp6v2/audio_ssr.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>

/* These are the SDM660 remoteproc SSR names, not the sysmon names. */
static const char * const audio_ssr_domains[AUDIO_SSR_DOMAIN_MAX] = {
	[AUDIO_SSR_DOMAIN_ADSP] = "lpass",
	[AUDIO_SSR_DOMAIN_MODEM] = "mpss",
};

void *audio_ssr_register(int domain_id, struct notifier_block *nb)
{
	if (domain_id < 0 || domain_id >= AUDIO_SSR_DOMAIN_MAX || !nb)
		return ERR_PTR(-EINVAL);
	if (!IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON))
		return ERR_PTR(-ENODEV);
	return qcom_register_ssr_notifier(audio_ssr_domains[domain_id], nb);
}
EXPORT_SYMBOL_GPL(audio_ssr_register);

int audio_ssr_deregister(void *handle, struct notifier_block *nb)
{
	if (IS_ERR_OR_NULL(handle) || !nb)
		return -EINVAL;
	if (!IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON))
		return -ENODEV;
	return qcom_unregister_ssr_notifier(handle, nb);
}
EXPORT_SYMBOL_GPL(audio_ssr_deregister);

struct client_data {
	struct list_head list;
	struct notifier_block bridge;
	struct notifier_block *nb;
	void *handle;
	int domain;
	char name[];
};

static LIST_HEAD(client_list);
static DEFINE_MUTEX(notifier_mutex);

static int audio_notifer_service_cb(struct notifier_block *nb, unsigned long opcode, void *data)
{
	struct client_data *client = container_of(nb, struct client_data, bridge);
	struct audio_notifier_cb_data cb = {
		.service = AUDIO_NOTIFIER_SSR_SERVICE,
		.domain = client->domain,
	};
	unsigned long event;

	switch (opcode) {
	case QCOM_SSR_BEFORE_SHUTDOWN:
		event = AUDIO_NOTIFIER_SERVICE_DOWN;
		break;
	case QCOM_SSR_AFTER_POWERUP:
		event = AUDIO_NOTIFIER_SERVICE_UP;
		break;
	default:
		return NOTIFY_DONE;
	}
	return client->nb->notifier_call(client->nb, event, &cb);
}

/* Osborn has no separate audio protection domain in its APR node.
 * Each registration gets its own bridge, including repeated client names.
 */
int audio_notifier_register(char *client_name, int domain, struct notifier_block *nb)
{
	struct client_data *client;
	size_t len;
	int ret;

	if (!client_name || !nb || !nb->notifier_call ||
	    domain < 0 || domain >= AUDIO_NOTIFIER_MAX_DOMAINS)
		return -EINVAL;

	len = strlen(client_name) + 1;
	client = kzalloc(struct_size(client, name, len), GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	memcpy(client->name, client_name, len);
	client->domain = domain;
	client->nb = nb;
	client->bridge.notifier_call = audio_notifer_service_cb;
	client->bridge.priority = nb->priority;

	guard(mutex)(&notifier_mutex);
	client->handle = audio_ssr_register(domain, &client->bridge);
	if (IS_ERR_OR_NULL(client->handle)) {
		ret = client->handle ? PTR_ERR(client->handle) : -ENODEV;
		kfree(client);
		return ret;
	}
	list_add_tail(&client->list, &client_list);
	return 0;
}
EXPORT_SYMBOL_GPL(audio_notifier_register);

int audio_notifier_deregister(char *client_name)
{
	struct client_data *client, *next;
	LIST_HEAD(retired);
	int ret = 0;

	if (!client_name)
		return -EINVAL;

	scoped_guard(mutex, &notifier_mutex) {
		list_for_each_entry_safe(client, next, &client_list, list)
			if (!strcmp(client->name, client_name))
				list_move_tail(&client->list, &retired);
	}

	/* SRCU unregister waits for callbacks. Never hold the list lock here. */
	list_for_each_entry_safe(client, next, &retired, list) {
		int err = audio_ssr_deregister(client->handle, &client->bridge);

		/* A valid SSR handle always passes through synchronize_srcu(),
		 * including when the chain reports -ENOENT.
		 */
		if (err)
			ret = err;
		list_del(&client->list);
		kfree(client);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(audio_notifier_deregister);

MODULE_DESCRIPTION("Osborn audio subsystem notifications");
MODULE_LICENSE("GPL");
