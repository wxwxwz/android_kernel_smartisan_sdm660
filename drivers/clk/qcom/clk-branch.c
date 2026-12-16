// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2013, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/kernel.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/clk-provider.h>
#include <linux/clk/msm-clk.h>
#include <linux/regmap.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/debugfs.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>

#include "clk-debug.h"
#include "clk-branch.h"

static bool osborn_voted_delay __ro_after_init;

static int __init clk_branch_osborn_init(void)
{
	osborn_voted_delay = of_machine_is_compatible("smartisan,osborn");
	return 0;
}
core_initcall(clk_branch_osborn_init);

static bool clk_branch_in_hwcg_mode(const struct clk_branch *br)
{
	u32 val;

	if (!br->hwcg_reg)
		return false;

	regmap_read(br->clkr.regmap, br->hwcg_reg, &val);

	return !!(val & BIT(br->hwcg_bit));
}

static bool clk_branch_check_halt(const struct clk_branch *br, bool enabling)
{
	bool invert = (br->halt_check & BRANCH_HALT_ENABLE);
	u32 val;

	regmap_read(br->clkr.regmap, br->halt_reg, &val);

	val &= BIT(br->halt_bit);
	if (invert)
		val = !val;

	return !!val == !enabling;
}

static bool clk_branch2_check_halt(const struct clk_branch *br, bool enabling)
{
	u32 val;
	u32 mask;
	bool invert = (br->halt_check & BRANCH_HALT_ENABLE);

	mask = CBCR_NOC_FSM_STATUS;
	mask |= CBCR_CLK_OFF;

	regmap_read(br->clkr.regmap, br->halt_reg, &val);

	if (enabling) {
		val &= mask;
		return (val & CBCR_CLK_OFF) == (invert ? CBCR_CLK_OFF : 0) ||
			FIELD_GET(CBCR_NOC_FSM_STATUS, val) == FSM_STATUS_ON;
	}
	return (val & CBCR_CLK_OFF) == (invert ? 0 : CBCR_CLK_OFF);
}

static int clk_branch_wait(const struct clk_branch *br, bool enabling,
		bool (check_halt)(const struct clk_branch *, bool))
{
	bool voted = br->halt_check & BRANCH_VOTED;
	const char *name = clk_hw_get_name(&br->clkr.hw);

	/*
	 * Skip checking halt bit if we're explicitly ignoring the bit or the
	 * clock is in hardware gated mode
	 */
	if (br->halt_check == BRANCH_HALT_SKIP || clk_branch_in_hwcg_mode(br))
		return 0;

	/* Allow the GDS controller to finish an earlier disable before polling. */
	if (osborn_voted_delay && enabling && voted)
		udelay(5);

	if (br->halt_check == BRANCH_HALT_DELAY || (!enabling && voted)) {
		udelay(10);
	} else if (br->halt_check == BRANCH_HALT_ENABLE ||
		   br->halt_check == BRANCH_HALT ||
		   (enabling && voted)) {
		int count = 200;

		while (count-- > 0) {
			if (check_halt(br, enabling))
				return 0;
			udelay(1);
		}
		clk_debug_print_hw(br->clkr.hw.core, NULL);
		WARN(1, "%s status stuck at 'o%s'", name,
				enabling ? "ff" : "n");
		return -EBUSY;
	}
	return 0;
}

static int clk_branch_toggle(struct clk_hw *hw, bool en,
		bool (check_halt)(const struct clk_branch *, bool))
{
	struct clk_branch *br = to_clk_branch(hw);
	int ret;

	if (en) {
		ret = clk_enable_regmap(hw);
		if (ret)
			return ret;
	} else {
		clk_disable_regmap(hw);
	}

	return clk_branch_wait(br, en, check_halt);
}

static int clk_branch_enable(struct clk_hw *hw)
{
	return clk_branch_toggle(hw, true, clk_branch_check_halt);
}

static void clk_branch_disable(struct clk_hw *hw)
{
	clk_branch_toggle(hw, false, clk_branch_check_halt);
}

