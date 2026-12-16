// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015, Sony Mobile Communications AB.
 * Copyright (c) 2012-2013, The Linux Foundation. All rights reserved.
 */

#include <linux/debugfs.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/mailbox_client.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>

/*
 * The Shared Memory Point to Point (SMP2P) protocol facilitates communication
 * of a single 32-bit value between two processors.  Each value has a single
 * writer (the local side) and a single reader (the remote side). Values are
 * uniquely identified in the system by the directed edge (local processor ID
 * to remote processor ID) and a string identifier.
 *
 * Each processor is responsible for creating the outgoing SMEM items and each
 * item is writable by the local processor and readable by the remote
 * processor.  By using two separate SMEM items that are single-reader and
 * single-writer, SMP2P does not require any remote locking mechanisms.
 *
 * The driver uses the Linux GPIO and interrupt framework to expose a virtual
 * GPIO for each outbound entry and a virtual interrupt controller for each
 * inbound entry.
 */

#define SMP2P_MAX_ENTRY 16
#define SMP2P_MAX_ENTRY_NAME 16

#define SMP2P_FEATURE_SSR_ACK 0x1
#define SMP2P_FLAGS_RESTART_DONE_BIT 0
#define SMP2P_FLAGS_RESTART_ACK_BIT 1

#define SMP2P_MAGIC 0x504d5324
#define SMP2P_ALL_FEATURES	SMP2P_FEATURE_SSR_ACK

/**
 * struct smp2p_smem_item - in memory communication structure
 * @magic:		magic number
 * @version:		version - must be 1
 * @features:		features flag - currently unused
 * @local_pid:		processor id of sending end
 * @remote_pid:		processor id of receiving end
 * @total_entries:	number of entries - always SMP2P_MAX_ENTRY
 * @valid_entries:	number of allocated entries
 * @flags:
 * @entries:		individual communication entries
 * @entries.name:	name of the entry
 * @entries.value:	content of the entry
 */
struct smp2p_smem_item {
	u32 magic;
	u8 version;
	unsigned features:24;
	u16 local_pid;
	u16 remote_pid;
	u16 total_entries;
	u16 valid_entries;
	u32 flags;

	struct {
		u8 name[SMP2P_MAX_ENTRY_NAME];
		u32 value;
	} entries[SMP2P_MAX_ENTRY];
} __packed;

/**
 * struct smp2p_entry - driver context matching one entry
 * @node:	list entry to keep track of allocated entries
 * @smp2p:	reference to the device driver context
 * @name:	name of the entry, to match against smp2p_smem_item
 * @value:	pointer to smp2p_smem_item entry value
 * @last_value:	last handled value
 * @domain:	irq_domain for inbound entries
 * @irq_enabled:bitmap to track enabled irq bits
 * @irq_rising:	bitmap to mark irq bits for rising detection
 * @irq_falling:bitmap to mark irq bits for falling detection
 * @state:	smem state handle
 * @lock:	spinlock to protect read-modify-write of the value
 * @notify_pending: outstanding doorbell for a published outbound value
 */
struct smp2p_entry {
	struct list_head node;
	struct qcom_smp2p *smp2p;

	const char *name;
	u32 *value;
	u32 last_value;

	struct irq_domain *domain;
	DECLARE_BITMAP(irq_enabled, 32);
	DECLARE_BITMAP(irq_rising, 32);
	DECLARE_BITMAP(irq_falling, 32);

	struct qcom_smem_state *state;

	spinlock_t lock;
	unsigned long notify_pending;
};

#define SMP2P_INBOUND	0
#define SMP2P_OUTBOUND	1

/**
 * struct qcom_smp2p - device driver context
 * @dev:	device driver handle
 * @in:		pointer to the inbound smem item
 * @out:	pointer to the outbound smem item
 * @smem_items:	ids of the two smem items
 * @in_capacity: maximum entries backed by the inbound SMEM allocation
 * @sleep_pm: Osborn AP sleep notification
 * @sleepstate: dedicated ADSP outbound state bit
 * @osborn: apply board-specific wakeup and diagnostics
 * @debug_node: registered diagnostic edge
 * @wake_irq: inbound edge interrupt
 * @received: observed interrupts
 * @sent: outgoing notifications
 * @valid_entries: already scanned inbound entries
 * @initial_notify_pending: initial publication still needs a local doorbell
 * @ssr_ack_enabled: SMP2P_FEATURE_SSR_ACK feature is supported and was enabled
 * @ssr_ack: current cached state of the local ack bit
 * @ssr_ack_pending: published ACK whose doorbell still needs notification
 * @negotiation_done: whether negotiating finished
 * @local_pid:	processor id of the inbound edge
 * @remote_pid:	processor id of the outbound edge
 * @ipc_regmap:	regmap for the outbound ipc
 * @ipc_offset:	offset within the regmap
 * @ipc_bit:	bit in regmap@offset to kick to signal remote processor
 * @mbox_client: mailbox client handle
 * @mbox_chan:	apcs ipc mailbox channel handle
 * @inbound:	list of inbound entries
 * @outbound:	list of outbound entries
 */
