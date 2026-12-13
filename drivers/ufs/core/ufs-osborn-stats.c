// SPDX-License-Identifier: GPL-2.0-only
/* Osborn UFS 2.x single-doorbell request statistics. */
#include <linux/blk-mq.h>
#include <linux/debugfs.h>
#include <linux/math64.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <scsi/scsi_cmnd.h>
#include <ufs/ufshcd.h>
#include "ufshcd-priv.h"

enum osb_io_type {
	OSB_ALL, OSB_READ, OSB_WRITE, OSB_URG_READ, OSB_URG_WRITE,
	OSB_FLUSH, OSB_NR_TYPES
};

struct osb_times {
	u64 min, max, sum, count;
};

struct osb_tag_row {
	u64 n[OSB_NR_TYPES];
};

struct osborn_ufs_stats {
	spinlock_t lock;
	bool enabled;
	unsigned long io_mask;
	struct osb_times times[OSB_NR_TYPES];
	struct osb_tag_row tags[32];
};

void osborn_ufs_stats_init(struct ufs_hba *hba)
{
	struct osborn_ufs_stats *st;

	if (!hba->nutrs || hba->nutrs > 32)
		return;
	st = devm_kzalloc(hba->dev, sizeof(*st), GFP_KERNEL);
	if (!st)
		return;
	spin_lock_init(&st->lock);
	to_hba_priv(hba)->osborn_stats = st;
}

/* REQ_PRIO is the block-layer priority hint available in 6.18. */
static enum osb_io_type osb_io_type(struct scsi_cmnd *cmd)
{
	struct request *rq;

	if (!cmd)
		return OSB_ALL;
	rq = scsi_cmd_to_rq(cmd);
	if (blk_rq_is_passthrough(rq))
		return OSB_ALL;
	if (req_op(rq) == REQ_OP_FLUSH || (rq->cmd_flags & REQ_PREFLUSH))
		return OSB_FLUSH;
	if (req_op(rq) == REQ_OP_READ)
		return rq->cmd_flags & REQ_PRIO ? OSB_URG_READ : OSB_READ;
	return rq->cmd_flags & REQ_PRIO ? OSB_URG_WRITE : OSB_WRITE;
}

/* Called with outstanding_lock held, before setting the new doorbell bit. */
void osborn_ufs_stats_issue(struct ufs_hba *hba, unsigned int tag)
{
	struct osborn_ufs_stats *st = to_hba_priv(hba)->osborn_stats;
	enum osb_io_type type;
	unsigned int depth;

	if (!st || tag >= ARRAY_SIZE(st->tags))
		return;
	type = osb_io_type(hba->lrb[tag].cmd);
	guard(spinlock)(&st->lock);
	/* Do not count aborted requests, reused slots or device commands. */
	st->io_mask &= hba->outstanding_reqs & ~BIT(tag);
	depth = hweight_long(st->io_mask);
	if (type != OSB_ALL)
		st->io_mask |= BIT(tag);
	if (!st->enabled)
		return;
	st->tags[tag].n[OSB_ALL]++;
	if (type != OSB_ALL && depth < ARRAY_SIZE(st->tags))
		st->tags[depth].n[type]++;
}

static void osb_record_time(struct osb_times *t, u64 us)
{
	if (!t->count || us < t->min)
		t->min = us;
	if (us > t->max)
		t->max = us;
	t->sum += us;
	t->count++;
}

void osborn_ufs_stats_complete(struct ufs_hba *hba, struct ufshcd_lrb *lrb)
{
	struct osborn_ufs_stats *st = to_hba_priv(hba)->osborn_stats;
	enum osb_io_type type;
	unsigned long flags;
	s64 us;

	if (!st || hba->mcq_enabled)
		return;
	us = ktime_us_delta(lrb->compl_time_stamp, lrb->issue_time_stamp);
	if (us < 0)
		return;
	type = osb_io_type(lrb->cmd);
	spin_lock_irqsave(&st->lock, flags);
	osb_record_time(&st->times[OSB_ALL], us);
	if (type != OSB_ALL)
		osb_record_time(&st->times[type], us);
	spin_unlock_irqrestore(&st->lock, flags);
}