static int clk_cbcr_set_flags(struct regmap *regmap, u32 reg, unsigned int flags)
{
	unsigned int bit;
	int ret;

	if (!osborn_voted_delay || !reg)
		return -EOPNOTSUPP;

	switch (flags) {
	case CLKFLAG_PERIPH_OFF_SET:
	case CLKFLAG_PERIPH_OFF_CLEAR:
		bit = CBCR_FORCE_MEM_PERIPH_OFF;
		break;
	case CLKFLAG_RETAIN_PERIPH:
	case CLKFLAG_NORETAIN_PERIPH:
		bit = CBCR_FORCE_MEM_PERIPH_ON;
		break;
	case CLKFLAG_RETAIN_MEM:
	case CLKFLAG_NORETAIN_MEM:
		bit = CBCR_FORCE_MEM_CORE_ON;
		break;
	default:
		return -EINVAL;
	}

	/* Even selectors assert the bit. Preserve concurrent gate updates. */
	ret = regmap_update_bits(regmap, reg, bit, flags & 1 ? 0 : bit);
	if (ret)
		return ret;
	mb();
	udelay(1);
	return 0;
}

static int clk_branch_set_flags(struct clk_hw *hw, unsigned int flags)
{
	struct clk_branch *br = to_clk_branch(hw);

	return clk_cbcr_set_flags(br->clkr.regmap, br->halt_reg, flags);
}

const struct clk_ops clk_branch_ops = {
	.set_flags = clk_branch_set_flags,
	.enable = clk_branch_enable,
	.disable = clk_branch_disable,
	.is_enabled = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch_ops);

static int clk_branch2_enable(struct clk_hw *hw)
{
	return clk_branch_toggle(hw, true, clk_branch2_check_halt);
}

static void clk_branch2_disable(struct clk_hw *hw)
{
	clk_branch_toggle(hw, false, clk_branch2_check_halt);
}

static int clk_branch2_mem_enable(struct clk_hw *hw)
{
	struct clk_mem_branch *mem_br = to_clk_mem_branch(hw);
	struct clk_branch branch = mem_br->branch;
	u32 val;
	int ret;

	regmap_update_bits(branch.clkr.regmap, mem_br->mem_enable_reg,
			   mem_br->mem_enable_ack_mask, mem_br->mem_enable_ack_mask);

	ret = regmap_read_poll_timeout(branch.clkr.regmap, mem_br->mem_ack_reg,
				       val, val & mem_br->mem_enable_ack_mask, 0, 200);
	if (ret) {
		WARN(1, "%s mem enable failed\n", clk_hw_get_name(&branch.clkr.hw));
		return ret;
	}

	return clk_branch2_enable(hw);
}

static void clk_branch2_mem_disable(struct clk_hw *hw)
{
	struct clk_mem_branch *mem_br = to_clk_mem_branch(hw);

	regmap_update_bits(mem_br->branch.clkr.regmap, mem_br->mem_enable_reg,
			   mem_br->mem_enable_ack_mask, 0);

	return clk_branch2_disable(hw);
}

const struct clk_ops clk_branch2_mem_ops = {
	.enable = clk_branch2_mem_enable,
	.disable = clk_branch2_mem_disable,
	.is_enabled = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch2_mem_ops);

