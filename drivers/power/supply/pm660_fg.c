// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm PM660 Gen3 fuel gauge telemetry.
 * Register layout and conversion factors from the Qualcomm downstream driver.
 */
#include <linux/osborn_hwinfo.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/workqueue.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_batterydata.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/qpnp/qpnp-revid.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#define FG_SUBTYPE		0x05
#define FG_SOC_IRQ_STATUS	0x10
#define FG_MSOC_EMPTY		BIT(5)
#define FG_SOC_MONOTONIC	0x09
#define FG_INFO_IRQ_STATUS	0x10
#define FG_INFO_MISSING		BIT(3)
#define FG_INFO_TEMP		0x50
#define FG_INFO_THERM_C1	0x5c
#define FG_JEITA_COLD		0x62
#define FG_JEITA_COOL		0x63
#define FG_JEITA_WARM		0x64
#define FG_JEITA_HOT		0x65
#define FG_BATT_MISS_CFG	0x6b
#define FG_BM_FROM_ID		BIT(0)
#define FG_BM_FROM_THERM	BIT(1)
#define FG_INFO_VOLTAGE		0xa0
#define FG_INFO_CURRENT		0xa2

#define FG_CYCLE_BUCKETS	8

struct pm660_cycles {
	u16 count[FG_CYCLE_BUCKETS];
	u8 start_soc[FG_CYCLE_BUCKETS];
	bool started[FG_CYCLE_BUCKETS];
	bool valid;
};

struct pm660_learning {
	int learned_uah;
	int start_uah;
	int start_counter;
	bool active;
	bool persist;
};

struct pm660_fg {
	struct pm660_learning learning;
	struct pm660_cycles cycles;
	unsigned int cycle_id;
	struct power_supply_desc desc;
	struct regmap *map;
	u32 soc_base;
	u32 info_base;
	u32 mem_base;
	u32 cutoff_mv;
	int nominal_uah;
	int update_irq;
	int msoc_irq;
	int bsoc_irq;
	bool force_profile;
	bool ima_requested;
	bool ima_clearing;
	struct completion soc_ready;
	struct completion soc_update;
	struct delayed_work pack_work;
	struct delayed_work soc_work;
	int previous_capacity;
	struct power_supply *psy;
	struct power_supply *bms;
	u32 pack_max_uv;
	atomic_t pack_events;
	int pack_event;
	bool pack_done;
	bool auto_recharge_soc;
	bool hold_soc_while_full;
	bool charge_full;
	bool recharge_soc_adjusted;
	bool soc_work_ready;
	bool bsoc_irq_requested;
	bool bsoc_irq_enabled;
	bool bsoc_irq_wake;
	int delta_soc;
	int maint_soc;
	int last_msoc;
	atomic_t maint_update_pending;
	u32 vbatt_full_mv;
	u32 recharge_soc_thr;
	u32 recharge_voltage_mv;
	struct iio_channel *id_channel;
	struct mutex pack_lock;
	bool present;
	const char *model;
	int id_ohms;
};

/*
 * Gen3 single-word IMA and profile sequence from U3ProKernel fg-memif.c,
 * fg-util.c and qpnp-fg-gen3.c, Copyright (c) 2016-2017 The Linux Foundation.
 */
#define FG_MEM_CFG	0x50
#define FG_MEM_CTL	0x51
#define FG_IMA_CFG	0x52
#define FG_IMA_READY	0x54
#define FG_IMA_EXC	0x55
#define FG_IMA_HW	0x56
#define FG_IMA_BEAT	0x57
#define FG_BYTE_EN	0x60
#define FG_ADDR		0x61
#define FG_WR_DATA	0x63
#define FG_RD_DATA	0x67
#define FG_DMA_STS	0x70
#define FG_DMA_CTL	0x71
#define FG_REQUEST	(BIT(7) | BIT(5))
#define FG_ERRORS	(BIT(7) | GENMASK(5, 3) | GENMASK(1, 0))
#define FG_RESTART	0x48
#define FG_OCV		(97 * 4 + 2)
#define FG_ESR		(99 * 4)
#define FG_RSLOW	(101 * 4)
#define FG_NOM_CAP	(58 * 4)
#define FG_ACT_CAP_BKUP	(74 * 4)
#define FG_ACT_CAP	(117 * 4)
#define FG_CYCLE_COUNT	(75 * 4)
#define FG_CC_SOC	(95 * 4)
#define FG_CC_SOC_SW	(96 * 4)
#define FG_CC_SOC_FULL	GENMASK(29, 0)
#define FG_PROFILE_START	(24 * 4)
#define FG_PROFILE_LEN		224
#define FG_PROFILE_COMPARE	148
#define FG_PROFILE_MARK		(FG_PROFILE_START + FG_PROFILE_LEN - 1)
#define FG_ESR_TIMER_DISCHG	(17 * 4)
#define FG_ESR_TIMER_CHG	(18 * 4)
#define FG_SYS_TERM_CURRENT	(6 * 4)
#define FG_CHG_TERM_CURRENT	(15 * 4 + 1)
#define FG_VBATT_FULL		(7 * 4)
#define FG_RECHARGE_SOC		(14 * 4 + 1)
#define FG_RECHARGE_VBATT	(16 * 4 + 1)
#define FG_FLOAT_VOLT		(16 * 4 + 2)
#define FG_BATT_SOC		(91 * 4)
#define FG_FULL_SOC		(93 * 4 + 2)
#define FG_MONOTONIC_SOC_SRAM	(94 * 4 + 2)
#define FG_FULL_SOC_RAW		255

static int pm660_fg_present(struct pm660_fg *fg)
{
	unsigned int status;
	int ret;

	if (atomic_read(&fg->pack_events) != fg->pack_event)
		return -EAGAIN;
	ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
	if (ret)
		return ret;
	return status & FG_INFO_MISSING ? -ENODEV : 0;
}

/* All accesses to this MEM_IF are serialized by pack_lock. */
static int pm660_ima_request(struct pm660_fg *fg)
{
	int ret;

	if (fg->ima_requested)
		return 0;
	ret = regmap_update_bits(fg->map, fg->mem_base + FG_MEM_CFG,
				 FG_REQUEST, FG_REQUEST);
	if (!ret)
		fg->ima_requested = true;
	return ret;
}

static int pm660_ima_release(struct pm660_fg *fg)
{
	bool clearing = fg->ima_clearing;
	int ret;

	if (clearing) {
		ret = regmap_update_bits(fg->map, fg->mem_base + FG_IMA_CFG, BIT(2), 0);
		if (ret)
			return ret;
		fg->ima_clearing = false;
		udelay(5);
	}
	if (fg->ima_requested) {
		ret = regmap_update_bits(fg->map, fg->mem_base + FG_MEM_CFG, FG_REQUEST, 0);
		if (ret)
			return ret;
		fg->ima_requested = false;
	}
	if (clearing)
		usleep_range(35, 40);
	return 0;
}

static int pm660_ima_idle(struct pm660_fg *fg)
{
	unsigned int value;
	int ret;

	/* Finish our previous cleanup if an SPMI write failed. */
	ret = pm660_ima_release(fg);
	if (ret)
		return ret;
	return regmap_read_poll_timeout(fg->map, fg->mem_base + FG_MEM_CFG, value,
					!(value & BIT(7)), 4000, 20000);
}

static int pm660_ima_clear(struct pm660_fg *fg)
{
	unsigned int base = fg->mem_base, hw, exc, dummy;
	int ret, cleanup, i;

	ret = regmap_update_bits(fg->map, base + FG_IMA_CFG, BIT(2) | BIT(4), BIT(2) | BIT(4));
	if (ret)
		return ret;
	fg->ima_clearing = true;
	ret = regmap_update_bits(fg->map, base + FG_MEM_CTL, GENMASK(7, 6), 0);
	if (ret)
		goto clear;
	ret = pm660_ima_request(fg);
	if (ret)
		goto clear;

	usleep_range(35, 40);
	for (i = 0; i < 250; i++) {
		ret = regmap_write(fg->map, base + FG_ADDR + 1, 0);
		if (ret)
			break;
		ret = regmap_write(fg->map, base + FG_WR_DATA + 3, 0);
		if (ret)
			break;
		ret = regmap_read(fg->map, base + FG_RD_DATA + 3, &dummy);
		if (ret)
			break;
		usleep_range(35, 40);
		ret = regmap_read(fg->map, base + FG_IMA_HW, &hw);
		if (ret)
			break;
		if (hw)
			continue;
		ret = regmap_read(fg->map, base + FG_IMA_EXC, &exc);
		if (ret || !exc)
			break;
	}
	if (i == 250)
		ret = -ETIMEDOUT;
clear:
	cleanup = pm660_ima_release(fg);
	return cleanup ?: ret;
}

static int pm660_ima_errors(struct pm660_fg *fg, bool init)
{
	unsigned int base = fg->mem_base, exc, hw;
	int ret;

	ret = regmap_read(fg->map, base + FG_IMA_EXC, &exc);
	if (ret)
		return ret;
	ret = regmap_read(fg->map, base + FG_IMA_HW, &hw);
	if (ret)
		return ret;
	if (!(exc & FG_ERRORS) && (!init || (hw & 0xf) == (hw >> 4)))
		return 0;
	ret = pm660_ima_clear(fg);
	return ret ?: -EAGAIN;
}

static int pm660_ima_init(struct pm660_fg *fg)
{
	unsigned int value, base = fg->mem_base;
	int ret;

	ret = pm660_ima_idle(fg);
	if (ret)
		return ret;
	ret = regmap_update_bits(fg->map, base + FG_IMA_CFG, BIT(3), BIT(3));
	if (ret)
		return ret;
	ret = regmap_read(fg->map, base + FG_DMA_STS, &value);
	if (ret)
		return ret;
	ret = regmap_update_bits(fg->map, base + FG_DMA_CTL, BIT(0),
				 value & GENMASK(2, 1) ? BIT(0) : 0);
	if (ret)
		return ret;
	ret = pm660_ima_errors(fg, true);
	return ret == -EAGAIN ? 0 : ret;
}

