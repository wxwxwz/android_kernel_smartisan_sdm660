/*
 * Copyright (c) 2015-2016, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/sort.h>
#include <linux/oom.h>
#include <linux/sched.h>
#include <linux/rcupdate.h>
#include <linux/notifier.h>
#include <linux/vmpressure_notifier.h>
#include <linux/process_reclaim.h>
#include <linux/ctype.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/pagewalk.h>
#include <linux/hugetlb.h>
#include "internal.h"
#include "osborn_reclaim.h"

#define CREATE_TRACE_POINTS
#include <trace/events/process_reclaim.h>

#define MAX_SWAP_TASKS SWAP_CLUSTER_MAX

static void swap_fn(struct work_struct *work);
static DECLARE_WORK(swap_work, swap_fn);

/* User knob to enable/disable process reclaim feature */
static int enable_process_reclaim;
module_param_named(enable_process_reclaim, enable_process_reclaim, int,
	S_IRUGO | S_IWUSR);

/* The max number of pages tried to be reclaimed in a single run */
static int per_swap_size = SWAP_CLUSTER_MAX * 32;
module_param_named(per_swap_size, per_swap_size, int, S_IRUGO | S_IWUSR);

static int reclaim_avg_efficiency;
module_param_named(reclaim_avg_efficiency, reclaim_avg_efficiency,
			int, S_IRUGO);

/* The vmpressure region where process reclaim operates */
static unsigned long pressure_min = 50;
static unsigned long pressure_max = 90;
module_param_named(pressure_min, pressure_min, ulong, S_IRUGO | S_IWUSR);
module_param_named(pressure_max, pressure_max, ulong, S_IRUGO | S_IWUSR);

static short min_score_adj = 360;
module_param_named(min_score_adj, min_score_adj, short,
	S_IRUGO | S_IWUSR);

/*
 * Scheduling process reclaim workqueue unecessarily
 * when the reclaim efficiency is low does not make
 * sense. We try to detect a drop in efficiency and
 * disable reclaim for a time period. This period and the
 * period for which we monitor a drop in efficiency is
 * defined by swap_eff_win. swap_opt_eff is the optimal
 * efficincy used as theshold for this.
 */
static int swap_eff_win = 2;
module_param_named(swap_eff_win, swap_eff_win, int, S_IRUGO | S_IWUSR);

static int swap_opt_eff = 50;
module_param_named(swap_opt_eff, swap_opt_eff, int, S_IRUGO | S_IWUSR);

static atomic_t skip_reclaim = ATOMIC_INIT(0);
/* Not atomic since only a single instance of swap_fn run at a time */
static int monitor_eff;

struct selected_task {
	struct task_struct *p;
	int tasksize;
	short oom_score_adj;
};

static int selected_cmp(const void *a, const void *b)
{
	const struct selected_task *x = a;
	const struct selected_task *y = b;
	return (x->tasksize > y->tasksize) - (x->tasksize < y->tasksize);
}

static int reclaim_pmd(pmd_t *pmd, unsigned long addr, unsigned long end,
		       struct mm_walk *walk)
{
	struct reclaim_param *rp = walk->private;
	struct vm_area_struct *vma = rp->vma;
	LIST_HEAD(batch);

	walk->action = ACTION_CONTINUE;
	split_huge_pmd(vma, pmd, addr);
	while (addr < end && rp->nr_to_reclaim) {
		unsigned long isolated = 0;
		spinlock_t *ptl;
		pte_t *start, *pte;

		if (fatal_signal_pending(current))
			return -EINTR;
		start = pte_offset_map_lock(vma->vm_mm, pmd, addr, &ptl);
		if (!start)
			break;
		pte = start;
		while (addr < end && isolated < SWAP_CLUSTER_MAX) {
			unsigned long pos = addr;
			pte_t entry = ptep_get(pte);
			struct folio *folio;
			unsigned long nr;

			addr += PAGE_SIZE;
			pte++;
			if (!pte_present(entry))
				continue;
			folio = vm_normal_folio(vma, pos, entry);
			if (!folio || folio_test_unevictable(folio))
				continue;
			nr = folio_nr_pages(folio);
			if (nr > 1 && (folio_page(folio, 0) != pte_page(entry) ||
				       nr > (end - pos) / PAGE_SIZE))
				continue;
			if (!folio_isolate_lru(folio))
				continue;
			list_add(&folio->lru, &batch);
			isolated += nr;
		}
		pte_unmap_unlock(start, ptl);
		if (isolated) {
			unsigned long reclaimed;

			rp->nr_scanned += isolated;
			if (osborn_reclaim)
				reclaimed = osborn_reclaim_pages(&batch, vma);
			else
				reclaimed = reclaim_pages(&batch);
			rp->nr_reclaimed += reclaimed;
			rp->nr_to_reclaim -= min(rp->nr_to_reclaim, reclaimed);
		}
		cond_resched();
	}
	return 0;
}

