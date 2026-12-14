// SPDX-License-Identifier: GPL-2.0-only
/* Osborn SDCC request latency votes. Included by sdhci-msm.c. */
#ifndef SDHCI_MSM_OSBORN_QOS_H
#define SDHCI_MSM_OSBORN_QOS_H

#include <linux/osborn_qos.h>
#include <linux/workqueue.h>
#if IS_ENABLED(CONFIG_MMC_BLOCK)
#include "../core/queue.h"
#endif

#define MSM_QOS_CQE_SLOTS	32
#define MSM_QOS_RELEASE_MS	10
#define MSM_QOS_GROUPS		2

struct msm_qos_vote {
	struct osborn_qos_request req;
	struct delayed_work release;
	struct msm_io_qos *owner;
	unsigned long deadline;
	unsigned int users;
	bool waiting;
	s32 value;
};

struct msm_qos_slot {
	struct mmc_request *mrq;
	bool irq;
	struct msm_qos_vote *group;
};

struct msm_io_qos {
	spinlock_t lock;
	bool stopping, irq_enabled, groups_enabled, attrs;
	u32 low_rate;
	u32 irq_us[SDHCI_POWER_POLICY_NUM];
	u32 masks[MSM_QOS_GROUPS];
	u32 legacy[MSM_QOS_GROUPS * SDHCI_POWER_POLICY_NUM];
	u32 cmdq[MSM_QOS_GROUPS * SDHCI_POWER_POLICY_NUM];
	struct msm_qos_vote irq, group[MSM_QOS_GROUPS];
	/* A legacy request may be prepared before the previous post_req. */
	struct msm_qos_slot slot[MSM_QOS_CQE_SLOTS + SDHCI_MAX_MRQS];
};

static struct msm_io_qos *msm_qos_get(struct sdhci_host *host)
{
	struct sdhci_pltfm_host *pltfm = sdhci_priv(host);
	struct sdhci_msm_host *msm = sdhci_pltfm_priv(pltfm);

	return msm->io_qos;
}

/* The per-host lock serializes the count, deadline and applied value. */
static void msm_qos_set(struct msm_qos_vote *vote, s32 value)
{
	if (vote->value != value) {
		vote->value = value;
		osborn_qos_update(&vote->req, value);
	}
}

static void msm_qos_drop(struct msm_qos_vote *vote)
{
	vote->waiting = false;
	vote->users = 0;
	msm_qos_set(vote, PM_QOS_DEFAULT_VALUE);
}

static void msm_qos_release(struct work_struct *work)
{
	struct msm_qos_vote *vote = container_of(to_delayed_work(work),
						 struct msm_qos_vote, release);
	struct msm_io_qos *q = vote->owner;
	unsigned long flags;

	spin_lock_irqsave(&q->lock, flags);
	/* A previous callback can run after a new request has come and gone. */
	if (!q->stopping && vote->waiting && !vote->users &&
	    time_after_eq(jiffies, vote->deadline))
		msm_qos_drop(vote);
	spin_unlock_irqrestore(&q->lock, flags);
}

static void msm_qos_delay(struct msm_qos_vote *vote)
{
	unsigned long delay = msecs_to_jiffies(MSM_QOS_RELEASE_MS);

	vote->waiting = true;
	vote->deadline = jiffies + delay;
	mod_delayed_work(system_wq, &vote->release, delay);
}

static void msm_qos_hold(struct msm_qos_vote *vote, s32 latency)
{
	vote->waiting = false;
	vote->users++;
	msm_qos_set(vote, latency);
}

static void msm_qos_put(struct msm_qos_vote *vote, bool queued)
{
	if (WARN_ON_ONCE(!vote->users) || --vote->users)
		return;
	if (queued)
		msm_qos_delay(vote);
	else
		msm_qos_drop(vote);
}

static struct msm_qos_slot *msm_qos_find(struct msm_io_qos *q,
					 struct mmc_request *mrq, bool queued)
{
	struct msm_qos_slot *slot, *free = NULL;
	unsigned int i;

