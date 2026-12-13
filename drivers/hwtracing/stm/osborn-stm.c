// SPDX-License-Identifier: GPL-2.0-only
/*
 * Smartisan Osborn OST framing. Each entity is an independently linked STM
 * source. A p_osborn policy and an explicit source link are both required.
 */

#include <linux/capability.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/security.h>
#include <linux/stm.h>
#include <linux/trace.h>
#include "../../../kernel/trace/osborn_stm.h"
#include "stm.h"

#define OST_ENTITY_FTRACE_EVENTS 0x01
#define OST_ENTITY_TRACE_PRINTK  0x02
#define OST_ENTITY_TRACE_MARKER  0x04

struct osborn_ost_context {
	__le16 version;
	__le16 magic;
	__le32 cpu;
	__le64 timestamp;
	char comm[16];
};

struct osborn_ost_source {
	struct stm_source_data data;
	struct trace_export export;
	u8 entity;
	bool registered;
};

static DEFINE_MUTEX(osborn_stm_lock);
static DEFINE_PER_CPU(unsigned int, osborn_in_stm);

static int osborn_stm_link(struct stm_source_data *data);
static void osborn_stm_unlink(struct stm_source_data *data);
static void notrace osborn_stm_export(struct trace_export *export, const void *buf,
				      unsigned int len);

#define OSBORN_OST_SOURCE(_name, _entity, _selector) {			\
	.data = { .name = _name, .link = osborn_stm_link,			\
		  .unlink = osborn_stm_unlink },				\
	.entity = _entity,							\
	.export = { .flags = _selector, .write = osborn_stm_export },	\
}

static struct osborn_ost_source sources[] = {
	OSBORN_OST_SOURCE("osborn_events", OST_ENTITY_FTRACE_EVENTS, OSBORN_EXPORT_EVENT),
	OSBORN_OST_SOURCE("osborn_printk", OST_ENTITY_TRACE_PRINTK, OSBORN_EXPORT_PRINTK),
	OSBORN_OST_SOURCE("osborn_marker", OST_ENTITY_TRACE_MARKER, OSBORN_EXPORT_MARKER),
};

/* The 32-bit marked header and the timestamped end flag delimit a record. */
static ssize_t notrace osborn_ost_frame(struct stm_data *data, unsigned int m,
					unsigned int c, u8 entity,
					const struct osborn_ost_context *ctx,
					const char *buf, size_t count)
{
	const u8 header[] = { 0x10, 0x10, entity, 0 };
	const u8 zero = 0;
	ssize_t ret, tail;

	if (!count || count >= BIT(24))
		return -EMSGSIZE;

	ret = data->packet(data, m, c, STP_PACKET_DATA, STP_PACKET_MARKED,
			   sizeof(header), header);
	if (ret != sizeof(header))
		return ret < 0 ? ret : -EIO;

	ret = stm_data_write(data, m, c, false, ctx, sizeof(*ctx));
	if (ret == sizeof(*ctx)) {
		ret = stm_data_write(data, m, c, false, buf, count);
		if (ret >= 0 && ret != count)
			ret = -EIO;
	} else if (ret >= 0) {
		ret = -EIO;
	}
	tail = data->packet(data, m, c, STP_PACKET_FLAG, STP_PACKET_TIMESTAMPED,
			    sizeof(zero), &zero);
	if (ret < 0)
		return ret;
	return tail > 0 ? ret : (tail ?: -EIO);
}

static ssize_t notrace osborn_ost_write(struct stm_data *data, struct stm_output *out,
					unsigned int chan, const char *buf, size_t count,
					struct stm_source_data *source)
{
	struct osborn_ost_context ctx = {
		.version = cpu_to_le16(1),
		.magic = cpu_to_le16(0x5953),
		.cpu = cpu_to_le32(raw_smp_processor_id()),
		.timestamp = cpu_to_le64(sched_clock()),
	};
	unsigned int i;

