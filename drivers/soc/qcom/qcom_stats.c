// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2025, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>

#include <linux/soc/qcom/qcom_aoss.h>
#include <linux/soc/qcom/smem.h>
#include <clocksource/arm_arch_timer.h>

#define RPM_DYNAMIC_ADDR	0x14
#define RPM_DYNAMIC_ADDR_MASK	0xFFFF

#define STAT_TYPE_OFFSET	0x0
#define COUNT_OFFSET		0x4
#define LAST_ENTERED_AT_OFFSET	0x8
#define LAST_EXITED_AT_OFFSET	0x10
#define ACCUMULATED_OFFSET	0x18
#define CLIENT_VOTES_OFFSET	0x20

#define DDR_STATS_MAGIC_KEY		0xA1157A75
#define DDR_STATS_MAX_NUM_MODES		20
#define DDR_STATS_MAGIC_KEY_ADDR	0x0
#define DDR_STATS_NUM_MODES_ADDR	0x4
#define DDR_STATS_ENTRY_START_ADDR	0x8

#define DDR_STATS_CP_IDX(data)		FIELD_GET(GENMASK(4, 0), data)
#define DDR_STATS_LPM_NAME(data)	FIELD_GET(GENMASK(7, 0), data)
#define DDR_STATS_TYPE(data)		FIELD_GET(GENMASK(15, 8), data)
#define DDR_STATS_FREQ(data)		FIELD_GET(GENMASK(31, 16), data)

static struct qmp *qcom_stats_qmp;

struct subsystem_data {
	const char *name;
	u32 smem_item;
	u32 pid;
};

static const struct subsystem_data subsystems[] = {
	{ "modem", 605, 1 },
	{ "wpss", 605, 13 },
	{ "adsp", 606, 2 },
	{ "cdsp", 607, 5 },
	{ "cdsp1", 607, 12 },
	{ "gpdsp0", 607, 17 },
	{ "gpdsp1", 607, 18 },
	{ "slpi", 608, 3 },
	{ "gpu", 609, 0 },
	{ "display", 610, 0 },
	{ "adsp_island", 613, 2 },
	{ "slpi_island", 613, 3 },
	{ "apss", 631, QCOM_SMEM_HOST_ANY },
};

struct stats_config {
	size_t stats_offset;
	size_t ddr_stats_offset;
	size_t num_records;
	bool appended_stats_avail;
	bool dynamic_offset;
	bool subsystem_stats_in_smem;
};

struct ddr_stats_entry {
	u32 name;
	u32 count;
	u64 duration;
};

struct stats_data {
	bool appended_stats_avail;
	void __iomem *base;
};

struct sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct appended_stats {
	u32 client_votes;
	u32 reserved[3];
};

static void qcom_print_stats(struct seq_file *s, const struct sleep_stats *stat)
{
	u64 accumulated = stat->accumulated;
	/*
	 * If a subsystem is in sleep when reading the sleep stats adjust
	 * the accumulated sleep duration to show actual sleep time.
	 */
	if (stat->last_entered_at > stat->last_exited_at)
		accumulated += arch_timer_read_counter() - stat->last_entered_at;

	seq_printf(s, "Count: %u\n", stat->count);
	seq_printf(s, "Last Entered At: %llu\n", stat->last_entered_at);
	seq_printf(s, "Last Exited At: %llu\n", stat->last_exited_at);
	seq_printf(s, "Accumulated Duration: %llu\n", accumulated);
}

static int qcom_subsystem_sleep_stats_show(struct seq_file *s, void *unused)
{
	struct subsystem_data *subsystem = s->private;
	struct sleep_stats *stat;

	/* Items are allocated lazily, so lookup pointer each time */
	stat = qcom_smem_get(subsystem->pid, subsystem->smem_item, NULL);
	if (IS_ERR(stat))
		return 0;

	qcom_print_stats(s, stat);

	return 0;
}