static int pm660_ima_ready(struct pm660_fg *fg)
{
	unsigned int value;
	int ret;

	usleep_range(30, 35);
	ret = regmap_read_poll_timeout(fg->map, fg->mem_base + FG_IMA_READY,
					value, value & BIT(1), 5000, 1250000);
	if (ret == -ETIMEDOUT) {
		int err = pm660_ima_errors(fg, false);

		return err ?: ret;
	}
	return ret;
}

static int pm660_ima_data(struct pm660_fg *fg, unsigned int addr, u8 *data,
			  unsigned int len, bool write)
{
	unsigned int base = fg->mem_base, count, offset, start_beat, end_beat;
	int ret;

	ret = regmap_update_bits(fg->map, base + FG_MEM_CTL, GENMASK(7, 6), write ? BIT(6) : 0);
	if (ret)
		return ret;
	ret = pm660_ima_ready(fg);
	if (ret)
		return ret;
	ret = regmap_read(fg->map, base + FG_IMA_BEAT, &start_beat);
	if (ret)
		return ret;

	while (len) {
		u8 word[2] = { addr / 4, 0 };

		if (write && atomic_read(&fg->pack_events) != fg->pack_event)
			return -EAGAIN;
		offset = addr % 4;
		count = min(len, 4 - offset);
		ret = regmap_bulk_write(fg->map, base + FG_ADDR, word, sizeof(word));
		if (ret)
			return ret;
		if (write) {
			ret = regmap_write(fg->map, base + FG_BYTE_EN, ((BIT(count) - 1) << offset));
			if (ret)
				return ret;
			ret = regmap_bulk_write(fg->map, base + FG_WR_DATA + offset, data, count);
			if (!ret && offset + count < 4)
				ret = regmap_write(fg->map, base + FG_WR_DATA + 3, 0);
		} else {
			ret = pm660_ima_ready(fg);
			if (!ret)
				ret = regmap_bulk_read(fg->map, base + FG_RD_DATA + offset, data, count);
		}
		if (ret)
			return ret;
		ret = pm660_ima_errors(fg, false);
		if (ret)
			return ret;
		ret = pm660_ima_ready(fg);
		if (ret)
			return ret;
		data += count;
		addr += count;
		len -= count;
	}
	ret = regmap_read(fg->map, base + FG_IMA_BEAT, &end_beat);
	if (ret)
		return ret;
	return (start_beat ^ end_beat) & 0xf ? -EAGAIN : 0;
}

static int pm660_ima_xfer(struct pm660_fg *fg, unsigned int addr, u8 *data,
			  unsigned int len, bool write)
{
	int ret, cleanup;

	if (!len || addr >= 1024 || len > 1024 - addr)
		return -EINVAL;
	ret = pm660_fg_present(fg);
	if (ret)
		return ret;
	ret = pm660_ima_idle(fg);
	if (ret)
		return ret;
	ret = pm660_ima_request(fg);
	if (ret)
		return ret;
	ret = pm660_ima_data(fg, addr, data, len, write);
	cleanup = pm660_ima_release(fg);
	return cleanup ?: ret;
}

static int pm660_profile_read(struct pm660_fg *fg, unsigned int addr, u8 *data, unsigned int len)
{
	int ret, i;

	for (i = 0; i < 3; i++) {
		ret = pm660_ima_xfer(fg, addr, data, len, false);
		if (ret != -EAGAIN)
			break;
	}
	return ret;
}

/* Gen3 FG_IMA_ATOMIC writes must start after an SOC_UPDATE interrupt. */
static int pm660_fg_wait_update(struct pm660_fg *fg)
{
	unsigned long ready;

	reinit_completion(&fg->soc_update);
	enable_irq(fg->update_irq);
	ready = wait_for_completion_timeout(&fg->soc_update, msecs_to_jiffies(1500));
	disable_irq(fg->update_irq);
	return ready ? 0 : -ETIMEDOUT;
}

static int pm660_profile_write(struct pm660_fg *fg, u8 *profile, u8 marker)
{
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = pm660_fg_wait_update(fg);
		if (ret)
			return ret;
		/* Keep a valid marker until the replacement can actually begin. */
		if (marker) {
			u8 invalid = 0;

			ret = pm660_ima_xfer(fg, FG_PROFILE_MARK, &invalid, 1, true);
			if (ret)
				return ret;
			marker = 0;
		}
		ret = pm660_ima_xfer(fg, FG_PROFILE_START, profile, FG_PROFILE_LEN, true);
		if (ret != -EAGAIN)
			break;
	}
	return ret;
}

/*
 * qpnp-fg-gen3.c:fg_bp_params_config() programs these v2 SRAM fields after
 * the profile is accepted. Keep the same fixed-point encodings used by the
 * stock PARAM() table instead of relying on charger register defaults.
 */
static int pm660_fg_write_esr_timer(struct pm660_fg *fg, const char *name,
				    unsigned int addr, bool end_of_charge)
{
	struct device *dev = fg->psy->dev.parent;
	u32 timer[2];
	u8 bytes[4], readback[4];
	int ret;

	if (!device_property_present(dev, name))
		return 0;
	ret = device_property_read_u32_array(dev, name, timer, ARRAY_SIZE(timer));
	if (ret || timer[0] > timer[1] || timer[1] > U16_MAX)
		return ret ?: -ERANGE;
	put_unaligned_le16(timer[1], bytes);
	put_unaligned_le16(end_of_charge ? 0 : timer[0], bytes + 2);
	ret = pm660_profile_read(fg, addr, readback, sizeof(readback));
	if (ret || !memcmp(bytes, readback, sizeof(bytes)))
		return ret;
	ret = pm660_ima_xfer(fg, addr, bytes, sizeof(bytes), true);
	if (!ret)
		ret = pm660_profile_read(fg, addr, readback, sizeof(readback));
	if (!ret && memcmp(bytes, readback, sizeof(bytes)))
		ret = -EIO;
	return ret;
}

/* pack_lock serializes timer changes with the fuel gauge SRAM/profile. */
static int pm660_fg_esr_state(struct pm660_fg *fg, bool sleep, bool eoc)
{
	int ret;

	ret = pm660_fg_write_esr_timer(fg, sleep ? "qcom,fg-esr-timer-asleep" :
				     "qcom,fg-esr-timer-awake", FG_ESR_TIMER_DISCHG, eoc);
	if (ret || (!sleep && !eoc))
		return ret;
	return pm660_fg_write_esr_timer(fg, "qcom,fg-esr-timer-charging",
					FG_ESR_TIMER_CHG, false);
}

static int pm660_fg_write_term_currents(struct pm660_fg *fg)
{
	struct device *dev = fg->psy->dev.parent;
	u32 raw;
	s64 code;
	u8 data[3], readback[3];
	int ret;

	/* PM660 Gen3 v2 table: termination current is a single signed byte;
	 * system termination is a signed 24-bit little endian value.
	 */
	if (device_property_present(dev, "qcom,fg-chg-term-current")) {
		ret = device_property_read_u32(dev, "qcom,fg-chg-term-current", &raw);
		if (ret || raw > 496)
			return ret ?: -ERANGE;
		code = div_s64((s64)raw * 100000, 390625);
		if (code > S8_MAX)
			return -ERANGE;
		data[0] = code;
		ret = pm660_ima_xfer(fg, FG_CHG_TERM_CURRENT, data, 1, true);
		if (!ret)
			ret = pm660_profile_read(fg, FG_CHG_TERM_CURRENT, readback, 1);
		if (!ret && readback[0] != data[0])
			ret = -EIO;
		if (ret)
			return ret;
	}
	if (device_property_present(dev, "qcom,fg-sys-term-current")) {
		ret = device_property_read_u32(dev, "qcom,fg-sys-term-current", &raw);
		if (ret || (s32)raw < -1000 || (s32)raw > 1000)
			return ret ?: -ERANGE;
		code = div_s64((s64)(s32)raw * 1000000, 122070);
		data[0] = code;
		data[1] = code >> 8;
		data[2] = code >> 16;
		ret = pm660_ima_xfer(fg, FG_SYS_TERM_CURRENT, data, sizeof(data), true);
		if (!ret)
			ret = pm660_profile_read(fg, FG_SYS_TERM_CURRENT, readback, sizeof(readback));
		if (!ret && memcmp(data, readback, sizeof(data)))
			ret = -EIO;
		if (ret)
			return ret;
	}
	return 0;
}

static int pm660_fg_write_bp_params(struct pm660_fg *fg, struct fwnode_handle *pack)
{
	u32 max_voltage_uv, raw, vbatt_full_uv;
	u8 data[2];
	int ret;

	if (!pack)
		return 0;
	ret = fwnode_property_read_u32(pack, "qcom,max-voltage-uv", &max_voltage_uv);
	if (ret)
		return ret;

	/*
	 * U3ProKernel overrides the profile value with the Smartisan CC/CV
	 * threshold before fg_bp_params_config(). Keep that board value
	 * configurable and fall back to the profile when it is absent.
	 */
	fg->pack_max_uv = max_voltage_uv;
	vbatt_full_uv = fg->vbatt_full_mv ? fg->vbatt_full_mv * 1000 : max_voltage_uv;
	raw = div_u64((u64)vbatt_full_uv * 1000, 244141);
	put_unaligned_le16(clamp_val(raw, 0U, U16_MAX), data);
	ret = pm660_ima_xfer(fg, FG_VBATT_FULL, data, sizeof(data), true);
	if (ret)
		return ret;

	/* 原厂 fg_hw_init() 在自动再充开启时写入默认 SRAM 再充门限。 */
	if (fg->auto_recharge_soc && fg->recharge_soc_thr > 0 &&
	    fg->recharge_soc_thr < 100) {
		raw = div_u64((u64)fg->recharge_soc_thr * 256, 100);
		data[0] = min_t(u32, raw, U8_MAX);
		ret = pm660_ima_xfer(fg, FG_RECHARGE_SOC, data, 1, true);
		if (ret)
			return ret;
	}

	/* 原厂在非自动 SOC 模式下保留板级再充电压。 */
	if (!fg->auto_recharge_soc && fg->recharge_voltage_mv > 0) {
		if (fg->recharge_voltage_mv <= 2000)
			return -ERANGE;
		raw = div_u64((u64)(fg->recharge_voltage_mv - 2000) * 1000, 15625);
		data[0] = min_t(u32, raw, U8_MAX);
		ret = pm660_ima_xfer(fg, FG_RECHARGE_VBATT, data, 1, true);
		if (ret)
			return ret;
	}

	/* FLOAT_VOLT: (mV - 2000) * 1000 / 15625. */
	raw = max_voltage_uv / 1000 > 2000 ?
		div_u64((u64)(max_voltage_uv / 1000 - 2000) * 1000, 15625) : 0;
	data[0] = min_t(u32, raw, U8_MAX);
	return pm660_ima_xfer(fg, FG_FLOAT_VOLT, data, 1, true);
}

