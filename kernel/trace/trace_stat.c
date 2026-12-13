// SPDX-License-Identifier: GPL-2.0
/*
 * Infrastructure for statistic tracing (histogram output).
 *
 * Copyright (C) 2008-2009 Frederic Weisbecker <fweisbec@gmail.com>
 *
 * Based on the code from trace_branch.c which is
 * Copyright (C) 2008 Steven Rostedt <srostedt@redhat.com>
 *
 */

#include <linux/security.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/rbtree.h>
#include <linux/tracefs.h>
#include "trace_stat.h"
#include "trace.h"


/*
 * List of stat red-black nodes from a tracer
 * We use a such tree to sort quickly the stat
 * entries from the tracer.
 */
struct stat_node {
	struct rb_node		node;
	void			*stat;
};

/* A stat session is the stats output in one file */
struct stat_session {
	struct list_head	session_list;
	struct tracer_stat	*ts;
	struct rb_root		stat_root;
	struct mutex		stat_mutex;
	struct dentry		*file;
};

/* All of the sessions currently in use. Each stat file embed one session */
static LIST_HEAD(all_stat_sessions);
static DEFINE_MUTEX(all_stat_sessions_mutex);

/* The root directory for all stat files */
static struct dentry		*stat_dir;

static void __reset_stat_session(struct stat_session *session)
{
	struct stat_node *snode, *n;

	rbtree_postorder_for_each_entry_safe(snode, n, &session->stat_root, node) {
		if (session->ts->stat_release)
			session->ts->stat_release(snode->stat);
		kfree(snode);
	}

	session->stat_root = RB_ROOT;
}

static void reset_stat_session(struct stat_session *session)
{
	mutex_lock(&session->stat_mutex);
	__reset_stat_session(session);
	mutex_unlock(&session->stat_mutex);
}

static void destroy_session(struct stat_session *session)
{
	tracefs_remove(session->file);
	__reset_stat_session(session);
	mutex_destroy(&session->stat_mutex);
	kfree(session);
}

static int insert_stat(struct rb_root *root, void *stat, cmp_func_t cmp)
{
	struct rb_node **new = &(root->rb_node), *parent = NULL;
	struct stat_node *data;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->stat = stat;

	/*
	 * Figure out where to put new node
	 * This is a descendent sorting
	 */
	while (*new) {
		struct stat_node *this;
		int result;

		this = container_of(*new, struct stat_node, node);
		result = cmp(data->stat, this->stat);

		parent = *new;
		if (result >= 0)
			new = &((*new)->rb_left);
		else
			new = &((*new)->rb_right);
	}

	rb_link_node(&data->node, parent, new);
	rb_insert_color(&data->node, root);
	return 0;
}

/*
 * For tracers that don't provide a stat_cmp callback.
 * This one will force an insertion as right-most node
 * in the rbtree.
 */
static int dummy_cmp(const void *p1, const void *p2)
{
	return -1;
}

/*
 * Initialize the stat rbtree at each trace_stat file opening.
 * All of these copies and sorting are required on all opening
 * since the stats could have changed between two file sessions.
 */
static int stat_seq_init(struct stat_session *session)
{
	struct tracer_stat *ts = session->ts;
	struct rb_root *root = &session->stat_root;
	void *stat;
	int ret = 0;
	int i;

	guard(mutex)(&session->stat_mutex);
	__reset_stat_session(session);

	if (!ts->stat_cmp)
		ts->stat_cmp = dummy_cmp;

	stat = ts->stat_start(ts);
	if (!stat)
		return 0;

	ret = insert_stat(root, stat, ts->stat_cmp);
	if (ret)
		return ret;

	/*
	 * Iterate over the tracer stat entries and store them in an rbtree.
	 */
	for (i = 1; ; i++) {
		stat = ts->stat_next(stat, i);

		/* End of insertion */
		if (!stat)
			break;

		ret = insert_stat(root, stat, ts->stat_cmp);
		if (ret)
			goto exit_free_rbtree;
	}

	return ret;

exit_free_rbtree:
	__reset_stat_session(session);
	return ret;
}