static int qcom_soc_sleep_stats_show(struct seq_file *s, void *unused)
{
	struct stats_data *d = s->private;
	void __iomem *reg = d->base;
	struct sleep_stats stat;

	memcpy_fromio(&stat, reg, sizeof(stat));
	qcom_print_stats(s, &stat);

	if (d->appended_stats_avail) {
		struct appended_stats votes;

		memcpy_fromio(&votes, reg + CLIENT_VOTES_OFFSET, sizeof(votes));
		seq_printf(s, "Client Votes: %#x\n", votes.client_votes);
	}

	return 0;
}

static void qcom_ddr_stats_print(struct seq_file *s, struct ddr_stats_entry *data)
{
	u32 cp_idx;

	/*
	 * DDR statistic have two different types of details encoded.
	 * (1) DDR LPM Stats
	 * (2) DDR Frequency Stats
	 *
	 * The name field have details like which type of DDR stat (bits 8:15)
	 * along with other details as explained below
	 *
	 * In case of DDR LPM stat, name field will be encoded as,
	 * Bits	 -  Meaning
	 * 0:7	 -  DDR LPM name, can be of 0xd4, 0xd3, 0x11 and 0xd0.
	 * 8:15	 -  0x0 (indicates its a LPM stat)
	 * 16:31 -  Unused
	 *
	 * In case of DDR FREQ stats, name field will be encoded as,
	 * Bits  -  Meaning
	 * 0:4   -  DDR Clock plan index (CP IDX)
	 * 5:7   -  Unused
	 * 8:15  -  0x1 (indicates its Freq stat)
	 * 16:31 -  Frequency value in Mhz
	 */
	switch (DDR_STATS_TYPE(data->name)) {
	case 0:
		seq_printf(s, "DDR LPM Stat Name:0x%lx\tcount:%u\tDuration (ticks):%llu\n",
			   DDR_STATS_LPM_NAME(data->name), data->count, data->duration);
		break;
	case 1:
		if (!data->count || !DDR_STATS_FREQ(data->name))
			return;

		cp_idx = DDR_STATS_CP_IDX(data->name);
		seq_printf(s, "DDR Freq %luMhz:\tCP IDX:%u\tcount:%u\tDuration (ticks):%llu\n",
			   DDR_STATS_FREQ(data->name), cp_idx, data->count, data->duration);
		break;
	}
}

