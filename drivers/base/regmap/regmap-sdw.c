// SPDX-License-Identifier: GPL-2.0
// Copyright(c) 2015-17 Intel Corporation.

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/unaligned.h>
#include <linux/regmap.h>
#include <linux/soundwire/sdw.h>
#include <linux/types.h>
#include "internal.h"

static int regmap_sdw_write(void *context, const void *val_buf, size_t val_size)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	/* First word of buffer contains the destination address */
	u32 addr = le32_to_cpu(*(const __le32 *)val_buf);
	const u8 *val = val_buf;

	return sdw_nwrite_no_pm(slave, addr, val_size - sizeof(addr), val + sizeof(addr));
}

static int regmap_sdw_gather_write(void *context,
				   const void *reg_buf, size_t reg_size,
				   const void *val_buf, size_t val_size)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	u32 addr = le32_to_cpu(*(const __le32 *)reg_buf);

	return sdw_nwrite_no_pm(slave, addr, val_size, val_buf);
}

static int regmap_sdw_read(void *context,
			   const void *reg_buf, size_t reg_size,
			   void *val_buf, size_t val_size)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	u32 addr = le32_to_cpu(*(const __le32 *)reg_buf);

	return sdw_nread_no_pm(slave, addr, val_size, val_buf);
}

static const struct regmap_bus regmap_sdw = {
	.write = regmap_sdw_write,
	.gather_write = regmap_sdw_gather_write,
	.read = regmap_sdw_read,
	.reg_format_endian_default = REGMAP_ENDIAN_LITTLE,
	.val_format_endian_default = REGMAP_ENDIAN_LITTLE,
};

/* Osborn codecs use a 16-bit register address and a single data byte. */
static int regmap_swr_gather_write(void *context, const void *reg, size_t reg_size,
				   const void *val, size_t val_len)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	u16 addr;

	if (reg_size != sizeof(addr) || !val_len)
		return -EINVAL;
	addr = get_unaligned_le16(reg);
	if (val_len > U16_MAX + 1U - addr)
		return -ERANGE;

	return sdw_nwrite_no_pm(slave, addr, val_len, val);
}

static int regmap_swr_write(void *context, const void *data, size_t count)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	const u8 *buf = data;
	int ret;

	/* Regmap packs non-contiguous writes as (le16 register, u8 value). */
	if (!count || count % 3)
		return -EINVAL;

	while (count) {
		ret = sdw_write_no_pm(slave, get_unaligned_le16(buf), buf[2]);
		if (ret < 0)
			return ret;
		buf += 3;
		count -= 3;
	}

	return 0;
}

static int regmap_swr_read(void *context, const void *reg, size_t reg_size,
			   void *val, size_t val_size)
{
	struct device *dev = context;
	struct sdw_slave *slave = dev_to_sdw_dev(dev);
	u16 addr;

	if (reg_size != sizeof(addr) || !val_size)
		return -EINVAL;
	addr = get_unaligned_le16(reg);
	if (val_size > U16_MAX + 1U - addr)
		return -ERANGE;

	return sdw_nread_no_pm(slave, addr, val_size, val);
}

static const struct regmap_bus regmap_swr = {
	.write = regmap_swr_write,
	.gather_write = regmap_swr_gather_write,
	.read = regmap_swr_read,
	.reg_format_endian_default = REGMAP_ENDIAN_LITTLE,
	.val_format_endian_default = REGMAP_ENDIAN_LITTLE,
};

static int regmap_sdw_config_check(const struct regmap_config *config,
				   const struct regmap_bus **bus)
{
	if (IS_ENABLED(CONFIG_REGMAP_SWR) && config->reg_bits == 16 &&
	    config->val_bits == 8 && !config->pad_bits &&
	    config->reg_format_endian != REGMAP_ENDIAN_BIG &&
	    of_machine_is_compatible("smartisan,osborn")) {
		*bus = &regmap_swr;
		return 0;
	}

	*bus = &regmap_sdw;
	/* Register addresses are 32 bits wide */
	if (config->reg_bits != 32)
		return -ENOTSUPP;

	if (config->pad_bits != 0)
		return -ENOTSUPP;

	/* Only bulk writes are supported not multi-register writes */
	if (config->can_multi_write)
		return -ENOTSUPP;

	return 0;
}

struct regmap *__regmap_init_sdw(struct sdw_slave *sdw,
				 const struct regmap_config *config,
				 struct lock_class_key *lock_key,
				 const char *lock_name)
{
	const struct regmap_bus *bus;
	int ret;

	ret = regmap_sdw_config_check(config, &bus);
	if (ret)
		return ERR_PTR(ret);

	return __regmap_init(&sdw->dev, bus,
			&sdw->dev, config, lock_key, lock_name);
}
EXPORT_SYMBOL_GPL(__regmap_init_sdw);

struct regmap *__devm_regmap_init_sdw(struct sdw_slave *sdw,
				      const struct regmap_config *config,
				      struct lock_class_key *lock_key,
				      const char *lock_name)
{
	const struct regmap_bus *bus;
	int ret;

	ret = regmap_sdw_config_check(config, &bus);
	if (ret)
		return ERR_PTR(ret);

	return __devm_regmap_init(&sdw->dev, bus,
			&sdw->dev, config, lock_key, lock_name);
}
EXPORT_SYMBOL_GPL(__devm_regmap_init_sdw);

MODULE_DESCRIPTION("regmap SoundWire Module");
MODULE_LICENSE("GPL v2");
