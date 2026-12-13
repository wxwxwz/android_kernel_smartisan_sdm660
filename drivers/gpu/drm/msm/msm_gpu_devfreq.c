// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include "msm_gpu.h"
#include "msm_gpu_trace.h"

#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/of_address.h>
#include <linux/units.h>

/*
 * Power Management:
 */

/*
 * Count the actual clock, not the shadow frequency used by the governor
 * during idle clamping.  The timer, OPP transitions and sysfs reads share
 * this baseline but never advance the governor's busy_cycles counter.
 */
static void osborn_account_cycles(struct msm_gpu_devfreq *df, u64 cycles,
				  unsigned long hz)
{
	struct msm_osborn_activity *a = df->activity;
	struct devfreq *devfreq = df->devfreq;
	u64 prev = a->cycles;
	unsigned long best = 5000000;
	unsigned int i, index = devfreq->max_state;

	lockdep_assert_held(&df->lock);
	a->cycles = cycles;
	if (!hz || cycles <= prev)
		return;

	/* Match the factory <5 MHz tolerance for PLL rounding. */
	for (i = 0; i < devfreq->max_state; i++) {
		unsigned long rate = devfreq->freq_table[i];
		unsigned long diff = max(rate, hz) - min(rate, hz);

		if (diff < best) {
			best = diff;
			index = i;
		}
	}
	if (index < devfreq->max_state)
		a->clock_us[index] += mul_u64_u64_div_u64(cycles - prev,
							 USEC_PER_SEC, hz);
}

static void osborn_clock_tick_locked(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned long hz;
	u64 cycles;

	lockdep_assert_held(&df->lock);
	if (df->suspended || !df->activity)
		return;
	cycles = gpu->funcs->gpu_busy(gpu, &hz);
	osborn_account_cycles(df, cycles, hz);
}

static void osborn_clock_before_opp(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	guard(mutex)(&df->lock);
	osborn_clock_tick_locked(gpu);
}

ssize_t msm_osborn_clock_stats(struct msm_gpu *gpu, char *buf)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned int i;
	int len = 0;

	if (!df->activity)
		return -EOPNOTSUPP;

	/* set_freq_table() builds this table from ascending available OPPs. */
	guard(mutex)(&df->devfreq->lock);
	guard(mutex)(&df->lock);
	osborn_clock_tick_locked(gpu);
	for (i = df->devfreq->max_state; i > 0; i--) {
		len += sysfs_emit_at(buf, len, "%llu ", df->activity->clock_us[i - 1]);
		if (len >= PAGE_SIZE - 2)
			return -EOVERFLOW;
	}
	return len + sysfs_emit_at(buf, len, "\n");
}

/* KGSL publishes the last complete window rather than a live ratio. */
static void osborn_activity_sample(struct msm_gpu_devfreq *df, u64 busy, u64 total)
{
	struct msm_osborn_activity *a = df->activity;

	lockdep_assert_held(&df->lock);
	a->window_busy += busy;
	a->window_total += total;
	if (a->window_total < USEC_PER_SEC)
		return;
	a->last_busy = a->window_busy;
	a->last_total = a->window_total;
	a->window_busy = 0;
	a->window_total = 0;
}

/* SDM660's CX limit manager throttles CDSP before the GPU crosses 700 MHz. */
#define CXIP_BYPASS	0x04
#define CXIP_CLEAR	0x08
#define CXIP_SET	0x0c
#define CXIP_ENABLE	0x10
#define CXIP_TRS	0x24
#define CXIP_GPU_VOTE	BIT(1)
#define CXIP_GPU_HZ	700000000UL