static int qcom_ddr_stats_show(struct seq_file *s, void *d)
{
	struct ddr_stats_entry data[DDR_STATS_MAX_NUM_MODES];
	void __iomem *reg = (void __iomem *)s->private;
	u32 entry_count;
	int i, ret;

	entry_count = readl_relaxed(reg + DDR_STATS_NUM_MODES_ADDR);
	if (entry_count > DDR_STATS_MAX_NUM_MODES)
		return -EINVAL;

	if (qcom_stats_qmp) {
		/*
		 * Recent SoCs (SM8450 onwards) do not have duration field
		 * populated from boot up onwards for both DDR LPM Stats
		 * and DDR Frequency Stats.
		 *
		 * Send QMP message to Always on processor which will
		 * populate duration field into MSG RAM area.
		 *
		 * Sent every time to read latest data.
		 */
		ret = qmp_send(qcom_stats_qmp, "{class: ddr, action: freqsync}");
		if (ret)
			return ret;
	}

	reg += DDR_STATS_ENTRY_START_ADDR;
	memcpy_fromio(data, reg, sizeof(struct ddr_stats_entry) * entry_count);

	for (i = 0; i < entry_count; i++)
		qcom_ddr_stats_print(s, &data[i]);

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(qcom_soc_sleep_stats);
DEFINE_SHOW_ATTRIBUTE(qcom_subsystem_sleep_stats);
DEFINE_SHOW_ATTRIBUTE(qcom_ddr_stats);

static void qcom_create_ddr_stat_files(struct dentry *root, void __iomem *reg,
				       const struct stats_config *config)
{
	u32 key;

	if (!config->ddr_stats_offset)
		return;

	key = readl_relaxed(reg + config->ddr_stats_offset + DDR_STATS_MAGIC_KEY_ADDR);
	if (key == DDR_STATS_MAGIC_KEY)
		debugfs_create_file("ddr_stats", 0400, root,
				    (__force void *)reg + config->ddr_stats_offset,
				    &qcom_ddr_stats_fops);
}

/*
 * Osborn firmware pointers are offsets from 0x200000. The shared RAM
 * slice already mapped by the sleep-stats driver begins at 0x290000.
 * Validate complete ranges before dereferencing a firmware pointer.
 */
#define OSBORN_RPM_START	0x290000
#define OSBORN_RPM_OFFSET	0x90000
#define OSBORN_RPM_HZ		19200000
#define OSBORN_RPM_RAIL		0x0c
#define OSBORN_RPM_ULOG		0x18
#define OSBORN_RPM_HEAP		0x1c

static void __iomem *osborn_rpm_data(void __iomem *reg, u32 addr, u32 bytes)
{
	if (!IS_ALIGNED(addr, 4) || addr < OSBORN_RPM_OFFSET + 0x20 ||
	    bytes > SZ_64K || addr - OSBORN_RPM_OFFSET > SZ_64K - bytes)
		return NULL;

	return reg + (addr - OSBORN_RPM_OFFSET);
}

struct msm_rpm_stats_data_v2 {
	struct sleep_stats stats;
	struct appended_stats votes;
};

static_assert(sizeof(struct msm_rpm_stats_data_v2) == 48);
static_assert(offsetof(struct msm_rpm_stats_data_v2, votes) == 32);

static void __iomem *osborn_rpm_sleep_data(void __iomem *reg)
{
	return osborn_rpm_data(reg, readl(reg + RPM_DYNAMIC_ADDR),
			       2 * sizeof(struct msm_rpm_stats_data_v2));
}

static void qcom_create_soc_sleep_stat_files(struct dentry *root, void __iomem *reg,
					     struct stats_data *d,
					     const struct stats_config *config)
{
	char stat_type[sizeof(u32) + 1] = {0};
	size_t stats_offset = config->stats_offset;
	u32 offset = 0, type;
	int i, j;

	/*
	 * On RPM targets, stats offset location is dynamic and changes from target
	 * to target and sometimes from build to build for same target.
	 *
	 * In such cases the dynamic address is present at 0x14 offset from base
	 * address in devicetree. The last 16bits indicates the stats_offset.
	 */
	if (config->dynamic_offset) {
		if (of_machine_is_compatible("smartisan,osborn")) {
			void __iomem *base = osborn_rpm_sleep_data(reg);

			if (!base)
				return;
			stats_offset = base - reg;
		} else {
			stats_offset = readl(reg + RPM_DYNAMIC_ADDR) & RPM_DYNAMIC_ADDR_MASK;
		}
	}

	for (i = 0; i < config->num_records; i++) {
		d[i].base = reg + offset + stats_offset;

		/*
		 * Read the low power mode name and create debugfs file for it.
		 * The names read could be of below,
		 * (may change depending on low power mode supported).
		 * For rpmh-sleep-stats: "aosd", "cxsd" and "ddr".
		 * For rpm-sleep-stats: "vmin" and "vlow".
		 */
		type = readl(d[i].base);
		for (j = 0; j < sizeof(u32); j++) {
			stat_type[j] = type & 0xff;
			type = type >> 8;
		}
		strim(stat_type);
		debugfs_create_file(stat_type, 0400, root, &d[i],
				    &qcom_soc_sleep_stats_fops);

		offset += sizeof(struct sleep_stats);
		if (d[i].appended_stats_avail)
			offset += sizeof(struct appended_stats);
	}
}

static void qcom_create_subsystem_stat_files(struct dentry *root,
					     const struct stats_config *config)
{
	int i;

	if (!config->subsystem_stats_in_smem)
		return;

	for (i = 0; i < ARRAY_SIZE(subsystems); i++)
		debugfs_create_file(subsystems[i].name, 0400, root, (void *)&subsystems[i],
				    &qcom_subsystem_sleep_stats_fops);
}

/* The original millisecond figures are truncated to whole seconds first. */
static int osborn_rpm_format(void __iomem *reg, char *buf, size_t size, bool system)
{
	struct msm_rpm_stats_data_v2 rows[2];
	const char *indent = system ? "\t" : "";
	void __iomem *data;
	int i, len = 0;

	data = osborn_rpm_sleep_data(reg);
	if (!data)
		return -ENODATA;

	memcpy_fromio(rows, data, sizeof(rows));
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		struct sleep_stats *st = &rows[i].stats;
		u64 now = arch_timer_read_counter();
		u64 start = st->last_entered_at;
		u64 end = st->last_exited_at;
		char name[5] = {};

		memcpy(name, &st->stat_type, sizeof(st->stat_type));
		len += scnprintf(buf + len, size - len,
				 "RPM Mode:%s\n\t%scount:%d\n%stime in last mode(msec):%llu\n"
				 "%stime since last mode(sec):%llu\n%sactual last sleep(msec):%llu\n"
				 "%sclient votes: %#010x\n\n", name, system ? "" : " ",
				 st->count, indent,
				 div_u64(end >= start ? end - start : 0, OSBORN_RPM_HZ) * 1000,
				 indent, div_u64(now >= end ? now - end : 0, OSBORN_RPM_HZ),
				 indent, div_u64(st->accumulated, OSBORN_RPM_HZ) * 1000,
				 indent, rows[i].votes.client_votes);
	}
	return len;
}

