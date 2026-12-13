// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2012-2016, The Linux Foundation. All rights reserved.
 * User exception triggers for Osborn CoreSight sysfs sessions.
 */
#include <linux/coresight.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/workqueue.h>
#include <asm/ptrace.h>
#include <trace/events/exception.h>

static int event_abort_enable;
static bool event_ready;
static DEFINE_MUTEX(event_lock);

/* A tracepoint probe must not acquire coresight_mutex or sleep. */
static void event_abort_workfn(struct work_struct *work)
{
	if (READ_ONCE(event_abort_enable))
		coresight_abort();
}
static DECLARE_WORK(event_abort_work, event_abort_workfn);

static void event_abort_user_fault(void *ignore, struct task_struct *task,
				   unsigned long addr, unsigned int fsr)
{
	if (READ_ONCE(event_abort_enable))
		schedule_work(&event_abort_work);
}

static void event_abort_undef_instr(void *ignore, struct pt_regs *regs, void *pc)
{
	if (user_mode(regs) && READ_ONCE(event_abort_enable))
		schedule_work(&event_abort_work);
}

static void event_abort_unhandled_abort(void *ignore, struct pt_regs *regs,
					unsigned long addr, unsigned int fsr)
{
	if (user_mode(regs) && READ_ONCE(event_abort_enable))
		schedule_work(&event_abort_work);
}

/* Exception tracepoints live in the kernel, without exported symbols. */
static struct event_abort_probe {
	const char *name;
	void *probe;
	struct tracepoint *tp;
} event_probes[] = {
	{ "user_fault", event_abort_user_fault },
	{ "undef_instr", event_abort_undef_instr },
	{ "unhandled_abort", event_abort_unhandled_abort },
};

static void event_find_tracepoint(struct tracepoint *tp, void *unused)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(event_probes); i++)
		if (!strcmp(tp->name, event_probes[i].name))
			event_probes[i].tp = tp;
}

static void event_abort_unregister(unsigned int count)
{
	while (count) {
		struct event_abort_probe *p = &event_probes[--count];

		tracepoint_probe_unregister(p->tp, p->probe, NULL);
	}
	tracepoint_synchronize_unregister();
	cancel_work_sync(&event_abort_work);
}

static int event_abort_register(void)
{
	int ret, i;

	check_trace_callback_type_user_fault(event_abort_user_fault);
	check_trace_callback_type_undef_instr(event_abort_undef_instr);
	check_trace_callback_type_unhandled_abort(event_abort_unhandled_abort);
	for_each_kernel_tracepoint(event_find_tracepoint, NULL);
	for (i = 0; i < ARRAY_SIZE(event_probes); i++) {
		struct event_abort_probe *p = &event_probes[i];

		ret = p->tp ? tracepoint_probe_register(p->tp, p->probe, NULL) : -ENOENT;
		if (ret) {
			event_abort_unregister(i);
			return ret;
		}
	}
	return 0;
}

static int event_abort_set(const char *val, const struct kernel_param *kp)
{
	bool enable;
	int ret = kstrtobool(val, &enable);

	if (ret)
		return ret;

	guard(mutex)(&event_lock);
	if (enable == event_abort_enable)
		return 0;
	/* Built-in command line parameters are parsed before the bus exists. */
	if (!event_ready) {
		event_abort_enable = enable;
		return 0;
	}
	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	if (enable) {
		ret = event_abort_register();
		if (ret)
			return ret;
		WRITE_ONCE(event_abort_enable, 1);
	} else {
		WRITE_ONCE(event_abort_enable, 0);
		event_abort_unregister(ARRAY_SIZE(event_probes));
	}
	return 0;
}

static const struct kernel_param_ops event_abort_ops = {
	.set = event_abort_set,
	.get = param_get_int,
};
module_param_cb(event_abort_enable, &event_abort_ops, &event_abort_enable, 0644);

static int __init event_init(void)
{
	int ret = 0;

	guard(mutex)(&event_lock);
	event_ready = true;
	if (!of_machine_is_compatible("smartisan,osborn")) {
		event_abort_enable = 0;
		return 0;
	}
	if (event_abort_enable) {
		WRITE_ONCE(event_abort_enable, 0);
		ret = event_abort_register();
		if (!ret)
			WRITE_ONCE(event_abort_enable, 1);
	}
	return ret;
}
module_init(event_init);

static void __exit event_exit(void)
{
	guard(mutex)(&event_lock);
	event_ready = false;
	if (event_abort_enable) {
		WRITE_ONCE(event_abort_enable, 0);
		event_abort_unregister(ARRAY_SIZE(event_probes));
	}
}
module_exit(event_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CoreSight Event driver to abort tracing");
