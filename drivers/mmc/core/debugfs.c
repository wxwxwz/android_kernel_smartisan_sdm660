// SPDX-License-Identifier: GPL-2.0-only
/*
 * Debugfs support for hosts and cards
 *
 * Copyright (C) 2008 Atmel Corporation
 */
#include <linux/moduleparam.h>
#include <linux/export.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/kstrtox.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/fault-inject.h>
#include <linux/time.h>
#include <linux/unaligned.h>

#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/ring_buffer.h>
#include <linux/mmc/sd.h>

#include "../sdhci-log.h"
#include "core.h"
#include "osborn-trace.h"
#include "card.h"
#include "host.h"
#include "mmc_ops.h"
#include "osborn.h"

#ifdef CONFIG_FAIL_MMC_REQUEST

static DECLARE_FAULT_ATTR(fail_default_attr);
static char *fail_request;
module_param(fail_request, charp, 0);
MODULE_PARM_DESC(fail_request, "default fault injection attributes");

#endif /* CONFIG_FAIL_MMC_REQUEST */

/* The debugfs functions are optimized away when CONFIG_DEBUG_FS isn't set. */
static int mmc_ios_show(struct seq_file *s, void *data)
{
	static const char *vdd_str[] = {
		[8]	= "2.0",
		[9]	= "2.1",
		[10]	= "2.2",
		[11]	= "2.3",
		[12]	= "2.4",
		[13]	= "2.5",
		[14]	= "2.6",
		[15]	= "2.7",
		[16]	= "2.8",
		[17]	= "2.9",
		[18]	= "3.0",
		[19]	= "3.1",
		[20]	= "3.2",
		[21]	= "3.3",
		[22]	= "3.4",
		[23]	= "3.5",
		[24]	= "3.6",
	};
	struct mmc_host	*host = s->private;
	struct mmc_ios	*ios = &host->ios;
	const char *str;

	seq_printf(s, "clock:\t\t%u Hz\n", ios->clock);
	if (host->actual_clock)
		seq_printf(s, "actual clock:\t%u Hz\n", host->actual_clock);
	seq_printf(s, "vdd:\t\t%u ", ios->vdd);
	if ((1 << ios->vdd) & MMC_VDD_165_195)
		seq_printf(s, "(1.65 - 1.95 V)\n");
	else if (ios->vdd < (ARRAY_SIZE(vdd_str) - 1)
			&& vdd_str[ios->vdd] && vdd_str[ios->vdd + 1])
		seq_printf(s, "(%s ~ %s V)\n", vdd_str[ios->vdd],
				vdd_str[ios->vdd + 1]);
	else
		seq_printf(s, "(invalid)\n");

	switch (ios->bus_mode) {
	case MMC_BUSMODE_OPENDRAIN:
		str = "open drain";
		break;
	case MMC_BUSMODE_PUSHPULL:
		str = "push-pull";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "bus mode:\t%u (%s)\n", ios->bus_mode, str);

	switch (ios->chip_select) {
	case MMC_CS_DONTCARE:
		str = "don't care";
		break;
	case MMC_CS_HIGH:
		str = "active high";
		break;
	case MMC_CS_LOW:
		str = "active low";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "chip select:\t%u (%s)\n", ios->chip_select, str);

	switch (ios->power_mode) {
	case MMC_POWER_OFF:
		str = "off";
		break;
	case MMC_POWER_UP:
		str = "up";
		break;
	case MMC_POWER_ON:
		str = "on";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "power mode:\t%u (%s)\n", ios->power_mode, str);
	seq_printf(s, "bus width:\t%u (%u bits)\n",
			ios->bus_width, 1 << ios->bus_width);

	switch (ios->timing) {
	case MMC_TIMING_LEGACY:
		str = "legacy";
		break;
	case MMC_TIMING_MMC_HS:
		str = "mmc high-speed";
		break;
	case MMC_TIMING_SD_HS:
		str = "sd high-speed";
		break;
	case MMC_TIMING_UHS_SDR12:
		str = "sd uhs SDR12";
		break;
	case MMC_TIMING_UHS_SDR25:
		str = "sd uhs SDR25";
		break;
	case MMC_TIMING_UHS_SDR50:
		str = "sd uhs SDR50";
		break;
	case MMC_TIMING_UHS_SDR104:
		str = "sd uhs SDR104";
		break;
	case MMC_TIMING_UHS_DDR50:
		str = "sd uhs DDR50";
		break;
	case MMC_TIMING_MMC_DDR52:
		str = "mmc DDR52";
		break;
	case MMC_TIMING_MMC_HS200:
		str = "mmc HS200";
		break;
	case MMC_TIMING_MMC_HS400:
		str = mmc_card_hs400es(host->card) ?
			"mmc HS400 enhanced strobe" : "mmc HS400";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "timing spec:\t%u (%s)\n", ios->timing, str);

	switch (ios->signal_voltage) {
	case MMC_SIGNAL_VOLTAGE_330:
		str = "3.30 V";
		break;
	case MMC_SIGNAL_VOLTAGE_180:
		str = "1.80 V";
		break;
	case MMC_SIGNAL_VOLTAGE_120:
		str = "1.20 V";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "signal voltage:\t%u (%s)\n", ios->signal_voltage, str);

	switch (ios->drv_type) {
	case MMC_SET_DRIVER_TYPE_A:
		str = "driver type A";
		break;
	case MMC_SET_DRIVER_TYPE_B:
		str = "driver type B";
		break;
	case MMC_SET_DRIVER_TYPE_C:
		str = "driver type C";
		break;
	case MMC_SET_DRIVER_TYPE_D:
		str = "driver type D";
		break;
	default:
		str = "invalid";
		break;
	}
	seq_printf(s, "driver type:\t%u (%s)\n", ios->drv_type, str);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mmc_ios);

