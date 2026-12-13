// SPDX-License-Identifier: GPL-2.0-only
/*
 * Factory SDM630/660 OSM cold-start path, adapted from
 * Smartisan U3ProKernel drivers/clk/qcom/clk-cpu-osm.c.
 * Copyright (c) 2016-2017, The Linux Foundation.
 *
 * The shipping DT does NOT contain qcom,osm-no-tz: secure firmware must
 * already have installed the sequencer and PLL/APM register addresses.
 * Build a complete, validated write plan before any OSM writes. Never
 * reprogram a running domain. This path is opt-in, not default.
 */
#define COLD_SEQ(n)		(0x300 + (n) * 4)
#define COLD_MAX_WRITES		256
#define COLD_APB_RCG_CMD	0x12c
#define COLD_APB_RCG_CFG	0x130
#define COLD_RCG_MASK		(GENMASK(4, 0) | GENMASK(10, 8) | GENMASK(13, 12) | BIT(20))
#define COLD_RCG_VALUE		(BIT(8) | 2) /* 300MHz / 1.5 = 200MHz */

struct osm_cold_write {
	u32 offset, mask, value;
	bool secure;
};

struct osm_cold_plan {
	struct osm_cold_write writes[COLD_MAX_WRITES];
	unsigned int count, boot_index;
};

static int osm_plan_add(struct osm_cold_plan *p, u32 off, u32 mask, u32 val,
			bool secure)
{
	if (p->count == ARRAY_SIZE(p->writes) || off >= OSM_DOMAIN_SIZE ||
	    !IS_ALIGNED(off, 4) || (val & ~mask))
		return -EINVAL;
	p->writes[p->count++] = (struct osm_cold_write) {
		.offset = off, .mask = mask, .value = val, .secure = secure,
	};
	return 0;
}

#define OSM_PLAN_WRITE(off, val) do { \
	ret = osm_plan_add(p, off, U32_MAX, val, false); \
	if (ret) return ret; \
} while (0)
#define OSM_PLAN_OR(off, val) do { \
	u32 bits = (val); \
	ret = osm_plan_add(p, off, bits, bits, false); \
	if (ret) return ret; \
} while (0)
#define OSM_PLAN_SEC(off, val) do { \
	ret = osm_plan_add(p, off, U32_MAX, val, true); \
	if (ret) return ret; \
} while (0)

/* Same floor of (OSM clk * nanoseconds / 1e9) as clk_osm_count_ns(). */
static u32 osm_cold_cycles(u32 ns)
{
	return div_u64((u64)200000000 * ns, NSEC_PER_SEC);
}

static int osm_cold_timer(struct device_node *np, unsigned int id,
			  struct osm_cold_plan *p, const char *name,
			  u32 offset, u32 shift)
{
	u32 ns, cycles;
	int ret;

	ret = of_property_read_u32_index(np, name, id, &ns);
	if (ret)
		return ret;
	cycles = osm_cold_cycles(ns);
	if (cycles > U16_MAX)
		return -ERANGE;
	/* Original driver ORs timer fields into firmware-initialized register. */
	return osm_plan_add(p, offset, cycles << shift, cycles << shift, false);
}

static int osm_cold_policy(struct device_node *np, unsigned int id,
			    struct osm_cold_plan *p)
{
	u32 pc_index;
	int ret, i;
	static const struct {
		const char *property;
		u32 offset, bit;
	} boost[] = {
		{ "qcom,boost-fsm-en", 0x1074, BIT(0) },
		{ "qcom,safe-fsm-en", 0x1084, BIT(2) },
		{ "qcom,ps-fsm-en", 0x1094, BIT(1) },
	};
	bool any_boost = false;

