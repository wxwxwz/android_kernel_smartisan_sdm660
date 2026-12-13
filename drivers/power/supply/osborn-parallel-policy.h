/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Smartisan U3ProKernel qcom/battery.c and smb1351-charger.c.
 * USBIN_USBIN, internal current sense (slave current crosses main BATFET).
 * All quantities are uA/uV; floor to hardware setpoints, never round up.
 */
#ifndef _OSBORN_PARALLEL_POLICY_H
#define _OSBORN_PARALLEL_POLICY_H

#define OSBORN_PL_MIN_ICL	1400000U
#define OSBORN_PL_MIN_FCC	500000U
#define OSBORN_PL_ICL_DELTA	300000U
#define OSBORN_PL_DELAY_MS	3000U
#define OSBORN_PL_TAPER_MS	100U
#define OSBORN_PL_RESIDUAL_PCT	75U

static const unsigned int osborn_smb1351_icl[] = {
	500000, 685000, 1000000, 1100000, 1200000, 1300000, 1500000,
	1600000, 1700000, 1800000, 2000000, 2200000, 2500000, 3000000,
};
static const unsigned int osborn_smb1351_fcc_fast[] = {
	1000000, 1200000, 1400000, 1600000, 1800000, 2000000, 2200000,
	2400000, 2600000, 2800000, 3000000, 3400000, 3600000, 3800000,
	4000000, 4640000,
};
static const unsigned int osborn_smb1351_fcc_pre[] = {
	200000, 300000, 400000, 500000, 600000, 700000,
};

static inline int osborn_pl_floor(const unsigned int *table,
				  unsigned int count, unsigned int ceiling)
{
	while (count)
		if (table[--count] <= ceiling)
			return count;
	return -1;
}

static inline unsigned int osborn_pl_icl_floor(unsigned int ua)
{
	int i = osborn_pl_floor(osborn_smb1351_icl,
			       sizeof(osborn_smb1351_icl) / sizeof(osborn_smb1351_icl[0]), ua);

	/* The original programs the USB500 mode for 500 mA. */
	return i < 0 ? 0 : osborn_smb1351_icl[i];
}

static inline unsigned int osborn_pl_fcc_floor(unsigned int ua)
{
	const unsigned int *table = osborn_smb1351_fcc_pre;
	unsigned int count = sizeof(osborn_smb1351_fcc_pre) / sizeof(osborn_smb1351_fcc_pre[0]);
	int i;

	if (ua >= 1000000) {
		table = osborn_smb1351_fcc_fast;
		count = sizeof(osborn_smb1351_fcc_fast) / sizeof(osborn_smb1351_fcc_fast[0]);
	}
	i = osborn_pl_floor(table, count, ua);
	return i < 0 ? 0 : table[i];
}

struct osborn_pl_plan {
	unsigned int budget_ua, main_icl_ua, slave_icl_ua;
	unsigned int main_fcc_ua, slave_fcc_ua, slave_fv_uv;
};

static inline bool osborn_pl_calculate(unsigned int configured_ua,
				       unsigned int settled_ua,
				       unsigned int fcc_ua,
				       unsigned int fv_uv,
				       unsigned int taper_pct,
				       struct osborn_pl_plan *p)
{
	unsigned int budget = configured_ua < settled_ua ? configured_ua : settled_ua;

	*p = (struct osborn_pl_plan){ 0 };
	if (budget <= OSBORN_PL_MIN_ICL || budget > 3000000 ||
	    !fcc_ua || fcc_ua > 3400000 || fv_uv < 3500000 ||
	    fv_uv > 4402500 || taper_pct > 100)
		return false;
	p->budget_ua = budget;
	/* Stock slave_pct=50; slave ICL is 10 percentage points less. */
	p->slave_icl_ua = osborn_pl_icl_floor(budget * 40 / 100);
	p->main_icl_ua = (budget - p->slave_icl_ua) / 25000 * 25000;
	p->main_fcc_ua = fcc_ua;
	p->slave_fcc_ua = osborn_pl_fcc_floor(fcc_ua * 50 / 100 * taper_pct / 100);
	/* Unlike the factory +50mV vote, keep the board pack ceiling. */
	p->slave_fv_uv = 3500000 + (fv_uv - 3500000) / 20000 * 20000;
	return p->slave_icl_ua && p->main_icl_ua &&
	       p->slave_fcc_ua >= OSBORN_PL_MIN_FCC;
}

static inline unsigned int osborn_pl_taper_next(unsigned int pct)
{
	return pct * OSBORN_PL_RESIDUAL_PCT / 100;
}
enum osborn_pl_stage {
	OSBORN_PL_PREPARE,
	OSBORN_PL_RESERVE,
	OSBORN_PL_ENABLE,
	OSBORN_PL_ABORT,
};

/* Shared with host tests: the same ordered stages call the real hardware
 * backend. On any failure, abort must suspend before releasing headroom.
 */
static inline int osborn_pl_start_transaction(void *ctx,
				   int (*stage)(void *, enum osborn_pl_stage))
{
	int ret;

	ret = stage(ctx, OSBORN_PL_PREPARE);
	if (!ret)
		ret = stage(ctx, OSBORN_PL_RESERVE);
	if (!ret)
		ret = stage(ctx, OSBORN_PL_ENABLE);
	if (ret)
		stage(ctx, OSBORN_PL_ABORT);
	return ret;
}

static inline bool osborn_pl_restore_allowed(bool stopped, bool owned,
					       bool generation_ok, bool source_ok,
					       bool aicl_done, bool aicl_fault)
{
	return stopped && owned && generation_ok && source_ok && aicl_done && !aicl_fault;
}
#endif