static void __iomem *osborn_ipeak_map(struct msm_gpu *gpu)
{
	struct device *dev = &gpu->pdev->dev;
	struct of_phandle_args args;
	struct resource res;
	void __iomem *base;
	u32 rate;
	int ret;

	if (!gpu->osborn_boot_rate || gpu->fast_rate < CXIP_GPU_HZ ||
	    !of_machine_is_compatible("smartisan,osborn-sdm660") ||
	    !of_device_is_compatible(dev->of_node, "qcom,adreno-512.0") ||
	    !of_property_present(dev->of_node, "qcom,gpu-cx-ipeak"))
		return NULL;

	ret = of_property_read_u32(dev->of_node, "qcom,gpu-cx-ipeak-clk", &rate);
	if (ret || rate != CXIP_GPU_HZ)
		return IOMEM_ERR_PTR(-EINVAL);

	ret = of_parse_phandle_with_fixed_args(dev->of_node, "qcom,gpu-cx-ipeak",
					       1, 0, &args);
	if (ret)
		return IOMEM_ERR_PTR(ret);
	if (!of_device_is_available(args.np)) {
		of_node_put(args.np);
		return NULL;
	}
	if (!of_device_is_compatible(args.np, "qcom,cx-ipeak-sdm660") ||
	    args.args[0] != 1) {
		of_node_put(args.np);
		return IOMEM_ERR_PTR(-EINVAL);
	}
	ret = of_address_to_resource(args.np, 0, &res);
	of_node_put(args.np);
	if (ret || resource_size(&res) != CXIP_TRS + sizeof(u32))
		return IOMEM_ERR_PTR(-EINVAL);

	base = devm_ioremap_resource(dev, &res);
	if (IS_ERR(base))
		return base;
	if (!readl(base + CXIP_ENABLE) || (readl(base + CXIP_BYPASS) & CXIP_GPU_VOTE))
		return NULL;

	return base;
}

static void osborn_ipeak_clear(struct msm_gpu_devfreq *df)
{
	lockdep_assert_held(&df->lock);
	if (df->ipeak_voted) {
		writel(CXIP_GPU_VOTE, df->ipeak + CXIP_CLEAR);
		df->ipeak_voted = false;
	}
}

/* Both the calibrated and default GPU tables go through this transition. */
static int osborn_ipeak_target(struct msm_gpu *gpu, struct dev_pm_opp *opp)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	bool high = dev_pm_opp_get_freq(opp) >= CXIP_GPU_HZ;
	u32 status;
	int ret;

	guard(mutex)(&df->lock);
	if (df->suspended)
		return -EHOSTDOWN;
	if (high && !df->ipeak_voted) {
		if (IS_ERR(df->ipeak))
			return PTR_ERR(df->ipeak);

		writel(CXIP_GPU_VOTE, df->ipeak + CXIP_SET);
		/* The first read allows the last client's TRS to assert. */
		readl(df->ipeak + CXIP_TRS);
		ret = readl_poll_timeout(df->ipeak + CXIP_TRS, status, !status,
					 0, 50000);
		if (ret) {
			writel(CXIP_GPU_VOTE, df->ipeak + CXIP_CLEAR);
			return ret;
		}
		df->ipeak_voted = true;
	}

	if (gpu->osborn_gfx)
		ret = msm_gpu_apply_opp(gpu, opp);
	else
		ret = dev_pm_opp_set_opp(&gpu->pdev->dev, opp);

	/* A failed OPP change may have left the GPU running at the high rate. */
	if (!ret && !high)
		osborn_ipeak_clear(df);
	return ret;
}

void msm_devfreq_ipeak_gated(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (IS_ERR_OR_NULL(df->ipeak))
		return;

	guard(mutex)(&df->lock);
	osborn_ipeak_clear(df);
}

static int msm_devfreq_target(struct device *dev, unsigned long *freq,
		u32 flags)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct dev_pm_opp *opp;
	int ret = 0;

	if (flags & DEVFREQ_FLAG_WAKEUP_MAXFREQ) {
		df->wakeup_maxpwrlevel = true;
		return 0;
	}

	/*
	 * Note that devfreq_recommended_opp() can modify the freq
	 * to something that actually is in the opp table:
	 */
	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	trace_msm_gpu_freq_change(dev_pm_opp_get_freq(opp));

	/*
	 * If the GPU is idle, devfreq is not aware, so just stash
	 * the new target freq (to use when we return to active)
	 */
	if (df->idle_freq) {
		df->idle_freq = *freq;
		dev_pm_opp_put(opp);
		return 0;
	}

	if (gpu->osborn_boot_rate)
		osborn_clock_before_opp(gpu);

	if (df->ipeak) {
		ret = osborn_ipeak_target(gpu, opp);
	} else if (gpu->funcs->gpu_set_freq) {
		mutex_lock(&df->lock);
		gpu->funcs->gpu_set_freq(gpu, opp, df->suspended);
		mutex_unlock(&df->lock);
	} else if (gpu->osborn_gfx) {
		ret = msm_gpu_apply_opp(gpu, opp);
	} else if (gpu->osborn_boot_rate) {
		ret = dev_pm_opp_set_opp(dev, opp);
	} else {
		dev_pm_opp_set_rate(dev, *freq);
	}

	dev_pm_opp_put(opp);

	/* The performance governor uses the current thermal and QoS ceiling. */
	if (!ret && df->wakeup_maxpwrlevel && !READ_ONCE(df->suspended))
		df->wakeup_maxpwrlevel = false;
	return ret;
}