static int osborn_rpm_sleep_show(struct seq_file *s, void *unused)
{
	char buf[512];
	int len = osborn_rpm_format((void __iomem *)s->private, buf, sizeof(buf), false);

	if (len < 0)
		return len;
	seq_write(s, buf, len);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_rpm_sleep);

static int osborn_rpm_heap_show(struct seq_file *s, void *unused)
{
	void __iomem *reg = (void __iomem *)s->private;

	seq_printf(s, "RPM FREE HEAP SPACE is 0x%x Bytes\n", readl(reg + OSBORN_RPM_HEAP));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_rpm_heap);

struct msm_rpm_rail_type {
	u32 rail, num_corners, current_corner, last_entered;
};

struct msm_rpm_rail_corner {
	u64 time;
	u32 corner, reserved;
};

static_assert(sizeof(struct msm_rpm_rail_type) == 16);
static_assert(sizeof(struct msm_rpm_rail_corner) == 16);

static int osborn_rpm_rail_show(struct seq_file *s, void *unused)
{
	void __iomem *reg = (void __iomem *)s->private;
	struct {
		u32 num_rails, reserved;
		u8 entries[SZ_256 - 8];
	} snapshot;
	struct msm_rpm_rail_type rail;
	struct msm_rpm_rail_corner corner;
	u32 i, j, pos = 0;
	void __iomem *data;
	char name[5] = {};

	data = osborn_rpm_data(reg, readl(reg + OSBORN_RPM_RAIL), sizeof(snapshot));
	if (!data)
		return -ENODATA;
	memcpy_fromio(&snapshot, data, sizeof(snapshot));
	if (snapshot.num_rails > sizeof(snapshot.entries) / sizeof(rail))
		return -EINVAL;
	seq_printf(s, "Number of Rails:%u\n", snapshot.num_rails);
	for (i = 0; i < snapshot.num_rails; i++) {
		if (sizeof(snapshot.entries) - pos < sizeof(rail))
			return -EINVAL;
		memcpy(&rail, snapshot.entries + pos, sizeof(rail));
		pos += sizeof(rail);
		if (rail.num_corners > (sizeof(snapshot.entries) - pos) / sizeof(corner))
			return -EINVAL;
		memcpy(name, &rail.rail, sizeof(rail.rail));
		seq_printf(s, "\trail:%-2s \tnum_corners:%-2u current_corner:%-2u last_entered:%-8u\n",
			   name, rail.num_corners, rail.current_corner, rail.last_entered);
		for (j = 0; j < rail.num_corners; j++) {
			memcpy(&corner, snapshot.entries + pos, sizeof(corner));
			pos += sizeof(corner);
			memcpy(name, &corner.corner, sizeof(corner.corner));
			seq_printf(s, "\t\tcorner:%-5s time:%-16llu\n", name, corner.time);
		}
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_rpm_rail);

/* ULog v0x1000. Each reader tracks its own cursor and partial reads. */
struct osborn_rpm_log {
	struct mutex lock;
	void __iomem *header;
	void __iomem *ring;
	u32 size;
	u32 cursor;
	loff_t pos;
	size_t len;
	char text[];
};

static int osborn_rpm_log_open(struct inode *inode, struct file *file)
{
	void __iomem *reg = (void __iomem *)inode->i_private;
	struct osborn_rpm_log *log;
	void __iomem *header, *ring;
	u32 size;

	header = osborn_rpm_data(reg, readl(reg + OSBORN_RPM_ULOG), 0x40);
	if (!header || readl(header + 4) != 0x1000)
		return -ENODATA;
	size = readl(header + 0x28);
	if (size < 4 || size > SZ_16K || !is_power_of_2(size) ||
	    readl(header + 0x2c) != size - 1)
		return -EINVAL;
	ring = osborn_rpm_data(reg, readl(header + 0x24), size);
	if (!ring)
		return -EINVAL;

	log = kvzalloc(struct_size(log, text, 6 * size + 3), GFP_KERNEL);
	if (!log)
		return -ENOMEM;
	mutex_init(&log->lock);
	log->header = header;
	log->ring = ring;
	log->size = size;
	log->cursor = readl(header + 0x3c);
	file->private_data = log;
	return nonseekable_open(inode, file);
}

/* Consume at most one ring per refill, even when the writer stays busy. */
static int osborn_rpm_log_refill(struct osborn_rpm_log *log)
{
	u32 tail = readl(log->header + 0x38);
	u32 head = readl(log->header + 0x3c);
	u32 mask = log->size - 1;
	u32 pos = 0;

	if (!IS_ALIGNED(tail | head | log->cursor, 4))
		return -EINVAL;
	if (tail - head > log->size)
		return -EAGAIN;
	if (tail - log->cursor > tail - head)
		log->cursor = head;

	while (tail != log->cursor) {
		u32 len, i, word = 0, old = pos;
		u32 check_tail, check_head;

		len = readl(log->ring + (log->cursor & mask)) >> 16;
		if (len < 4)
			break;
		/* Stock ULog caps the final message at the published tail. */
		if (len > tail - log->cursor)
			len = tail - log->cursor;
		log->text[pos++] = '-';
		log->text[pos++] = ' ';
		for (i = 0; i < len - 4; i++) {
			if (IS_ALIGNED(i, 4))
				word = readl(log->ring + ((log->cursor + 4 + i) & mask));
			pos += scnprintf(log->text + pos, 7, "0x%02X, ", word & 0xff);
			word >>= 8;
		}
		log->text[pos++] = '\n';

		/* The producer may have overwritten the message during the copy. */
		check_tail = readl(log->header + 0x38);
		check_head = readl(log->header + 0x3c);
		if (!IS_ALIGNED(check_tail | check_head, 4) ||
		    check_tail - check_head > log->size ||
		    check_tail - log->cursor > check_tail - check_head) {
			pos = old;
			break;
		}
		log->cursor += ALIGN(len, 4);
	}

	if (!pos)
		return -EAGAIN;
	log->pos = 0;
	log->len = pos;
	return 0;
}

static ssize_t osborn_rpm_log_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct osborn_rpm_log *log = file->private_data;
	int ret;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&log->lock))
		return -ERESTARTSYS;
	while (log->pos == log->len) {
		if (d_unlinked(file_dentry(file))) {
			ret = -ENODEV;
			goto out;
		}
		ret = osborn_rpm_log_refill(log);
		if (!ret)
			break;
		if (ret != -EAGAIN || file->f_flags & O_NONBLOCK)
			goto out;
		if (msleep_interruptible(50)) {
			ret = -ERESTARTSYS;
			goto out;
		}
	}
	ret = simple_read_from_buffer(buf, count, &log->pos, log->text, log->len);