	ret = osm_cold_timer(np, id, p, "qcom,up-timer", 0x101c, 16);
	if (ret)
		return ret;
	ret = osm_cold_timer(np, id, p, "qcom,down-timer", 0x101c, 0);
	if (ret)
		return ret;
	if (!of_property_read_u32_index(np, "qcom,pc-override-index", id, &pc_index)) {
		if (pc_index >= OSM_ROWS)
			return -ERANGE;
		OSM_PLAN_WRITE(0x100c, (pc_index << 1) | BIT(0));
	} else {
		OSM_PLAN_WRITE(0x100c, 0);
	}
	OSM_PLAN_WRITE(0x1024, of_property_read_bool(np, "qcom,set-ret-inactive") ? 0 : 1);
	OSM_PLAN_WRITE(0x1020, of_property_read_bool(np, "qcom,disable-cc-dvcs") ? 1 : 0);
	ret = osm_cold_timer(np, id, p, "qcom,llm-freq-up-timer", 0x102c, 16);
	if (ret)
		return ret;
	ret = osm_cold_timer(np, id, p, "qcom,llm-freq-down-timer", 0x102c, 0);
	if (ret)
		return ret;
	if (!of_property_read_bool(np, "qcom,enable-llm-freq-vote"))
		OSM_PLAN_OR(0x1034, BIT(0));
	ret = osm_cold_timer(np, id, p, "qcom,llm-volt-up-timer", 0x1030, 16);
	if (ret)
		return ret;
	ret = osm_cold_timer(np, id, p, "qcom,llm-volt-down-timer", 0x1030, 0);
	if (ret)
		return ret;
	if (!of_property_read_bool(np, "qcom,enable-llm-volt-vote"))
		OSM_PLAN_OR(0x1034, BIT(1));
	if (of_property_read_bool(np, "qcom,red-fsm-en")) {
		OSM_PLAN_OR(0x103c, BIT(0));
		OSM_PLAN_WRITE(0x1040, osm_cold_cycles(10000));
	}
	for (i = 0; i < ARRAY_SIZE(boost); i++) {
		if (!of_property_read_bool(np, boost[i].property))
			continue;
		any_boost = true;
		OSM_PLAN_OR(0x1070, boost[i].bit);
		OSM_PLAN_OR(boost[i].offset, osm_cold_cycles(10000) |
			    (osm_cold_cycles(5000) << 16));
		OSM_PLAN_OR(boost[i].offset + 4, osm_cold_cycles(10000) |
			    (osm_cold_cycles(10000) << 16));
		OSM_PLAN_OR(boost[i].offset + 8, osm_cold_cycles(1000));
	}
	if (any_boost)
		OSM_PLAN_WRITE(0x10a0, 5);
	if (of_property_read_bool(np, "qcom,wfx-fsm-en")) {
		OSM_PLAN_OR(0x1070, BIT(4));
		OSM_PLAN_OR(0x10ac, osm_cold_cycles(500) << 16);
		OSM_PLAN_OR(0x10b0, osm_cold_cycles(250) << 16);
	}
	if (of_property_read_bool(np, "qcom,pc-fsm-en")) {
		OSM_PLAN_OR(0x1070, BIT(3));
		OSM_PLAN_OR(0x10ac, osm_cold_cycles(500));
		OSM_PLAN_OR(0x10b0, osm_cold_cycles(250));
	}
	if (of_property_read_bool(np, "qcom,droop-fsm-en"))
		OSM_PLAN_OR(0x1070, BIT(5));
	if (of_property_read_bool(np, "qcom,wfx-fsm-en") ||
	    of_property_read_bool(np, "qcom,ps-fsm-en") ||
	    of_property_read_bool(np, "qcom,droop-fsm-en")) {
		OSM_PLAN_WRITE(0x10bc, 1);
		OSM_PLAN_WRITE(0x10a8, osm_cold_cycles(5));
		OSM_PLAN_WRITE(0x10b8, osm_cold_cycles(500));
		OSM_PLAN_OR(0x10a4, BIT(31) | (2 << 16) | 8);
	}
	OSM_PLAN_OR(0x10c0, BIT(0));
	return 0;
}

static int osm_cold_make_plan(struct device *dev, unsigned int id, u32 bin,
			      struct regulator *reg, struct osm_cold_plan *p)
{
	struct device_node *np = dev->of_node;
	const char *cluster = id ? "perfcl" : "pwrcl";
	struct osm_expected lut[OSM_ROWS];
	u32 floor[OSM_ROWS], ceiling[OSM_ROWS], voltage[OSM_ROWS];
	u32 mem_map[3] = {}, mem_threshold[4], apm_uv, apm_vc = 39, apm_pre = 38;
	u32 prev_uv = 0, prev_corner = 0, curr_level, boot_hz;
	int count, n, i, corners, ret, nreg, j = 0;
	char name[48];

