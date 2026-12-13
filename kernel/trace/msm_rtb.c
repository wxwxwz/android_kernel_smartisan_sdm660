// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2017, The Linux Foundation. All rights reserved.
 * Qualcomm register trace buffer for Osborn. The buffer is for offline
 * crash analysis only. No log data or addresses are published to userspace.
 */
#include <linux/atomic.h>
#include <linux/dma-mapping.h>
#include <linux/init.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/msm_rtb.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic_notifier.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/sched/clock.h>
#include <linux/sizes.h>
#include <linux/timex.h>

#define RTB_COMPAT_STR "qcom,msm-rtb"

struct msm_rtb_layout {
	u8 sentinel[3];
	u8 log_type;
	u32 idx;
	u64 caller;
	u64 data;
	u64 timestamp;
	u64 cycle_count;
};

static_assert(sizeof(struct msm_rtb_layout) == 40);

static struct msm_rtb_state {
	struct msm_rtb_layout *rtb;
	dma_addr_t phys;
	unsigned int nentries;
	unsigned int size;
	int enabled;
	bool initialized;
	u32 filter;
	unsigned int step_size;
} msm_rtb = {
	.filter = BIT(LOGK_LOGBUF),
};

module_param_named(filter, msm_rtb.filter, uint, 0644);
module_param_named(enable, msm_rtb.enabled, int, 0644);

#ifdef CONFIG_QCOM_RTB_SEPARATE_CPUS
static DEFINE_PER_CPU(atomic_t, msm_rtb_idx_cpu);
#else
static atomic_t msm_rtb_idx;
#endif

int notrace msm_rtb_event_should_log(enum logk_event_type log_type)
{
	unsigned int type = log_type & ~LOGTYPE_NOPC;

	return smp_load_acquire(&msm_rtb.initialized) &&
		READ_ONCE(msm_rtb.enabled) && type <= LOGK_IRQ &&
		(READ_ONCE(msm_rtb.filter) & BIT(type));
}
EXPORT_SYMBOL(msm_rtb_event_should_log);

static void notrace uncached_logk_pc_idx(u8 type, u64 caller, u64 data, u32 idx)
{
	struct msm_rtb_layout *entry = &msm_rtb.rtb[idx & (msm_rtb.nentries - 1)];

	/* Publish the sentinel last so incomplete samples can be discarded. */
	WRITE_ONCE(entry->sentinel[0], 0);
	dma_wmb();
	entry->sentinel[1] = 0xaa;
	entry->sentinel[2] = 0xff;
	entry->log_type = type;
	entry->idx = idx;
	entry->caller = caller;
	entry->data = data;
	entry->timestamp = sched_clock();
	entry->cycle_count = get_cycles();
	dma_wmb();
	WRITE_ONCE(entry->sentinel[0], 0xff);
	mb();
}

static u32 notrace msm_rtb_get_idx(void)
{
	u32 step = msm_rtb.step_size;
	atomic_t *index;
	u32 idx;

#ifdef CONFIG_QCOM_RTB_SEPARATE_CPUS
	index = this_cpu_ptr(&msm_rtb_idx_cpu);
#else
	index = &msm_rtb_idx;
#endif
	idx = atomic_fetch_add_relaxed(step, index);
	if ((idx & (msm_rtb.nentries - 1)) < step) {
		u64 ts = sched_clock();

		uncached_logk_pc_idx(LOGK_TIMESTAMP | LOGTYPE_NOPC,
				     lower_32_bits(ts), upper_32_bits(ts), idx);
		idx = atomic_fetch_add_relaxed(step, index);
	}
	return idx;
}

int notrace uncached_logk_pc(enum logk_event_type type, void *caller, void *data)
{
	if (!msm_rtb_event_should_log(type))
		return 0;

	preempt_disable_notrace();
	uncached_logk_pc_idx(type, (uintptr_t)caller, (uintptr_t)data, msm_rtb_get_idx());
	preempt_enable_notrace();
	return 1;
}
EXPORT_SYMBOL(uncached_logk_pc);

noinline int notrace uncached_logk(enum logk_event_type type, void *data)
{
	return uncached_logk_pc(type, __builtin_return_address(0), data);
}
EXPORT_SYMBOL(uncached_logk);

static int msm_rtb_panic_notifier(struct notifier_block *nb, unsigned long event, void *ptr)
{
	WRITE_ONCE(msm_rtb.enabled, 0);
	return NOTIFY_DONE;
}

static struct notifier_block msm_rtb_panic_blk = {
	.notifier_call = msm_rtb_panic_notifier,
	.priority = INT_MAX,
};

static int __init msm_rtb_size(void)
{
	struct device_node *np, *region;
	u64 size = 0;
	u32 bytes;
	int ret;

	np = of_find_compatible_node(NULL, NULL, RTB_COMPAT_STR);
	if (!np)
		/* Both stock SDM630 and SDM660 allocate one MiB. */
		return SZ_1M;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	region = of_parse_phandle(np, "linux,contiguous-region", 0);
	if (region) {
		ret = of_get_address(region, 0, &size, NULL) ? 0 : -EINVAL;
		of_node_put(region);
	} else {
		ret = of_property_read_u32(np, "qcom,rtb-size", &bytes);
		if (!ret)
			size = bytes;
	}
	of_node_put(np);
	if (ret || !size || size > SZ_1M)
		return -EINVAL;
	return size;
}

static int __init msm_rtb_init(void)
{
	const struct platform_device_info info = {
		.name = "msm_rtb",
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(32),
	};
	struct platform_device *pdev;
	int ret, size;
#ifdef CONFIG_QCOM_RTB_SEPARATE_CPUS
	unsigned int cpu;
#endif

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;

	size = msm_rtb_size();
	if (size == -ENODEV)
		return 0;
	if (size < 0)
		return size;

#ifdef CONFIG_QCOM_RTB_SEPARATE_CPUS
	/* A power-of-two stride also works with holes in the possible mask. */
	msm_rtb.step_size = roundup_pow_of_two(nr_cpu_ids);
	for_each_possible_cpu(cpu)
		atomic_set(&per_cpu(msm_rtb_idx_cpu, cpu), cpu);
#else
	msm_rtb.step_size = 1;
#endif
	if (size < 2 * msm_rtb.step_size * sizeof(struct msm_rtb_layout))
		return -EINVAL;
	msm_rtb.size = size;
	msm_rtb.nentries = rounddown_pow_of_two(size / sizeof(struct msm_rtb_layout));

	/* A built-in DMA owner lives as long as the IRQ entry hook. */
	pdev = platform_device_register_full(&info);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	msm_rtb.rtb = dma_alloc_coherent(&pdev->dev, size, &msm_rtb.phys, GFP_KERNEL);
	if (!msm_rtb.rtb) {
		platform_device_unregister(pdev);
		return -ENOMEM;
	}

	memset(msm_rtb.rtb, 0, size);
	ret = atomic_notifier_chain_register(&panic_notifier_list, &msm_rtb_panic_blk);
	if (ret) {
		dma_free_coherent(&pdev->dev, size, msm_rtb.rtb, msm_rtb.phys);
		platform_device_unregister(pdev);
		return ret;
	}

	smp_store_release(&msm_rtb.initialized, true);
	return 0;
}
device_initcall(msm_rtb_init);