out:
	mutex_unlock(&log->lock);
	return ret;
}

static int osborn_rpm_log_release(struct inode *inode, struct file *file)
{
	kvfree(file->private_data);
	return 0;
}

static const struct file_operations osborn_rpm_log_fops = {
	.owner = THIS_MODULE,
	.open = osborn_rpm_log_open,
	.read = osborn_rpm_log_read,
	.release = osborn_rpm_log_release,
};

#if IS_BUILTIN(CONFIG_QCOM_STATS) && IS_ENABLED(CONFIG_PM)
struct osborn_rpm_attr {
	struct kobj_attribute attr;
	struct kobject *kobj;
	void __iomem *reg;
};

static ssize_t osborn_rpm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct osborn_rpm_attr *rpm = container_of(attr, struct osborn_rpm_attr, attr);

	return osborn_rpm_format(rpm->reg, buf, PAGE_SIZE, false);
}

static void osborn_rpm_sysfs_remove(void *data)
{
	struct osborn_rpm_attr *rpm = data;

	sysfs_remove_file(rpm->kobj, &rpm->attr.attr);
	kobject_put(rpm->kobj);
}

static void osborn_rpm_sysfs_add(struct device *dev, void __iomem *reg)
{
	struct osborn_rpm_attr *rpm;

	if (!power_kobj)
		return;
	rpm = devm_kzalloc(dev, sizeof(*rpm), GFP_KERNEL);
	if (!rpm)
		return;
	rpm->reg = reg;
	rpm->kobj = kobject_create_and_add("system_sleep", power_kobj);
	if (!rpm->kobj)
		return;
	sysfs_attr_init(&rpm->attr.attr);
	rpm->attr.attr.name = "stats";
	rpm->attr.attr.mode = 0444;
	rpm->attr.show = osborn_rpm_show;
	if (sysfs_create_file(rpm->kobj, &rpm->attr.attr)) {
		kobject_put(rpm->kobj);
		return;
	}
	if (devm_add_action_or_reset(dev, osborn_rpm_sysfs_remove, rpm))
		dev_warn(dev, "failed to retain RPM sleep statistics\n");
}
#endif