static int pm660_fg_apply_profile(struct pm660_fg *fg, struct fwnode_handle *pack)
{
	u8 buffer[FG_PROFILE_LEN], profile[FG_PROFILE_LEN], marker;
	int ret, cleanup;

	if (fwnode_property_count_u8(pack, "qcom,fg-profile-data") != FG_PROFILE_LEN)
		return -EINVAL;
	ret = fwnode_property_read_u8_array(pack, "qcom,fg-profile-data", profile, sizeof(profile));
	if (ret)
		return ret;
	/* The final byte is the integrity marker. Publish it only after SOC_READY. */
	if (profile[FG_PROFILE_LEN - 1])
		return -EINVAL;
	ret = pm660_ima_init(fg);
	if (ret)
		return ret;
	ret = pm660_profile_read(fg, FG_PROFILE_MARK, &marker, 1);
	if (ret)
		return ret;
	if (marker == 3 || marker == 7 || marker == 9) {
		ret = pm660_profile_read(fg, FG_PROFILE_START, buffer, FG_PROFILE_COMPARE);
		if (ret)
			return ret;
		if (!memcmp(buffer, profile, FG_PROFILE_COMPARE) || !fg->force_profile)
			return 0;
	}
	ret = regmap_update_bits(fg->map, fg->soc_base + FG_RESTART, BIT(0), 0);
	if (ret)
		return ret;

	ret = pm660_profile_write(fg, profile, marker);
	if (ret)
		return ret;
	ret = pm660_profile_read(fg, FG_PROFILE_START, buffer, sizeof(buffer));
	if (ret)
		return ret;
	if (memcmp(profile, buffer, sizeof(buffer)))
		return -EIO;
	reinit_completion(&fg->soc_ready);
	ret = regmap_update_bits(fg->map, fg->soc_base + FG_RESTART, BIT(0), BIT(0));
	if (!ret && !wait_for_completion_timeout(&fg->soc_ready, msecs_to_jiffies(2000)))
		ret = -ETIMEDOUT;
	cleanup = regmap_update_bits(fg->map, fg->soc_base + FG_RESTART, BIT(0), 0);
	if (cleanup || ret)
		return cleanup ?: ret;
	marker = BIT(3) | BIT(0);
	ret = pm660_ima_xfer(fg, FG_PROFILE_MARK, &marker, 1, true);
	if (ret)
		return ret;
	ret = pm660_profile_read(fg, FG_PROFILE_MARK, buffer, 1);
	return ret ?: (buffer[0] == marker ? 0 : -EIO);
}

static irqreturn_t pm660_fg_complete(int irq, void *data)
{
	complete(data);
	return IRQ_HANDLED;
}

/* U3ProKernel fg_get_batt_id() takes the comparator off the ID pin. */
static int pm660_fg_read_id(struct pm660_fg *fg, int *ohms)
{
	unsigned int reg = fg->info_base + FG_BATT_MISS_CFG;
	unsigned int mask = FG_BM_FROM_ID | FG_BM_FROM_THERM;
	int ret, restore;

	ret = regmap_update_bits(fg->map, reg, mask, 0);
	if (ret)
		return ret;
	ret = iio_read_channel_processed(fg->id_channel, ohms);
	if (!ret)
		msleep(200);
	restore = regmap_update_bits(fg->map, reg, mask, FG_BM_FROM_ID);
	return restore ?: ret;
}

static struct fwnode_handle *pm660_fg_match_pack(struct fwnode_handle *packs, int ohms)
{
	struct fwnode_handle *best = NULL;
	unsigned int best_delta = UINT_MAX;
	u32 percent;

	if (!packs || ohms < 0)
		return NULL;

	if (is_of_node(packs)) {
		struct device_node *node;

		node = of_batterydata_get_best_profile(to_of_node(packs), ohms / 1000, NULL);
		/* The caller drops the returned node through fwnode_handle_put(). */
		return IS_ERR_OR_NULL(node) ? NULL : of_fwnode_handle(node);
	}

	if (fwnode_property_read_u32(packs, "qcom,batt-id-range-pct", &percent))
		return NULL;

	fwnode_for_each_available_child_node_scoped(packs, pack) {
		const char *model;
		u32 id, kohms = ohms / 1000;
		u32 delta;

		if (fwnode_property_read_u32(pack, "qcom,batt-id-kohm", &id) ||
		    fwnode_property_read_string(pack, "qcom,battery-type", &model))
			continue;

		delta = id > kohms ? id - kohms : kohms - id;
		if (delta < best_delta && delta <= div_u64((u64)id * percent, 100)) {
			fwnode_handle_put(best);
			best = fwnode_handle_get(pack);
			best_delta = delta;
		}
	}
	return best;
}

/*
 * 原厂 profile_load_work() 在参数校验或重载后读 SRAM 第 58 字的低两字节。
 * 电芯标称容量以 mAh 存放，Android Health 读取的 charge_full_design 使用 µAh。
 */
static int pm660_fg_nominal_capacity(struct pm660_fg *fg, int *uah)
{
	u8 data[2];
	int ret;

	ret = pm660_profile_read(fg, FG_NOM_CAP, data, sizeof(data));
	if (ret)
		return ret;
	*uah = get_unaligned_le16(data) * 1000;
	return 0;
}

static void pm660_fg_update_pack(struct work_struct *work)
{
	struct pm660_fg *fg = container_of(to_delayed_work(work), struct pm660_fg, pack_work);
	struct fwnode_handle *packs, *pack;
	struct power_supply *psy = fg->psy;
	unsigned int status;
	int event, ret, ohms;
	bool present;

	guard(mutex)(&fg->pack_lock);
	event = atomic_read(&fg->pack_events);
	ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
	if (ret)
		goto retry;
	present = !(status & FG_INFO_MISSING);
	if (event == fg->pack_event && present == fg->present && fg->pack_done)
		return;
	/* Neither the old pack's full latch nor its maintained SOC can
	 * describe a replacement pack, even if the PMIC still reports full.
	 */
	if (fg->pack_event != event || fg->present != present) {
		fg->charge_full = false;
		fg->delta_soc = 0;
		fg->maint_soc = 0;
		fg->last_msoc = 0;
	}
	fg->pack_event = event;
	fg->pack_max_uv = 0;
	fg->present = present;
	fg->model = NULL;
	fg->nominal_uah = 0;
	/* The 224-byte replacement profile includes the cycle count words. */
	memset(&fg->cycles, 0, sizeof(fg->cycles));
	memset(&fg->learning, 0, sizeof(fg->learning));
	fg->id_ohms = -ENODATA;
	osborn_hwinfo_set_battery_id(-ENODATA);
	fg->pack_done = false;
	if (!present)
		goto done;

	ret = pm660_fg_read_id(fg, &ohms);
	if (ret)
		goto retry;
	fg->id_ohms = ohms;
	osborn_hwinfo_set_battery_id(ohms);
	packs = fwnode_get_named_child_node(dev_fwnode(psy->dev.parent), "qcom,battery-data");
	pack = pm660_fg_match_pack(packs, ohms);
	fwnode_handle_put(packs);
	ret = 0;
	if (pack)
		ret = fwnode_property_read_string(pack, "qcom,battery-type", &fg->model);
	if (!ret && fg->mem_base) {
		pm_stay_awake(psy->dev.parent);
		if (pack) {
			ret = pm660_fg_apply_profile(fg, pack);
			if (!ret)
				ret = pm660_fg_write_bp_params(fg, pack);
			if (!ret)
				ret = pm660_fg_write_term_currents(fg);
			if (!ret)
				ret = pm660_fg_write_esr_timer(fg, "qcom,fg-esr-timer-awake",
							 FG_ESR_TIMER_DISCHG, false);
			if (!ret)
				ret = pm660_fg_write_esr_timer(fg, "qcom,fg-esr-timer-charging",
							 FG_ESR_TIMER_CHG, false);
			if (!ret)
				ret = pm660_fg_nominal_capacity(fg, &fg->nominal_uah);
		} else {
			/* 原厂对未匹配电芯沿用 PMIC 参数。只初始化读通道，保留参数区。 */
			ret = pm660_ima_init(fg);
		}
		pm_relax(psy->dev.parent);
	}
	fwnode_handle_put(pack);
	if (ret)
		goto retry;
done:
	fg->pack_done = true;
	dev_info(&psy->dev, "battery %s, ID %d ohms\n", fg->model ?: "unknown", fg->id_ohms);
	power_supply_changed(psy);
	if (fg->bms)
		power_supply_changed(fg->bms);
	return;

retry:
	fg->pack_done = false;
	dev_warn_ratelimited(&psy->dev, "battery characterization incomplete: %d\n", ret);
	power_supply_changed(psy);
	queue_delayed_work(system_freezable_wq, &fg->pack_work, msecs_to_jiffies(10000));
}

