// SPDX-License-Identifier: GPL-2.0-only
/* OS105 CPRh fuse positions and corner data from Smartisan U3ProKernel
 * 2609e92e3619304ba4be72cbe6c14e869ddc0294. QFPROM bits are relative
 * to corrected CPU calibration row 65 (physical address 0x784208).
 */
#define CPRH_MAX_CORNERS 8
#define CPRH_FUSE_CORNERS 5
#define CPRH_OTP_SIZE 56

struct cprh_calibration {
	u16 volt_bit[5], ro_bit[5], quot_bit[5], offset_bit[5];
	s32 ref_uv[5], open_adj_uv[5], closed_adj_uv[5];
	u32 ro_scale[16], floor_uv[8], ceiling_uv[8], range_uv[8];
	u32 fmax[5], freq_hz[3][8];
	u32 count;
};

static const struct cprh_calibration osborn_cprh_calibration[] = {
	{
		.volt_bit = { 162, 156, 387, 150, 144 },
		.ro_bit = { 140, 136, 56, 132, 128 },
		.quot_bit = { 204, 192, 393, 180, 168 },
		.offset_bit = { 0, 230, 405, 223, 216 },
		.ref_uv = { 644000, 724000, 788000, 868000, 1068000 },
		.open_adj_uv = { -4000, 4000, 7000, 19000, -8000 },
		.closed_adj_uv = { -32000, -30000, -29000, -38000, -36000 },
		.ro_scale = { 3600, 3600, 3830, 2430, 2520, 2700, 1790, 1760, 1970, 1880, 2110, 2010, 2510, 4900, 4370, 4780 },
		.floor_uv = { 588000, 588000, 596000, 652000, 712000, 744000, 784000, 844000 },
		.ceiling_uv = { 724000, 724000, 724000, 788000, 868000, 1068000, 1068000, 1068000 },
		.range_uv = { 32000, 32000, 32000, 40000, 44000, 40000, 40000, 40000 },
		.fmax = { 1, 2, 3, 4, 7 },
		.freq_hz = {
			{ 300000000, 633600000, 902400000, 1113600000, 1401600000, 1536000000, 1747200000, 1843200000 },
			{ 300000000, 633600000, 902400000, 1113600000, 1401600000, 1536000000, 1747200000, 1843200000 },
			{ 300000000, 633600000, 902400000, 1113600000, 1401600000, 1536000000, 1612800000, 1843200000 },
		},
		.count = 8,
	},
	{
		.volt_bit = { 273, 279, 267, 261, 362 },
		.ro_bit = { 253, 257, 249, 245, 78 },
		.quot_bit = { 309, 321, 297, 285, 368 },
		.offset_bit = { 0, 347, 340, 333, 380 },
		.ref_uv = { 724000, 788000, 868000, 988000, 1068000 },
		.open_adj_uv = { 16000, 27000, 39000, 39000, 20000 },
		.closed_adj_uv = { -22000, -9000, -7000, -2000, 11000 },
		.ro_scale = { 4040, 4230, 0, 2210, 2560, 2450, 2230, 2220, 2410, 2300, 2560, 2470, 1600, 3120, 2620, 2280 },
		.floor_uv = { 588000, 596000, 652000, 712000, 744000, 784000, 844000 },
		.ceiling_uv = { 724000, 724000, 788000, 868000, 988000, 988000, 1068000 },
		.range_uv = { 40000, 40000, 40000, 40000, 66000, 66000, 40000 },
		.fmax = { 1, 2, 3, 5, 6 },
		.freq_hz = {
			{ 300000000, 1113600000, 1401600000, 1747200000, 1958400000, 2150400000, 2457600000 },
			{ 300000000, 1113600000, 1401600000, 1747200000, 1958400000, 2150400000, 2208000000 },
			{ 300000000, 1113600000, 1401600000, 1747200000, 1804800000, 2150400000, 2208000000 },
		},
		.count = 7,
	},
};

struct cprh_corner {
	u32 hz, open_uv, floor_uv, ro, quot, reg;
};

struct cprh_plan {
	u32 count, base_quot[16];
	struct cprh_corner corners[CPRH_MAX_CORNERS + 1];
};

static u32 cprh_fuse(const u8 *otp, u32 bit, u32 width)
{
	u32 i, value = 0;

	for (i = 0; i < width; i++)
		if (otp[(bit + i) / 8] & BIT((bit + i) % 8))
			value |= BIT(i);
	return value;
}

/* Keep the stock upper endpoint minus truncated difference convention. */
static u32 cprh_interpolate(u32 x, u32 x1, u32 x2, u32 y1, u32 y2)
{
	if (x1 >= x2 || x < x1 || x > x2 || y1 > y2)
		return y2;
	return y2 - div_u64((u64)(x2 - x) * (y2 - y1), x2 - x1);
}

/* U3ProKernel cpr3-util.c and cprh-kbss-regulator.c, for the OS105 DT.
 * Its per-fuse voltage adjustments are shared by all supported fuse combos.
 * Neither aging adjustment nor per-core/per-temperature margins are enabled.
 */