static void osborn_rpm_remove(void *data)
{
	debugfs_remove(data);
}

/* Stock system_stats concatenates sleep modes and master records. */
struct osborn_rpm_master {
	u32 active_cores, shutdowns;
	u64 shutdown_req, wakeup_ind, bringup_req, bringup_ack;
	u32 wakeup_reason, sleep_duration, wake_duration, xo_count;
	u64 xo_enter, xo_exit, xo_total;
};

static_assert(sizeof(struct osborn_rpm_master) == 80);
static_assert(offsetof(struct osborn_rpm_master, xo_enter) == 56);

struct osborn_system_stats {
	void __iomem *reg;
	void __iomem *masters[5];
	const char *names[5];
};

static int osborn_system_show(struct seq_file *s, void *unused)
{
	struct osborn_system_stats *data = s->private;
	struct osborn_rpm_master st;
	char buf[512];
	int i, len;

	len = osborn_rpm_format(data->reg, buf, sizeof(buf), true);
	if (len < 0)
		return len;
	seq_write(s, buf, len);
	for (i = 0; i < ARRAY_SIZE(data->masters); i++) {
		memcpy_fromio(&st, data->masters[i], sizeof(st));
		seq_printf(s, "%s\n", data->names[i]);
		seq_printf(s, "\tShutdown Request:0x%llX\n", st.shutdown_req);
		seq_printf(s, "\tWakeup interrupt:0x%llX\n", st.wakeup_ind);
		seq_printf(s, "\tBringup Req::0x%llX\n", st.bringup_req);
		seq_printf(s, "\tBringup Ack:0x%llX\n", st.bringup_ack);
		seq_printf(s, "\tLast XO Entry:0x%llX\n", st.xo_enter);
		seq_printf(s, "\tLast XO Exit:0x%llX\n", st.xo_exit);
		seq_printf(s, "\tAccumulated XO duration:0x%llX\n", st.xo_total);
		seq_printf(s, "\tLast sleep transition duration:0x%x\n", st.sleep_duration);
		seq_printf(s, "\tLast wake transition duration:0x%x\n", st.wake_duration);
		seq_printf(s, "\tXO Count:0x%x\n", st.xo_count);
		seq_printf(s, "\tWakeup Reason:0x%s\n", st.wakeup_reason ? "Sched" : "Rude");
		seq_printf(s, "\tNum Shutdowns:0x%x\n", st.shutdowns);
		seq_printf(s, "\tActive Cores:0x%x\n", st.active_cores);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_system);

static void osborn_system_add(struct device *dev, void __iomem *reg)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "qcom,rpm-master-stats");
	struct osborn_system_stats *data;
	struct dentry *file;
	struct resource res;
	int i;

	if (!np || !of_device_is_available(np) ||
	    of_property_count_strings(np, "qcom,master-names") != ARRAY_SIZE(data->names) ||
	    of_count_phandle_with_args(np, "qcom,rpm-msg-ram", NULL) != ARRAY_SIZE(data->masters))
		return;
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return;
	data->reg = reg;

	for (i = 0; i < ARRAY_SIZE(data->masters); i++) {
		struct device_node *slot __free(device_node) =
			of_parse_phandle(np, "qcom,rpm-msg-ram", i);

		if (!slot || of_address_to_resource(slot, 0, &res) ||
		    res.start != 0x778150 + i * SZ_4K ||
		    resource_size(&res) != sizeof(struct osborn_rpm_master))
			return;
		if (of_property_read_string_index(np, "qcom,master-names", i, &data->names[i]))
			return;
		data->masters[i] = devm_ioremap(dev, res.start, resource_size(&res));
		if (!data->masters[i])
			return;
	}
	file = debugfs_create_file("system_stats", 0444, NULL, data, &osborn_system_fops);
	if (!IS_ERR_OR_NULL(file) && devm_add_action_or_reset(dev, osborn_rpm_remove, file))
		dev_warn(dev, "failed to retain system_stats\n");
}