static int osb_tag_stats_show(struct seq_file *s, void *data)
{
	struct osborn_ufs_stats *st = s->private;
	struct osb_tag_row *rows;
	unsigned long flags;
	int i, j;

	rows = kmalloc(sizeof(st->tags), GFP_KERNEL);
	if (!rows)
		return -ENOMEM;
	spin_lock_irqsave(&st->lock, flags);
	if (!st->enabled) {
		spin_unlock_irqrestore(&st->lock, flags);
		seq_puts(s, "ufs statistics are disabled");
		kfree(rows);
		return 0;
	}
	memcpy(rows, st->tags, sizeof(st->tags));
	spin_unlock_irqrestore(&st->lock, flags);

	seq_puts(s, " Tag Stat\t\t | * |  Number of pending reqs upon issue (Q fullness)\n");
	seq_puts(s, " #\tnum uses\t | * | \t #\tAll\tRead\tWrite\tUrg.R\tUrg.W\tFlush\n");
	for (i = 0; i < ARRAY_SIZE(st->tags); i++) {
		u64 sum = 0;

		for (j = 1; j < OSB_NR_TYPES; j++)
			sum += rows[i].n[j];
		if (!sum && !rows[i].n[OSB_ALL])
			continue;
		seq_printf(s, " %d\t %llu\t\t | * | \t %d\t%llu", i,
			   rows[i].n[OSB_ALL], i, sum);
		for (j = 1; j < OSB_NR_TYPES; j++)
			seq_printf(s, "\t%llu", rows[i].n[j]);
		seq_putc(s, '\n');
	}
	kfree(rows);
	return 0;
}

static ssize_t osb_tag_stats_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct osborn_ufs_stats *st = s->private;
	int val, err;

	err = kstrtoint_from_user(buf, count, 0, &val);
	if (err)
		return err;
	guard(spinlock_irqsave)(&st->lock);
	st->enabled = !!val;
	if (val)
		memset(st->tags, 0, sizeof(st->tags));
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(osb_tag_stats);

static int osb_req_stats_show(struct seq_file *s, void *data)
{
	struct osborn_ufs_stats *st = s->private;
	struct osb_times t[OSB_NR_TYPES];
	unsigned long flags;
	int i;

	spin_lock_irqsave(&st->lock, flags);
	memcpy(t, st->times, sizeof(t));
	spin_unlock_irqrestore(&st->lock, flags);
	seq_printf(s, "\t%-10s %-10s %-10s %-10s %-10s %-10s",
		   "All", "Read", "Write", "Read(urg)", "Write(urg)", "Flush");
	seq_puts(s, "\nMin:\t");
	for (i = 0; i < OSB_NR_TYPES; i++)
		seq_printf(s, "%-10llu ", t[i].min);
	seq_puts(s, "\nMax:\t");
	for (i = 0; i < OSB_NR_TYPES; i++)
		seq_printf(s, "%-10llu ", t[i].max);
	seq_puts(s, "\nAvg.:\t");
	for (i = 0; i < OSB_NR_TYPES; i++)
		seq_printf(s, "%-10llu ", t[i].count ?
			   div64_u64(t[i].sum, t[i].count) : 0);
	seq_puts(s, "\nCount:\t");
	for (i = 0; i < OSB_NR_TYPES; i++)
		seq_printf(s, "%-10llu ", t[i].count);
	seq_putc(s, '\n');
	return 0;
}

static ssize_t osb_req_stats_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct osborn_ufs_stats *st = s->private;
	int val, err;

	err = kstrtoint_from_user(buf, count, 0, &val);
	if (err)
		return err;
	guard(spinlock_irqsave)(&st->lock);
	memset(st->times, 0, sizeof(st->times));
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(osb_req_stats);

void osborn_ufs_stats_debugfs(struct ufs_hba *hba)
{
	struct osborn_ufs_stats *st = to_hba_priv(hba)->osborn_stats;

	if (!st || hba->mcq_enabled)
		return;
	debugfs_create_file("tag_stats", 0600, hba->debugfs_root, st,
			    &osb_tag_stats_fops);
	debugfs_create_file("req_stats", 0600, hba->debugfs_root, st,
			    &osb_req_stats_fops);
}