static const struct mm_walk_ops reclaim_ops = {
	.pmd_entry = reclaim_pmd,
	.walk_lock = PGWALK_RDLOCK,
};

enum reclaim_kind { RECLAIM_ANON, RECLAIM_FILE, RECLAIM_ALL };

static int reclaim_mm_range(struct mm_struct *mm, enum reclaim_kind kind,
			    unsigned long start, unsigned long end,
			    struct reclaim_param *rp)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, start);
	int ret = 0;

	if (start >= end)
		return 0;
	if (mmap_read_lock_killable(mm))
		return -EINTR;
	for_each_vma_range(vmi, vma, end) {
		if (!rp->nr_to_reclaim)
			break;
		if (is_vm_hugetlb_page(vma) ||
		    (vma->vm_flags & (VM_LOCKED | VM_PFNMAP | VM_IO)))
			continue;
		if ((kind == RECLAIM_ANON && vma->vm_file) ||
		    (kind == RECLAIM_FILE && !vma->vm_file))
			continue;
		rp->vma = vma;
		ret = walk_page_range_vma(vma, max(start, vma->vm_start),
					  min(end, vma->vm_end), &reclaim_ops, rp);
		rp->vma = NULL;
		if (ret)
			break;
	}
	mmap_read_unlock(mm);
	return ret;
}

static int reclaim_size(char *token, unsigned long *out)
{
	size_t len = strlen(token);
	unsigned int shift = 0;
	unsigned long value;

	if (!len || !isdigit(*token))
		return -EINVAL;
	switch (tolower(token[len - 1])) {
	case 'e': shift = 60; break;
	case 'p': shift = 50; break;
	case 't': shift = 40; break;
	case 'g': shift = 30; break;
	case 'm': shift = 20; break;
	case 'k': shift = 10; break;
	}
	/* A hexadecimal address can legitimately end in E. */
	if (shift == 60 && len > 2 && !strncasecmp(token, "0x", 2))
		shift = 0;
	if (shift)
		token[len - 1] = 0;
	if (kstrtoul(token, 0, &value) || check_shl_overflow(value, shift, out))
		return -EINVAL;
	return 0;
}

static int parse_reclaim(char *cmd, enum reclaim_kind *kind,
			 unsigned long *start, unsigned long *end)
{
	char *token;
	unsigned long len;

	*start = 0;
	*end = ULONG_MAX;
	*kind = RECLAIM_ALL;
	if (!strcmp(cmd, "anon"))
		*kind = RECLAIM_ANON;
	else if (!strcmp(cmd, "file"))
		*kind = RECLAIM_FILE;
	else if (strcmp(cmd, "all")) {
		token = strsep(&cmd, " \t");
		if (!cmd || reclaim_size(token, start) || !PAGE_ALIGNED(*start))
			return -EINVAL;
		if (reclaim_size(skip_spaces(cmd), &len) ||
		    len > ULONG_MAX - (PAGE_SIZE - 1))
			return -EINVAL;
		if (check_add_overflow(*start, (unsigned long)PAGE_ALIGN(len), end))
			return -EINVAL;
	}
	return 0;
}

int process_reclaim_write(struct mm_struct *mm, char *command)
{
	struct reclaim_param rp = { .nr_to_reclaim = ULONG_MAX };
	enum reclaim_kind kind;
	unsigned long start, end;
	int ret;

	ret = parse_reclaim(strim(command), &kind, &start, &end);
	if (ret)
		return ret;
	return reclaim_mm_range(mm, kind, start, end, &rp);
}

struct reclaim_param reclaim_task_anon(struct task_struct *task, int nr_to_reclaim)
{
	struct reclaim_param rp = {};
	struct mm_struct *mm;

	if (nr_to_reclaim <= 0)
		return rp;

	rp.nr_to_reclaim = nr_to_reclaim;
	mm = get_task_mm(task);
	if (mm) {
		reclaim_mm_range(mm, RECLAIM_ANON, 0, ULONG_MAX, &rp);
		mmput(mm);
	}
	return rp;
}

