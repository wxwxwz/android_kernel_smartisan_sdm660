// SPDX-License-Identifier: GPL-2.0-only
/*
 * U3ProKernel drivers/scsi/ufs/ufs-qcom.c group latency votes.
 * Copyright (c) 2013-2017, The Linux Foundation. All rights reserved.
 */
#include <linux/blk-mq.h>
#include <linux/debugfs.h>
#include <linux/of.h>
#include <linux/osborn_qos.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "ufshcd-priv.h"

#define OSBORN_UFS_HOLD_US	10000
#define OSBORN_UFS_MAX_GROUPS	32

struct ufs_osborn_group {
	struct ufs_osborn_qos *owner;
	struct osborn_qos_request req;
	cpumask_t mask;
	struct delayed_work unvote;
	unsigned long deadline;
	unsigned int active;
	s32 latency_us;
	bool voted;
};

struct ufs_osborn_qos {
	spinlock_t lock;
	bool enabled;
	unsigned int count;
	unsigned int fallback;
	unsigned int nr_tags;
	struct ufs_osborn_group **tags;
	struct ufs_osborn_group groups[];
};

static void ufs_osborn_unvote(struct ufs_osborn_group *g)
{
	if (g->voted) {
		osborn_qos_update(&g->req, PM_QOS_DEFAULT_VALUE);
		g->voted = false;
	}
}

static void ufs_osborn_timeout(struct work_struct *work)
{
	struct ufs_osborn_group *g = container_of(to_delayed_work(work),
						  struct ufs_osborn_group, unvote);
	struct ufs_osborn_qos *q = g->owner;
	unsigned long flags;

	spin_lock_irqsave(&q->lock, flags);
	/* A new request may have both started and finished while this
	 * callback waited for the lock. Its own timeout must win.
	 */
	if (q->enabled && !g->active && time_after_eq(jiffies, g->deadline))
		ufs_osborn_unvote(g);
	spin_unlock_irqrestore(&q->lock, flags);
}

static struct ufs_osborn_group *ufs_osborn_cpu_group(struct ufs_osborn_qos *q,
						      unsigned int cpu)
{
	unsigned int i;

	if (cpu < nr_cpu_ids)
		for (i = 0; i < q->count; i++)
			if (cpumask_test_cpu(cpu, &q->groups[i].mask))
				return &q->groups[i];

	/* Despite its DT name the factory driver uses this as a group index. */
	return &q->groups[q->fallback];
}

void ufs_osborn_qos_start(struct ufs_hba *hba, unsigned int tag, struct request *rq)
{
	struct ufs_osborn_qos *q = to_hba_priv(hba)->osborn_qos;
	struct ufs_osborn_group *g;
	unsigned long flags;

	if (!q || tag >= q->nr_tags)
		return;

	g = ufs_osborn_cpu_group(q, blk_mq_rq_cpu(rq));
	spin_lock_irqsave(&q->lock, flags);
	if (q->enabled && !q->tags[tag]) {
		q->tags[tag] = g;
		if (!g->active++) {
			osborn_qos_update(&g->req, g->latency_us);
			g->voted = true;
		}
	}
	spin_unlock_irqrestore(&q->lock, flags);
}

void ufs_osborn_qos_end(struct ufs_hba *hba, unsigned int tag)
{
	struct ufs_osborn_qos *q = to_hba_priv(hba)->osborn_qos;
	struct ufs_osborn_group *g;
	unsigned long flags, delay = usecs_to_jiffies(OSBORN_UFS_HOLD_US);

	if (!q || tag >= q->nr_tags)
		return;

	spin_lock_irqsave(&q->lock, flags);
	/* The completion CPU can differ from the request's original CPU. */
	g = q->tags[tag];
	if (g) {
		q->tags[tag] = NULL;
		if (!--g->active) {
			g->deadline = jiffies + delay;
			mod_delayed_work(system_wq, &g->unvote, delay);
		}
	}
	spin_unlock_irqrestore(&q->lock, flags);
}

void ufs_osborn_qos_suspend(struct ufs_hba *hba)
{
	struct ufs_osborn_qos *q = to_hba_priv(hba)->osborn_qos;
	unsigned long flags;
	unsigned int i;

	if (!q)
		return;

	spin_lock_irqsave(&q->lock, flags);
	if (q->enabled)
		for (i = 0; i < q->count; i++)
			if (!q->groups[i].active)
				ufs_osborn_unvote(&q->groups[i]);
	spin_unlock_irqrestore(&q->lock, flags);
}

/* Called under pm_qos_mutex, before changing the sysfs enable state. */
void ufs_osborn_qos_enable(struct ufs_hba *hba, bool enable)
{
	struct ufs_osborn_qos *q = to_hba_priv(hba)->osborn_qos;
	unsigned long flags;
	unsigned int i;

	if (enable) {
		for (i = 0; i < q->count; i++)
			osborn_qos_add_mask(&q->groups[i].req, &q->groups[i].mask,
					    PM_QOS_DEFAULT_VALUE);
	}

	spin_lock_irqsave(&q->lock, flags);
	q->enabled = enable;
	if (!enable) {
		/* Forget old tags before draining work. Their late completions
		 * must not decrement counters after a sysfs re-enable.
		 */
		memset(q->tags, 0, q->nr_tags * sizeof(*q->tags));
		for (i = 0; i < q->count; i++) {
			q->groups[i].active = 0;
			q->groups[i].voted = false;
		}
	}
	spin_unlock_irqrestore(&q->lock, flags);

	if (!enable) {
		for (i = 0; i < q->count; i++) {
			cancel_delayed_work_sync(&q->groups[i].unvote);
			osborn_qos_remove(&q->groups[i].req);
		}
	}
}