	if (queued) {
		if ((unsigned int)mrq->tag >= MSM_QOS_CQE_SLOTS)
			return NULL;
		return &q->slot[mrq->tag];
	}
	for (i = MSM_QOS_CQE_SLOTS; i < ARRAY_SIZE(q->slot); i++) {
		slot = &q->slot[i];
		if (slot->mrq == mrq)
			return slot;
		if (!slot->mrq)
			free = slot;
	}
	return free;
}

static void msm_qos_request(struct msm_io_qos *q, struct mmc_request *mrq,
			    bool queued, bool start, unsigned int cpu, unsigned int clock)
{
	const u32 *table = queued ? q->cmdq : q->legacy;
	enum sdhci_power_policy policy = clock && clock <= q->low_rate ?
		SDHCI_POWER_SAVE_MODE : SDHCI_PERFORMANCE_MODE;
	unsigned int i;
	struct msm_qos_slot *slot;
	unsigned long flags;

	spin_lock_irqsave(&q->lock, flags);
	if (q->stopping)
		goto out;

	slot = msm_qos_find(q, mrq, queued);
	if (!slot)
		goto out;

	if (!start) {
		/* Includes DMA cleanup after a CQE rejection, before any vote. */
		if (slot->mrq != mrq)
			goto out;
		if (slot->irq)
			msm_qos_put(&q->irq, queued);
		if (slot->group)
			msm_qos_put(slot->group, queued);
		*slot = (struct msm_qos_slot){};
		goto out;
	}
	if (slot->mrq)
		goto out;
	slot->mrq = mrq;
	if (q->irq_enabled) {
		msm_qos_hold(&q->irq, q->irq_us[policy]);
		slot->irq = true;
	}
	if (q->groups_enabled && cpu < 32) {
		for (i = 0; i < MSM_QOS_GROUPS; i++) {
			if (!(q->masks[i] & BIT(cpu)))
				continue;
			slot->group = &q->group[i];
			msm_qos_hold(slot->group, table[SDHCI_POWER_POLICY_NUM * i + policy]);
			break;
		}
	}
out:
	spin_unlock_irqrestore(&q->lock, flags);
}

static void msm_qos_legacy_request(struct sdhci_host *host,
				   struct mmc_request *mrq, bool start)
{
	struct msm_io_qos *q = msm_qos_get(host);
	unsigned int cpu;

	if (!q)
		return;
	cpu = get_cpu();
	msm_qos_request(q, mrq, false, start, cpu, READ_ONCE(host->mmc->ios.clock));
	put_cpu();
}

static void msm_qos_cqe_request(struct mmc_host *mmc, struct mmc_request *mrq,
				bool start)
{
	struct msm_io_qos *q = msm_qos_get(mmc_priv(mmc));
	unsigned int cpu = 32;

	if (!q)
		return;
#if IS_ENABLED(CONFIG_MMC_BLOCK)
	/* CQHCI data requests come from mmc_blk_cqe_start_req. The CPU at
	 * completion need not be the CPU which submitted the block request.
	 */
	if (start) {
		struct mmc_queue_req *mqrq = container_of(mrq, struct mmc_queue_req,
							  brq.mrq);

		cpu = blk_mq_rq_cpu(mmc_queue_req_to_req(mqrq));
	}
#endif
	msm_qos_request(q, mrq, true, start, cpu, READ_ONCE(mmc->ios.clock));
}

static void msm_qos_enable(struct msm_io_qos *q, bool irq, bool enable)
{
	unsigned long flags;
	unsigned int i;
	bool *state = irq ? &q->irq_enabled : &q->groups_enabled;

	spin_lock_irqsave(&q->lock, flags);
	if (*state == enable || q->stopping)
		goto out;
	*state = enable;
	if (enable)
		goto out;

	/* Invalidate only this class of votes. An old post_req must not put
	 * another request's vote after a disable/enable cycle.
	 */
	for (i = 0; i < ARRAY_SIZE(q->slot); i++) {
		if (irq)
			q->slot[i].irq = false;
		else
			q->slot[i].group = NULL;
	}
	if (irq)
		msm_qos_drop(&q->irq);
	else
		for (i = 0; i < MSM_QOS_GROUPS; i++)
			msm_qos_drop(&q->group[i]);
out:
	spin_unlock_irqrestore(&q->lock, flags);
}