static void *stat_seq_start(struct seq_file *s, loff_t *pos)
{
	struct stat_session *session = s->private;
	struct rb_node *node;
	int n = *pos;
	int i;

	/* Prevent from tracer switch or rbtree modification */
	mutex_lock(&session->stat_mutex);

	/* If we are in the beginning of the file, print the headers */
	if (session->ts->stat_headers) {
		if (n == 0)
			return SEQ_START_TOKEN;
		n--;
	}

	node = rb_first(&session->stat_root);
	for (i = 0; node && i < n; i++)
		node = rb_next(node);

	return node;
}

static void *stat_seq_next(struct seq_file *s, void *p, loff_t *pos)
{
	struct stat_session *session = s->private;
	struct rb_node *node = p;

	(*pos)++;

	if (p == SEQ_START_TOKEN)
		return rb_first(&session->stat_root);

	return rb_next(node);
}

static void stat_seq_stop(struct seq_file *s, void *p)
{
	struct stat_session *session = s->private;
	mutex_unlock(&session->stat_mutex);
}

static int stat_seq_show(struct seq_file *s, void *v)
{
	struct stat_session *session = s->private;
	struct stat_node *l = container_of(v, struct stat_node, node);

	if (v == SEQ_START_TOKEN)
		return session->ts->stat_headers(s);

	return session->ts->stat_show(s, l->stat);
}

static const struct seq_operations trace_stat_seq_ops = {
	.start		= stat_seq_start,
	.next		= stat_seq_next,
	.stop		= stat_seq_stop,
	.show		= stat_seq_show
};

/* The session stat is refilled and resorted at each stat file opening */
static int tracing_stat_open(struct inode *inode, struct file *file)
{
	int ret;
	struct seq_file *m;
	struct stat_session *session = inode->i_private;

	ret = security_locked_down(LOCKDOWN_TRACEFS);
	if (ret)
		return ret;

	ret = stat_seq_init(session);
	if (ret)
		return ret;

	ret = seq_open(file, &trace_stat_seq_ops);
	if (ret) {
		reset_stat_session(session);
		return ret;
	}

	m = file->private_data;
	m->private = session;
	return ret;
}

/*
 * Avoid consuming memory with our now useless rbtree.
 */
static int tracing_stat_release(struct inode *i, struct file *f)
{
	struct stat_session *session = i->i_private;

	reset_stat_session(session);

	return seq_release(i, f);
}

static const struct file_operations tracing_stat_fops = {
	.open		= tracing_stat_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= tracing_stat_release
};

static int tracing_stat_init(void)
{
	int ret;

	ret = tracing_init_dentry();
	if (ret)
		return -ENODEV;

	stat_dir = tracefs_create_dir("trace_stat", NULL);
	if (!stat_dir) {
		pr_warn("Could not create tracefs 'trace_stat' entry\n");
		return -ENOMEM;
	}
	return 0;
}

static int init_stat_file(struct stat_session *session)
{
	int ret;

	if (!stat_dir && (ret = tracing_stat_init()))
		return ret;

	session->file = tracefs_create_file(session->ts->name, TRACE_MODE_WRITE,
					    stat_dir, session,
					    &tracing_stat_fops);
	if (!session->file)
		return -ENOMEM;
	return 0;
}

int register_stat_tracer(struct tracer_stat *trace)
{
	struct stat_session *session, *node;
	int ret;

	if (!trace)
		return -EINVAL;

	if (!trace->stat_start || !trace->stat_next || !trace->stat_show)
		return -EINVAL;

	guard(mutex)(&all_stat_sessions_mutex);

	/* Already registered? */
	list_for_each_entry(node, &all_stat_sessions, session_list) {
		if (node->ts == trace)
			return -EINVAL;
	}

	/* Init the session */
	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	session->ts = trace;
	INIT_LIST_HEAD(&session->session_list);
	mutex_init(&session->stat_mutex);

	ret = init_stat_file(session);
	if (ret) {
		destroy_session(session);
		return ret;
	}

	/* Register */
	list_add_tail(&session->session_list, &all_stat_sessions);

	return 0;
}