static irqreturn_t pm660_fg_missing_irq(int irq, void *data)
{
	struct pm660_fg *fg = data;

	atomic_inc(&fg->pack_events);
	mod_delayed_work(system_freezable_wq, &fg->pack_work, 0);
	return IRQ_HANDLED;
}

static ssize_t resistance_id_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct pm660_fg *fg = power_supply_get_drvdata(psy);

	guard(mutex)(&fg->pack_lock);
	if (fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;
	if (fg->id_ohms < 0)
		return fg->id_ohms;
	return sysfs_emit(buf, "%d\n", fg->id_ohms);
}
static DEVICE_ATTR_RO(resistance_id);

/*
 * Original Android charging/thermal daemon used
 * /sys/class/power_supply/battery/system_temp_level.
 * Route the level to the single primary charger owner through its phandle.
 */
static ssize_t system_temp_level_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	union power_supply_propval v;
	int ret;

	ret = power_supply_get_property_from_supplier(psy,
						      POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT, &v);
	return ret ? ret : sysfs_emit(buf, "%d\n", v.intval);
}

static ssize_t system_temp_level_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct power_supply *charger;
	union power_supply_propval v;
	int ret;

	ret = kstrtoint(buf, 0, &v.intval);
	if (ret || v.intval < 0)
		return ret ?: -EINVAL;
	charger = power_supply_get_by_reference(dev_fwnode(psy->dev.parent), "power-supplies");
	if (IS_ERR_OR_NULL(charger))
		return charger ? PTR_ERR(charger) : -ENODEV;
	ret = power_supply_set_property(charger, POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT, &v);
	power_supply_put(charger);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(system_temp_level);

static struct attribute *pm660_fg_attrs[] = {
	&dev_attr_resistance_id.attr,
	&dev_attr_system_temp_level.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pm660_fg);

static int pm660_configure_therm_coeffs(struct device *dev, struct pm660_fg *fg)
{
	const char *prop = "qcom,battery-thermal-coefficients";
	u8 coeffs[3];
	int ret;

	/* 原厂 fg_hw_init() 只在有完整三字节且 C1 非零时更新 C1 至 C3。 */
	if (device_property_count_u8(dev, prop) != ARRAY_SIZE(coeffs))
		return 0;
	ret = device_property_read_u8_array(dev, prop, coeffs, ARRAY_SIZE(coeffs));
	if (ret) {
		dev_warn(dev, "Cannot read battery thermal coefficients: %d\n", ret);
		return 0;
	}
	if (!coeffs[0])
		return 0;
	return regmap_bulk_write(fg->map, fg->info_base + FG_INFO_THERM_C1,
				 coeffs, sizeof(coeffs));
}

/* Keep tighter bootloader limits when applying the board's pack profile. */
static int pm660_configure_jeita(struct device *dev, struct pm660_fg *fg)
{
	u32 degrees[4];
	u8 old[4], clamped[4];
	int i, ret;

	if (!device_property_present(dev, "qcom,fg-jeita-thresholds"))
		return 0;
	ret = device_property_read_u32_array(dev, "qcom,fg-jeita-thresholds",
					     degrees, ARRAY_SIZE(degrees));
	if (ret)
		return ret;
	ret = regmap_bulk_read(fg->map, fg->info_base + FG_JEITA_COLD, old, sizeof(old));
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(clamped); i++) {
		if (degrees[i] > 97)
			return -ERANGE;
		clamped[i] = 2 * (degrees[i] + 30);
		if (i < 2)
			clamped[i] = max(clamped[i], old[i]);
		else
			clamped[i] = min(clamped[i], old[i]);
		if (i && clamped[i] <= clamped[i - 1])
			return -ERANGE;
	}
	if (!memcmp(old, clamped, sizeof(old)))
		return 0;
	return regmap_bulk_write(fg->map, fg->info_base + FG_JEITA_COLD,
				 clamped, sizeof(clamped));
}

/* 原厂 PM660 使用 v2 SRAM 表。开路电压为 15 位，内阻两项各为 16 位。
 * 电压单位为 µV，电阻单位为 µΩ。两项电阻必须分别取整后相加。
 */
static int pm660_fg_read_scaled(struct pm660_fg *fg, unsigned int addr, int *value)
{
	u8 data[2];
	unsigned int raw;
	int ret;

	ret = pm660_profile_read(fg, addr, data, sizeof(data));
	if (ret)
		return ret;
	raw = get_unaligned_le16(data);
	if (addr == FG_OCV)
		raw &= GENMASK(14, 0);
	*value = div_u64((u64)raw * 244141, 1000);
	return 0;
}