static void osborn_rpm_add(struct device *dev, void __iomem *reg)
{
	static const struct {
		const char *name;
		const struct file_operations *ops;
	} files[] = {
		{ "rpm_stats", &osborn_rpm_sleep_fops },
		{ "rpm_heap", &osborn_rpm_heap_fops },
		{ "rpm_rail_stats", &osborn_rpm_rail_fops },
		{ "rpm_log", &osborn_rpm_log_fops },
	};
	struct dentry *file;
	int i;

#if IS_BUILTIN(CONFIG_QCOM_STATS) && IS_ENABLED(CONFIG_PM)
	osborn_rpm_sysfs_add(dev, reg);
#endif
	osborn_system_add(dev, reg);
	for (i = 0; i < ARRAY_SIZE(files); i++) {
		if (files[i].ops == &osborn_rpm_rail_fops && !readl(reg + OSBORN_RPM_RAIL))
			continue;
		file = debugfs_create_file(files[i].name, 0444, NULL,
					   (void __force *)reg, files[i].ops);
		if (!IS_ERR_OR_NULL(file) && devm_add_action_or_reset(dev, osborn_rpm_remove, file))
			dev_warn(dev, "failed to retain %s\n", files[i].name);
	}
}

static int qcom_stats_probe(struct platform_device *pdev)
{
	void __iomem *reg;
	struct dentry *root;
	const struct stats_config *config;
	struct stats_data *d;
	struct resource *res;
	int i;

	config = device_get_match_data(&pdev->dev);
	if (!config)
		return -ENODEV;

	reg = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(reg))
		return -ENOMEM;

	if (of_machine_is_compatible("smartisan,osborn") && config->dynamic_offset &&
	    (res->start != OSBORN_RPM_START || resource_size(res) != SZ_64K))
		return dev_err_probe(&pdev->dev, -EINVAL, "unexpected RPM shared RAM window\n");

	d = devm_kcalloc(&pdev->dev, config->num_records,
			 sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	for (i = 0; i < config->num_records; i++)
		d[i].appended_stats_avail = config->appended_stats_avail;
	/*
	 * QMP is used for DDR stats syncing to MSG RAM for recent SoCs (SM8450 onwards).
	 * The prior SoCs do not need QMP handle as the required stats are already present
	 * in MSG RAM, provided the DDR_STATS_MAGIC_KEY matches.
	 */
	qcom_stats_qmp = qmp_get(&pdev->dev);
	if (IS_ERR(qcom_stats_qmp)) {
		/* We ignore error if QMP is not defined/needed */
		if (!of_property_present(pdev->dev.of_node, "qcom,qmp"))
			qcom_stats_qmp = NULL;
		else if (PTR_ERR(qcom_stats_qmp) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		else
			return PTR_ERR(qcom_stats_qmp);
	}

	root = debugfs_create_dir("qcom_stats", NULL);

	qcom_create_subsystem_stat_files(root, config);
	qcom_create_soc_sleep_stat_files(root, reg, d, config);
	qcom_create_ddr_stat_files(root, reg, config);
	if (of_machine_is_compatible("smartisan,osborn") && config->dynamic_offset)
		osborn_rpm_add(&pdev->dev, reg);

	platform_set_drvdata(pdev, root);

	device_set_pm_not_required(&pdev->dev);

	return 0;
}

static void qcom_stats_remove(struct platform_device *pdev)
{
	struct dentry *root = platform_get_drvdata(pdev);

	debugfs_remove_recursive(root);
}

static const struct stats_config rpm_data = {
	.stats_offset = 0,
	.num_records = 2,
	.appended_stats_avail = true,
	.dynamic_offset = true,
	.subsystem_stats_in_smem = false,
};

/* Older RPM firmwares have the stats at a fixed offset instead */
static const struct stats_config rpm_data_dba0 = {
	.stats_offset = 0xdba0,
	.num_records = 2,
	.appended_stats_avail = true,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = false,
};

static const struct stats_config rpmh_data_sdm845 = {
	.stats_offset = 0x48,
	.num_records = 2,
	.appended_stats_avail = false,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = true,
};

static const struct stats_config rpmh_data = {
	.stats_offset = 0x48,
	.ddr_stats_offset = 0xb8,
	.num_records = 3,
	.appended_stats_avail = false,
	.dynamic_offset = false,
	.subsystem_stats_in_smem = true,
};

static const struct of_device_id qcom_stats_table[] = {
	{ .compatible = "qcom,apq8084-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8226-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8916-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,msm8974-rpm-stats", .data = &rpm_data_dba0 },
	{ .compatible = "qcom,rpm-stats", .data = &rpm_data },
	{ .compatible = "qcom,rpmh-stats", .data = &rpmh_data },
	{ .compatible = "qcom,sdm845-rpmh-stats", .data = &rpmh_data_sdm845 },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_stats_table);

static struct platform_driver qcom_stats = {
	.probe = qcom_stats_probe,
	.remove = qcom_stats_remove,
	.driver = {
		.name = "qcom_stats",
		.of_match_table = qcom_stats_table,
	},
};

static int __init qcom_stats_init(void)
{
	return platform_driver_register(&qcom_stats);
}
late_initcall(qcom_stats_init);

static void __exit qcom_stats_exit(void)
{
	platform_driver_unregister(&qcom_stats);
}
module_exit(qcom_stats_exit)

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. (QTI) Stats driver");
MODULE_LICENSE("GPL v2");