void unregister_stat_tracer(struct tracer_stat *trace)
{
	struct stat_session *node, *tmp;

	mutex_lock(&all_stat_sessions_mutex);
	list_for_each_entry_safe(node, tmp, &all_stat_sessions, session_list) {
		if (node->ts == trace) {
			list_del(&node->session_list);
			destroy_session(node);
			break;
		}
	}
	mutex_unlock(&all_stat_sessions_mutex);
}

#ifdef CONFIG_ARM_OSBORN_CPUFREQ
#include <linux/cpufreq.h>
#include <linux/of.h>

/*
 * The stock profiler brackets qcom-cpufreq. OSM uses target_index instead,
 * so observe the matching PRECHANGE/POSTCHANGE pair for the policy CPU.
 * An opened report owns its snapshot, including across disable and reopen.
 */
struct osborn_switch_key {
	unsigned int cpu;
	unsigned int from;
	unsigned int to;
};

struct osborn_switch_row {
	struct rb_node node;
	struct osborn_switch_key key;
	u64 total_ns;
	u64 count;
	u64 min_us;
	u64 max_us;
};

struct osborn_switch_pending {
	unsigned int from;
	unsigned int to;
	u64 start;
	bool valid;
};

static DEFINE_PER_CPU(struct osborn_switch_pending, osborn_pending);
static DEFINE_RAW_SPINLOCK(osborn_switch_lock);
static DEFINE_MUTEX(osborn_switch_control);
static struct rb_root osborn_switch_tree = RB_ROOT;
static struct dentry *osborn_switch_file;

static bool osborn_switch_less(struct osborn_switch_key a, struct osborn_switch_key b)
{
	if (a.cpu != b.cpu)
		return a.cpu < b.cpu;
	if (a.from != b.from)
		return a.from < b.from;
	return a.to < b.to;
}

static struct osborn_switch_row *osborn_switch_find(struct osborn_switch_key key)
{
	struct rb_node **link = &osborn_switch_tree.rb_node, *parent = NULL;
	struct osborn_switch_row *row;

	while (*link) {
		parent = *link;
		row = rb_entry(parent, struct osborn_switch_row, node);
		if (osborn_switch_less(key, row->key))
			link = &parent->rb_left;
		else if (osborn_switch_less(row->key, key))
			link = &parent->rb_right;
		else
			return row;
	}

	row = kzalloc(sizeof(*row), GFP_ATOMIC);
	if (!row)
		return NULL;
	row->key = key;
	row->min_us = U64_MAX;
	rb_link_node(&row->node, parent, link);
	rb_insert_color(&row->node, &osborn_switch_tree);
	return row;
}

static void osborn_switch_record(struct osborn_switch_row *row, u64 ns)
{
	u64 us = div_u64(ns, NSEC_PER_USEC);

	row->count++;
	row->total_ns += ns;
	row->min_us = min(row->min_us, us);
	row->max_us = max(row->max_us, us);
}

static int osborn_switch_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct cpufreq_freqs *f = data;
	unsigned int cpu = f->policy->cpu;
	struct osborn_switch_pending *p = &per_cpu(osborn_pending, cpu);
	struct osborn_switch_row *row;
	u64 now = ktime_get_ns();

	guard(raw_spinlock_irqsave)(&osborn_switch_lock);
	if (action == CPUFREQ_PRECHANGE) {
		p->from = f->old;
		p->to = f->new;
		p->start = now;
		p->valid = true;
	} else if (action == CPUFREQ_POSTCHANGE && p->valid) {
		p->valid = false;
		if (p->from != f->old || p->to != f->new || now < p->start)
			return NOTIFY_DONE;
		row = osborn_switch_find((struct osborn_switch_key){ cpu, p->from, p->to });
		if (row)
			osborn_switch_record(row, now - p->start);
	}
	return NOTIFY_OK;
}

static struct notifier_block osborn_switch_nb = {
	.notifier_call = osborn_switch_notify,
};

static void osborn_switch_free(struct rb_root *tree)
{
	struct osborn_switch_row *row, *tmp;

	rbtree_postorder_for_each_entry_safe(row, tmp, tree, node)
		kfree(row);
}