static ssize_t pm_qos_irq_status_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct msm_io_qos *q = msm_qos_get(dev_get_drvdata(dev));
	unsigned long flags;
	ssize_t len;

	spin_lock_irqsave(&q->lock, flags);
	len = sysfs_emit(buf, "IRQ PM QoS: enabled=%d, counter=%d, latency=%d\n",
			 q->irq_enabled, q->irq.users, q->irq.value);
	spin_unlock_irqrestore(&q->lock, flags);
	return len;
}
static DEVICE_ATTR_RO(pm_qos_irq_status);

static ssize_t pm_qos_cpu_groups_status_show(struct device *dev,
					     struct device_attribute *attr, char *buf)
{
	struct msm_io_qos *q = msm_qos_get(dev_get_drvdata(dev));
	unsigned long flags;
	int i, len = 0;

	spin_lock_irqsave(&q->lock, flags);
	for (i = 0; i < MSM_QOS_GROUPS; i++)
		len += sysfs_emit_at(buf, len,
			"Group #%d (mask=0x%x) PM QoS: enabled=%d, counter=%d, latency=%d\n",
			i, q->masks[i], q->groups_enabled, q->group[i].users,
			q->group[i].value);
	spin_unlock_irqrestore(&q->lock, flags);
	return len;
}
static DEVICE_ATTR_RO(pm_qos_cpu_groups_status);

static ssize_t pm_qos_irq_enable_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct msm_io_qos *q = msm_qos_get(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%u\n", READ_ONCE(q->irq_enabled));
}

static ssize_t pm_qos_cpu_groups_enable_show(struct device *dev,
					     struct device_attribute *attr, char *buf)
{
	struct msm_io_qos *q = msm_qos_get(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%s\n", READ_ONCE(q->groups_enabled) ? "enabled" : "disabled");
}

static ssize_t msm_qos_store(struct device *dev, const char *buf, size_t count,
			     bool irq)
{
	u32 value;
	int ret = kstrtou32(buf, 0, &value);

	if (ret)
		return ret;
	msm_qos_enable(msm_qos_get(dev_get_drvdata(dev)), irq, !!value);
	return count;
}

static ssize_t pm_qos_irq_enable_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	return msm_qos_store(dev, buf, count, true);
}
static DEVICE_ATTR_RW(pm_qos_irq_enable);

static ssize_t pm_qos_cpu_groups_enable_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t count)
{
	return msm_qos_store(dev, buf, count, false);
}
static DEVICE_ATTR_RW(pm_qos_cpu_groups_enable);

static struct attribute *msm_qos_attrs[] = {
	&dev_attr_pm_qos_irq_status.attr,
	&dev_attr_pm_qos_irq_enable.attr,
	&dev_attr_pm_qos_cpu_groups_status.attr,
	&dev_attr_pm_qos_cpu_groups_enable.attr,
	NULL,
};

static const struct attribute_group msm_qos_group = {
	.attrs = msm_qos_attrs,
};

static bool msm_qos_read(struct device_node *node, const char *name,
			 u32 *values, unsigned int nr)
{
	unsigned int i;

	if (of_property_count_u32_elems(node, name) != nr ||
	    of_property_read_u32_array(node, name, values, nr))
		return false;
	for (i = 0; i < nr; i++)
		if (values[i] > S32_MAX)
			return false;
	return true;
}