static unsigned long get_freq(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	/*
	 * If the GPU is idle, use the shadow/saved freq to avoid
	 * confusing devfreq (which is unaware that we are switching
	 * to lowest freq until the device is active again)
	 */
	if (df->idle_freq)
		return df->idle_freq;

	if (gpu->funcs->gpu_get_freq)
		return gpu->funcs->gpu_get_freq(gpu);

	return clk_get_rate(gpu->core_clk);
}

/* Match KGSL's per-sample floor before accumulating relative busy time. */
static void osborn_gpu_sample(struct msm_gpu *gpu,
			      const struct devfreq_dev_status *status)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!gpu->osborn_boot_rate || !gpu->fast_rate)
		return;

	guard(mutex)(&df->lock);
	df->osborn_total += status->total_time;
	df->osborn_busy += mul_u64_u64_div_u64(status->busy_time,
					       status->current_frequency,
					       gpu->fast_rate);
}

static int msm_devfreq_get_dev_status(struct device *dev,
		struct devfreq_dev_status *status)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	u64 busy_cycles, busy_time;
	unsigned long sample_rate;
	ktime_t time;

	mutex_lock(&df->lock);

	status->current_frequency = get_freq(gpu);
	time = ktime_get();
	status->total_time = ktime_us_delta(time, df->time);
	df->time = time;

	if (df->suspended) {
		mutex_unlock(&df->lock);
		status->busy_time = 0;
		return 0;
	}

	busy_cycles = gpu->funcs->gpu_busy(gpu, &sample_rate);
	busy_time = busy_cycles - df->busy_cycles;
	if (gpu->osborn_boot_rate && busy_cycles < df->busy_cycles)
		busy_time = 0;
	df->busy_cycles = busy_cycles;

	if (!sample_rate)
		busy_time = 0;
	else
		busy_time = mul_u64_u64_div_u64(busy_time, USEC_PER_SEC, sample_rate);
	if (WARN_ON(busy_time > ~0LU))
		busy_time = ~0LU;

	status->busy_time = busy_time;
	if (df->activity) {
		osborn_account_cycles(df, busy_cycles, sample_rate);
		osborn_activity_sample(df, busy_time, status->total_time);
	}
	mutex_unlock(&df->lock);
	osborn_gpu_sample(gpu, status);

	return 0;
}

static int msm_devfreq_get_cur_freq(struct device *dev, unsigned long *freq)
{
	*freq = get_freq(dev_to_gpu(dev));

	return 0;
}

static struct devfreq_dev_profile msm_devfreq_profile = {
	.timer = DEVFREQ_TIMER_DELAYED,
	.polling_ms = 50,
	.target = msm_devfreq_target,
	.get_dev_status = msm_devfreq_get_dev_status,
	.get_cur_freq = msm_devfreq_get_cur_freq,
};

static void msm_devfreq_boost_work(struct kthread_work *work);
static void msm_devfreq_idle_work(struct kthread_work *work);

static bool has_devfreq(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	return !!df->devfreq;
}

