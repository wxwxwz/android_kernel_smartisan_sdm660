// SPDX-License-Identifier: GPL-2.0-only
/*
 * HARDIDLETIMER revision 1, adapted for the ACK alarmtimer and device APIs.
 * Copyright (c) 2014-2015, The Linux Foundation. All rights reserved.
 * Copyright (C) 2004, 2010 Nokia Corporation
 * Original authors Timo Teras and Luciano Coelho.
 */

#include <linux/alarmtimer.h>
#include <linux/device.h>
#include <linux/kdev_t.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netfilter/x_tables.h>
#include <linux/netfilter/xt_HARDIDLETIMER.h>
#include <linux/of.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>

struct hardidletimer_tg {
	struct list_head node;
	struct alarm alarm;
	struct work_struct work;
	struct device_attribute attr;
	char label[MAX_HARDIDLETIMER_LABEL_SIZE];
	refcount_t refs;
	spinlock_t lock;
	ktime_t deadline;
	bool active;
	bool send_nl_msg;
};

static LIST_HEAD(timers);
static DEFINE_MUTEX(timers_lock);
static struct class *timer_class;
static struct device *timer_dev;

static ssize_t hardidle_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct hardidletimer_tg *t = container_of(attr, struct hardidletimer_tg, attr);
	struct timespec64 left;
	unsigned long flags;
	ktime_t deadline;

	spin_lock_irqsave(&t->lock, flags);
	deadline = t->deadline;
	spin_unlock_irqrestore(&t->lock, flags);
	left = ktime_to_timespec64(ktime_sub(deadline, ktime_get_boottime()));
	if (left.tv_sec >= 0)
		return sysfs_emit(buf, "%lld\n", left.tv_sec);
	if (t->send_nl_msg)
		return sysfs_emit(buf, "0 %lld\n", left.tv_sec);
	return sysfs_emit(buf, "0\n");
}

static void hardidle_notify(struct work_struct *work)
{
	struct hardidletimer_tg *t = container_of(work, struct hardidletimer_tg, work);
	char iface[NLMSG_MAX_SIZE], state[NLMSG_MAX_SIZE];
	char *env[] = { iface, state, NULL };

	sysfs_notify(&timer_dev->kobj, NULL, t->label);
	if (!t->send_nl_msg)
		return;

	snprintf(iface, sizeof(iface), "INTERFACE=%s", t->label);
	snprintf(state, sizeof(state), "STATE=%s",
		 READ_ONCE(t->active) ? "active" : "inactive");
	kobject_uevent_env(&timer_dev->kobj, KOBJ_CHANGE, env);
}

static void hardidle_expire(struct alarm *alarm, ktime_t now)
{
	struct hardidletimer_tg *t = container_of(alarm, struct hardidletimer_tg, alarm);
	unsigned long flags;

	spin_lock_irqsave(&t->lock, flags);
	/* A packet may already have advanced the deadline of this callback. */
	if (t->active && !ktime_before(now, t->deadline)) {
		WRITE_ONCE(t->active, false);
		schedule_work(&t->work);
	}
	spin_unlock_irqrestore(&t->lock, flags);
}

static void hardidle_reset(const struct hardidletimer_tg_info *info)
{
	struct hardidletimer_tg *t = info->timer;
	unsigned long flags;

	spin_lock_irqsave(&t->lock, flags);
	t->deadline = ktime_add_safe(ktime_get_boottime(), ktime_set(info->timeout, 0));
	alarm_start(&t->alarm, t->deadline);
	if (!t->active) {
		WRITE_ONCE(t->active, true);
		schedule_work(&t->work);
	}
	spin_unlock_irqrestore(&t->lock, flags);
}

static unsigned int hardidle_target(struct sk_buff *skb, const struct xt_action_param *par)
{
	hardidle_reset(par->targinfo);
	return XT_CONTINUE;
}

static int hardidle_check(const struct xt_tgchk_param *par)
{
	struct hardidletimer_tg_info *info = par->targinfo;
	struct hardidletimer_tg *t;
	int ret;

	/* The device and its label namespace are global. */
	if (!net_eq(par->net, &init_net))
		return -EOPNOTSUPP;
	if (!info->timeout || xt_check_proc_name(info->label, sizeof(info->label)) ||
	    !strcmp(info->label, "power") || !strcmp(info->label, "subsystem") ||
	    !strcmp(info->label, "uevent"))
		return -EINVAL;

	guard(mutex)(&timers_lock);
	list_for_each_entry(t, &timers, node) {
		if (strcmp(t->label, info->label))
			continue;
		refcount_inc(&t->refs);
		info->timer = t;
		hardidle_reset(info);
		return 0;
	}

	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	strscpy(t->label, info->label, sizeof(t->label));
	refcount_set(&t->refs, 1);
	spin_lock_init(&t->lock);
	INIT_WORK(&t->work, hardidle_notify);
	alarm_init(&t->alarm, ALARM_BOOTTIME, hardidle_expire);
	t->send_nl_msg = !!info->send_nl_msg;
	t->active = true;
	sysfs_attr_init(&t->attr.attr);
	t->attr.attr.name = t->label;
	t->attr.attr.mode = 0444;
	t->attr.show = hardidle_show;
	info->timer = t;
	hardidle_reset(info);
	ret = device_create_file(timer_dev, &t->attr);
	if (ret) {
		alarm_cancel(&t->alarm);
		cancel_work_sync(&t->work);
		kfree(t);
		return ret;
	}
	list_add(&t->node, &timers);
	return 0;
}

static void hardidle_destroy(const struct xt_tgdtor_param *par)
{
	const struct hardidletimer_tg_info *info = par->targinfo;
	struct hardidletimer_tg *t = info->timer;

	guard(mutex)(&timers_lock);
	if (!refcount_dec_and_test(&t->refs))
		return;
	list_del(&t->node);
	alarm_cancel(&t->alarm);
	cancel_work_sync(&t->work);
	device_remove_file(timer_dev, &t->attr);
	kfree(t);
}

static struct xt_target hardidle_tg __read_mostly = {
	.name = "HARDIDLETIMER",
	.revision = 1,
	.family = NFPROTO_UNSPEC,
	.target = hardidle_target,
	.targetsize = sizeof(struct hardidletimer_tg_info),
	.usersize = offsetof(struct hardidletimer_tg_info, timer),
	.checkentry = hardidle_check,
	.destroy = hardidle_destroy,
	.me = THIS_MODULE,
};

static int __init hardidle_init(void)
{
	int err;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return IS_MODULE(CONFIG_NETFILTER_XT_TARGET_HARDIDLETIMER) ? -ENODEV : 0;
	timer_class = class_create("xt_hardidletimer");
	if (IS_ERR(timer_class))
		return PTR_ERR(timer_class);
	timer_dev = device_create(timer_class, NULL, MKDEV(0, 0), NULL, "timers");
	if (IS_ERR(timer_dev)) {
		err = PTR_ERR(timer_dev);
		goto out_class;
	}
	err = xt_register_target(&hardidle_tg);
	if (!err)
		return 0;
	device_unregister(timer_dev);
out_class:
	class_destroy(timer_class);
	return err;
}

static void __exit hardidle_exit(void)
{
	xt_unregister_target(&hardidle_tg);
	device_unregister(timer_dev);
	class_destroy(timer_class);
}

module_init(hardidle_init);
module_exit(hardidle_exit);
MODULE_DESCRIPTION("Osborn suspend-aware packet inactivity timer");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("ipt_HARDIDLETIMER");
MODULE_ALIAS("ip6t_HARDIDLETIMER");