static void swap_fn(struct work_struct *work)
{
	struct task_struct *tsk;
	struct reclaim_param rp;

	/* Pick the best MAX_SWAP_TASKS tasks in terms of anon size */
	struct selected_task selected[MAX_SWAP_TASKS] = {{0, 0, 0},};
	int si = 0;
	int i;
	int tasksize;
	unsigned long total_sz = 0;
	unsigned long total_scan = 0;
	unsigned long total_reclaimed = 0;
	int nr_to_reclaim;
	int efficiency;
	int budget = READ_ONCE(per_swap_size);

	if (budget <= 0 || !READ_ONCE(enable_process_reclaim))
		return;

	rcu_read_lock();
	for_each_process(tsk) {
		struct task_struct *p;
		short oom_score_adj;

		if (tsk->flags & PF_KTHREAD)
			continue;

		if (tsk_is_oom_victim(tsk))
			continue;

		p = find_lock_task_mm(tsk);
		if (!p)
			continue;

		oom_score_adj = READ_ONCE(p->signal->oom_score_adj);
		if (oom_score_adj < READ_ONCE(min_score_adj)) {
			task_unlock(p);
			continue;
		}

		tasksize = min_t(unsigned long, get_mm_counter(p->mm, MM_ANONPAGES), INT_MAX);
		task_unlock(p);

		if (tasksize <= 0)
			continue;

		if (si == MAX_SWAP_TASKS) {
			sort(&selected[0], MAX_SWAP_TASKS,
					sizeof(struct selected_task),
					&selected_cmp, NULL);
			if (tasksize < selected[0].tasksize)
				continue;
			selected[0].p = p;
			selected[0].oom_score_adj = oom_score_adj;
			selected[0].tasksize = tasksize;
		} else {
			selected[si].p = p;
			selected[si].oom_score_adj = oom_score_adj;
			selected[si].tasksize = tasksize;
			si++;
		}
	}

	for (i = 0; i < si; i++)
		total_sz += selected[i].tasksize;

	/* Skip reclaim if total size is too less */
	if (total_sz < SWAP_CLUSTER_MAX) {
		rcu_read_unlock();
		return;
	}

	for (i = 0; i < si; i++)
		get_task_struct(selected[i].p);

	rcu_read_unlock();

	while (si--) {
		nr_to_reclaim =
			div64_u64((u64)selected[si].tasksize * budget, total_sz);
		/* scan atleast a page */
		if (!nr_to_reclaim)
			nr_to_reclaim = 1;

		rp = reclaim_task_anon(selected[si].p, nr_to_reclaim);

		trace_process_reclaim(selected[si].tasksize,
				selected[si].oom_score_adj, rp.nr_scanned,
				rp.nr_reclaimed, budget, total_sz,
				nr_to_reclaim);
		total_scan += rp.nr_scanned;
		total_reclaimed += rp.nr_reclaimed;
		put_task_struct(selected[si].p);
	}

	if (total_scan) {
		efficiency = (total_reclaimed * 100) / total_scan;

		if (efficiency < READ_ONCE(swap_opt_eff)) {
			int window = READ_ONCE(swap_eff_win);

			if (window > 0 && ++monitor_eff >= window) {
				atomic_set(&skip_reclaim, window);
				monitor_eff = 0;
			}
		} else {
			monitor_eff = 0;
		}

		reclaim_avg_efficiency =
			(efficiency + reclaim_avg_efficiency) / 2;
		trace_process_reclaim_eff(efficiency, reclaim_avg_efficiency);
	}
}

static int vmpressure_notifier(struct notifier_block *nb,
			unsigned long action, void *data)
{
	unsigned long pressure = action;

	if (!READ_ONCE(enable_process_reclaim))
		return 0;

	if (!current_is_kswapd())
		return 0;

	if (atomic_dec_if_positive(&skip_reclaim) >= 0)
		return 0;

	if ((pressure >= READ_ONCE(pressure_min)) && (pressure < READ_ONCE(pressure_max)))
		if (!work_pending(&swap_work))
			queue_work(system_unbound_wq, &swap_work);
	return 0;
}

static struct notifier_block vmpr_nb = {
	.notifier_call = vmpressure_notifier,
};

static int __init process_reclaim_init(void)
{
	return vmpressure_notifier_register(&vmpr_nb);
}

static void __exit process_reclaim_exit(void)
{
	vmpressure_notifier_unregister(&vmpr_nb);
	cancel_work_sync(&swap_work);
}

module_init(process_reclaim_init);
module_exit(process_reclaim_exit);