	/* Both factory boards use the TZ-initialized sequencer path. */
	if (of_property_read_bool(np, "qcom,osm-no-tz") ||
	    of_property_read_bool(np, "qcom,osm-pll-setup") ||
	    of_property_present(np, "qcom,perfcl-apcs-mem-acc-threshold-voltage"))
		return -EOPNOTSUPP;
	if (!id)
		of_property_read_u32(np, "qcom,pwrcl-fixed-bin", &bin);
	snprintf(name, sizeof(name), "qcom,%s-speedbin%u-v0", cluster, bin);
	count = of_property_count_u32_elems(np, name);
	if (count <= 0 || count % 5 || count / 5 < 2 || count / 5 > OSM_ROWS)
		return -EINVAL;
	n = count / 5;
	ret = of_property_read_u32_array(np, name, (u32 *)lut, count);
	if (ret)
		return ret;
	snprintf(name, sizeof(name), "qcom,%s-voltage-floor%s", cluster,
		 id && bin == 2 && of_property_present(np, "qcom,perfcl-voltage-floor-bin2") ? "-bin2" : "");
	corners = of_property_read_variable_u32_array(np, name, floor, 1, OSM_ROWS);
	if (corners < 0)
		return corners;
	snprintf(name, sizeof(name), "qcom,%s-voltage-ceiling%s", cluster,
		 id && bin == 2 && of_property_present(np, "qcom,perfcl-voltage-ceiling-bin2") ? "-bin2" : "");
	if (of_property_count_u32_elems(np, name) != corners)
		return -EINVAL;
	ret = of_property_read_u32_array(np, name, ceiling, corners);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "qcom,apm-threshold-voltage", &apm_uv);
	if (ret)
		return ret;
	ret = of_property_read_u32_index(np, "smartisan,osm-boot-hz", id, &boot_hz);
	if (ret)
		return ret;
	nreg = regulator_count_voltages(reg);
	if (nreg <= 0 || nreg > OSM_ROWS)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		u32 vc = lut[i].corner, uv;
		int calibrated;

		if (!vc || vc > corners || vc >= nreg || vc < prev_corner ||
		    lut[i].spare < 1 || lut[i].spare > 3 ||
		    (i && (lut[i].hz <= lut[i - 1].hz ||
		     lut[i].spare < lut[i - 1].spare ||
		     (vc == prev_corner && lut[i].spare != lut[i - 1].spare))))
			return -EINVAL;
		calibrated = regulator_list_corner_voltage(reg, vc);
		if (calibrated <= 0)
			return calibrated ?: -EINVAL;
		uv = calibrated / 1000 * 1000;
		if (uv < floor[vc - 1] || uv > ceiling[vc - 1] || uv < prev_uv ||
		    uv / 1000 > FIELD_MAX(OSM_MILLIVOLTS))
			return -ERANGE;
		voltage[i] = uv;
		if (apm_vc == 39 && uv >= apm_uv) {
			apm_vc = vc - 1;
			apm_pre = apm_vc ? apm_vc - 1 : 0xff;
		}
		if (lut[i].hz == boot_hz)
			p->boot_index = i;
		prev_uv = uv;
		prev_corner = vc;
	}
	if (lut[0].hz != 300000000 || !p->boot_index || nreg != corners + 1 || prev_corner > nreg - 1)
		return -EINVAL; /* Require exactly the factory APM crossover corner. */

	/* Cycle counter ratio 200MHz/19.2MHz, factory integer division. */
	OSM_PLAN_WRITE(0x1f00, BIT(0) | ((200000000 / 19200000 - 1) << 1) | BIT(8));
	/* Exact five-cell LUT conversion and repetition of the final row. */
	for (i = 0; i < OSM_ROWS; i++) {
		unsigned int e = min(i, n - 1);
		u32 off = OSM_ROW(i);

		OSM_PLAN_WRITE(off, i);
		OSM_PLAN_WRITE(off + 4, lut[e].freq);
		OSM_PLAN_WRITE(off + 8, FIELD_PREP(OSM_CORNER, lut[e].corner - 1) |
			       FIELD_PREP(OSM_MILLIVOLTS, voltage[e] / 1000));
		OSM_PLAN_WRITE(off + 12, lut[e].override);
		OSM_PLAN_WRITE(off + 20, lut[e].spare);
	}
	ret = osm_cold_policy(np, id, p);
	if (ret)
		return ret;
	/* The shipping sequencer uses secure writes for MEM-ACC and APM. */
	curr_level = lut[0].spare;
	for (i = 0; i < n && curr_level != 3; i++) {
		if (lut[i].spare != curr_level) {
			if (j >= ARRAY_SIZE(mem_map) || lut[i].corner < 2)
				return -EINVAL;
			mem_map[j++] = lut[i].corner - 2;
			curr_level = lut[i].spare;
		}
	}
	mem_threshold[0] = mem_map[0];
	mem_threshold[1] = mem_map[0] + 1;
	mem_threshold[2] = mem_map[1];
	mem_threshold[3] = mem_map[1] + 1;
	for (i = 0; i < 4; i++)
		OSM_PLAN_SEC(COLD_SEQ(55 + i), mem_threshold[i]);
	for (i = 0; i < n; i++)
		if (mem_threshold[3] == lut[i].corner - 1)
			OSM_PLAN_SEC(COLD_SEQ(32), lut[i].freq & 0xff);
	if (apm_vc)
		OSM_PLAN_WRITE(0x1048, apm_vc);
	OSM_PLAN_SEC(COLD_SEQ(72), nreg - 1);
	OSM_PLAN_SEC(COLD_SEQ(15), apm_vc);
	OSM_PLAN_SEC(COLD_SEQ(31), apm_pre);
	OSM_PLAN_SEC(COLD_SEQ(76), 0x39 | (apm_vc << 6));
	return 0;
}
#undef OSM_PLAN_WRITE
#undef OSM_PLAN_OR
#undef OSM_PLAN_SEC