void msm_devfreq_init(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct msm_drm_private *priv = gpu->dev->dev_private;
	int ret;

	/* We need target support to do devfreq */
	if (!gpu->funcs->gpu_busy)
		return;

	/*
	 * Setup default values for simple_ondemand governor tuning.  We
	 * want to throttle up at 50% load for the double-buffer case,
	 * where due to stalling waiting for vblank we could get stuck
	 * at (for ex) 30fps at 50% utilization.
	 */
	priv->gpu_devfreq_config.upthreshold = 50;
	priv->gpu_devfreq_config.downdifferential = 10;

	mutex_init(&df->lock);
	df->suspended = true;
	df->ipeak = osborn_ipeak_map(gpu);
	if (IS_ERR(df->ipeak))
		dev_warn(&gpu->pdev->dev,
			 "CX ipeak unavailable (%ld), high GPU OPPs blocked\n",
			 PTR_ERR(df->ipeak));

	ret = dev_pm_qos_add_request(&gpu->pdev->dev, &df->boost_freq,
				     DEV_PM_QOS_MIN_FREQUENCY, 0);
	if (ret < 0) {
		DRM_DEV_ERROR(&gpu->pdev->dev, "Couldn't initialize QoS\n");
		return;
	}

	msm_devfreq_profile.initial_freq = gpu->osborn_boot_rate ?: gpu->fast_rate;

	/*
	 * Don't set the freq_table or max_state and let devfreq build the table
	 * from OPP
	 * After a deferred probe, these may have be left to non-zero values,
	 * so set them back to zero before creating the devfreq device
	 */
	msm_devfreq_profile.freq_table = NULL;
	msm_devfreq_profile.max_state = 0;

	df->devfreq = devm_devfreq_add_device(&gpu->pdev->dev,
			&msm_devfreq_profile, DEVFREQ_GOV_SIMPLE_ONDEMAND,
			&priv->gpu_devfreq_config);

	if (IS_ERR(df->devfreq)) {
		DRM_DEV_ERROR(&gpu->pdev->dev, "Couldn't initialize GPU devfreq\n");
		dev_pm_qos_remove_request(&df->boost_freq);
		df->devfreq = NULL;
		return;
	}

	devfreq_suspend_device(df->devfreq);
	if (gpu->osborn_boot_rate) {
		df->osborn_since_ms = ktime_to_ms(ktime_get());
		df->activity = devm_kzalloc(&gpu->pdev->dev,
				struct_size(df->activity, clock_us, df->devfreq->max_state),
				GFP_KERNEL);
	}

	gpu->cooling = of_devfreq_cooling_register(gpu->pdev->dev.of_node, df->devfreq);
	if (IS_ERR(gpu->cooling)) {
		DRM_DEV_ERROR(&gpu->pdev->dev,
				"Couldn't register GPU cooling device\n");
		gpu->cooling = NULL;
	}

	msm_hrtimer_work_init(&df->boost_work, gpu->worker, msm_devfreq_boost_work,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	msm_hrtimer_work_init(&df->idle_work, gpu->worker, msm_devfreq_idle_work,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
}

static void cancel_idle_work(struct msm_gpu_devfreq *df)
{
	hrtimer_cancel(&df->idle_work.timer);
	kthread_cancel_work_sync(&df->idle_work.work);
}

static void cancel_boost_work(struct msm_gpu_devfreq *df)
{
	hrtimer_cancel(&df->boost_work.timer);
	kthread_cancel_work_sync(&df->boost_work.work);
}

void msm_devfreq_cleanup(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	devfreq_cooling_unregister(gpu->cooling);
	dev_pm_qos_remove_request(&df->boost_freq);
}

void msm_devfreq_resume(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned long sample_rate;

	if (!has_devfreq(gpu))
		return;

	/* A power cycle selected the factory boot OPP. Do not restore a
	 * stale (possibly higher) pre-suspend idle target on first submit.
	 */
	if (gpu->osborn_boot_rate) {
		mutex_lock(&df->devfreq->lock);
		df->idle_freq = 0;
		mutex_unlock(&df->devfreq->lock);
	}

	mutex_lock(&df->lock);
	df->busy_cycles = gpu->funcs->gpu_busy(gpu, &sample_rate);
	if (df->activity)
		df->activity->cycles = df->busy_cycles;
	df->time = ktime_get();
	if (gpu->osborn_boot_rate && df->suspended)
		df->osborn_sleep_ms += ktime_to_ms(df->time) - df->osborn_since_ms;
	df->suspended = false;
	mutex_unlock(&df->lock);

	devfreq_resume_device(df->devfreq);
}

void msm_devfreq_suspend(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	mutex_lock(&df->lock);
	osborn_clock_tick_locked(gpu);
	if (gpu->osborn_boot_rate && !df->suspended)
		df->osborn_since_ms = ktime_to_ms(ktime_get());
	df->suspended = true;
	mutex_unlock(&df->lock);

	devfreq_suspend_device(df->devfreq);

	cancel_idle_work(df);
	cancel_boost_work(df);
}

static void msm_devfreq_boost_work(struct kthread_work *work)
{
	struct msm_gpu_devfreq *df = container_of(work,
			struct msm_gpu_devfreq, boost_work.work);

	dev_pm_qos_update_request(&df->boost_freq, 0);
}

void msm_devfreq_boost(struct msm_gpu *gpu, unsigned factor)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	uint64_t freq;

	if (!has_devfreq(gpu))
		return;

	freq = get_freq(gpu);
	freq *= factor;

	/*
	 * A nice little trap is that PM QoS operates in terms of KHz,
	 * while devfreq operates in terms of Hz:
	 */
	do_div(freq, HZ_PER_KHZ);

	dev_pm_qos_update_request(&df->boost_freq, freq);

	msm_hrtimer_queue_work(&df->boost_work,
			       ms_to_ktime(msm_devfreq_profile.polling_ms),
			       HRTIMER_MODE_REL);
}

void msm_devfreq_active(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned int idle_time;
	unsigned long target_freq;

	if (!has_devfreq(gpu))
		return;

	/*
	 * Cancel any pending transition to idle frequency:
	 */
	cancel_idle_work(df);

	/*
	 * Hold devfreq lock to synchronize with get_dev_status()/
	 * target() callbacks
	 */
	mutex_lock(&df->devfreq->lock);

	target_freq = df->idle_freq;

	idle_time = ktime_to_ms(ktime_sub(ktime_get(), df->idle_time));

	df->idle_freq = 0;

	/*
	 * We could have become active again before the idle work had a
	 * chance to run, in which case the df->idle_freq would have
	 * still been zero.  In this case, no need to change freq.
	 */
	if (df->wakeup_maxpwrlevel) {
#ifdef CONFIG_PM_DEVFREQ
		/* Reapply the governor under current thermal and QoS limits. */
		if (!atomic_read(&df->devfreq->suspend_count))
			update_devfreq(df->devfreq);
#endif
	} else if (target_freq) {
		msm_devfreq_target(&gpu->pdev->dev, &target_freq, 0);
	}

	mutex_unlock(&df->devfreq->lock);

	/*
	 * If we've been idle for a significant fraction of a polling
	 * interval, then we won't meet the threshold of busyness for
	 * the governor to ramp up the freq.. so give some boost
	 */
	if (idle_time > msm_devfreq_profile.polling_ms) {
		msm_devfreq_boost(gpu, 2);
	}
}


static void msm_devfreq_idle_work(struct kthread_work *work)
{
	struct msm_gpu_devfreq *df = container_of(work,
			struct msm_gpu_devfreq, idle_work.work);
	struct msm_gpu *gpu = container_of(df, struct msm_gpu, devfreq);
	struct msm_drm_private *priv = gpu->dev->dev_private;
	unsigned long idle_freq, target_freq = 0;

	/*
	 * Hold devfreq lock to synchronize with get_dev_status()/
	 * target() callbacks
	 */
	mutex_lock(&df->devfreq->lock);

	idle_freq = get_freq(gpu);

	if (priv->gpu_clamp_to_idle)
		msm_devfreq_target(&gpu->pdev->dev, &target_freq, 0);

	df->idle_time = ktime_get();
	df->idle_freq = idle_freq;

	mutex_unlock(&df->devfreq->lock);
}

void msm_devfreq_idle(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	msm_hrtimer_queue_work(&df->idle_work, ms_to_ktime(1),
			       HRTIMER_MODE_REL);
}