	static_assert(sizeof(ctx) == 32);
	for (i = 0; i < ARRAY_SIZE(sources); i++)
		if (source == &sources[i].data)
			break;
	if (i == ARRAY_SIZE(sources))
		return -EACCES;

	/* The tracepoint may already hold task_lock(). */
	strscpy(ctx.comm, current->comm, sizeof(ctx.comm));
	return osborn_ost_frame(data, out->master, out->channel + chan,
				sources[i].entity, &ctx, buf, count);
}

static const struct stm_protocol_driver osborn_ost = {
	.owner = THIS_MODULE,
	.name = "p_osborn",
	.write = osborn_ost_write,
};

static void notrace osborn_stm_export(struct trace_export *export, const void *buf,
				      unsigned int len)
{
	struct osborn_ost_source *ost = container_of(export, struct osborn_ost_source, export);
	struct stm_source_device *src = ost->data.src;
	struct stm_device *stm;
	unsigned long flags;

	/* Ftrace calls exports with preemption disabled. Drop recursive events
	 * and avoid waiting behind an ongoing channel reassignment.
	 */
	if (in_nmi() || this_cpu_xchg(osborn_in_stm, 1))
		return;
	if (spin_trylock_irqsave(&src->link_lock, flags)) {
		stm = rcu_dereference_protected(src->link, lockdep_is_held(&src->link_lock));
		if (stm && READ_ONCE(stm->pdrv) == &osborn_ost)
			stm_source_write(&ost->data, raw_smp_processor_id(), buf, len);
		spin_unlock_irqrestore(&src->link_lock, flags);
	}
	this_cpu_write(osborn_in_stm, 0);
}

static int osborn_stm_link(struct stm_source_data *data)
{
	struct osborn_ost_source *ost = container_of(data, struct osborn_ost_source, data);
	struct stm_source_device *src = data->src;
	struct stm_device *stm;
	unsigned long flags;
	int ret;

	if (!capable(CAP_SYS_ADMIN) || security_locked_down(LOCKDOWN_TRACEFS))
		return -EPERM;

	guard(mutex)(&osborn_stm_lock);
	if (ost->registered)
		return -EBUSY;

	spin_lock_irqsave(&src->link_lock, flags);
	stm = rcu_dereference_protected(src->link, lockdep_is_held(&src->link_lock));
	ret = stm && READ_ONCE(stm->pdrv) == &osborn_ost ? 0 : -EPROTONOSUPPORT;
	spin_unlock_irqrestore(&src->link_lock, flags);
	if (ret)
		return ret;

	ret = register_ftrace_export(&ost->export);
	if (!ret)
		ost->registered = true;
	return ret;
}

static void osborn_stm_unlink(struct stm_source_data *data)
{
	struct osborn_ost_source *ost = container_of(data, struct osborn_ost_source, data);

	guard(mutex)(&osborn_stm_lock);
	if (!ost->registered)
		return;
	unregister_ftrace_export(&ost->export);
	synchronize_rcu();
	ost->registered = false;
}

static int __init osborn_stm_init(void)
{
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn") || IS_ENABLED(CONFIG_PREEMPT_RT))
		return -ENODEV;
	ret = stm_register_protocol(&osborn_ost);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(sources); i++) {
		sources[i].data.nr_chans = roundup_pow_of_two(nr_cpu_ids);
		ret = stm_source_register_device(NULL, &sources[i].data);
		if (ret)
			goto undo;
	}
	return 0;
undo:
	while (i)
		stm_source_unregister_device(&sources[--i].data);
	stm_unregister_protocol(&osborn_ost);
	return ret;
}

static void __exit osborn_stm_exit(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sources); i++)
		stm_source_unregister_device(&sources[i].data);
	stm_unregister_protocol(&osborn_ost);
}

module_init(osborn_stm_init);
module_exit(osborn_stm_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Osborn OST trace sources and framing");
