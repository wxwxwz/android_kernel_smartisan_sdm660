// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015-2017 The Linux Foundation. All rights reserved. */
/* Qualcomm PMIC voting, adapted from the Osborn charger driver. */
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/pmic-voter.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#define NUM_MAX_CLIENTS		16
#define DEBUG_FORCE_CLIENT	"DEBUG_FORCE_CLIENT"

static DEFINE_MUTEX(votable_list_lock);
static LIST_HEAD(votable_list);
static struct dentry *debug_root;

struct client_vote {
	char *name;
	bool enabled;
	int value;
};

struct votable {
	char *name;
	struct list_head list;
	struct client_vote votes[NUM_MAX_CLIENTS];
	int num_clients;
	int type;
	int effective_client_id;
	int effective_result;
	struct mutex vote_lock;
	void *data;
	int (*callback)(struct votable *votable, void *data,
			int effective_result, const char *effective_client);
	bool voted_on;
	bool dying;
	struct dentry *root;
	u32 force_val;
	bool force_active;
};

void lock_votable(struct votable *votable)
{
	mutex_lock(&votable->vote_lock);
}
EXPORT_SYMBOL_GPL(lock_votable);

void unlock_votable(struct votable *votable)
{
	mutex_unlock(&votable->vote_lock);
}
EXPORT_SYMBOL_GPL(unlock_votable);

static int get_client_id(struct votable *votable, const char *client_str, bool create)
{
	int i;
	char *name;

	lockdep_assert_held(&votable->vote_lock);
	if (!client_str || !*client_str)
		return -EINVAL;
	for (i = 0; i < votable->num_clients; i++)
		if (!strcmp(votable->votes[i].name, client_str))
			return i;

	if (!create || i == NUM_MAX_CLIENTS)
		return -EINVAL;
	name = kstrdup(client_str, GFP_KERNEL);
	if (!name)
		return -ENOMEM;
	votable->votes[i].name = name;
	votable->num_clients++;
	return i;
}

bool is_client_vote_enabled_locked(struct votable *votable, const char *client_str)
{
	int id = get_client_id(votable, client_str, false);

	return id >= 0 && votable->votes[id].enabled;
}
EXPORT_SYMBOL_GPL(is_client_vote_enabled_locked);

bool is_client_vote_enabled(struct votable *votable, const char *client_str)
{
	guard(mutex)(&votable->vote_lock);
	return is_client_vote_enabled_locked(votable, client_str);
}
EXPORT_SYMBOL_GPL(is_client_vote_enabled);

int get_client_vote_locked(struct votable *votable, const char *client_str)
{
	int id = get_client_id(votable, client_str, false);

	if (id < 0)
		return votable->type == VOTE_SET_ANY && client_str && *client_str ? 0 : -EINVAL;
	if (votable->type != VOTE_SET_ANY && !votable->votes[id].enabled)
		return -EINVAL;
	return votable->votes[id].value;
}
EXPORT_SYMBOL_GPL(get_client_vote_locked);

int get_client_vote(struct votable *votable, const char *client_str)
{
	guard(mutex)(&votable->vote_lock);
	return get_client_vote_locked(votable, client_str);
}
EXPORT_SYMBOL_GPL(get_client_vote);

int get_effective_result_locked(struct votable *votable)
{
	lockdep_assert_held(&votable->vote_lock);
	if (votable->force_active)
		return READ_ONCE(votable->force_val);
	return votable->effective_result;
}
EXPORT_SYMBOL_GPL(get_effective_result_locked);

int get_effective_result(struct votable *votable)
{
	guard(mutex)(&votable->vote_lock);
	return get_effective_result_locked(votable);
}
EXPORT_SYMBOL_GPL(get_effective_result);

const char *get_effective_client_locked(struct votable *votable)
{
	int id = votable->effective_client_id;

	lockdep_assert_held(&votable->vote_lock);
	if (votable->force_active)
		return DEBUG_FORCE_CLIENT;
	return id < 0 ? NULL : votable->votes[id].name;
}
EXPORT_SYMBOL_GPL(get_effective_client_locked);

const char *get_effective_client(struct votable *votable)
{
	guard(mutex)(&votable->vote_lock);
	return get_effective_client_locked(votable);
}
EXPORT_SYMBOL_GPL(get_effective_client);

static int rerun_election_locked(struct votable *votable)
{
	lockdep_assert_held(&votable->vote_lock);
	if (!votable->callback)
		return 0;
	return votable->callback(votable, votable->data,
				 get_effective_result_locked(votable),
				 get_effective_client_locked(votable));
}

int rerun_election(struct votable *votable)
{
	guard(mutex)(&votable->vote_lock);
	return rerun_election_locked(votable);
}
EXPORT_SYMBOL_GPL(rerun_election);