/* Check factory TZ-installed physical references before touching OSM. */
static int osm_cold_check_tz(struct device *dev, resource_size_t phys, int id)
{
	static const struct {
		u32 reg;
		const char *prop;
	} refs[] = {
		{ 2, "qcom,apm-mode-ctl" },
		{ 3, "qcom,apm-ctrl-status" },
		{ 16, "qcom,apcs-cfg-rcgr" },
		{ 33, "qcom,apcs-cmd-rcgr" },
		{ 37, "qcom,apcs-itm-present" },
	};
	u32 expected, actual;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(refs); i++) {
		ret = of_property_read_u32_index(dev->of_node, refs[i].prop, id, &expected);
		if (ret)
			return ret;
		ret = qcom_scm_io_readl(phys + COLD_SEQ(refs[i].reg), &actual);
		if (ret)
			return ret;
		if (actual != expected)
			return -ENODEV;
	}
	/* Original TZ path assumes SEQ_REG49 points to SEQ_REG28. */
	ret = qcom_scm_io_readl(phys + COLD_SEQ(49), &actual);
	if (ret)
		return ret;
	return actual == phys + COLD_SEQ(28) ? 0 : -ENODEV;
}

static int osm_cold_apply_plan(struct osm_domain *dom, resource_size_t phys,
			       struct osm_cold_plan *p)
{
	int i, ret;
	u32 val, actual;

	if (readl(dom->base + OSM_ENABLE))
		return -EBUSY;
	for (i = 0; i < p->count; i++) {
		struct osm_cold_write *w = &p->writes[i];

		if (w->secure) {
			ret = qcom_scm_io_writel(phys + w->offset, w->value);
			if (ret)
				return ret;
			ret = qcom_scm_io_readl(phys + w->offset, &actual);
			if (ret)
				return ret;
			if (actual != w->value)
				return -EIO;
		} else {
			val = readl(dom->base + w->offset);
			val = (val & ~w->mask) | w->value;
			writel(val, dom->base + w->offset);
			actual = readl(dom->base + w->offset);
			if ((actual & w->mask) != w->value)
				return -EIO;
		}
	}
	return 0;
}