struct qcom_smp2p {
	struct device *dev;

	struct smp2p_smem_item *in;
	struct smp2p_smem_item *out;

	unsigned smem_items[SMP2P_OUTBOUND + 1];

	unsigned valid_entries;
	unsigned int in_capacity;

	struct notifier_block sleep_pm;
	struct smp2p_entry sleepstate;
	bool osborn;
	struct list_head debug_node;
	unsigned int wake_irq;
	atomic_t received;
	atomic_t sent;

	unsigned long initial_notify_pending;
	bool ssr_ack_enabled;
	bool ssr_ack;
	bool ssr_ack_pending;
	bool negotiation_done;

	unsigned local_pid;
	unsigned remote_pid;

	struct regmap *ipc_regmap;
	int ipc_offset;
	int ipc_bit;

	struct mbox_client mbox_client;
	struct mbox_chan *mbox_chan;

	struct list_head inbound;
	struct list_head outbound;
};

#define CREATE_TRACE_POINTS
#include "trace-smp2p.h"

/* Keep per-edge diagnostics alive only while the device is bound. */
static LIST_HEAD(osborn_smp2p_edges);
static DEFINE_MUTEX(osborn_smp2p_lock);
static struct dentry *osborn_smp2p_dir;

static const char *osborn_smp2p_name(struct qcom_smp2p *edge)
{
	switch (edge->remote_pid) {
	case 1:
		return "modem";
	case 2:
		return "lpass";
	case 5:
		return "cdsp";
	default:
		return dev_name(edge->dev);
	}
}

static u32 osborn_smp2p_mask(struct qcom_smp2p *edge)
{
	struct of_phandle_args args;
	unsigned int bit = edge->ipc_bit;

	if (edge->mbox_chan) {
		if (of_parse_phandle_with_args(edge->dev->of_node, "mboxes",
					       "#mbox-cells", 0, &args))
			return 0;
		of_node_put(args.np);
		if (args.args_count != 1)
			return 0;
		bit = args.args[0];
	}
	return bit < 32 ? BIT(bit) : 0;
}