static int mmc_clock_opt_get(void *data, u64 *val)
{
	struct mmc_host *host = data;

	*val = host->ios.clock;

	return 0;
}

static int mmc_clock_opt_set(void *data, u64 val)
{
	struct mmc_host *host = data;

	/* We need this check due to input value is u64 */
	if (val != 0 && (val > host->f_max || val < host->f_min))
		return -EINVAL;

	mmc_claim_host(host);
	mmc_set_clock(host, (unsigned int) val);
	mmc_release_host(host);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(mmc_clock_fops, mmc_clock_opt_get, mmc_clock_opt_set,
	"%llu\n");

static int mmc_force_err_set(void *data, u64 val)
{
	struct mmc_host *host = data;
	int ret;

	mmc_claim_host(host);
	ret = host->ops->force_err_irq(host, val);
	mmc_release_host(host);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(mmc_force_err_fops, NULL, mmc_force_err_set, "%llu\n");

static int mmc_err_state_get(void *data, u64 *val)
{
	struct mmc_host *host = data;
	int i;

	if (!host)
		return -EINVAL;

	*val = 0;
	for (i = 0; i < MMC_ERR_MAX; i++) {
		if (host->err_stats[i]) {
			*val = 1;
			break;
		}
	}

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(mmc_err_state, mmc_err_state_get, NULL, "%llu\n");

static int mmc_err_stats_show(struct seq_file *file, void *data)
{
	struct mmc_host *host = file->private;
	const char *desc[MMC_ERR_MAX] = {
		[MMC_ERR_CMD_TIMEOUT] = "Command Timeout Occurred",
		[MMC_ERR_CMD_CRC] = "Command CRC Errors Occurred",
		[MMC_ERR_DAT_TIMEOUT] = "Data Timeout Occurred",
		[MMC_ERR_DAT_CRC] = "Data CRC Errors Occurred",
		[MMC_ERR_AUTO_CMD] = "Auto-Cmd Error Occurred",
		[MMC_ERR_ADMA] = "ADMA Error Occurred",
		[MMC_ERR_TUNING] = "Tuning Error Occurred",
		[MMC_ERR_CMDQ_RED] = "CMDQ RED Errors",
		[MMC_ERR_CMDQ_GCE] = "CMDQ GCE Errors",
		[MMC_ERR_CMDQ_ICCE] = "CMDQ ICCE Errors",
		[MMC_ERR_REQ_TIMEOUT] = "Request Timedout",
		[MMC_ERR_CMDQ_REQ_TIMEOUT] = "CMDQ Request Timedout",
		[MMC_ERR_ICE_CFG] = "ICE Config Errors",
		[MMC_ERR_CTRL_TIMEOUT] = "Controller Timedout errors",
		[MMC_ERR_UNEXPECTED_IRQ] = "Unexpected IRQ errors",
	};
	int i;

	for (i = 0; i < MMC_ERR_MAX; i++) {
		if (desc[i])
			seq_printf(file, "# %s:\t %d\n",
					desc[i], host->err_stats[i]);
	}

	return 0;
}

static int mmc_err_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, mmc_err_stats_show, inode->i_private);
}

static ssize_t mmc_err_stats_write(struct file *filp, const char __user *ubuf,
				   size_t cnt, loff_t *ppos)
{
	struct mmc_host *host = filp->f_mapping->host->i_private;

	pr_debug("%s: Resetting MMC error statistics\n", __func__);
	memset(host->err_stats, 0, sizeof(host->err_stats));

	return cnt;
}

static const struct file_operations mmc_err_stats_fops = {
	.open	= mmc_err_stats_open,
	.read	= seq_read,
	.write	= mmc_err_stats_write,
	.release = single_release,
};

static int mmc_caps_get(void *data, u64 *val)
{
	*val = *(u32 *)data;
	return 0;
}

static int mmc_caps_set(void *data, u64 val)
{
	u32 *caps = data;
	u32 diff = *caps ^ val;
	u32 allowed = MMC_CAP_AGGRESSIVE_PM |
		      MMC_CAP_SD_HIGHSPEED |
		      MMC_CAP_MMC_HIGHSPEED |
		      MMC_CAP_UHS |
		      MMC_CAP_DDR;

	if (diff & ~allowed)
		return -EINVAL;

	*caps = val;

	return 0;
}

static int mmc_caps2_set(void *data, u64 val)
{
	u32 allowed = MMC_CAP2_HSX00_1_8V | MMC_CAP2_HSX00_1_2V;
	u32 *caps = data;
	u32 diff = *caps ^ val;

	if (diff & ~allowed)
		return -EINVAL;

	*caps = val;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(mmc_caps_fops, mmc_caps_get, mmc_caps_set,
			 "0x%08llx\n");
DEFINE_DEBUGFS_ATTRIBUTE(mmc_caps2_fops, mmc_caps_get, mmc_caps2_set,
			 "0x%08llx\n");

#ifdef CONFIG_MMC_RING_BUFFER
/* Same history depth as the factory four-page, 256-byte text ring. */
#define MMC_LOG_DEPTH MMC_TRACE_RBUF_NUM_EVENTS

struct mmc_log_entry {
	u64 stamp;
	bool sdhci, freeze, text_event;
	union {
		char text[MMC_TRACE_EVENT_SZ];
		struct {
			u32 clock, opcode, arg, blocks, bytes, response;
			int tag, error;
			bool done, write, sdio_pm, resume;
			const char *pm_func;
		};
		struct {
			char label[40];
			u32 values[6];
			unsigned int nr_values;
		};
	};
};

struct mmc_osborn_log {
	struct mmc_host *host;
	unsigned long clk_ts;
	unsigned int old_rate, last_clock;
	unsigned int max_frequency;
	bool skip_clk_scale_freq_update;
	bool cmdq_thist_enabled;
	u64 bkops[8];
	bool bkops_enabled, stopped, err_occurred;
	spinlock_t lock;
	unsigned int next, count, generation;
	struct mmc_log_entry entries[MMC_LOG_DEPTH];
};

void mmc_trace_init(struct mmc_host *host)
{
	struct mmc_osborn_log *log = kvzalloc(sizeof(*log), GFP_KERNEL);

	if (log) {
		spin_lock_init(&log->lock);
		log->host = host;
	}
	host->osborn_log = log;
}

void mmc_trace_free(struct mmc_host *host)
{
	kvfree(host->osborn_log);
	host->osborn_log = NULL;
}

void mmc_stop_tracing(struct mmc_host *host)
{
	struct mmc_osborn_log *log = host->osborn_log;
	unsigned long flags;

	if (!log)
		return;
	spin_lock_irqsave(&log->lock, flags);
	WRITE_ONCE(log->stopped, true);
	spin_unlock_irqrestore(&log->lock, flags);
}
EXPORT_SYMBOL_GPL(mmc_stop_tracing);

/*
 * set_ios is serialized by the core. Preserve the last non-zero rate
 * while the card clock is temporarily stopped during a voltage switch.
 */
void mmc_osborn_clock_change(struct mmc_host *host)
{
	struct mmc_osborn_log *log = host->osborn_log;
	unsigned int rate = host->ios.clock;
	unsigned long now = jiffies;

	if (!log || log->old_rate == rate)
		return;
	if (log->clk_ts && trace_mmc_clk_enabled()) {
		char info[80];

		snprintf(info, sizeof(info), "%s: freq_KHz %u --> %u | t = %u",
			 mmc_hostname(host), log->old_rate / 1000, rate / 1000,
			 jiffies_to_msecs(now - log->clk_ts));
		trace_mmc_clk(info);
	}
	if (rate)
		WRITE_ONCE(log->last_clock, rate);
	log->old_rate = rate;
	log->clk_ts = now;
}

unsigned int mmc_osborn_last_clock(struct mmc_host *host)
{
	struct mmc_osborn_log *log = host->osborn_log;

	return log ? READ_ONCE(log->last_clock) : 0;
}

static void mmc_log_append(struct mmc_osborn_log *log, struct mmc_log_entry entry)
{
	unsigned long flags;

	spin_lock_irqsave(&log->lock, flags);
	/* A later dump must reassert err_state even after the log froze. */
	if (entry.sdhci && entry.freeze)
		log->err_occurred = true;
	/* Commit the final register snapshot and freeze under the same lock. */
	if (log->stopped)
		goto out;
	WRITE_ONCE(log->stopped, entry.freeze);
	if (!entry.stamp)
		entry.stamp = ktime_get_ns();
	log->entries[log->next] = entry;
	log->generation++;
	log->next = (log->next + 1) % MMC_LOG_DEPTH;
	if (log->count < MMC_LOG_DEPTH)
		log->count++;
out:
	spin_unlock_irqrestore(&log->lock, flags);
}

void mmc_trace_write(struct mmc_host *host, const char *fmt, ...)
{
	struct mmc_osborn_log *log = host->osborn_log;
	struct mmc_log_entry entry = { .text_event = true };
	va_list args;
	int len;

	if (!log || READ_ONCE(log->stopped))
		return;
	entry.stamp = ktime_get_ns();
	len = scnprintf(entry.text, sizeof(entry.text), "<%u> %llu: %s: ",
			(unsigned int)raw_smp_processor_id(), entry.stamp, mmc_hostname(host));
	va_start(args, fmt);
	vscnprintf(entry.text + len, sizeof(entry.text) - len, fmt, args);
	va_end(args);
	mmc_log_append(log, entry);
}
EXPORT_SYMBOL_GPL(mmc_trace_write);

/* Only called with static __func__ strings from the MMC core. */
void mmc_record_card_pm(struct mmc_host *host, const char *func, bool done, int err)
{
	struct mmc_log_entry entry = {
		.pm_func = func, .done = done, .error = err,
		.clock = READ_ONCE(host->ios.clock),
	};

	if (host->osborn_log)
		mmc_log_append(host->osborn_log, entry);
}

void mmc_record_sdio_pm(struct mmc_host *host, bool resume, bool done, int err)
{
	struct mmc_log_entry entry = {
		.sdio_pm = true, .resume = resume, .done = done, .error = err,
		.clock = READ_ONCE(host->ios.clock),
	};

	if (host->osborn_log)
		mmc_log_append(host->osborn_log, entry);
}

void mmc_osborn_record(struct mmc_host *host, struct mmc_request *mrq, bool done)
{
	struct mmc_osborn_log *log = host->osborn_log;
	struct mmc_log_entry entry = {};

	if (!log)
		return;
	entry.clock = READ_ONCE(host->ios.clock);
	entry.tag = mrq->tag;
	entry.done = done;
	entry.opcode = U32_MAX;
	if (mrq->cmd) {
		entry.opcode = mrq->cmd->opcode;
		entry.arg = mrq->cmd->arg;
		if (done) {
			entry.response = mrq->cmd->resp[0];
			entry.error = mrq->cmd->error;
		}
	}
	if (mrq->data) {
		entry.blocks = mrq->data->blocks;
		entry.write = !!(mrq->data->flags & MMC_DATA_WRITE);
		if (done) {
			entry.bytes = mrq->data->bytes_xfered;
			entry.error = entry.error ?: mrq->data->error;
		}
	}
	if (done && mrq->sbc)
		entry.error = entry.error ?: mrq->sbc->error;
	if (done && mrq->stop)
		entry.error = entry.error ?: mrq->stop->error;
	mmc_log_append(log, entry);
}

static __printf(2, 3) void mmc_trace_print(struct seq_file *s, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	if (s)
		seq_vprintf(s, fmt, args);
	else
		vprintk(fmt, args);
	va_end(args);
}

static void mmc_trace_emit(struct seq_file *s, const struct mmc_log_entry *e,
			   bool latest)
{
	char text[MMC_TRACE_EVENT_SZ + 64], *msg = text;
	unsigned int j;
	int left = sizeof(text);

	if (latest) {
		int n = scnprintf(msg, left, "latest_event: ");

		msg += n;
		left -= n;
	}
	if (e->text_event) {
		size_t len = strlen(e->text);

		while (len && e->text[len - 1] == '\n')
			len--;
		scnprintf(msg, left, "%.*s", (int)len, e->text);
	} else if (e->sdhci) {
		int n = scnprintf(msg, left, "%llu sdhci %s", e->stamp, e->label);

		msg += n;
		left -= n;
		for (j = 0; j < e->nr_values; j++) {
			n = scnprintf(msg, left, " %08x", e->values[j]);
			msg += n;
			left -= n;
		}
	} else if (e->pm_func) {
		scnprintf(msg, left, "%llu %s: %s clk=%u err=%d",
			  e->stamp, e->pm_func, e->done ? "Exit" : "Enter",
			  e->clock, e->error);
	} else if (e->sdio_pm) {
		scnprintf(msg, left, "%llu mmc_sdio_%s: %s clk=%u err=%d",
			  e->stamp, e->resume ? "resume" : "suspend",
			  e->done ? "Exit" : "Enter", e->clock, e->error);
	} else {
		scnprintf(msg, left,
			  "%llu %s tag=%d cmd=%d arg=%08x clk=%u %c blocks=%u bytes=%u resp=%08x err=%d",
			  e->stamp, e->done ? "done" : "start", e->tag, (int)e->opcode,
			  e->arg, e->clock, !e->blocks ? '-' : e->write ? 'W' : 'R',
			  e->blocks, e->bytes, e->response, e->error);
	}
	mmc_trace_print(s, "%s\n", text);
}

static int mmc_ring_buffer_show(struct seq_file *s, void *unused)
{
	const struct mmc_osborn_log *copy = s->private;
	unsigned int i;

	for (i = 0; i < copy->count; i++) {
		unsigned int idx = (copy->next + MMC_LOG_DEPTH - copy->count + i) % MMC_LOG_DEPTH;

		mmc_trace_emit(s, &copy->entries[idx], i + 1 == copy->count);
	}
	return 0;
}

void mmc_dump_trace_buffer(struct mmc_host *host, struct seq_file *s)
{
	struct mmc_osborn_log *log = host->osborn_log;
	unsigned int count, start, i, generation;
	struct mmc_log_entry entry;
	unsigned long flags;

	if (!log)
		return;

	spin_lock_irqsave(&log->lock, flags);
	count = log->count;
	start = (log->next + MMC_LOG_DEPTH - count) % MMC_LOG_DEPTH;
	generation = log->generation;
	for (i = 0; i < count; i++) {
		if (generation != log->generation)
			break;
		entry = log->entries[(start + i) % MMC_LOG_DEPTH];
		spin_unlock_irqrestore(&log->lock, flags);
		mmc_trace_emit(s, &entry, i + 1 == count);
		spin_lock_irqsave(&log->lock, flags);
	}
	spin_unlock_irqrestore(&log->lock, flags);
}
EXPORT_SYMBOL_GPL(mmc_dump_trace_buffer);

static int mmc_ring_buffer_open(struct inode *inode, struct file *file)
{
	struct mmc_osborn_log *log = inode->i_private;
	struct mmc_osborn_log *copy;
	unsigned long flags;
	int ret;

	copy = kvzalloc(sizeof(*copy), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	spin_lock_irqsave(&log->lock, flags);
	copy->count = log->count;
	copy->next = log->next;
	memcpy(copy->entries, log->entries, sizeof(copy->entries));
	spin_unlock_irqrestore(&log->lock, flags);
	ret = single_open(file, mmc_ring_buffer_show, copy);
	if (ret)
		kvfree(copy);
	return ret;
}

bool mmc_skip_clk_scale_freq_update(struct mmc_host *host)
{
	return host->osborn_log && READ_ONCE(host->osborn_log->skip_clk_scale_freq_update);
}

static ssize_t mmc_skip_clk_scale_write(struct file *file, const char __user *buf,
					size_t count, loff_t *ppos)
{
	struct mmc_osborn_log *log = container_of(file->private_data,
						  struct mmc_osborn_log,
						  skip_clk_scale_freq_update);
	bool skip;

	/* Match debugfs_create_bool(): malformed writes leave the value alone. */
	if (kstrtobool_from_user(buf, count, &skip))
		return count;

	mmc_claim_host(log->host);
	WRITE_ONCE(log->skip_clk_scale_freq_update, skip);
	mmc_clk_scaling_clear_vote(log->host);
	mmc_release_host(log->host);
	return count;
}

static const struct file_operations mmc_skip_clk_scale_fops = {
	.owner		= THIS_MODULE,
	.open		= simple_open,
	.read		= debugfs_read_file_bool,
	.write		= mmc_skip_clk_scale_write,
	.llseek		= default_llseek,
};

static int mmc_scale_set(struct mmc_host *host, u64 val, bool limit)
{
	unsigned long freq = val;
	unsigned int old_freq;
	int err = -EOPNOTSUPP;

	if (val < host->f_min || val > host->osborn_log->max_frequency)
		return -EINVAL;

	mmc_claim_host(host);
	if (host->bus_ops && host->bus_ops->change_bus_speed && host->card) {
		old_freq = host->f_max;
		/* A failed tuning must still be able to restore the old clock. */
		if (limit && freq > old_freq)
			WRITE_ONCE(host->f_max, freq);
		err = host->bus_ops->change_bus_speed(host, &freq);
		if (limit)
			WRITE_ONCE(host->f_max, err ? old_freq : (unsigned int)val);
	}
	mmc_release_host(host);
	return err;
}

static int mmc_max_clock_set(void *data, u64 val)
{
	return mmc_scale_set(data, val, true);
}

static int mmc_max_clock_get(void *data, u64 *val)
{
	struct mmc_host *host = data;

	*val = READ_ONCE(host->f_max);
	return 0;
}

static int mmc_scale_write(void *data, u64 val)
{
	return mmc_scale_set(data, val, false);
}

DEFINE_DEBUGFS_ATTRIBUTE(mmc_max_clock_fops, mmc_max_clock_get, mmc_max_clock_set, "%llu\n");
DEFINE_DEBUGFS_ATTRIBUTE(mmc_scale_fops, mmc_clock_opt_get, mmc_scale_write, "%llu\n");

void mmc_record_sdhci(struct mmc_host *host, const char *label, const u32 *values,
		      unsigned int count, bool freeze)
{
	struct mmc_log_entry entry = { .sdhci = true, .freeze = freeze };

	if (!host->osborn_log || count > ARRAY_SIZE(entry.values))
		return;

	strscpy(entry.label, label, sizeof(entry.label));
	memcpy(entry.values, values, count * sizeof(*values));
	entry.nr_values = count;
	mmc_log_append(host->osborn_log, entry);
}
EXPORT_SYMBOL_GPL(mmc_record_sdhci);

void cmdq_log_task_desc_history(struct mmc_host *host, u32 tag,
				const u8 *desc, bool is_dcmd)
{
	u32 values[3];

	if (!host->osborn_log || !READ_ONCE(host->osborn_log->cmdq_thist_enabled))
		return;

	values[0] = tag;
	values[1] = get_unaligned_le32(desc);
	values[2] = get_unaligned_le32(desc + 4);
	mmc_record_sdhci(host, is_dcmd ? "DCMD: tag lo hi" : "CMDQ: tag lo hi",
			 values, ARRAY_SIZE(values), false);
}
EXPORT_SYMBOL_GPL(cmdq_log_task_desc_history);

static int mmc_ring_buffer_release(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;

	kvfree(seq->private);
	return single_release(inode, file);
}

static int mmc_osborn_error_get(void *data, u64 *val)
{
	struct mmc_osborn_log *log = data;
	unsigned long flags;

	spin_lock_irqsave(&log->lock, flags);
	*val = log->err_occurred;
	spin_unlock_irqrestore(&log->lock, flags);
	return 0;
}

static int mmc_osborn_error_clear(void *data, u64 val)
{
	struct mmc_osborn_log *log = data;
	unsigned long flags;

	spin_lock_irqsave(&log->lock, flags);
	log->err_occurred = false;
	spin_unlock_irqrestore(&log->lock, flags);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(mmc_osborn_err_state, mmc_osborn_error_get,
			 mmc_osborn_error_clear, "%llu\n");

static const struct file_operations mmc_ring_buffer_fops = {
	.owner = THIS_MODULE,
	.open = mmc_ring_buffer_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = mmc_ring_buffer_release,
};
#endif

void mmc_add_host_debugfs(struct mmc_host *host)
{
	struct dentry *root;

	root = debugfs_create_dir(mmc_hostname(host), NULL);
	host->debugfs_root = root;
	if (mmc_is_osborn && host->ops->force_err_irq)
		debugfs_create_file_unsafe("force_error", 0200, root, host,
					   &mmc_force_err_fops);
#ifdef CONFIG_MMC_RING_BUFFER
	if (host->osborn_log)
		debugfs_create_file("ring_buffer", 0400, root, host->osborn_log,
				    &mmc_ring_buffer_fops);
	if (mmc_is_osborn && host->osborn_log) {
		struct mmc_osborn_log *log = host->osborn_log;

		log->max_frequency = host->f_max;
		debugfs_create_file_unsafe("max_clock", 0600, root, host, &mmc_max_clock_fops);
		debugfs_create_file_unsafe("scale", 0600, root, host, &mmc_scale_fops);
		debugfs_create_file("skip_clk_scale_freq_update", 0600, root,
				    &log->skip_clk_scale_freq_update,
				    &mmc_skip_clk_scale_fops);
		debugfs_create_bool("cmdq_task_history", 0600, root, &log->cmdq_thist_enabled);
	} else {
		debugfs_create_u32("max_clock", 0400, root, &host->f_max);
	}
#endif

	debugfs_create_file("ios", 0400, root, host, &mmc_ios_fops);
	debugfs_create_file("caps", 0600, root, &host->caps, &mmc_caps_fops);
	debugfs_create_file("caps2", 0600, root, &host->caps2,
			    &mmc_caps2_fops);
	debugfs_create_file_unsafe("clock", 0600, root, host,
				   &mmc_clock_fops);

#ifdef CONFIG_MMC_RING_BUFFER
	if (host->osborn_log && of_machine_is_compatible("smartisan,osborn"))
		debugfs_create_file_unsafe("err_state", 0600, root,
					   host->osborn_log, &mmc_osborn_err_state);
	else
#endif
		debugfs_create_file_unsafe("err_state", 0600, root, host,
					   &mmc_err_state);
	debugfs_create_file("err_stats", 0600, root, host,
			    &mmc_err_stats_fops);

#ifdef CONFIG_FAIL_MMC_REQUEST
	if (fail_request)
		setup_fault_attr(&fail_default_attr, fail_request);
	host->fail_mmc_request = fail_default_attr;
	fault_create_debugfs_attr("fail_mmc_request", root,
				  &host->fail_mmc_request);
#endif
}

void mmc_remove_host_debugfs(struct mmc_host *host)
{
	debugfs_remove_recursive(host->debugfs_root);
}

#ifdef CONFIG_MMC_RING_BUFFER
void mmc_osborn_bkops_count(struct mmc_card *card, unsigned int event)
{
	struct mmc_osborn_log *log = card->host->osborn_log;
	unsigned long flags;

	if (!log || event >= ARRAY_SIZE(log->bkops))
		return;
	spin_lock_irqsave(&log->lock, flags);
	if (log->bkops_enabled)
		log->bkops[event]++;
	spin_unlock_irqrestore(&log->lock, flags);
}

static int mmc_bkops_stats_show(struct seq_file *s, void *unused)
{
	struct mmc_host *host = s->private;
	struct mmc_osborn_log *log = host->osborn_log;
	const char *name = mmc_hostname(host);
	unsigned long flags;
	u64 values[ARRAY_SIZE(log->bkops)];
	bool enabled;
	int i;

	spin_lock_irqsave(&log->lock, flags);
	enabled = log->bkops_enabled;
	memcpy(values, log->bkops, sizeof(values));
	spin_unlock_irqrestore(&log->lock, flags);
	if (!enabled)
		return 0;

	seq_printf(s, "%s: bkops statistics:\n", name);
	seq_printf(s, "%s: BKOPS: sent START_BKOPS to device: %llu\n",
		   name, values[MMC_OSB_MANUAL]);
	seq_printf(s, "%s: BKOPS: stopped due to HPI: %llu\n", name, values[MMC_OSB_HPI]);
	seq_printf(s, "%s: BKOPS: sent AUTO_EN set to 1: %llu\n", name, values[MMC_OSB_AUTO_ON]);
	seq_printf(s, "%s: BKOPS: sent AUTO_EN set to 0: %llu\n", name, values[MMC_OSB_AUTO_OFF]);
	for (i = 0; i < 4; i++)
		seq_printf(s, "%s: BKOPS: due to level %d: %llu\n",
			   name, i, values[MMC_OSB_LEVEL + i]);
	return 0;
}

static void mmc_osborn_stats_enable(struct mmc_osborn_log *log, bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&log->lock, flags);
	if (enable)
		memset(log->bkops, 0, sizeof(log->bkops));
	log->bkops_enabled = enable;
	spin_unlock_irqrestore(&log->lock, flags);
}

static ssize_t mmc_bkops_stats_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct mmc_host *host = s->private;
	int val, ret;

	ret = kstrtoint_from_user(buf, count, 0, &val);
	if (ret)
		return ret;
	mmc_osborn_stats_enable(host->osborn_log, !!val);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(mmc_bkops_stats);
#endif

static int mmc_pack_stats_show(struct seq_file *s, void *data)
{
	struct mmc_osborn_card *p = s->private;
	struct mmc_osborn_pack_stats v;
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&p->lock, flags);
	v = p->stats;
	enabled = p->enabled;
	spin_unlock_irqrestore(&p->lock, flags);
	seq_printf(s, "max_packed_writes %u\nmax_packed_reads %u\n",
		   p->max_packed_writes, p->max_packed_reads);
	seq_printf(s, "barrier_support %u\ncache_flush_policy %u\n",
		   p->barrier_support, p->cache_flush_policy);
	seq_printf(s, "enabled %d\nhardware_packing 0\n", enabled);
	seq_printf(s, "write_dispatches %llu\nread_dispatches %llu\nother %llu\n",
		   v.writes, v.reads, v.other);
	seq_printf(s, "cqe %llu\nexcluded %llu\nrandom_breaks %llu\ncandidates %llu\n",
		   v.cqe, v.excluded, v.random, v.eligible);
	return 0;
}

static ssize_t mmc_pack_stats_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct mmc_osborn_card *p = s->private;
	unsigned long flags;
	int value, ret;

	ret = kstrtoint_from_user(buf, count, 0, &value);
	if (ret)
		return ret;
	spin_lock_irqsave(&p->lock, flags);
	if (value)
		memset(&p->stats, 0, sizeof(p->stats));
	WRITE_ONCE(p->enabled, !!value);
	spin_unlock_irqrestore(&p->lock, flags);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(mmc_pack_stats);

void mmc_add_card_debugfs(struct mmc_card *card)
{
	struct mmc_host	*host = card->host;
	struct dentry	*root;

	if (!host->debugfs_root)
		return;

	root = debugfs_create_dir(mmc_card_id(card), host->debugfs_root);
	card->debugfs_root = root;
	if (card->osborn && mmc_card_mmc(card) && card->ext_csd.rev >= 6 &&
	    card->osborn->max_packed_writes >= 3 && card->osborn->max_packed_reads >= 5)
		debugfs_create_file("wr_pack_stats", 0600, root, card->osborn,
				    &mmc_pack_stats_fops);
#ifdef CONFIG_MMC_RING_BUFFER
	if (host->osborn_log && mmc_card_mmc(card) && card->ext_csd.rev >= 5 &&
	    (card->ext_csd.man_bkops_en || card->ext_csd.auto_bkops_en)) {
		mmc_osborn_stats_enable(host->osborn_log, false);
		debugfs_create_file("bkops_stats", 0600, root, host,
				    &mmc_bkops_stats_fops);
	}
#endif

	debugfs_create_x32("state", 0400, root, &card->state);
	debugfs_create_x32("quirks", 0400, root, &card->quirks);
}

void mmc_remove_card_debugfs(struct mmc_card *card)
{
	debugfs_remove_recursive(card->debugfs_root);
	card->debugfs_root = NULL;
}