static int pm660_fg_sram_property(struct power_supply *psy,
				  enum power_supply_property prop, int *value)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);
	int first, second = 0;
	bool ocv = prop == POWER_SUPPLY_PROP_VOLTAGE_OCV;
	int ret;

	guard(mutex)(&fg->pack_lock);
	if (!fg->mem_base || !fg->pack_done || !fg->present ||
	    fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	/* 与加载参数共用 IMA 锁。换电池中断可以在两次读取之间发生。 */
	pm_stay_awake(psy->dev.parent);
	ret = pm660_fg_read_scaled(fg, ocv ? FG_OCV : FG_ESR, &first);
	if (!ret && !ocv)
		ret = pm660_fg_read_scaled(fg, FG_RSLOW, &second);
	pm_relax(psy->dev.parent);
	if (fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;
	if (ret) {
		/* 6.18 的 uevent 会遍历所有属性。记录总线错误，其余电池属性仍可上报。 */
		dev_dbg_ratelimited(&psy->dev, "SRAM property %u unavailable: %d\n", prop, ret);
		return -ENODATA;
	}
	*value = first + second;
	return 0;
}

/* U3ProKernel fg_load_learned_cap_from_sram(): the backup is in mAh.
 * Keep the fallback local to reporting, never rewrite the cell parameters.
 */
static int pm660_fg_learned_uah(int nominal, u16 backup_mah)
{
	int learned = backup_mah * 1000;

	if (!learned || abs(learned - nominal) > nominal / 2)
		return nominal;
	return learned;
}

/* CC_SOC and CC_SOC_SW are signed 32-bit values, with bit 30 minus one
 * representing full scale. Negative offsets must not be masked away.
 */
static int pm660_fg_counter_uah(s32 counter, int capacity)
{
	return div_s64((s64)counter * capacity, FG_CC_SOC_FULL);
}

/* Called with pack_lock held, only for a characterized pack. */
static int pm660_fg_read_charge(struct pm660_fg *fg, unsigned int addr, int *value)
{
	int capacity = fg->nominal_uah;
	u8 data[4];
	int ret;

	if (addr != FG_CC_SOC) {
		if (!fg->learning.learned_uah) {
			ret = pm660_profile_read(fg, FG_ACT_CAP_BKUP, data, 2);
			if (ret)
				return ret;
			fg->learning.learned_uah = pm660_fg_learned_uah(capacity,
								       get_unaligned_le16(data));
		}
		capacity = fg->learning.learned_uah;
		if (addr == FG_ACT_CAP_BKUP) {
			*value = capacity;
			return 0;
		}
	}

	ret = pm660_profile_read(fg, addr, data, sizeof(data));
	if (!ret)
		*value = pm660_fg_counter_uah((s32)get_unaligned_le32(data), capacity);
	return ret;
}

/* Restore the eight little-endian counters before the first sample. */
static int pm660_fg_restore_cycles(struct pm660_fg *fg)
{
	struct pm660_cycles *cycles = &fg->cycles;
	u8 data[FG_CYCLE_BUCKETS * 2];
	int i, ret;

	if (cycles->valid)
		return 0;
	ret = pm660_profile_read(fg, FG_CYCLE_COUNT, data, sizeof(data));
	if (ret)
		return ret;
	for (i = 0; i < FG_CYCLE_BUCKETS; i++)
		cycles->count[i] = get_unaligned_le16(data + i * 2);
	cycles->valid = true;
	return 0;
}

static int pm660_fg_bms_value(struct pm660_fg *fg, unsigned int addr, int *value)
{
	int ret, sample = 0;

	guard(mutex)(&fg->pack_lock);
	if (!fg->mem_base || !fg->pack_done || !fg->present || !fg->nominal_uah ||
	    fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	pm_stay_awake(fg->psy->dev.parent);
	if (addr == FG_CYCLE_COUNT) {
		ret = fg->cycle_id ? pm660_fg_restore_cycles(fg) : -ENODATA;
		if (!ret)
			sample = fg->cycles.count[fg->cycle_id - 1];
	} else {
		ret = pm660_fg_read_charge(fg, addr, &sample);
	}
	pm_relax(fg->psy->dev.parent);
	if (ret || fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	*value = sample;
	return 0;
}

static int pm660_fg_voltage(struct pm660_fg *fg, int *uv)
{
	u8 data[2];
	int ret;

	ret = regmap_bulk_read(fg->map, fg->info_base + FG_INFO_VOLTAGE,
			       data, sizeof(data));
	if (!ret)
		*uv = div_u64((u64)get_unaligned_le16(data) * 122070, 1000);
	return ret;
}

/* 量产系统的 CAPACITY 经 smart_fg_get_msoc() 走锤子的显示曲线。 */
static int pm660_fg_display_soc(u8 raw)
{
	if (!raw)
		return 0;
	if (raw <= 7)
		return 1;
	if (raw >= 249)
		return 100;
	return 1 + DIV_ROUND_CLOSEST((raw - 7) * 1000, 2459);
}

/* 原厂用 MONOTONIC_SOC 的双影子字节确认读数一致。 */
static int pm660_fg_raw_msoc(struct pm660_fg *fg, u8 *msoc)
{
	u8 soc[2];
	int ret, i;

	for (i = 0; i < 5; i++) {
		ret = regmap_bulk_read(fg->map, fg->soc_base + FG_SOC_MONOTONIC,
				       soc, sizeof(soc));
		if (ret)
			return ret;
		if (soc[0] == soc[1]) {
			*msoc = soc[0];
			return 0;
		}
	}

	return -EINVAL;
}

static int pm660_fg_read_capacity(struct pm660_fg *fg, int *capacity, bool raw)
{
	unsigned int status;
	u8 soc;
	int ret, uv;

	guard(mutex)(&fg->pack_lock);
	if (fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
	if (ret)
		return ret;
	if (status & FG_INFO_MISSING) {
		*capacity = 50;
		return 0;
	}

	/* 原厂 is_batt_empty() 同时看实时空电位和端电压；采样失败时继续读 SOC。 */
	ret = regmap_read(fg->map, fg->soc_base + FG_SOC_IRQ_STATUS, &status);
	if (!ret && (status & FG_MSOC_EMPTY) && !pm660_fg_voltage(fg, &uv) &&
	    uv < fg->cutoff_mv * 1000) {
		*capacity = 0;
		return 0;
	}

	if (fg->hold_soc_while_full && fg->charge_full) {
		*capacity = 100;
		return 0;
	}

	ret = pm660_fg_raw_msoc(fg, &soc);
	if (ret)
		return ret;
	if (fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	/* CAPACITY_RAW is a percentage, not the PMIC's 8-bit SOC code. */
	if (!raw)
		*capacity = pm660_fg_display_soc(soc);
	else if (fg->delta_soc > 0)
		*capacity = fg->maint_soc;
	else
		*capacity = DIV_ROUND_CLOSEST((unsigned int)soc * 100, FG_FULL_SOC_RAW);

	return 0;
}

static int pm660_fg_capacity(struct pm660_fg *fg, int *capacity)
{
	return pm660_fg_read_capacity(fg, capacity, false);
}

/* 原厂 v2 SRAM 表以 256/100 编码自动再充 SOC 阈值。 */
static int pm660_fg_set_recharge_soc(struct pm660_fg *fg, int recharge_soc)
{
	u8 value;
	int ret, i;

	if (!fg->auto_recharge_soc || recharge_soc < 0 || recharge_soc > 100)
		return 0;

	value = min_t(unsigned int, div_u64((u64)recharge_soc * 256, 100), U8_MAX);
	for (i = 0; i < 3; i++) {
		ret = pm660_ima_xfer(fg, FG_RECHARGE_SOC, &value, sizeof(value), true);
		if (ret != -EAGAIN)
			return ret;
	}

	return ret;
}

/* 原厂 v2 参数表以 (mV - 2000) * 1000 / 15625 编码再充电压。 */
static int pm660_fg_set_recharge_voltage(struct pm660_fg *fg, u32 voltage_mv)
{
	u64 raw;
	u8 value;
	int ret, i;

	if (fg->auto_recharge_soc || !voltage_mv)
		return 0;
	if (voltage_mv <= 2000)
		return -ERANGE;

	raw = div_u64((u64)(voltage_mv - 2000) * 1000, 15625);
	value = min_t(u64, raw, U8_MAX);
	for (i = 0; i < 3; i++) {
		ret = pm660_ima_xfer(fg, FG_RECHARGE_VBATT, &value, sizeof(value), true);
		if (ret != -EAGAIN)
			return ret;
	}

	return ret;
}

static void pm660_fg_bsoc_irq_cleanup(void *data)
{
	struct pm660_fg *fg = data;

	if (fg->bsoc_irq_wake)
		disable_irq_wake(fg->bsoc_irq);
	if (fg->bsoc_irq_enabled)
		disable_irq(fg->bsoc_irq);
}

static void pm660_fg_irq_wake_cleanup(void *data)
{
	disable_irq_wake((int)(uintptr_t)data);
}

/*
 * 原厂 fg_register_interrupts() 对 wakeable 中断调用 enable_irq_wake()，
 * 失败时只记录不返回。这里同样容忍唤醒失败，仅在成功时登记 devm 清理，
 * 清理先于 devm 释放中断执行。
 */
static int pm660_fg_irq_wake(struct device *dev, int irq, const char *name)
{
	int ret;

	ret = enable_irq_wake(irq);
	if (ret) {
		dev_warn(dev, "Cannot enable %s IRQ wake: %d\n", name, ret);
		return 0;
	}

	return devm_add_action_or_reset(dev, pm660_fg_irq_wake_cleanup,
					(void *)(uintptr_t)irq);
}

/* 原厂只在 CHARGE_DONE 时启用 BSOC delta 中断，并同步设置唤醒。 */
static void pm660_fg_set_bsoc_irq(struct pm660_fg *fg, bool enable)
{
	int ret;

	if (!fg->bsoc_irq_requested || fg->bsoc_irq_enabled == enable)
		return;

	if (enable) {
		enable_irq(fg->bsoc_irq);
		fg->bsoc_irq_enabled = true;
		if (!fg->bsoc_irq_wake) {
			ret = enable_irq_wake(fg->bsoc_irq);
			if (ret)
				dev_warn_ratelimited(&fg->psy->dev,
						     "Cannot enable BSOC IRQ wake: %d\n", ret);
			else
				fg->bsoc_irq_wake = true;
		}
	} else {
		if (fg->bsoc_irq_wake) {
			ret = disable_irq_wake(fg->bsoc_irq);
			if (ret)
				dev_warn_ratelimited(&fg->psy->dev,
						     "Cannot disable BSOC IRQ wake: %d\n", ret);
			else
				fg->bsoc_irq_wake = false;
		}
		disable_irq(fg->bsoc_irq);
		fg->bsoc_irq_enabled = false;
	}
}

/*
 * 移植 U3ProKernel qpnp-fg-gen3.c 的满电锁存、再充门限和维护 SOC。
 * SRAM 字段地址取自同文件的 BATT_SOC、FULL_SOC、MONOTONIC_SOC 和
 * v2 RECHARGE_SOC_THR 定义。所有 IMA 访问均由 pack_lock 串行化。
 */
static int pm660_fg_update_charge_state(struct pm660_fg *fg, bool update_maint,
					bool *state_changed)
{
	union power_supply_propval charge_done = {}, health = {}, online = {};
	u8 batt_soc[4], raw_msoc, full_soc[2], full_msoc[2] = { U8_MAX, U8_MAX };
	unsigned int recharge_soc;
	int msoc, new_recharge_soc, ret;
	bool input_present;

	*state_changed = false;
	if (!fg->hold_soc_while_full && !fg->auto_recharge_soc)
		return 0;
	ret = power_supply_get_property_from_supplier(fg->psy,
			POWER_SUPPLY_PROP_CHARGE_DONE, &charge_done);
	if (ret)
		return ret;
	if (fg->hold_soc_while_full)
		pm660_fg_set_bsoc_irq(fg, charge_done.intval);
	ret = power_supply_get_property_from_supplier(fg->psy,
			POWER_SUPPLY_PROP_HEALTH, &health);
	if (ret)
		return ret;
	ret = power_supply_get_property_from_supplier(fg->psy,
			POWER_SUPPLY_PROP_ONLINE, &online);
	if (ret)
		return ret;
	input_present = online.intval != 0;

	mutex_lock(&fg->pack_lock);
	if (!fg->mem_base || !fg->pack_done || !fg->present ||
	    fg->pack_event != atomic_read(&fg->pack_events)) {
		ret = -ENODATA;
		goto out;
	}
	if (fg->model) {
		ret = pm660_fg_esr_state(fg, false, input_present && charge_done.intval);
		if (ret)
			goto out;
	}
	ret = pm660_profile_read(fg, FG_BATT_SOC, batt_soc, sizeof(batt_soc));
	if (ret)
		goto out;
	ret = pm660_fg_raw_msoc(fg, &raw_msoc);
	if (ret)
		goto out;
	msoc = DIV_ROUND_CLOSEST((unsigned int)raw_msoc * 100, FG_FULL_SOC_RAW);

	/* 原厂仅在 TERM、SOC 至少 99% 且电池健康时锁存满电。 */
	if (fg->hold_soc_while_full && charge_done.intval && !fg->charge_full &&
	    msoc >= 99 && health.intval == POWER_SUPPLY_HEALTH_GOOD) {
		ret = pm660_fg_set_recharge_voltage(fg, 3700);
		if (ret)
			goto out;
		full_soc[0] = batt_soc[2];
		full_soc[1] = batt_soc[3];
		ret = pm660_ima_xfer(fg, FG_FULL_SOC, full_soc, sizeof(full_soc), true);
		if (ret)
			goto out;
		ret = pm660_ima_xfer(fg, FG_MONOTONIC_SOC_SRAM, full_msoc,
				     sizeof(full_msoc), true);
		if (ret)
			goto out;
		fg->charge_full = true;
		*state_changed = true;
	} else if (fg->hold_soc_while_full && fg->charge_full) {
		recharge_soc = DIV_ROUND_CLOSEST(fg->recharge_soc_thr *
						FG_FULL_SOC_RAW, 100);
		/* 原厂以 BATT_SOC 整数部分判断是否达到再充门限。 */
		if (batt_soc[3] <= recharge_soc) {
			fg->delta_soc = 100 - msoc;
			if (fg->delta_soc > 9) {
				fg->delta_soc = 0;
				fg->maint_soc = 0;
			} else {
				fg->maint_soc = 100;
				fg->last_msoc = msoc;
			}
			ret = pm660_fg_set_recharge_voltage(fg, fg->recharge_voltage_mv);
			if (ret)
				goto out;
			fg->charge_full = false;
			*state_changed = true;
		}
	}

	/* 插着电且终止充电时平移门限，拔掉输入后恢复设备树默认门限。 */
	if (fg->auto_recharge_soc && input_present && charge_done.intval &&
	    !fg->recharge_soc_adjusted) {
		new_recharge_soc = msoc - (100 - fg->recharge_soc_thr);
		ret = pm660_fg_set_recharge_soc(fg, new_recharge_soc);
		if (ret)
			goto out;
		fg->recharge_soc_adjusted = true;
	} else if (fg->auto_recharge_soc && !input_present &&
		   fg->recharge_soc_adjusted) {
		ret = pm660_fg_set_recharge_soc(fg, fg->recharge_soc_thr);
		if (ret)
			goto out;
		fg->recharge_soc_adjusted = false;
	}

	/* 原厂在单调 SOC 中断中逐步释放满电后的显示电量。 */
	if (update_maint && fg->delta_soc > 0) {
		if (msoc > fg->maint_soc) {
			fg->delta_soc = 0;
			fg->maint_soc = 0;
		} else if (msoc <= fg->last_msoc) {
			fg->maint_soc--;
			if (!(msoc % 10)) {
				fg->maint_soc--;
				fg->delta_soc--;
			}
		}
		fg->last_msoc = msoc;
	}
	ret = 0;
out:
	mutex_unlock(&fg->pack_lock);
	return ret;
}

/* Keep the old count until verified. If a transfer reports a late error
 * after committing to SRAM, retrying writes the same number, not another +1.
 */
static int pm660_fg_finish_bucket(struct pm660_fg *fg, unsigned int bucket)
{
	unsigned int addr = FG_CYCLE_COUNT + bucket * 2;
	struct pm660_cycles *cycles = &fg->cycles;
	u16 next = cycles->count[bucket] + 1;
	u8 data[2];
	int ret;

	put_unaligned_le16(next, data);
	ret = pm660_ima_xfer(fg, addr, data, sizeof(data), true);
	if (ret)
		return ret;
	ret = pm660_profile_read(fg, addr, data, sizeof(data));
	if (ret)
		return ret;
	if (get_unaligned_le16(data) != next)
		return -EIO;
	cycles->count[bucket] = next;
	cycles->started[bucket] = false;
	return 0;
}

/* qpnp-fg-gen3.c cycle_count_work() counts SOC ranges, not full cycles.
 * Use the MSB of BATT_SOC, never the user-visible smoothed percentage.
 */
static int pm660_fg_count_cycles(struct pm660_fg *fg, u8 soc, bool charging)
{
	unsigned int i, bucket = soc / (256 / FG_CYCLE_BUCKETS);
	struct pm660_cycles *cycles = &fg->cycles;
	int ret;

	if (charging) {
		if (cycles->started[bucket])
			return 0;
		if (bucket && cycles->started[bucket - 1]) {
			ret = pm660_fg_finish_bucket(fg, bucket - 1);
			if (ret)
				return ret;
		}
		cycles->started[bucket] = true;
		cycles->start_soc[bucket] = soc;
		return 0;
	}

	for (i = 0; i < FG_CYCLE_BUCKETS; i++) {
		if (!cycles->started[i])
			continue;
		if (soc > cycles->start_soc[i]) {
			ret = pm660_fg_finish_bucket(fg, i);
			if (ret)
				return ret;
		}
		cycles->started[i] = false;
	}
	return 0;
}

static int pm660_fg_prime_counter(struct pm660_fg *fg, u32 value)
{
	u8 data[4];
	int ret;

	put_unaligned_le32(value, data);
	ret = pm660_fg_wait_update(fg);
	if (ret)
		return ret;
	return pm660_ima_xfer(fg, FG_CC_SOC_SW, data, sizeof(data), true);
}

/* fg_save_learned_cap_to_sram(): backup for reboot, then FG_ALG input.
 * On an interrupted pair, retry the same capacity, never count it twice.
 */
static int pm660_fg_save_learning(struct pm660_fg *fg)
{
	int mah = fg->learning.learned_uah / 1000;
	u8 data[2];
	int ret;

	if (mah <= 0 || mah > S16_MAX)
		return -ERANGE;
	put_unaligned_le16(mah, data);
	ret = pm660_ima_xfer(fg, FG_ACT_CAP_BKUP, data, sizeof(data), true);
	if (!ret)
		ret = pm660_ima_xfer(fg, FG_ACT_CAP, data, sizeof(data), true);
	if (!ret)
		fg->learning.persist = false;
	return ret;
}

/* No cl-* overrides in the Osborn DTS. Use Gen3's default 15% start,
 * 15 to 45 degrees C and +0.5% / -10% per learning session.
 */
static int pm660_fg_learn(struct pm660_fg *fg, u32 soc, int status, int temp,
			   bool done, bool online)
{
	struct pm660_learning *cl = &fg->learning;
	u32 msb = soc >> 24;
	int ret, capacity, initial;
	s64 delta, final, upper, lower;
	u8 data[4];

	if (cl->persist)
		return pm660_fg_save_learning(fg);
	if (temp < 150 || temp > 450) {
		cl->active = false;
		cl->start_uah = 0;
		return 0;
	}
	if (!cl->active) {
		if (status != POWER_SUPPLY_STATUS_CHARGING ||
		    DIV_ROUND_CLOSEST(msb * 100, FG_FULL_SOC_RAW) > 15)
			return 0;
		ret = pm660_fg_read_charge(fg, FG_ACT_CAP_BKUP, &capacity);
		if (ret)
			return ret;
		initial = div_u64((u64)soc * FG_CC_SOC_FULL, U32_MAX);
		ret = pm660_fg_prime_counter(fg, initial);
		if (ret)
			return ret;
		cl->start_uah = div_u64((u64)capacity * msb, FG_FULL_SOC_RAW);
		cl->start_counter = initial;
		cl->active = true;
		return 0;
	}

	if (!done) {
		if (status == POWER_SUPPLY_STATUS_NOT_CHARGING ||
		    (status == POWER_SUPPLY_STATUS_DISCHARGING && !online)) {
			cl->active = false;
			cl->start_uah = 0;
		}
		return 0;
	}

	cl->active = false;
	final = cl->start_uah;
	cl->start_uah = 0;
	ret = pm660_profile_read(fg, FG_CC_SOC_SW, data, sizeof(data));
	if (ret)
		return ret;
	delta = (s64)(s32)get_unaligned_le32(data) - cl->start_counter;
	delta = div_s64(delta * 100, FG_CC_SOC_FULL);
	if (delta < 50)
		return -ERANGE;
	final += div_s64(delta * cl->learned_uah, 100);
	upper = div_s64((s64)cl->learned_uah * 1005, 1000);
	lower = div_s64((s64)cl->learned_uah * 900, 1000);
	ret = pm660_fg_prime_counter(fg, FG_CC_SOC_FULL);
	if (ret)
		return ret;
	cl->learned_uah = clamp(final, lower, upper);
	cl->persist = true;
	return pm660_fg_save_learning(fg);
}

static int pm660_fg_update_accounting(struct pm660_fg *fg)
{
	union power_supply_propval status, temp, done, online;
	int event = atomic_read(&fg->pack_events);
	int ret, cycle_ret = 0, inputs;
	u8 soc[4];

	if (!fg->mem_base || !fg->id_channel)
		return 0;
	ret = power_supply_get_property_from_supplier(fg->psy, POWER_SUPPLY_PROP_STATUS,
						      &status);
	if (ret || status.intval == POWER_SUPPLY_STATUS_UNKNOWN)
		return ret;
	inputs = power_supply_get_property(fg->psy, POWER_SUPPLY_PROP_TEMP, &temp);
	if (!inputs)
		inputs = power_supply_get_property_from_supplier(fg->psy,
							 POWER_SUPPLY_PROP_CHARGE_DONE, &done);
	if (!inputs)
		inputs = power_supply_get_property_from_supplier(fg->psy,
							 POWER_SUPPLY_PROP_ONLINE, &online);

	guard(mutex)(&fg->pack_lock);
	if (!fg->pack_done || !fg->present || !fg->nominal_uah ||
	    event != fg->pack_event || event != atomic_read(&fg->pack_events))
		return -ENODATA;

	pm_stay_awake(fg->psy->dev.parent);
	ret = pm660_profile_read(fg, FG_BATT_SOC, soc, sizeof(soc));
	if (ret || event != atomic_read(&fg->pack_events))
		goto out;
	if (fg->cycle_id) {
		cycle_ret = pm660_fg_restore_cycles(fg);
		if (!cycle_ret)
			cycle_ret = pm660_fg_count_cycles(fg, soc[3],
						status.intval == POWER_SUPPLY_STATUS_CHARGING);
	}
	if (inputs) {
		fg->learning.active = false;
		fg->learning.start_uah = 0;
		ret = inputs;
	} else if (event == atomic_read(&fg->pack_events)) {
		ret = pm660_fg_learn(fg, get_unaligned_le32(soc), status.intval,
				     temp.intval, done.intval, online.intval);
	}
out:
	pm_relax(fg->psy->dev.parent);
	return ret ?: cycle_ret;
}

/* 4.1.0 qpnp-fg-gen3.c 的 update_soc_work 轮询上报给 Android 的电量百分比。 */
static void pm660_fg_update_soc(struct work_struct *work)
{
	struct pm660_fg *fg = container_of(to_delayed_work(work), struct pm660_fg, soc_work);
	bool state_changed;
	int capacity, ret;

	ret = pm660_fg_update_accounting(fg);
	if (ret && ret != -ENODATA)
		dev_dbg_ratelimited(&fg->psy->dev, "Cannot update fuel gauge accounting: %d\n", ret);

	ret = pm660_fg_update_charge_state(fg,
					  atomic_xchg(&fg->maint_update_pending, 0),
					  &state_changed);
	if (ret && ret != -ENODATA)
		dev_dbg_ratelimited(&fg->psy->dev, "Cannot update stock charge state: %d\n", ret);

	ret = pm660_fg_capacity(fg, &capacity);
	if (ret) {
		dev_err_ratelimited(&fg->psy->dev, "Cannot read battery capacity: %d\n", ret);
	} else if (fg->previous_capacity != capacity || state_changed) {
		fg->previous_capacity = capacity;
		power_supply_changed(fg->psy);
		if (fg->bms)
			power_supply_changed(fg->bms);
	}
	queue_delayed_work(system_freezable_wq, &fg->soc_work, msecs_to_jiffies(20000));
}

static void pm660_fg_external_power_changed(struct power_supply *psy)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);

	power_supply_changed(psy);
	if (READ_ONCE(fg->soc_work_ready))
		mod_delayed_work(system_freezable_wq, &fg->soc_work, 0);
}

static int pm660_fg_manufacturer(struct pm660_fg *fg, union power_supply_propval *val)
{
	guard(mutex)(&fg->pack_lock);
	if (fg->id_ohms < 0)
		return -EAGAIN;
	/* SmartisanOS 4.1.0 用实测 ID 电阻区分电芯，单位为欧姆。 */
	val->strval = fg->id_ohms >= 85000 ? "SCUD" : "ATL";
	return 0;
}

static int pm660_fg_get_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);
	u8 buf[2];
	unsigned int status, offset;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_MANUFACTURER:
		return pm660_fg_manufacturer(fg, val);
	case POWER_SUPPLY_PROP_MODEL_NAME: {
		guard(mutex)(&fg->pack_lock);
		if (!fg->model || !fg->pack_done ||
		    fg->pack_event != atomic_read(&fg->pack_events))
			return -ENODATA;
		val->strval = fg->model;
		return 0;
	}
	case POWER_SUPPLY_PROP_CHARGE_NOW: {
		guard(mutex)(&fg->pack_lock);
		if (!fg->pack_done || !fg->present || !fg->nominal_uah ||
		    fg->pack_event != atomic_read(&fg->pack_events))
			return -ENODATA;
		/* The vendor BMS reports the learning session's initial charge. */
		val->intval = fg->learning.start_uah;
		return 0;
	}
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		return pm660_fg_bms_value(fg, FG_ACT_CAP_BKUP, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		return pm660_fg_bms_value(fg, FG_CC_SOC_SW, &val->intval);
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		return pm660_fg_bms_value(fg, FG_CYCLE_COUNT, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN: {
		guard(mutex)(&fg->pack_lock);
		if (fg->pack_done && fg->nominal_uah &&
		    fg->pack_event == atomic_read(&fg->pack_events)) {
			val->intval = fg->nominal_uah;
			return 0;
		}
		/* 电芯待识别或旧设备树缺少 MEM_IF 时，沿用板级 simple-battery 额定值。 */
		return power_supply_battery_info_get_prop(psy->battery_info, prop, val);
	}
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_HEALTH:
		return power_supply_get_property_from_supplier(psy, prop, val);
	case POWER_SUPPLY_PROP_PRESENT:
		ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
		if (!ret)
			val->intval = !(status & FG_INFO_MISSING);
		return ret;
	case POWER_SUPPLY_PROP_TEMP_MIN:
		offset = FG_JEITA_COLD;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		offset = FG_JEITA_COOL;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		offset = FG_JEITA_WARM;
		goto read_threshold;
	case POWER_SUPPLY_PROP_TEMP_MAX:
		offset = FG_JEITA_HOT;
read_threshold:
		ret = regmap_read(fg->map, fg->info_base + offset, &status);
		if (!ret)
			val->intval = (int)status * 5 - 300;
		return ret;
	case POWER_SUPPLY_PROP_CAPACITY:
		return pm660_fg_capacity(fg, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		offset = FG_INFO_TEMP;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = regmap_read(fg->map, fg->info_base + FG_INFO_IRQ_STATUS, &status);
		if (ret)
			return ret;
		if (status & FG_INFO_MISSING) {
			val->intval = 3700000;
			return 0;
		}
		return pm660_fg_voltage(fg, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
	case POWER_SUPPLY_PROP_INTERNAL_RESISTANCE:
		return pm660_fg_sram_property(psy, prop, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		offset = FG_INFO_CURRENT;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_bulk_read(fg->map, fg->info_base + offset, buf, sizeof(buf));
	if (ret)
		return ret;
	switch (prop) {
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = (DIV_ROUND_CLOSEST(get_unaligned_le16(buf) & 0x7ff, 4) - 273) * 10;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* The PMIC reports current leaving the battery as positive. */
		val->intval = div_s64(-(s64)(s16)get_unaligned_le16(buf) * 488281, 1000);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* U3ProKernel exposes a separate fuel gauge named bms.
 * Share the battery driver's measurements, IRQs and pack lifetime.
 */
static int pm660_bms_battery_type(struct pm660_fg *fg, const char **type)
{
	guard(mutex)(&fg->pack_lock);
	if (fg->pack_event != atomic_read(&fg->pack_events))
		return -ENODATA;

	*type = "Unknown Battery";
	if (fg->pack_done && !fg->present)
		*type = "Missing Battery";
	else if (fg->model)
		*type = fg->pack_done ? fg->model : "Loading Battery";

	return 0;
}

static int pm660_bms_set_property(struct power_supply *psy,
				  enum power_supply_property prop,
				  const union power_supply_propval *val)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);

	if (prop != POWER_SUPPLY_PROP_CYCLE_COUNT_ID ||
	    val->intval < 1 || val->intval > FG_CYCLE_BUCKETS)
		return -EINVAL;
	guard(mutex)(&fg->pack_lock);
	if (!fg->cycle_id)
		return -ENODATA;
	WRITE_ONCE(fg->cycle_id, val->intval);
	return 0;
}

static int pm660_bms_property_is_writeable(struct power_supply *psy,
					   enum power_supply_property prop)
{
	return prop == POWER_SUPPLY_PROP_CYCLE_COUNT_ID;
}

static int pm660_bms_get_property(struct power_supply *psy,
				  enum power_supply_property prop,
				  union power_supply_propval *val)
{
	struct pm660_fg *fg = power_supply_get_drvdata(psy);
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_CYCLE_COUNT_ID:
		val->intval = READ_ONCE(fg->cycle_id);
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY_RAW:
		return pm660_fg_read_capacity(fg, &val->intval, true);
	case POWER_SUPPLY_PROP_CHARGE_NOW_RAW:
		return pm660_fg_bms_value(fg, FG_CC_SOC, &val->intval);
	case POWER_SUPPLY_PROP_RESISTANCE:
		return pm660_fg_sram_property(psy, POWER_SUPPLY_PROP_INTERNAL_RESISTANCE,
					      &val->intval);
	case POWER_SUPPLY_PROP_RESISTANCE_ID: {
		guard(mutex)(&fg->pack_lock);
		if (fg->pack_event != atomic_read(&fg->pack_events))
			return -ENODATA;
		if (fg->id_ohms < 0)
			return fg->id_ohms;
		val->intval = fg->id_ohms;
		return 0;
	}
	case POWER_SUPPLY_PROP_BATTERY_TYPE:
		return pm660_bms_battery_type(fg, &val->strval);
	default:
		break;
	}

	if (prop == POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN) {
		guard(mutex)(&fg->pack_lock);
		if (!fg->pack_done || !fg->pack_max_uv ||
		    fg->pack_event != atomic_read(&fg->pack_events))
			return -ENODATA;
		val->intval = fg->pack_max_uv;
		return 0;
	}

	ret = pm660_fg_get_property(fg->psy, prop, val);
	/* Legacy BMS used discharge-positive, unlike the battery class. */
	if (!ret && prop == POWER_SUPPLY_PROP_CURRENT_NOW)
		val->intval = -val->intval;
	return ret;
}

static const enum power_supply_property pm660_bms_properties[] = {
	POWER_SUPPLY_PROP_CAPACITY_RAW, POWER_SUPPLY_PROP_CHARGE_NOW_RAW,
	POWER_SUPPLY_PROP_RESISTANCE, POWER_SUPPLY_PROP_RESISTANCE_ID,
	POWER_SUPPLY_PROP_BATTERY_TYPE,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN, POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER, POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CYCLE_COUNT_ID,
	POWER_SUPPLY_PROP_CHARGE_NOW,
};

static const struct power_supply_desc pm660_bms_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_BMS,
	.properties = pm660_bms_properties,
	.num_properties = ARRAY_SIZE(pm660_bms_properties),
	.get_property = pm660_bms_get_property,
	.set_property = pm660_bms_set_property,
	.property_is_writeable = pm660_bms_property_is_writeable,
	.no_thermal = true,
};

static const enum power_supply_property pm660_fg_properties[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_TEMP_MIN, POWER_SUPPLY_PROP_TEMP_MAX,
	POWER_SUPPLY_PROP_TEMP_ALERT_MIN, POWER_SUPPLY_PROP_TEMP_ALERT_MAX,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_MODEL_NAME, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_OCV, POWER_SUPPLY_PROP_INTERNAL_RESISTANCE,
	/* 有 ID 通道的 osborn 电芯才提供末项。 */
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static const struct power_supply_desc pm660_fg_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm660_fg_properties,
	.num_properties = ARRAY_SIZE(pm660_fg_properties) - 1,
	.get_property = pm660_fg_get_property,
	.external_power_changed = pm660_fg_external_power_changed,
};

static irqreturn_t pm660_fg_irq(int irq, void *data)
{
	struct pm660_fg *fg = data;

	if (of_machine_is_compatible("smartisan,osborn") &&
	    (irq == fg->msoc_irq || (fg->bsoc_irq_requested && irq == fg->bsoc_irq))) {
		if (irq == fg->msoc_irq)
			atomic_set(&fg->maint_update_pending, 1);
		if (READ_ONCE(fg->soc_work_ready))
			mod_delayed_work(system_freezable_wq, &fg->soc_work, 0);
	}
	power_supply_changed(fg->psy);
	return IRQ_HANDLED;
}

static int pm660_fg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	struct power_supply *psy;
	struct pm660_fg *fg;
	unsigned int subtype;
	u32 base[2];
	int ret, irq;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;
	ret = qpnp_revid_validate(dev, PM660_SUBTYPE);
	if (ret)
		return dev_err_probe(dev, ret, "Invalid fuel gauge PMIC revision source\n");
	fg->map = dev_get_regmap(dev->parent, NULL);
	if (!fg->map)
		return -ENODEV;
	ret = device_property_read_u32_array(dev, "reg", base, ARRAY_SIZE(base));
	if (ret)
		return ret;
	fg->soc_base = base[0];
	fg->info_base = base[1];
	ret = regmap_read(fg->map, fg->soc_base + FG_SUBTYPE, &subtype);
	if (ret || subtype != 0x10)
		return dev_err_probe(dev, ret ?: -ENODEV, "Invalid SOC peripheral\n");
	ret = regmap_read(fg->map, fg->info_base + FG_SUBTYPE, &subtype);
	if (ret || subtype != 0x11)
		return dev_err_probe(dev, ret ?: -ENODEV, "Invalid BATT_INFO peripheral\n");

	fg->cutoff_mv = 3200;
	if (device_property_present(dev, "qcom,fg-cutoff-voltage")) {
		ret = device_property_read_u32(dev, "qcom,fg-cutoff-voltage", &fg->cutoff_mv);
		if (ret || !fg->cutoff_mv || fg->cutoff_mv > INT_MAX / 1000)
			return dev_err_probe(dev, ret ?: -ERANGE, "Invalid cutoff voltage (mV)\n");
	}
	mutex_init(&fg->pack_lock);
	atomic_set(&fg->maint_update_pending, 0);
	fg->id_ohms = -ENODATA;
	if (device_property_read_bool(dev, "qcom,cycle-counter-en"))
		fg->cycle_id = 1;
	fg->auto_recharge_soc = device_property_read_bool(dev, "qcom,fg-auto-recharge-soc");
	fg->hold_soc_while_full = device_property_read_bool(dev, "qcom,hold-soc-while-full");
	fg->vbatt_full_mv = 0;
	fg->recharge_soc_thr = 95;
	fg->recharge_voltage_mv = 0;
	device_property_read_u32(dev, "qcom,fg-cc-cv-threshold-mv", &fg->vbatt_full_mv);
	device_property_read_u32(dev, "qcom,fg-recharge-soc-thr", &fg->recharge_soc_thr);
	device_property_read_u32(dev, "qcom,fg-recharge-voltage", &fg->recharge_voltage_mv);
	if (device_property_present(dev, "io-channels")) {
		fg->id_channel = devm_iio_channel_get(dev, "batt_id");
		if (IS_ERR(fg->id_channel))
			return dev_err_probe(dev, PTR_ERR(fg->id_channel), "Battery ID ADC\n");
		cfg.attr_grp = pm660_fg_groups;
		if (device_property_count_u32(dev, "reg") == 3) {
			u32 regs[3];

			ret = device_property_read_u32_array(dev, "reg", regs, ARRAY_SIZE(regs));
			if (ret)
				return ret;
			fg->mem_base = regs[2];
			ret = regmap_read(fg->map, fg->mem_base + FG_SUBTYPE, &subtype);
			if (ret || subtype != 0x0d)
				return dev_err_probe(dev, ret ?: -ENODEV, "Invalid MEM_IF peripheral\n");
			fg->force_profile = device_property_read_bool(dev, "qcom,fg-force-load-profile");
			init_completion(&fg->soc_update);
			init_completion(&fg->soc_ready);
			fg->update_irq = platform_get_irq_byname(pdev, "soc-update");
			if (fg->update_irq < 0)
				return fg->update_irq;
			ret = devm_request_irq(dev, fg->update_irq, pm660_fg_complete, IRQF_NO_AUTOEN,
					       "fg-soc-update", &fg->soc_update);
			if (ret)
				return ret;
			irq = platform_get_irq_byname(pdev, "soc-ready");
			if (irq < 0)
				return irq;
			ret = devm_request_irq(dev, irq, pm660_fg_complete, 0,
					       "fg-soc-ready", &fg->soc_ready);
			if (ret)
				return ret;
			ret = pm660_fg_irq_wake(dev, irq, "soc-ready");
			if (ret)
				return ret;
			ret = devm_device_init_wakeup(dev);
			if (ret)
				return ret;
		}
	}

	ret = pm660_configure_therm_coeffs(dev, fg);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot program battery thermal coefficients\n");
	ret = pm660_configure_jeita(dev, fg);
	if (ret)
		dev_err(dev, "JEITA profile not applied: %d\n", ret);
	cfg.drv_data = fg;
	fg->desc = pm660_fg_desc;
	if (fg->id_channel && of_machine_is_compatible("smartisan,osborn"))
		fg->desc.num_properties++;
	psy = devm_power_supply_register(dev, &fg->desc, &cfg);
	if (IS_ERR(psy))
		return dev_err_probe(dev, PTR_ERR(psy), "Cannot register fuel gauge\n");
	fg->psy = psy;

	if (fg->id_channel && of_machine_is_compatible("smartisan,osborn")) {
		struct power_supply_config bms_cfg = {
			.drv_data = fg,
			.no_wakeup_source = true,
		};

		psy = devm_power_supply_register(dev, &pm660_bms_desc, &bms_cfg);
		if (IS_ERR(psy))
			return dev_err_probe(dev, PTR_ERR(psy), "Cannot register bms\n");
		fg->bms = psy;
	}

	if (fg->id_channel) {
		ret = devm_delayed_work_autocancel(dev, &fg->pack_work, pm660_fg_update_pack);
		if (ret)
			return ret;
		irq = platform_get_irq_byname(pdev, "batt-missing");
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_missing_irq,
						IRQF_ONESHOT, "batt-missing", fg);
		if (ret)
			return ret;
		ret = pm660_fg_irq_wake(dev, irq, "batt-missing");
		if (ret)
			return ret;
		mod_delayed_work(system_freezable_wq, &fg->pack_work, 0);
	}

	irq = platform_get_irq_byname(pdev, "msoc-delta");
	if (irq < 0)
		return irq;
	fg->msoc_irq = irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_irq, IRQF_ONESHOT,
					"msoc-delta", fg);
	if (ret)
		return ret;
	ret = pm660_fg_irq_wake(dev, irq, "msoc-delta");
	if (ret)
		return ret;
	irq = platform_get_irq_byname_optional(pdev, "bsoc-delta");
	if (irq != -ENXIO) {
		if (irq < 0)
			return irq;
		fg->bsoc_irq = irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_irq,
						IRQF_ONESHOT | IRQF_NO_AUTOEN,
						"bsoc-delta", fg);
		if (ret)
			return ret;
		fg->bsoc_irq_requested = true;
		ret = devm_add_action_or_reset(dev, pm660_fg_bsoc_irq_cleanup, fg);
		if (ret)
			return ret;
	}
	irq = platform_get_irq_byname_optional(pdev, "batt-temp-delta");
	if (irq != -ENXIO) {
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pm660_fg_irq, IRQF_ONESHOT,
						"batt-temp-delta", fg);
		if (ret)
			return ret;
		ret = pm660_fg_irq_wake(dev, irq, "batt-temp-delta");
		if (ret)
			return ret;
	}

	if (of_machine_is_compatible("smartisan,osborn")) {
		ret = devm_delayed_work_autocancel(dev, &fg->soc_work, pm660_fg_update_soc);
		if (ret)
			return ret;
		platform_set_drvdata(pdev, fg);
		WRITE_ONCE(fg->soc_work_ready, true);
		queue_delayed_work(system_freezable_wq, &fg->soc_work, msecs_to_jiffies(1000));
	}
	return 0;
}