static int osborn_smp2p_stats_show(struct seq_file *s, void *unused)
{
	struct qcom_smp2p *edge;

	seq_puts(s, "| Processor | Incoming Id | Incoming # | Outgoing # | Base Ptr |   Mask   |\n");
	mutex_lock(&osborn_smp2p_lock);
	list_for_each_entry(edge, &osborn_smp2p_edges, debug_node)
		seq_printf(s, "| %5s (%u) | %11u | %10u | %10u | %8s | %08x |\n",
			   osborn_smp2p_name(edge), edge->remote_pid, edge->wake_irq,
			   atomic_read(&edge->received), atomic_read(&edge->sent),
			   edge->mbox_chan ? "mailbox" : "regmap", osborn_smp2p_mask(edge));
	mutex_unlock(&osborn_smp2p_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_smp2p_stats);

static void osborn_smp2p_cell(char *buf, size_t len, struct smp2p_smem_item *item,
			      unsigned int valid, const char *state, int row)
{
	u32 flags;

	if (!item || row >= (int)valid) {
		scnprintf(buf, len, "None");
		return;
	}
	switch (row) {
	case -3:
		scnprintf(buf, len, "%-14s LPID %u RPID %u", state, item->local_pid,
			  item->remote_pid);
		break;
	case -2:
		scnprintf(buf, len, "Version: %08x Features: %08x", item->version,
			  item->features);
		break;
	case -1:
		flags = item->flags;
		scnprintf(buf, len, "Entries #/Max: %u/%u Flags: %c%c", valid,
			  item->total_entries, flags & BIT(SMP2P_FLAGS_RESTART_ACK_BIT) ? 'A' : 'a',
			  flags & BIT(SMP2P_FLAGS_RESTART_DONE_BIT) ? 'D' : 'd');
		break;
	default:
		scnprintf(buf, len, "%-16.16s 0x%08x", item->entries[row].name,
			  item->entries[row].value);
	}
}

static void osborn_smp2p_dump(struct seq_file *s, struct smp2p_smem_item *out,
			      unsigned int out_capacity, struct smp2p_smem_item *in,
			      unsigned int in_capacity, bool opened)
{
	unsigned int nout = out ? min_t(unsigned int, out->valid_entries, out_capacity) : 0;
	unsigned int nin = in ? min_t(unsigned int, in->valid_entries, in_capacity) : 0;
	const char *state = opened ? "State: Opened" : "State: Opening";
	char left[64], right[64];
	int row;

	nout = min_t(unsigned int, nout, SMP2P_MAX_ENTRY);
	nin = min_t(unsigned int, nin, SMP2P_MAX_ENTRY);
	for (row = -3; row <= (int)(nout > nin ? nout : nin); row++) {
		if (!row) {
			seq_printf(s, " %s %s\n", "--------------------------------------",
				   "--------------------------------------");
			seq_printf(s, "| %-37s| %-37s|\n", "Entry Name       Value",
				   "Entry Name       Value");
			seq_printf(s, " %s %s\n", "--------------------------------------",
				   "--------------------------------------");
		}
		osborn_smp2p_cell(left, sizeof(left), out, nout, state, row);
		osborn_smp2p_cell(right, sizeof(right), in, nin, "", row);
		seq_printf(s, "| %-37s| %-37s|\n", left, right);
	}
	seq_printf(s, " %s %s\n", "--------------------------------------",
		   "--------------------------------------");
}

static int osborn_smp2p_items_show(struct seq_file *s, void *unused)
{
	struct qcom_smp2p *edge;
	struct smp2p_smem_item *in;
	static const char rule[] = "======================================";

	mutex_lock(&osborn_smp2p_lock);
	list_for_each_entry(edge, &osborn_smp2p_edges, debug_node) {
		const char *name = osborn_smp2p_name(edge);
		char left[64], right[64];

		scnprintf(left, sizeof(left), "Apps(%u)->%s(%u)", edge->local_pid,
			  name, edge->remote_pid);
		scnprintf(right, sizeof(right), "%s(%u)->Apps(%u)", name,
			  edge->remote_pid, edge->local_pid);
		seq_printf(s, " %s %s\n", rule, rule);
		seq_printf(s, "| %-37s| %-37s|\n", left, right);
		seq_printf(s, " %s %s\n", rule, rule);
		in = smp_load_acquire(&edge->in);
		osborn_smp2p_dump(s, edge->out, SMP2P_MAX_ENTRY, in,
				   in ? edge->in_capacity : 0, READ_ONCE(edge->negotiation_done));
		seq_putc(s, '\n');
	}
	mutex_unlock(&osborn_smp2p_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_smp2p_items);

static void osborn_smp2p_add(struct qcom_smp2p *edge)
{
	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		return;

	mutex_lock(&osborn_smp2p_lock);
	if (!osborn_smp2p_dir) {
		osborn_smp2p_dir = debugfs_create_dir("smp2p", NULL);
		if (!IS_ERR_OR_NULL(osborn_smp2p_dir)) {
			debugfs_create_file("int_stats", 0400, osborn_smp2p_dir, NULL,
					    &osborn_smp2p_stats_fops);
			debugfs_create_file("items", 0400, osborn_smp2p_dir, NULL,
					    &osborn_smp2p_items_fops);
		}
	}
	list_add_tail(&edge->debug_node, &osborn_smp2p_edges);
	mutex_unlock(&osborn_smp2p_lock);
}

/* Success means the local transport accepted the doorbell, not a peer ACK. */
static int qcom_smp2p_kick(struct qcom_smp2p *smp2p)
{
	int ret;

	/* Make sure any updated data is written before the kick. */
	wmb();

	if (smp2p->mbox_chan) {
		ret = mbox_send_message(smp2p->mbox_chan, NULL);
		if (ret < 0)
			return ret;
		mbox_client_txdone(smp2p->mbox_chan, 0);
	} else {
		ret = regmap_write(smp2p->ipc_regmap, smp2p->ipc_offset,
				   BIT(smp2p->ipc_bit));
		if (ret)
			return ret;
	}

	if (IS_ENABLED(CONFIG_DEBUG_FS) && smp2p->osborn)
		atomic_inc(&smp2p->sent);
	return 0;
}

static bool qcom_smp2p_peer_restart_done(struct qcom_smp2p *smp2p)
{
	return !!(READ_ONCE(smp2p->in->flags) & BIT(SMP2P_FLAGS_RESTART_DONE_BIT));
}

static bool qcom_smp2p_check_ssr(struct qcom_smp2p *smp2p)
{
	return smp2p->ssr_ack_enabled &&
	       (smp2p->ssr_ack_pending ||
		qcom_smp2p_peer_restart_done(smp2p) != smp2p->ssr_ack);
}

static void qcom_smp2p_do_ssr_ack(struct qcom_smp2p *smp2p)
{
	struct smp2p_smem_item *out = smp2p->out;
	bool peer_done = qcom_smp2p_peer_restart_done(smp2p);
	u32 val;
	int ret;

	/* The peer may change RESTART_DONE while nested IRQ handlers run. */
	if (peer_done != smp2p->ssr_ack) {
		val = READ_ONCE(out->flags) & ~BIT(SMP2P_FLAGS_RESTART_ACK_BIT);
		if (peer_done)
			val |= BIT(SMP2P_FLAGS_RESTART_ACK_BIT);
		WRITE_ONCE(out->flags, val);
		smp2p->ssr_ack = peer_done;
		smp2p->ssr_ack_pending = true;
	}
	if (!smp2p->ssr_ack_pending)
		return;

	ret = qcom_smp2p_kick(smp2p);
	if (ret) {
		dev_warn_ratelimited(smp2p->dev, "failed to notify SSR ACK: %d\n", ret);
		return;
	}
	smp2p->ssr_ack_pending = false;
	trace_smp2p_ssr_ack(smp2p->dev);
}

static void qcom_smp2p_negotiate(struct qcom_smp2p *smp2p)
{
	struct smp2p_smem_item *out = smp2p->out;
	struct smp2p_smem_item *in = smp2p->in;

	if (in->version == out->version) {
		out->features &= in->features;

		if (out->features & SMP2P_FEATURE_SSR_ACK)
			smp2p->ssr_ack_enabled = true;

		WRITE_ONCE(smp2p->negotiation_done, true);
		trace_smp2p_negotiate(smp2p->dev, out->features);
	}
}

static void qcom_smp2p_notify_in(struct qcom_smp2p *smp2p)
{
	struct smp2p_smem_item *in;
	struct smp2p_entry *entry;
	int irq_pin;
	u32 status;
	char buf[SMP2P_MAX_ENTRY_NAME + 1] = {};
	unsigned int valid;
	u32 val;
	int i;

	in = smp2p->in;

	valid = min_t(unsigned int, READ_ONCE(in->valid_entries), smp2p->in_capacity);
	/* The peer publishes the entries before increasing valid_entries. */
	rmb();

	/* Match newly created entries */
	for (i = smp2p->valid_entries; i < valid; i++) {
		list_for_each_entry(entry, &smp2p->inbound, node) {
			memcpy(buf, in->entries[i].name, SMP2P_MAX_ENTRY_NAME);
			if (!strcmp(buf, entry->name)) {
				entry->value = &in->entries[i].value;
				break;
			}
		}
	}
	smp2p->valid_entries = i;

	/* Fire interrupts based on any value changes */
	list_for_each_entry(entry, &smp2p->inbound, node) {
		/* Ignore entries not yet allocated by the remote side */
		if (!entry->value)
			continue;

		val = readl(entry->value);

		status = val ^ entry->last_value;
		entry->last_value = val;

		trace_smp2p_notify_in(entry, status, val);

		/* No changes of this entry? */
		if (!status)
			continue;

		for_each_set_bit(i, entry->irq_enabled, 32) {
			if (!(status & BIT(i)))
				continue;

			if ((val & BIT(i) && test_bit(i, entry->irq_rising)) ||
			    (!(val & BIT(i)) && test_bit(i, entry->irq_falling))) {
				irq_pin = irq_find_mapping(entry->domain, i);
				if (irq_pin)
					handle_nested_irq(irq_pin);
			}
		}
	}
}

/**
 * qcom_smp2p_intr() - interrupt handler for incoming notifications
 * @irq:	unused
 * @data:	smp2p driver context
 *
 * Handle notifications from the remote side to handle newly allocated entries
 * or any changes to the state bits of existing entries.
 *
 * Return: %IRQ_HANDLED
 */
static irqreturn_t qcom_smp2p_intr(int irq, void *data)
{
	struct smp2p_smem_item *in;
	struct qcom_smp2p *smp2p = data;
	unsigned int smem_id = smp2p->smem_items[SMP2P_INBOUND];
	unsigned int pid = smp2p->remote_pid;
	bool ack_restart;
	size_t size;

	if (IS_ENABLED(CONFIG_DEBUG_FS) && smp2p->osborn)
		atomic_inc(&smp2p->received);
	in = smp2p->in;

	/* Acquire smem item, if not already found */
	if (!in) {
		in = qcom_smem_get(pid, smem_id, &size);
		if (IS_ERR(in)) {
			dev_err(smp2p->dev,
				"Unable to acquire remote smp2p item\n");
			goto out;
		}

		if (size < offsetof(struct smp2p_smem_item, entries))
			goto out;
		smp2p->in_capacity = min_t(size_t, SMP2P_MAX_ENTRY,
			(size - offsetof(struct smp2p_smem_item, entries)) / sizeof(in->entries[0]));
		if (smp2p->osborn) {
			/* The peer publishes the initialised header with version. */
			if (!READ_ONCE(in->version))
				goto out;
			/* Observe the peer version before consuming the header. */
			rmb();
			if (READ_ONCE(in->magic) != SMP2P_MAGIC ||
			    READ_ONCE(in->local_pid) != smp2p->remote_pid ||
			    READ_ONCE(in->remote_pid) != smp2p->local_pid)
				goto out;
			smp2p->in_capacity = min_t(unsigned int, smp2p->in_capacity,
						   READ_ONCE(in->total_entries));
			if (!smp2p->in_capacity)
				goto out;
		}
		smp_store_release(&smp2p->in, in);
	}

	if (!smp2p->negotiation_done)
		qcom_smp2p_negotiate(smp2p);

	if (smp2p->negotiation_done) {
		ack_restart = qcom_smp2p_check_ssr(smp2p);
		qcom_smp2p_notify_in(smp2p);

		if (ack_restart)
			qcom_smp2p_do_ssr_ack(smp2p);
	}

out:
	return IRQ_HANDLED;
}

static void smp2p_mask_irq(struct irq_data *irqd)
{
	struct smp2p_entry *entry = irq_data_get_irq_chip_data(irqd);
	irq_hw_number_t irq = irqd_to_hwirq(irqd);

	clear_bit(irq, entry->irq_enabled);
}

static void smp2p_unmask_irq(struct irq_data *irqd)
{
	struct smp2p_entry *entry = irq_data_get_irq_chip_data(irqd);
	irq_hw_number_t irq = irqd_to_hwirq(irqd);

	set_bit(irq, entry->irq_enabled);
}

static int smp2p_set_irq_type(struct irq_data *irqd, unsigned int type)
{
	struct smp2p_entry *entry = irq_data_get_irq_chip_data(irqd);
	irq_hw_number_t irq = irqd_to_hwirq(irqd);

	if (!(type & IRQ_TYPE_EDGE_BOTH))
		return -EINVAL;

	if (type & IRQ_TYPE_EDGE_RISING)
		set_bit(irq, entry->irq_rising);
	else
		clear_bit(irq, entry->irq_rising);

	if (type & IRQ_TYPE_EDGE_FALLING)
		set_bit(irq, entry->irq_falling);
	else
		clear_bit(irq, entry->irq_falling);

	return 0;
}

static void smp2p_irq_print_chip(struct irq_data *irqd, struct seq_file *p)
{
	struct smp2p_entry *entry = irq_data_get_irq_chip_data(irqd);

	seq_printf(p, "%8s", dev_name(entry->smp2p->dev));
}

static struct irq_chip smp2p_irq_chip = {
	.name           = "smp2p",
	.irq_mask       = smp2p_mask_irq,
	.irq_unmask     = smp2p_unmask_irq,
	.irq_set_type	= smp2p_set_irq_type,
	.irq_print_chip = smp2p_irq_print_chip,
};

static int smp2p_irq_map(struct irq_domain *d,
			 unsigned int irq,
			 irq_hw_number_t hw)
{
	struct smp2p_entry *entry = d->host_data;

	irq_set_chip_and_handler(irq, &smp2p_irq_chip, handle_level_irq);
	irq_set_chip_data(irq, entry);
	irq_set_nested_thread(irq, 1);
	irq_set_noprobe(irq);

	return 0;
}

static const struct irq_domain_ops smp2p_irq_ops = {
	.map = smp2p_irq_map,
	.xlate = irq_domain_xlate_twocell,
};

static int qcom_smp2p_inbound_entry(struct qcom_smp2p *smp2p,
				    struct smp2p_entry *entry,
				    struct device_node *node)
{
	entry->domain = irq_domain_create_linear(of_fwnode_handle(node), 32, &smp2p_irq_ops, entry);
	if (!entry->domain) {
		dev_err(smp2p->dev, "failed to add irq_domain\n");
		return -ENOMEM;
	}

	return 0;
}

static int smp2p_update_bits(void *data, u32 mask, u32 value)
{
	struct smp2p_entry *entry = data;
	unsigned long flags;
	bool initial, pending;
	u32 orig;
	u32 val;
	int ret;

	spin_lock_irqsave(&entry->lock, flags);
	val = orig = readl(entry->value);
	val = (val & ~mask) | (value & mask);
	if (val != orig) {
		writel(val, entry->value);
		set_bit(0, &entry->notify_pending);
	}
	spin_unlock_irqrestore(&entry->lock, flags);

	if (val != orig)
		trace_smp2p_update_bits(entry, orig, val);

	/* Retry a failed doorbell even if the state word did not change. */
	pending = test_and_clear_bit(0, &entry->notify_pending);
	initial = test_and_clear_bit(0, &entry->smp2p->initial_notify_pending);
	if (!pending && !initial)
		return 0;
	ret = qcom_smp2p_kick(entry->smp2p);
	if (ret) {
		if (pending)
			set_bit(0, &entry->notify_pending);
		if (initial)
			set_bit(0, &entry->smp2p->initial_notify_pending);
	}
	return ret;
}

/* Stock SDM630 and SDM660 use bit 12 of ADSP's separate sleepstate item. */
#define OSBORN_PROC_AWAKE BIT(12)

static int osborn_sleep_event(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct qcom_smp2p *edge = container_of(nb, struct qcom_smp2p, sleep_pm);

	int ret;

	if (event == PM_SUSPEND_PREPARE)
		ret = smp2p_update_bits(&edge->sleepstate, OSBORN_PROC_AWAKE, 0);
	else if (event == PM_POST_SUSPEND)
		ret = smp2p_update_bits(&edge->sleepstate, OSBORN_PROC_AWAKE, OSBORN_PROC_AWAKE);
	else
		return NOTIFY_DONE;
	if (ret)
		dev_warn_ratelimited(edge->dev, "failed to notify ADSP sleepstate: %d\n", ret);
	return NOTIFY_DONE;
}

static void osborn_sleep_register(struct qcom_smp2p *edge)
{
	struct smp2p_smem_item *out = edge->out;
	struct smp2p_entry *entry = &edge->sleepstate;
	unsigned int i = READ_ONCE(out->valid_entries);

	if (edge->remote_pid != 2 || i >= SMP2P_MAX_ENTRY)
		return;

	entry->smp2p = edge;
	entry->name = "sleepstate";
	spin_lock_init(&entry->lock);
	strscpy(out->entries[i].name, entry->name, SMP2P_MAX_ENTRY_NAME);
	out->entries[i].value = OSBORN_PROC_AWAKE;
	entry->value = &out->entries[i].value;
	edge->sleep_pm.notifier_call = osborn_sleep_event;
	if (register_pm_notifier(&edge->sleep_pm)) {
		edge->sleep_pm.notifier_call = NULL;
		dev_warn(edge->dev, "unable to register sleepstate notifier\n");
		return;
	}

	/*
	 * Do not advertise an awake bit we cannot maintain. A notifier may
	 * already have updated the initialized slot; the probe kicks the
	 * peer again after publishing the entry count.
	 */
	wmb();
	WRITE_ONCE(out->valid_entries, i + 1);
}

static const struct qcom_smem_state_ops smp2p_state_ops = {
	.update_bits = smp2p_update_bits,
};

static int qcom_smp2p_outbound_entry(struct qcom_smp2p *smp2p,
				     struct smp2p_entry *entry,
				     struct device_node *node)
{
	struct smp2p_smem_item *out = smp2p->out;
	unsigned int index = READ_ONCE(out->valid_entries);
	char buf[SMP2P_MAX_ENTRY_NAME] = {};

	if (index >= SMP2P_MAX_ENTRY)
		return -ENOMEM;

	if (strscpy(buf, entry->name, sizeof(buf)) < 0)
		return -EINVAL;

	memcpy(out->entries[index].name, buf, sizeof(buf));
	entry->value = &out->entries[index].value;

	entry->state = qcom_smem_state_register(node, &smp2p_state_ops, entry);
	if (IS_ERR(entry->state)) {
		dev_err(smp2p->dev, "failed to register qcom_smem_state\n");
		return PTR_ERR(entry->state);
	}

	/* Publish the complete record before the peer can discover it. */
	wmb();
	WRITE_ONCE(out->valid_entries, index + 1);

	return 0;
}

static int qcom_smp2p_alloc_outbound_item(struct qcom_smp2p *smp2p)
{
	struct smp2p_smem_item *out;
	unsigned smem_id = smp2p->smem_items[SMP2P_OUTBOUND];
	unsigned pid = smp2p->remote_pid;
	size_t size;
	int ret;

	ret = qcom_smem_alloc(pid, smem_id, sizeof(*out));
	if (ret < 0 && ret != -EEXIST)
		return dev_err_probe(smp2p->dev, ret,
				     "unable to allocate local smp2p item\n");

	out = qcom_smem_get(pid, smem_id, &size);
	if (IS_ERR(out)) {
		dev_err(smp2p->dev, "Unable to acquire local smp2p item\n");
		return PTR_ERR(out);
	}

	if (size < sizeof(*out))
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	out->magic = SMP2P_MAGIC;
	out->local_pid = smp2p->local_pid;
	out->remote_pid = smp2p->remote_pid;
	out->total_entries = SMP2P_MAX_ENTRY;
	out->valid_entries = 0;
	out->features = SMP2P_ALL_FEATURES;

	/*
	 * Make sure the rest of the header is written before we validate the
	 * item by writing a valid version number.
	 */
	wmb();
	WRITE_ONCE(out->version, 1);

	smp2p->out = out;

	return 0;
}

static int smp2p_parse_ipc(struct qcom_smp2p *smp2p)
{
	struct device_node *syscon;
	struct device *dev = smp2p->dev;
	const char *key;
	int ret;

	syscon = of_parse_phandle(dev->of_node, "qcom,ipc", 0);
	if (!syscon) {
		dev_err(dev, "no qcom,ipc node\n");
		return -ENODEV;
	}

	smp2p->ipc_regmap = syscon_node_to_regmap(syscon);
	of_node_put(syscon);
	if (IS_ERR(smp2p->ipc_regmap))
		return PTR_ERR(smp2p->ipc_regmap);

	key = "qcom,ipc";
	ret = of_property_read_u32_index(dev->of_node, key, 1, &smp2p->ipc_offset);
	if (ret < 0) {
		dev_err(dev, "no offset in %s\n", key);
		return -EINVAL;
	}

	ret = of_property_read_u32_index(dev->of_node, key, 2, &smp2p->ipc_bit);
	if (ret < 0 || smp2p->ipc_bit < 0 || smp2p->ipc_bit >= 32) {
		dev_err(dev, "invalid bit in %s\n", key);
		return -EINVAL;
	}

	return 0;
}

static int qcom_smp2p_probe(struct platform_device *pdev)
{
	struct smp2p_entry *entry;
	struct qcom_smp2p *smp2p;
	const char *key;
	int irq;
	int ret;

	smp2p = devm_kzalloc(&pdev->dev, sizeof(*smp2p), GFP_KERNEL);
	if (!smp2p)
		return -ENOMEM;

	smp2p->dev = &pdev->dev;
	smp2p->osborn = of_machine_is_compatible("smartisan,osborn");
	INIT_LIST_HEAD(&smp2p->inbound);
	INIT_LIST_HEAD(&smp2p->outbound);

	platform_set_drvdata(pdev, smp2p);

	key = "qcom,smem";
	ret = of_property_read_u32_array(pdev->dev.of_node, key,
					 smp2p->smem_items, 2);
	if (ret)
		return ret;

	key = "qcom,local-pid";
	ret = of_property_read_u32(pdev->dev.of_node, key, &smp2p->local_pid);
	if (ret)
		goto report_read_failure;

	key = "qcom,remote-pid";
	ret = of_property_read_u32(pdev->dev.of_node, key, &smp2p->remote_pid);
	if (ret)
		goto report_read_failure;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	smp2p->mbox_client.dev = &pdev->dev;
	smp2p->mbox_client.knows_txdone = true;
	smp2p->mbox_chan = mbox_request_channel(&smp2p->mbox_client, 0);
	if (IS_ERR(smp2p->mbox_chan)) {
		if (PTR_ERR(smp2p->mbox_chan) != -ENOENT)
			return PTR_ERR(smp2p->mbox_chan);

		smp2p->mbox_chan = NULL;

		ret = smp2p_parse_ipc(smp2p);
		if (ret)
			return ret;
	}

	ret = qcom_smp2p_alloc_outbound_item(smp2p);
	if (ret < 0)
		goto release_mbox;

	for_each_available_child_of_node_scoped(pdev->dev.of_node, node) {
		entry = devm_kzalloc(&pdev->dev, sizeof(*entry), GFP_KERNEL);
		if (!entry) {
			ret = -ENOMEM;
			goto unwind_interfaces;
		}

		entry->smp2p = smp2p;
		spin_lock_init(&entry->lock);

		ret = of_property_read_string(node, "qcom,entry-name", &entry->name);
		if (ret < 0)
			goto unwind_interfaces;

		if (of_property_read_bool(node, "interrupt-controller")) {
			ret = qcom_smp2p_inbound_entry(smp2p, entry, node);
			if (ret < 0)
				goto unwind_interfaces;

			list_add(&entry->node, &smp2p->inbound);
		} else  {
			ret = qcom_smp2p_outbound_entry(smp2p, entry, node);
			if (ret < 0)
				goto unwind_interfaces;

			list_add(&entry->node, &smp2p->outbound);
		}
	}

	ret = devm_request_threaded_irq(&pdev->dev, irq,
					NULL, qcom_smp2p_intr,
					IRQF_ONESHOT,
					NULL, (void *)smp2p);
	if (ret) {
		dev_err(&pdev->dev, "failed to request interrupt\n");
		goto unwind_interfaces;
	}

	/*
	 * Treat smp2p interrupt as wakeup source, but keep it disabled
	 * by default. User space can decide enabling it depending on its
	 * use cases. For example if remoteproc crashes and device wants
	 * to handle it immediatedly (e.g. to not miss phone calls) it can
	 * enable wakeup source from user space, while other devices which
	 * do not have proper autosleep feature may want to handle it with
	 * other wakeup events (e.g. Power button) instead waking up immediately.
	 */
	smp2p->wake_irq = irq;
	device_set_wakeup_capable(&pdev->dev, true);

	ret = dev_pm_set_wake_irq(&pdev->dev, irq);
	if (ret)
		goto set_wake_irq_fail;

	/* The original Osborn firmware expects modem and DSP edges to wake AP. */
	if (smp2p->osborn) {
		ret = device_set_wakeup_enable(&pdev->dev, true);
		if (ret)
			dev_warn(&pdev->dev, "failed to enable wakeup: %d\n", ret);
		osborn_sleep_register(smp2p);
		osborn_smp2p_add(smp2p);
	}

	/* Install the RX handler before asking the peer to respond. */
	ret = qcom_smp2p_kick(smp2p);
	if (ret) {
		set_bit(0, &smp2p->initial_notify_pending);
		dev_warn(smp2p->dev, "failed to notify initial SMP2P state: %d\n", ret);
	}
	return 0;

set_wake_irq_fail:
	dev_pm_clear_wake_irq(&pdev->dev);
	device_set_wakeup_capable(&pdev->dev, false);
	devm_free_irq(&pdev->dev, irq, smp2p);

unwind_interfaces:
	list_for_each_entry(entry, &smp2p->inbound, node)
		irq_domain_remove(entry->domain);

	list_for_each_entry(entry, &smp2p->outbound, node)
		qcom_smem_state_unregister(entry->state);

	smp2p->out->valid_entries = 0;

release_mbox:
	mbox_free_channel(smp2p->mbox_chan);

	return ret;

report_read_failure:
	dev_err(&pdev->dev, "failed to read %s\n", key);
	return -EINVAL;
}

static void qcom_smp2p_remove(struct platform_device *pdev)
{
	struct qcom_smp2p *smp2p = platform_get_drvdata(pdev);
	struct smp2p_entry *entry;

	if (smp2p->osborn) {
		if (IS_ENABLED(CONFIG_DEBUG_FS)) {
			mutex_lock(&osborn_smp2p_lock);
			list_del(&smp2p->debug_node);
			mutex_unlock(&osborn_smp2p_lock);
		}
		if (smp2p->sleep_pm.notifier_call)
			unregister_pm_notifier(&smp2p->sleep_pm);
	}
	device_set_wakeup_enable(&pdev->dev, false);
	dev_pm_clear_wake_irq(&pdev->dev);
	device_set_wakeup_capable(&pdev->dev, false);

	/* The threaded handler must finish before its nested domains go away. */
	devm_free_irq(&pdev->dev, smp2p->wake_irq, smp2p);

	list_for_each_entry(entry, &smp2p->inbound, node)
		irq_domain_remove(entry->domain);

	list_for_each_entry(entry, &smp2p->outbound, node)
		qcom_smem_state_unregister(entry->state);

	mbox_free_channel(smp2p->mbox_chan);

	smp2p->out->valid_entries = 0;
}

static const struct of_device_id qcom_smp2p_of_match[] = {
	{ .compatible = "qcom,smp2p" },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_smp2p_of_match);

static struct platform_driver qcom_smp2p_driver = {
	.probe = qcom_smp2p_probe,
	.remove = qcom_smp2p_remove,
	.driver  = {
		.name  = "qcom_smp2p",
		.of_match_table = qcom_smp2p_of_match,
	},
};

static int __init qcom_smp2p_init(void)
{
	return platform_driver_register(&qcom_smp2p_driver);
}
module_init(qcom_smp2p_init);

static void __exit qcom_smp2p_exit(void)
{
	platform_driver_unregister(&qcom_smp2p_driver);
	debugfs_remove_recursive(osborn_smp2p_dir);
}
module_exit(qcom_smp2p_exit);

MODULE_DESCRIPTION("Qualcomm Shared Memory Point to Point driver");
MODULE_LICENSE("GPL v2");