static ssize_t pm_qos_latency_us_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	struct ufs_osborn_qos *q = to_hba_priv(dev_get_drvdata(dev))->osborn_qos;
	unsigned long flags;
	unsigned int i;
	int offset = 0;

	spin_lock_irqsave(&q->lock, flags);
	for (i = 0; i < q->count; i++)
		offset += sysfs_emit_at(buf, offset, "cpu group #%u(mask=0x%lx): %d\n", i,
					cpumask_bits(&q->groups[i].mask)[0], q->groups[i].latency_us);
	spin_unlock_irqrestore(&q->lock, flags);
	return offset;
}

static ssize_t pm_qos_latency_us_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct ufs_osborn_qos *q = to_hba_priv(dev_get_drvdata(dev))->osborn_qos;
	s32 values[OSBORN_UFS_MAX_GROUPS];
	char *copy, *cursor, *token;
	unsigned long flags;
	unsigned int i, n = 0;

	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	cursor = copy;
	while ((token = strsep(&cursor, ","))) {
		if (n == q->count || kstrtos32(token, 0, &values[n]) || values[n] < 0) {
			kfree(copy);
			return -EINVAL;
		}
		n++;
	}
	kfree(copy);

	spin_lock_irqsave(&q->lock, flags);
	for (i = 0; i < n; i++) {
		q->groups[i].latency_us = values[i];
		if (q->groups[i].voted)
			osborn_qos_update(&q->groups[i].req, values[i]);
	}
	spin_unlock_irqrestore(&q->lock, flags);
	return count;
}
static DEVICE_ATTR_RW(pm_qos_latency_us);

#ifdef CONFIG_DEBUG_FS
static int ufs_osborn_pm_qos_show(struct seq_file *file, void *unused)
{
	struct ufs_osborn_qos *q = file->private;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&q->lock, flags);
	seq_printf(file, "enabled: %d\n", q->enabled);
	for (i = 0; i < q->count; i++) {
		struct ufs_osborn_group *g = &q->groups[i];

		seq_printf(file, "CPU Group #%u(mask=0x%lx): active_reqs=%u, state=%d, latency=%d\n",
			   i, cpumask_bits(&g->mask)[0], g->active, g->voted, g->latency_us);
	}
	spin_unlock_irqrestore(&q->lock, flags);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ufs_osborn_pm_qos);
#endif

/* Prepare before publishing the host attributes or scanning SCSI devices.
 * Other platforms and incomplete DTs retain the core's CPU latency request.
 */
void ufs_osborn_qos_prepare(struct ufs_hba *hba)
{
	struct device *dev = hba->dev;
	struct device_node *np = dev->of_node;
	struct ufs_osborn_qos *q;
	unsigned int fallback = 0;
	int i, n;

	if (!of_machine_is_compatible("smartisan,osborn") ||
	    !of_device_is_compatible(np, "qcom,sdm660-ufshc") || hba->mcq_enabled)
		return;
	n = of_property_count_u32_elems(np, "qcom,pm-qos-cpu-groups");
	if (n <= 0 || n > OSBORN_UFS_MAX_GROUPS || n > num_possible_cpus() ||
	    of_property_count_u32_elems(np, "qcom,pm-qos-cpu-group-latency-us") != n)
		return;

	q = devm_kzalloc(dev, struct_size(q, groups, n), GFP_KERNEL);
	if (!q)
		return;
	q->tags = devm_kcalloc(dev, hba->nutrs, sizeof(*q->tags), GFP_KERNEL);
	if (!q->tags)
		return;
	q->nr_tags = hba->nutrs;
	q->count = n;
	spin_lock_init(&q->lock);
	for (i = 0; i < n; i++) {
		struct ufs_osborn_group *g = &q->groups[i];
		u32 mask, latency;

		if (of_property_read_u32_index(np, "qcom,pm-qos-cpu-groups", i, &mask) ||
		    of_property_read_u32_index(np, "qcom,pm-qos-cpu-group-latency-us",
					       i, &latency) || !mask || latency > S32_MAX ||
		    fls(mask) > nr_cpu_ids)
			return;
		cpumask_bits(&g->mask)[0] = mask;
		if (!cpumask_subset(&g->mask, cpu_possible_mask))
			return;
		g->owner = q;
		g->latency_us = latency;
		INIT_DELAYED_WORK(&g->unvote, ufs_osborn_timeout);
	}
	of_property_read_u32(np, "qcom,pm-qos-default-cpu", &fallback);
	q->fallback = fallback < n ? fallback : 0;
	to_hba_priv(hba)->osborn_qos = q;
	ufshcd_pm_qos_init(hba);
	if (device_create_file(dev, &dev_attr_pm_qos_latency_us))
		dev_warn(dev, "Failed to expose UFS group latency controls\n");
#ifdef CONFIG_DEBUG_FS
	if (hba->debugfs_root)
		debugfs_create_file("pm_qos", 0400, hba->debugfs_root, q,
				    &ufs_osborn_pm_qos_fops);
#endif
}

void ufs_osborn_qos_remove_sysfs(struct ufs_hba *hba)
{
	if (ufs_osborn_qos_present(hba))
		device_remove_file(hba->dev, &dev_attr_pm_qos_latency_us);
}