static int osm_cold_start(struct platform_device *pdev, struct osborn_osm *osm,
			  u32 bin)
{
	struct device *dev = &pdev->dev;
	struct osm_cold_plan *plans;
	struct regulator *reg[OSM_DOMAINS];
	struct resource *res;
	struct clk *aux, *xo;
	void __iomem *common;
	u32 val, clk_rate, xo_rate;
	int id, ret;

	/* No writes when only one domain is enabled. */
	for (id = 0; id < OSM_DOMAINS; id++)
		if (readl(osm->domains[id].base + OSM_ENABLE))
			return -EBUSY;
	if (of_property_read_u32(dev->of_node, "qcom,osm-clk-rate", &clk_rate) ||
	    of_property_read_u32(dev->of_node, "qcom,xo-clk-rate", &xo_rate) ||
	    clk_rate != 200000000 || xo_rate != 19200000)
		return -EINVAL;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) != 2 * OSM_DOMAIN_SIZE)
		return -EINVAL;
	plans = devm_kcalloc(dev, OSM_DOMAINS, sizeof(*plans), GFP_KERNEL);
	if (!plans)
		return -ENOMEM;
	for (id = 0; id < OSM_DOMAINS; id++) {
		reg[id] = devm_regulator_get(dev, id ? "vdd-perfcl" : "vdd-pwrcl");
		if (IS_ERR(reg[id]))
			return PTR_ERR(reg[id]);
		ret = osm_cold_make_plan(dev, id, bin, reg[id], &plans[id]);
		if (ret)
			return ret;
		ret = osm_cold_check_tz(dev, res->start + id * OSM_DOMAIN_SIZE, id);
		if (ret)
			return dev_err_probe(dev, ret, "OSM TZ sequencer preflight failed for domain %d\n", id);
	}

	aux = devm_clk_get(dev, "aux_clk");
	if (IS_ERR(aux))
		return PTR_ERR(aux);
	xo = devm_clk_get(dev, "xo_a");
	if (IS_ERR(xo))
		return PTR_ERR(xo);
	if (clk_get_rate(xo) != xo_rate)
		return -EINVAL;
	common = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(common))
		return PTR_ERR(common);
	/* On the factory path the hardware is already clocked. Do not change
	 * a running CPU's auxiliary clock if it differs from the stock rate.
	 */
	if (clk_get_rate(aux) != 300000000)
		return -EOPNOTSUPP;
	ret = clk_prepare_enable(aux);
	if (ret)
		return ret;

	/* A failed partial write must never be retried as a fresh probe. */
	osm->cold_touched = true;
	for (id = 0; id < OSM_DOMAINS; id++) {
		ret = osm_cold_apply_plan(&osm->domains[id],
					 res->start + id * OSM_DOMAIN_SIZE, &plans[id]);
		if (ret)
			goto failed;
	}
	/* Same CFG source/divider fields as factory clk_rcg2's F(200MHz, 1, 1.5). */
	val = readl(common + COLD_APB_RCG_CFG);
	writel((val & ~COLD_RCG_MASK) | COLD_RCG_VALUE, common + COLD_APB_RCG_CFG);
	val = readl(common + COLD_APB_RCG_CMD);
	writel(val | BIT(0), common + COLD_APB_RCG_CMD);
	ret = readl_poll_timeout(common + COLD_APB_RCG_CMD, val, !(val & BIT(0)), 1, 500);
	if (ret)
		goto failed;

	for (id = 0; id < OSM_DOMAINS; id++) {
		writel(0, osm->domains[id].base + OSM_DESIRED);
		if (readl(osm->domains[id].base + OSM_DESIRED)) {
			ret = -EIO;
			goto failed;
		}
	}
	/* No ACD MMIO resource in either shipping Osborn DT. */
	udelay(5);
	for (id = 0; id < OSM_DOMAINS; id++) {
		writel(1, osm->domains[id].base + OSM_ENABLE);
		if (readl(osm->domains[id].base + OSM_ENABLE) != 1) {
			ret = -EIO;
			goto failed;
		}
	}
	udelay(5);
	for (id = 0; id < OSM_DOMAINS; id++) {
		writel(plans[id].boot_index, osm->domains[id].base + OSM_DESIRED);
		if (readl(osm->domains[id].base + OSM_DESIRED) != plans[id].boot_index) {
			ret = -EIO;
			goto failed;
		}
	}
	/* The aux clock is deliberately held for the lifetime of the CPU. */
	return 0;
failed:
	/* Never turn off a clock potentially selected by a live CPU. */
	dev_err(dev, "OSM cold-init stopped after a partial write (%d); no cpufreq registration\n", ret);
	return ret;
}