/* 量产驱动在挂起时取消任务，恢复后等待一秒。同步取消涵盖正在回调内重新排队的情况。 */
static int pm660_fg_suspend(struct device *dev)
{
	struct pm660_fg *fg = dev_get_drvdata(dev);

	if (fg) {
		union power_supply_propval online = {}, done = {};
		bool eoc = false;
		int ret;

		cancel_delayed_work_sync(&fg->soc_work);
		ret = power_supply_get_property_from_supplier(fg->psy, POWER_SUPPLY_PROP_ONLINE,
							     &online);
		if (!ret)
			ret = power_supply_get_property_from_supplier(fg->psy, POWER_SUPPLY_PROP_CHARGE_DONE,
								     &done);
		if (!ret)
			eoc = online.intval && done.intval;
		guard(mutex)(&fg->pack_lock);
		if (fg->mem_base && fg->pack_done && fg->present && fg->model &&
		    fg->pack_event == atomic_read(&fg->pack_events)) {
			ret = pm660_fg_esr_state(fg, true, eoc);
			if (ret)
				dev_warn_ratelimited(dev, "Sleep ESR timer unchanged: %d\n", ret);
		}
	}
	return 0;
}

static int pm660_fg_resume(struct device *dev)
{
	struct pm660_fg *fg = dev_get_drvdata(dev);

	if (fg)
		queue_delayed_work(system_freezable_wq, &fg->soc_work, msecs_to_jiffies(1000));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm660_fg_pm_ops, pm660_fg_suspend, pm660_fg_resume);

static const struct of_device_id pm660_fg_of_match[] = {
	{ .compatible = "qcom,pm660-fg" },
	{}
};
MODULE_DEVICE_TABLE(of, pm660_fg_of_match);

static struct platform_driver pm660_fg_driver = {
	.probe = pm660_fg_probe,
	.driver = {
		.name = "pm660-fg",
		.of_match_table = pm660_fg_of_match,
		.pm = pm_sleep_ptr(&pm660_fg_pm_ops),
	},
};
module_platform_driver(pm660_fg_driver);

MODULE_DESCRIPTION("Qualcomm PM660 fuel gauge telemetry");
MODULE_LICENSE("GPL");