int vote(struct votable *votable, const char *client_str, bool enabled, int val)
{
	bool any = votable->type == VOTE_SET_ANY;
	int i, id, effective_id = -EINVAL, result = -EINVAL;
	struct client_vote *client;
	bool changed;

	guard(mutex)(&votable->vote_lock);
	id = get_client_id(votable, client_str, true);
	if (id < 0)
		return id;
	if (any)
		val = enabled;
	client = &votable->votes[id];
	if (votable->voted_on && client->enabled == enabled && client->value == val)
		return 0;
	client->enabled = enabled;
	client->value = val;

	if (any) {
		result = 0;
		effective_id = id;
	}
	for (i = 0; i < votable->num_clients; i++) {
		client = &votable->votes[i];
		if (!client->enabled)
			continue;
		if (any) {
			result = 1;
			break;
		}
		/* The first enabled client also wins an INT_MIN/MAX tie. */
		if (effective_id < 0 ||
		    (votable->type == VOTE_MIN && client->value < result) ||
		    (votable->type == VOTE_MAX && client->value > result)) {
			effective_id = i;
			result = client->value;
		}
	}
	changed = !votable->voted_on || result != votable->effective_result;
	votable->voted_on = true;
	votable->effective_client_id = effective_id;
	votable->effective_result = result;
	if (changed && !votable->force_active)
		return rerun_election_locked(votable);
	return 0;
}
EXPORT_SYMBOL_GPL(vote);

static struct votable *find_votable_locked(const char *name)
{
	struct votable *votable;

	lockdep_assert_held(&votable_list_lock);
	list_for_each_entry(votable, &votable_list, list)
		if (!strcmp(votable->name, name))
			return votable;
	return NULL;
}

struct votable *find_votable(const char *name)
{
	struct votable *votable;

	if (!name)
		return NULL;
	guard(mutex)(&votable_list_lock);
	votable = find_votable_locked(name);
	return votable && !votable->dying ? votable : NULL;
}
EXPORT_SYMBOL_GPL(find_votable);

static int force_active_get(void *data, u64 *val)
{
	struct votable *votable = data;

	guard(mutex)(&votable->vote_lock);
	*val = votable->force_active;
	return 0;
}

static int force_active_set(void *data, u64 val)
{
	struct votable *votable = data;

	guard(mutex)(&votable->vote_lock);
	votable->force_active = !!val;
	return rerun_election_locked(votable);
}
DEFINE_DEBUGFS_ATTRIBUTE(votable_force_ops, force_active_get, force_active_set, "%llu\n");

static int votable_status_show(struct seq_file *m, void *data)
{
	static const char * const types[] = { "Min", "Max", "Set_any" };
	struct votable *votable = m->private;
	int i;

	guard(mutex)(&votable->vote_lock);
	seq_printf(m, "Votable %s:\nclients:\n", votable->name);
	for (i = 0; i < votable->num_clients; i++) {
		struct client_vote *c = &votable->votes[i];

		seq_printf(m, "%-15s:\t\ten=%d\t\tv=%d\n", c->name, c->enabled, c->value);
	}
	seq_printf(m, "type: %s\nEffective:\n%-15s:\t\tv=%d\n", types[votable->type],
		   get_effective_client_locked(votable) ?: "none",
		   get_effective_result_locked(votable));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(votable_status);

struct votable *create_votable(const char *name, int votable_type,
			       int (*callback)(struct votable *votable, void *data,
					       int effective_result,
					       const char *effective_client),
			       void *data)
{
	struct votable *votable;

	if (!name || !*name || votable_type < 0 || votable_type >= NUM_VOTABLE_TYPES)
		return ERR_PTR(-EINVAL);
	guard(mutex)(&votable_list_lock);
	if (find_votable_locked(name))
		return ERR_PTR(-EEXIST);
	votable = kzalloc(sizeof(*votable), GFP_KERNEL);
	if (!votable)
		return ERR_PTR(-ENOMEM);
	votable->name = kstrdup(name, GFP_KERNEL);
	if (!votable->name) {
		kfree(votable);
		return ERR_PTR(-ENOMEM);
	}
	votable->type = votable_type;
	votable->data = data;
	votable->callback = callback;
	votable->effective_client_id = -EINVAL;
	votable->effective_result = votable_type == VOTE_SET_ANY ? 0 : -EINVAL;
	mutex_init(&votable->vote_lock);

	/* A disabled debugfs must never prevent a charge limiter from probing. */
	if (!debug_root)
		debug_root = debugfs_create_dir("pmic-votable", NULL);
	if (!IS_ERR_OR_NULL(debug_root))
		votable->root = debugfs_create_dir(name, debug_root);
	if (!IS_ERR_OR_NULL(votable->root)) {
		debugfs_create_file("status", 0444, votable->root, votable,
				    &votable_status_fops);
		debugfs_create_u32("force_val", 0644, votable->root, &votable->force_val);
		debugfs_create_file_unsafe("force_active", 0444, votable->root, votable,
					   &votable_force_ops);
	}
	list_add(&votable->list, &votable_list);
	return votable;
}
EXPORT_SYMBOL_GPL(create_votable);

void destroy_votable(struct votable *votable)
{
	int i;

	if (IS_ERR_OR_NULL(votable))
		return;
	scoped_guard(mutex, &votable_list_lock)
		votable->dying = true;

	/* Drain debugfs users outside the registry lock before freeing data. */
	debugfs_remove_recursive(votable->root);
	scoped_guard(mutex, &votable_list_lock) {
		list_del(&votable->list);
		if (list_empty(&votable_list)) {
			debugfs_remove_recursive(debug_root);
			debug_root = NULL;
		}
	}
	for (i = 0; i < votable->num_clients; i++)
		kfree(votable->votes[i].name);
	kfree(votable->name);
	kfree(votable);
}
EXPORT_SYMBOL_GPL(destroy_votable);

MODULE_DESCRIPTION("Qualcomm PMIC voting for Osborn");
MODULE_LICENSE("GPL");