static int osborn_switch_show(struct seq_file *m, void *unused)
{
	struct rb_root *tree = m->private;
	struct rb_node *node;

	seq_puts(m, "CPU START_KHZ  END_KHZ COUNT AVG_US MIN_US MAX_US\n");
	seq_puts(m, "  |         |        |     |      |      |      |\n");
	for (node = rb_first(tree); node; node = rb_next(node)) {
		struct osborn_switch_row *row = rb_entry(node, struct osborn_switch_row, node);
		u64 avg = div64_u64(row->total_ns, row->count);

		seq_printf(m, "%3u %9u %8u %5llu %6llu %6llu %6llu\n",
			   row->key.cpu, row->key.from, row->key.to, row->count,
			   div_u64(avg, NSEC_PER_USEC), row->min_us, row->max_us);
	}
	return 0;
}

static int osborn_switch_open(struct inode *inode, struct file *file)
{
	struct rb_root *tree;
	int ret;

	ret = security_locked_down(LOCKDOWN_TRACEFS);
	if (ret)
		return ret;
	tree = kzalloc(sizeof(*tree), GFP_KERNEL);
	if (!tree)
		return -ENOMEM;
	ret = single_open(file, osborn_switch_show, tree);
	if (ret) {
		kfree(tree);
		return ret;
	}
	guard(raw_spinlock_irqsave)(&osborn_switch_lock);
	*tree = osborn_switch_tree;
	osborn_switch_tree = RB_ROOT;
	return 0;
}

static int osborn_switch_close(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;

	osborn_switch_free(seq->private);
	kfree(seq->private);
	return single_release(inode, file);
}

static const struct file_operations osborn_switch_fops = {
	.open = osborn_switch_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = osborn_switch_close,
};

static void osborn_switch_stop(void)
{
	struct rb_root tree;
	unsigned int cpu;

	cpufreq_unregister_notifier(&osborn_switch_nb, CPUFREQ_TRANSITION_NOTIFIER);
	scoped_guard(raw_spinlock_irqsave, &osborn_switch_lock) {
		tree = osborn_switch_tree;
		osborn_switch_tree = RB_ROOT;
		for_each_possible_cpu(cpu)
			per_cpu(osborn_pending, cpu).valid = false;
	}
	osborn_switch_free(&tree);
}

static int osborn_switch_set(void *data, u64 val)
{
	int ret;

	if (val > 1)
		return -EINVAL;
	guard(mutex)(&osborn_switch_control);
	if (!!osborn_switch_file == val)
		return 0;
	if (!val) {
		tracefs_remove(osborn_switch_file);
		osborn_switch_file = NULL;
		osborn_switch_stop();
		return 0;
	}

	ret = cpufreq_register_notifier(&osborn_switch_nb, CPUFREQ_TRANSITION_NOTIFIER);
	if (ret)
		return ret;
	osborn_switch_file = tracefs_create_file("cpu_freq_switch", TRACE_MODE_READ,
						 stat_dir, NULL, &osborn_switch_fops);
	if (!osborn_switch_file) {
		osborn_switch_stop();
		return -ENOMEM;
	}
	return 0;
}

static int osborn_switch_get(void *data, u64 *val)
{
	guard(mutex)(&osborn_switch_control);
	*val = !!osborn_switch_file;
	return 0;
}

static int osborn_control_open(struct inode *inode, struct file *file)
{
	int ret = security_locked_down(LOCKDOWN_TRACEFS);

	if (ret)
		return ret;
	return simple_attr_open(inode, file, osborn_switch_get, osborn_switch_set, "%llu\n");
}

static const struct file_operations osborn_switch_control_fops = {
	.open = osborn_control_open,
	.read = simple_attr_read,
	.write = simple_attr_write,
	.release = simple_attr_release,
};

static int __init osborn_switch_init(void)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	guard(mutex)(&all_stat_sessions_mutex);
	if (!stat_dir && tracing_stat_init())
		return -ENODEV;
	if (!tracefs_create_file("cpu_freq_switch_profile_enabled", 0644, NULL,
				 NULL, &osborn_switch_control_fops))
		return -ENOMEM;
	return 0;
}
late_initcall(osborn_switch_init);
#endif