#ifdef CONFIG_DEBUG_FS
static int osborn_branch_regs_show(struct seq_file *s, void *unused)
{
	struct clk_hw *hw = s->private;

	clk_debug_print_hw(hw->core, s);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(osborn_branch_regs);

static void osborn_branch_debug_init(struct clk_hw *hw, struct dentry *dir)
{
	struct device *dev = clk_hw_get_dev(hw);

	if (!dev || !osborn_voted_delay || !to_clk_branch(hw)->halt_reg)
		return;
	if (!of_device_is_compatible(dev->of_node, "qcom,mmcc-sdm660") &&
	    !of_device_is_compatible(dev->of_node, "qcom,mmcc-sdm630") &&
	    !of_device_is_compatible(dev->of_node, "qcom,gcc-sdm660") &&
	    !of_device_is_compatible(dev->of_node, "qcom,gcc-sdm630") &&
	    !of_device_is_compatible(dev->of_node, "qcom,gpucc-sdm660") &&
	    !of_device_is_compatible(dev->of_node, "qcom,gpucc-sdm630"))
		return;
	debugfs_create_file("clk_print_regs", 0444, dir, hw, &osborn_branch_regs_fops);
}
#endif

const struct clk_ops clk_branch2_ops = {
#ifdef CONFIG_DEBUG_FS
	.debug_init = osborn_branch_debug_init,
#endif
	.set_flags = clk_branch_set_flags,
	.enable = clk_branch2_enable,
	.disable = clk_branch2_disable,
	.is_enabled = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch2_ops);

/* Check the software branch under prepare_lock, outside the atomic enable path. */
static int clk_branch2_hw_ctl_prepare(struct clk_hw *hw)
{
	struct clk_hw *parent = clk_hw_get_parent(hw);

	return parent && clk_hw_is_prepared(parent) ? 0 : -EINVAL;
}

static int clk_branch2_hw_ctl_determine_rate(struct clk_hw *hw,
					     struct clk_rate_request *req)
{
	req->best_parent_hw = clk_hw_get_parent(hw);
	if (!req->best_parent_hw || !(clk_hw_get_flags(hw) & CLK_SET_RATE_PARENT))
		return -EINVAL;

	return clk_hw_determine_rate_no_reparent(hw, req);
}

static int clk_branch2_hw_ctl_set_rate(struct clk_hw *hw, unsigned long rate,
				      unsigned long parent_rate)
{
	return clk_hw_get_flags(hw) & CLK_SET_RATE_PARENT ? 0 : -EINVAL;
}

static unsigned long clk_branch2_hw_ctl_recalc_rate(struct clk_hw *hw,
						    unsigned long parent_rate)
{
	return parent_rate;
}

static void clk_branch2_hw_ctl_disable(struct clk_hw *hw)
{
	if (clk_hw_get_parent(hw))
		clk_disable_regmap(hw);
}

const struct clk_ops clk_branch2_hw_ctl_ops = {
#ifdef CONFIG_DEBUG_FS
	.debug_init = osborn_branch_debug_init,
#endif
	.prepare = clk_branch2_hw_ctl_prepare,
	.enable = clk_enable_regmap,
	.disable = clk_branch2_hw_ctl_disable,
	.is_enabled = clk_is_enabled_regmap,
	.set_rate = clk_branch2_hw_ctl_set_rate,
	.recalc_rate = clk_branch2_hw_ctl_recalc_rate,
	.determine_rate = clk_branch2_hw_ctl_determine_rate,
	.set_flags = clk_branch_set_flags,
};
EXPORT_SYMBOL_GPL(clk_branch2_hw_ctl_ops);

static int clk_gate_toggle(struct clk_hw *hw, bool en)
{
	struct clk_gate2 *gt = to_clk_gate2(hw);
	int ret;

	if (en) {
		ret = clk_enable_regmap(hw);
		if (ret)
			return ret;
	} else {
		clk_disable_regmap(hw);
	}
	if (gt->udelay)
		udelay(gt->udelay);
	return 0;
}

static int clk_gate2_enable(struct clk_hw *hw)
{
	return clk_gate_toggle(hw, true);
}

static void clk_gate2_disable(struct clk_hw *hw)
{
	clk_gate_toggle(hw, false);
}

static int clk_gate2_set_flags(struct clk_hw *hw, unsigned int flags)
{
	struct clk_regmap *clkr = to_clk_regmap(hw);

	/* The shared GPLL vote register has no CBCR retention fields. */
	if (clkr->enable_mask != CBCR_CLOCK_ENABLE)
		return -EOPNOTSUPP;

	return clk_cbcr_set_flags(clkr->regmap, clkr->enable_reg, flags);
}

const struct clk_ops clk_gate2_ops = {
	.enable = clk_gate2_enable,
	.disable = clk_gate2_disable,
	.is_enabled = clk_is_enabled_regmap,
	.set_flags = clk_gate2_set_flags,
};
EXPORT_SYMBOL_GPL(clk_gate2_ops);

const struct clk_ops clk_branch2_aon_ops = {
	.enable = clk_branch2_enable,
	.is_enabled = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch2_aon_ops);

const struct clk_ops clk_branch_simple_ops = {
	.enable = clk_enable_regmap,
	.disable = clk_disable_regmap,
	.is_enabled = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch_simple_ops);

const struct clk_ops clk_branch2_prepare_ops = {
	.prepare = clk_branch2_enable,
	.unprepare = clk_branch2_disable,
	.is_prepared = clk_is_enabled_regmap,
};
EXPORT_SYMBOL_GPL(clk_branch2_prepare_ops);