static int cprh_make_plan(const u8 *otp, u32 bin, unsigned int domain, struct cprh_plan *plan)
{
	const struct cprh_calibration *cfg = &osborn_cprh_calibration[domain];
	s32 voltage[5], quot_high[5], quot_low[5], ro[5], offset[5];
	const u32 *freq;
	u32 previous_floor = 0;
	int i, j;

	if (bin != 0 && bin != 1 && bin != 3)
		return -EINVAL;
	freq = cfg->freq_hz[bin == 3 ? 2 : bin];

	for (i = 0; i < CPRH_FUSE_CORNERS; i++) {
		u32 fuse = cprh_fuse(otp, cfg->volt_bit[i], 6);
		s32 steps = (fuse & BIT(5)) ? -(s32)(fuse & 31) : fuse;

		voltage[i] = cfg->ref_uv[i] + steps * 10000 + cfg->open_adj_uv[i];
		if (i)
			voltage[i] = max(voltage[i], voltage[i - 1]);
		quot_high[i] = cprh_fuse(otp, cfg->quot_bit[i], 12);
		ro[i] = cprh_fuse(otp, cfg->ro_bit[i], 4);
		offset[i] = i ? cprh_fuse(otp, cfg->offset_bit[i], 7) * 5 : 0;
	}
	/* The downstream driver adjusts the lowest target before deriving the
	 * raw low and high endpoints of all remaining fuse corners.
	 */
	quot_high[0] += (s32)cfg->ro_scale[ro[0]] * cfg->closed_adj_uv[0] / 1000000;
	quot_low[0] = quot_high[0];
	for (i = 1; i < CPRH_FUSE_CORNERS; i++) {
		quot_low[i] = ro[i] == ro[i - 1] ? quot_high[i - 1] : quot_high[i] - offset[i];
		quot_high[i] = max(quot_high[i], quot_low[i]);
	}
	for (i = 1; i < CPRH_FUSE_CORNERS; i++) {
		s32 scale = cfg->ro_scale[ro[i]];

		quot_high[i] += scale * cfg->closed_adj_uv[i] / 1000000;
		if (ro[i] == ro[i - 1])
			quot_low[i] = quot_high[i - 1];
		else
			quot_low[i] += scale * cfg->closed_adj_uv[i - 1] / 1000000;
		quot_high[i] = max(quot_high[i], quot_low[i]);
	}
	for (i = 0, j = 0; i < CPRH_FUSE_CORNERS; i++) {
		u32 first = i ? cfg->fmax[i - 1] : 0;
		u32 last = cfg->fmax[i];

		for (; j <= last; j++) {
			struct cprh_corner *c = &plan->corners[j];
			u32 uv, floor;

			c->hz = freq[j];
			c->ro = ro[i];
			if (quot_low[i] <= 0 || quot_high[i] > 4095)
				return -ERANGE;
			c->quot = cprh_interpolate(freq[j], freq[first], freq[last],
						  quot_low[i], quot_high[i]);
			if (j && plan->corners[j - 1].ro == c->ro)
				c->quot = max(c->quot, plan->corners[j - 1].quot);
			if (!plan->base_quot[c->ro] || c->quot < plan->base_quot[c->ro])
				plan->base_quot[c->ro] = c->quot;

			uv = cprh_interpolate(freq[j], freq[first], freq[last],
					     voltage[i ? i - 1 : 0], voltage[i]);
			uv = clamp(roundup(uv, 4000U), cfg->floor_uv[j], cfg->ceiling_uv[j]);
			floor = cfg->floor_uv[j];
			/* APM threshold 872 mV, hysteresis 20 mV. */
			if (floor < 872000 && cfg->ceiling_uv[j] >= 872000 && uv >= 872000)
				floor = max(floor, 852000U);
			floor = max(floor, roundup(uv - cfg->range_uv[j], 4000U));
			c->floor_uv = max(previous_floor, floor);
			c->open_uv = max(uv, c->floor_uv);
			previous_floor = c->floor_uv;
		}
	}
	/* APM switches rails with a dedicated open-loop corner after the
	 * active corners. The OS105 DT has no separate MEM-ACC crossover.
	 */
	plan->count = cfg->count + 1;
	plan->corners[cfg->count] = (struct cprh_corner){ .open_uv = 872000, .floor_uv = 872000 };
	for (i = 0; i < plan->count; i++) {
		struct cprh_corner *c = &plan->corners[i];
		u32 init = (c->open_uv - 400000) / 4000;
		u32 floor = (c->floor_uv - 400000) / 4000;
		u32 delta = c->hz ? DIV_ROUND_UP(c->quot - plan->base_quot[c->ro], 4) : 0;

		if (init > 255 || floor > 255 || delta > 511)
			return -ERANGE;
		c->reg = init | (floor << 8) | (delta << 16) | (c->ro << 25);
		if (!c->hz)
			c->reg |= BIT(29);
	}
	return 0;
}