static void msm_qos_init(struct sdhci_host *host)
{
	struct sdhci_pltfm_host *pltfm = sdhci_priv(host);
	struct sdhci_msm_host *msm = sdhci_pltfm_priv(pltfm);
	struct device *dev = &msm->pdev->dev;
	struct device_node *node = dev->of_node;
	struct msm_io_qos *q;
	const char *type;
	u32 rates[2];
	cpumask_t cpus;
	unsigned long flags;
	unsigned int cpu, i;

	if (!of_machine_is_compatible("smartisan,osborn") ||
	    !of_property_present(node, "qcom,pm-qos-irq-type"))
		return;

	q = devm_kzalloc(dev, sizeof(*q), GFP_KERNEL);
	if (!q || of_property_read_string(node, "qcom,pm-qos-irq-type", &type) ||
	    strcmp(type, "affine_irq") ||
	    !msm_qos_read(node, "qcom,devfreq,freq-table", rates, 2) ||
	    !rates[0] || rates[0] >= rates[1] ||
	    !msm_qos_read(node, "qcom,pm-qos-irq-latency", q->irq_us, SDHCI_POWER_POLICY_NUM) ||
	    !msm_qos_read(node, "qcom,pm-qos-cpu-groups", q->masks, MSM_QOS_GROUPS) ||
	    !msm_qos_read(node, "qcom,pm-qos-legacy-latency-us", q->legacy, ARRAY_SIZE(q->legacy)) ||
	    (of_property_read_bool(node, "supports-cqe") &&
	     !msm_qos_read(node, "qcom,pm-qos-cmdq-latency-us", q->cmdq, ARRAY_SIZE(q->cmdq))) ||
	    !q->masks[0] || !q->masks[1] || (q->masks[0] & q->masks[1])) {
		dev_warn(dev, "SDCC latency votes unavailable\n");
		return;
	}
	for (cpu = 0; cpu < 32; cpu++)
		if (((q->masks[0] | q->masks[1]) & BIT(cpu)) &&
		    (cpu >= nr_cpu_ids || !cpu_possible(cpu)))
			return;

	spin_lock_init(&q->lock);
	q->low_rate = rates[0];
	q->irq.owner = q;
	q->irq.value = q->irq_us[SDHCI_PERFORMANCE_MODE];
	INIT_DELAYED_WORK(&q->irq.release, msm_qos_release);
	osborn_qos_add_irq(&q->irq.req, host->irq, q->irq.value);

	for (i = 0; i < MSM_QOS_GROUPS; i++) {
		struct msm_qos_vote *vote = &q->group[i];

		vote->owner = q;
		vote->value = q->legacy[SDHCI_POWER_POLICY_NUM * i + SDHCI_PERFORMANCE_MODE];
		INIT_DELAYED_WORK(&vote->release, msm_qos_release);
		cpumask_clear(&cpus);
		for (cpu = 0; cpu < 32; cpu++)
			if (q->masks[i] & BIT(cpu))
				cpumask_set_cpu(cpu, &cpus);
		osborn_qos_add_mask(&vote->req, &cpus, vote->value);
	}

	/* Start at the factory performance values. Bound initial votes even
	 * for a group which never submits a request.
	 */
	spin_lock_irqsave(&q->lock, flags);
	msm_qos_delay(&q->irq);
	for (i = 0; i < MSM_QOS_GROUPS; i++)
		msm_qos_delay(&q->group[i]);
	q->irq_enabled = true;
	q->groups_enabled = true;
	spin_unlock_irqrestore(&q->lock, flags);

	msm->io_qos = q;
	q->attrs = !sysfs_create_group(&dev->kobj, &msm_qos_group);
	if (!q->attrs)
		dev_warn(dev, "could not expose SDCC latency controls\n");
}

static void msm_qos_exit(struct sdhci_host *host)
{
	struct msm_io_qos *q = msm_qos_get(host);
	unsigned long flags;
	unsigned int i;

	if (!q)
		return;
	if (q->attrs)
		sysfs_remove_group(&mmc_dev(host->mmc)->kobj, &msm_qos_group);

	spin_lock_irqsave(&q->lock, flags);
	q->stopping = true;
	spin_unlock_irqrestore(&q->lock, flags);
	cancel_delayed_work_sync(&q->irq.release);
	osborn_qos_remove(&q->irq.req);
	for (i = 0; i < MSM_QOS_GROUPS; i++) {
		cancel_delayed_work_sync(&q->group[i].release);
		osborn_qos_remove(&q->group[i].req);
	}
}

static const struct sdhci_qos_ops msm_qos_ops = {
	.init = msm_qos_init,
	.exit = msm_qos_exit,
	.request = msm_qos_legacy_request,
};
#endif
