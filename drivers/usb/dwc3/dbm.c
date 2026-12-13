// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2012-2016, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/of.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/spinlock.h>
#include <linux/io.h>

#include "dbm.h"

/* USB DBM hardware registers. */
enum dbm_reg {
	DBM_EP_CFG,
	DBM_DATA_FIFO,
	DBM_DATA_FIFO_SIZE,
	DBM_DATA_FIFO_EN,
	DBM_GEVNTADR,
	DBM_GEVNTSIZ,
	DBM_DBG_CNFG,
	DBM_HW_TRB0_EP,
	DBM_HW_TRB1_EP,
	DBM_HW_TRB2_EP,
	DBM_HW_TRB3_EP,
	DBM_PIPE_CFG,
	DBM_DISABLE_UPDXFER,
	DBM_SOFT_RESET,
	DBM_GEN_CFG,
	DBM_GEVNTADR_LSB,
	DBM_GEVNTADR_MSB,
	DBM_DATA_FIFO_LSB,
	DBM_DATA_FIFO_MSB,
	DBM_DATA_FIFO_ADDR_EN,
	DBM_DATA_FIFO_SIZE_EN,
};

struct dbm_reg_data {
	u32 offset;
	unsigned int ep_mult;
};

#define DBM_1_4_NUM_EP		4
#define DBM_1_5_NUM_EP		8

struct dbm {
	void __iomem *base;
	const struct dbm_reg_data *reg_table;

	spinlock_t lock;

	int dbm_num_eps;
	u8 ep_num_mapping[DBM_1_5_NUM_EP];
	bool dbm_reset_ep_after_lpm;

	bool is_1p4;
};

static const struct dbm_reg_data dbm_1_4_regtable[] = {
	[DBM_EP_CFG]		= { 0x0000, 0x4 },
	[DBM_DATA_FIFO]		= { 0x0010, 0x4 },
	[DBM_DATA_FIFO_SIZE]	= { 0x0020, 0x4 },
	[DBM_DATA_FIFO_EN]	= { 0x0030, 0x0 },
	[DBM_GEVNTADR]		= { 0x0034, 0x0 },
	[DBM_GEVNTSIZ]		= { 0x0038, 0x0 },
	[DBM_DBG_CNFG]		= { 0x003C, 0x0 },
	[DBM_HW_TRB0_EP]	= { 0x0040, 0x4 },
	[DBM_HW_TRB1_EP]	= { 0x0050, 0x4 },
	[DBM_HW_TRB2_EP]	= { 0x0060, 0x4 },
	[DBM_HW_TRB3_EP]	= { 0x0070, 0x4 },
	[DBM_PIPE_CFG]		= { 0x0080, 0x0 },
	[DBM_SOFT_RESET]	= { 0x0084, 0x0 },
	[DBM_GEN_CFG]		= { 0x0088, 0x0 },
	[DBM_GEVNTADR_LSB]	= { 0x0098, 0x0 },
	[DBM_GEVNTADR_MSB]	= { 0x009C, 0x0 },
	[DBM_DATA_FIFO_LSB]	= { 0x00A0, 0x8 },
	[DBM_DATA_FIFO_MSB]	= { 0x00A4, 0x8 },
};

static const struct dbm_reg_data dbm_1_5_regtable[] = {
	[DBM_EP_CFG]		= { 0x0000, 0x4 },
	[DBM_DATA_FIFO]		= { 0x0280, 0x4 },
	[DBM_DATA_FIFO_SIZE]	= { 0x0080, 0x4 },
	[DBM_DATA_FIFO_EN]	= { 0x026C, 0x0 },
	[DBM_GEVNTADR]		= { 0x0270, 0x0 },
	[DBM_GEVNTSIZ]		= { 0x0268, 0x0 },
	[DBM_DBG_CNFG]		= { 0x0208, 0x0 },
	[DBM_HW_TRB0_EP]	= { 0x0220, 0x4 },
	[DBM_HW_TRB1_EP]	= { 0x0230, 0x4 },
	[DBM_HW_TRB2_EP]	= { 0x0240, 0x4 },
	[DBM_HW_TRB3_EP]	= { 0x0250, 0x4 },
	[DBM_PIPE_CFG]		= { 0x0274, 0x0 },
	[DBM_DISABLE_UPDXFER]	= { 0x0298, 0x0 },
	[DBM_SOFT_RESET]	= { 0x020C, 0x0 },
	[DBM_GEN_CFG]		= { 0x0210, 0x0 },
	[DBM_GEVNTADR_LSB]	= { 0x0260, 0x0 },
	[DBM_GEVNTADR_MSB]	= { 0x0264, 0x0 },
	[DBM_DATA_FIFO_LSB]	= { 0x0100, 0x8 },
	[DBM_DATA_FIFO_MSB]	= { 0x0104, 0x8 },
	[DBM_DATA_FIFO_ADDR_EN]	= { 0x0200, 0x0 },
	[DBM_DATA_FIFO_SIZE_EN]	= { 0x0204, 0x0 },
};

static void __iomem *dbm_reg_addr(struct dbm *dbm, enum dbm_reg reg, unsigned int ep)
{
	const struct dbm_reg_data *r = &dbm->reg_table[reg];

	return dbm->base + r->offset + ep * r->ep_mult;
}

static void msm_dbm_write_ep_reg(struct dbm *dbm, enum dbm_reg reg, unsigned int ep,
				 u32 value)
{
	writel(value, dbm_reg_addr(dbm, reg, ep));
}

/* Callers serialize shared registers and the pipe map under dbm->lock. */
static void msm_dbm_write_ep_reg_field(struct dbm *dbm, enum dbm_reg reg,
				       unsigned int ep, u32 mask, u32 value)
{
	void __iomem *addr = dbm_reg_addr(dbm, reg, ep);
	u32 tmp = readl(addr);

	writel((tmp & ~mask) | ((value << __ffs(mask)) & mask), addr);
}

static int find_matching_dbm_ep(struct dbm *dbm, u8 usb_ep)
{
	int i;

	if (usb_ep < 2 || usb_ep > 31)
		return -EINVAL;
	for (i = 0; i < dbm->dbm_num_eps; i++)
		if (dbm->ep_num_mapping[i] == usb_ep)
			return i;
	return -ENODEV;
}

int dbm_soft_reset(struct dbm *dbm, bool reset)
{
	if (!dbm)
		return -ENODEV;

	guard(spinlock_irqsave)(&dbm->lock);
	msm_dbm_write_ep_reg_field(dbm, DBM_SOFT_RESET, 0, DBM_SFT_RST_MASK, reset);
	if (reset)
		memset(dbm->ep_num_mapping, 0, sizeof(dbm->ep_num_mapping));
	return 0;
}
EXPORT_SYMBOL_GPL(dbm_soft_reset);

int dbm_ep_soft_reset(struct dbm *dbm, u8 usb_ep, bool enter_reset)
{
	int ep;

	if (!dbm)
		return -ENODEV;
	guard(spinlock_irqsave)(&dbm->lock);
	ep = find_matching_dbm_ep(dbm, usb_ep);
	if (ep < 0)
		return ep;

	/* 1.5 has eight pipes, the old four-bit mask covers only 1.4. */
	msm_dbm_write_ep_reg_field(dbm, DBM_SOFT_RESET, 0, BIT(ep), enter_reset);
	return 0;
}
EXPORT_SYMBOL_GPL(dbm_ep_soft_reset);

int dbm_ep_config(struct dbm *dbm, u8 usb_ep, u8 bam_pipe, bool producer,
		  bool disable_wb, bool internal_mem, bool ioc)
{
	u32 ep_cfg;
	int ep;

	if (!dbm)
		return -ENODEV;
	guard(spinlock_irqsave)(&dbm->lock);
	ep = find_matching_dbm_ep(dbm, usb_ep);
	if (ep < 0)
		return ep;
	if (dbm->is_1p4 && bam_pipe >= DBM_1_4_NUM_EP)
		return -EINVAL;
	/* The last 1.5 pipe can only service an IN endpoint. */
	if (!dbm->is_1p4 && ep == 7 && producer)
		return -ENODEV;

	msm_dbm_write_ep_reg_field(dbm, DBM_DBG_CNFG, 0, BIT(ep), ioc);
	ep_cfg = (producer ? DBM_PRODUCER : 0) |
		 (disable_wb ? DBM_DISABLE_WB : 0) |
		 (internal_mem ? DBM_INT_RAM_ACC : 0);

	msm_dbm_write_ep_reg_field(dbm, DBM_EP_CFG, ep,
				   DBM_PRODUCER | DBM_DISABLE_WB | DBM_INT_RAM_ACC, ep_cfg >> 8);
	msm_dbm_write_ep_reg_field(dbm, DBM_EP_CFG, ep, USB3_EPNUM, usb_ep);
	if (dbm->is_1p4) {
		msm_dbm_write_ep_reg_field(dbm, DBM_EP_CFG, ep, DBM_BAM_PIPE_NUM, bam_pipe);
		msm_dbm_write_ep_reg_field(dbm, DBM_PIPE_CFG, 0, 0xff, 0xe4);
	}

	msm_dbm_write_ep_reg_field(dbm, DBM_EP_CFG, ep, DBM_EN_EP, 1);
	if (!dbm->is_1p4)
		msm_dbm_write_ep_reg_field(dbm, DBM_DISABLE_UPDXFER, 0, BIT(ep), 0);
	return ep;
}
EXPORT_SYMBOL_GPL(dbm_ep_config);

int dbm_get_num_of_eps_configured(struct dbm *dbm)
{
	int i, count = 0;

	if (!dbm)
		return -ENODEV;
	guard(spinlock_irqsave)(&dbm->lock);
	for (i = 0; i < dbm->dbm_num_eps; i++)
		if (dbm->ep_num_mapping[i])
			count++;
	return count;
}
EXPORT_SYMBOL_GPL(dbm_get_num_of_eps_configured);

int dbm_ep_unconfig(struct dbm *dbm, u8 usb_ep)
{
	int ep;

	if (!dbm)
		return -ENODEV;
	guard(spinlock_irqsave)(&dbm->lock);
	ep = find_matching_dbm_ep(dbm, usb_ep);
	if (ep < 0)
		return ep;
	msm_dbm_write_ep_reg_field(dbm, DBM_EP_CFG, ep, DBM_EN_EP, 0);
	dbm->ep_num_mapping[ep] = 0;
	return 0;
}
EXPORT_SYMBOL_GPL(dbm_ep_unconfig);

int dbm_event_buffer_config(struct dbm *dbm, u32 addr_lo, u32 addr_hi, int size)
{
	if (!dbm)
		return -ENODEV;
	if (size < 0 || size > DBM_GEVNTSIZ_MASK)
		return -EINVAL;
	guard(spinlock_irqsave)(&dbm->lock);
	if (size && (readl(dbm_reg_addr(dbm, DBM_GEVNTSIZ, 0)) & DBM_GEVNTSIZ_MASK))
		return 0;

	if (!size)
		msm_dbm_write_ep_reg_field(dbm, DBM_GEVNTSIZ, 0, DBM_GEVNTSIZ_MASK, 0);
	if (!dbm->is_1p4 || sizeof(phys_addr_t) > sizeof(u32)) {
		msm_dbm_write_ep_reg(dbm, DBM_GEVNTADR_LSB, 0, addr_lo);
		msm_dbm_write_ep_reg(dbm, DBM_GEVNTADR_MSB, 0, addr_hi);
	} else {
		msm_dbm_write_ep_reg(dbm, DBM_GEVNTADR, 0, addr_lo);
	}
	if (size)
		msm_dbm_write_ep_reg_field(dbm, DBM_GEVNTSIZ, 0, DBM_GEVNTSIZ_MASK, size);
	return 0;
}
EXPORT_SYMBOL_GPL(dbm_event_buffer_config);

int dwc3_dbm_disable_update_xfer(struct dbm *dbm, u8 usb_ep)
{
	int ep;

	if (!dbm)
		return -ENODEV;
	if (dbm->is_1p4)
		return -EOPNOTSUPP;

	guard(spinlock_irqsave)(&dbm->lock);
	ep = find_matching_dbm_ep(dbm, usb_ep);
	if (ep < 0)
		return ep;
	msm_dbm_write_ep_reg_field(dbm, DBM_DISABLE_UPDXFER, 0, BIT(ep), 1);
	return 0;
}
EXPORT_SYMBOL_GPL(dwc3_dbm_disable_update_xfer);

int dbm_data_fifo_config(struct dbm *dbm, u8 dep_num, phys_addr_t addr,
			 u32 size, u8 dst_pipe_idx)
{
	int ep = dst_pipe_idx;
	int previous;

	if (!dbm)
		return -ENODEV;
	if (ep >= dbm->dbm_num_eps || dep_num < 2 || dep_num > 31 ||
	    !size || size > DBM_DATA_FIFO_SIZE_MASK)
		return -EINVAL;

	guard(spinlock_irqsave)(&dbm->lock);
	previous = find_matching_dbm_ep(dbm, dep_num);
	if ((previous >= 0 && previous != ep) ||
	    (dbm->ep_num_mapping[ep] && dbm->ep_num_mapping[ep] != dep_num) ||
	    (readl(dbm_reg_addr(dbm, DBM_EP_CFG, ep)) & DBM_EN_EP))
		return -EBUSY;
	if (!dbm->is_1p4 || sizeof(addr) > sizeof(u32)) {
		msm_dbm_write_ep_reg(dbm, DBM_DATA_FIFO_LSB, ep, lower_32_bits(addr));
		msm_dbm_write_ep_reg(dbm, DBM_DATA_FIFO_MSB, ep, upper_32_bits(addr));
	} else {
		msm_dbm_write_ep_reg(dbm, DBM_DATA_FIFO, ep, addr);
	}
	msm_dbm_write_ep_reg_field(dbm, DBM_DATA_FIFO_SIZE, ep, DBM_DATA_FIFO_SIZE_MASK, size);
	dbm->ep_num_mapping[ep] = dep_num;
	return 0;
}
EXPORT_SYMBOL_GPL(dbm_data_fifo_config);

void dbm_set_speed(struct dbm *dbm, bool speed)
{
	if (dbm)
		msm_dbm_write_ep_reg(dbm, DBM_GEN_CFG, 0, speed);
}
EXPORT_SYMBOL_GPL(dbm_set_speed);

void dbm_enable(struct dbm *dbm)
{
	if (!dbm || dbm->is_1p4)
		return;

	msm_dbm_write_ep_reg(dbm, DBM_DATA_FIFO_ADDR_EN, 0, 0xff);
	msm_dbm_write_ep_reg(dbm, DBM_DATA_FIFO_SIZE_EN, 0, 0xff);
}
EXPORT_SYMBOL_GPL(dbm_enable);

bool dbm_reset_ep_after_lpm(struct dbm *dbm)
{
	return dbm && dbm->dbm_reset_ep_after_lpm;
}
EXPORT_SYMBOL_GPL(dbm_reset_ep_after_lpm);

bool dbm_l1_lpm_interrupt(struct dbm *dbm)
{
	return dbm && !dbm->is_1p4;
}
EXPORT_SYMBOL_GPL(dbm_l1_lpm_interrupt);

static const struct of_device_id msm_dbm_id_table[] = {
	{ .compatible = "qcom,usb-dbm-1p4", .data = dbm_1_4_regtable },
	{ .compatible = "qcom,usb-dbm-1p5", .data = dbm_1_5_regtable },
	{ }
};
MODULE_DEVICE_TABLE(of, msm_dbm_id_table);

static int msm_dbm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct dbm *dbm;

	dbm = devm_kzalloc(dev, sizeof(*dbm), GFP_KERNEL);
	if (!dbm)
		return -ENOMEM;
	dbm->reg_table = device_get_match_data(dev);
	if (!dbm->reg_table)
		return -ENODEV;
	dbm->is_1p4 = dbm->reg_table == dbm_1_4_regtable;
	dbm->dbm_num_eps = dbm->is_1p4 ? DBM_1_4_NUM_EP : DBM_1_5_NUM_EP;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < (dbm->is_1p4 ? 0xc0 : 0x29c))
		return -EINVAL;
	dbm->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(dbm->base))
		return PTR_ERR(dbm->base);

	dbm->dbm_reset_ep_after_lpm =
		device_property_read_bool(dev, "qcom,reset-ep-after-lpm-resume");
	spin_lock_init(&dbm->lock);
	platform_set_drvdata(pdev, dbm);
	return 0;
}

static struct platform_driver msm_dbm_driver = {
	.probe = msm_dbm_probe,
	.driver = {
		.name = "msm-usb-dbm",
		.of_match_table = msm_dbm_id_table,
	},
};
module_platform_driver(msm_dbm_driver);

struct dbm *usb_get_dbm_by_phandle(struct device *dev, const char *phandle)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct dbm *dbm = ERR_PTR(-EPROBE_DEFER);

	node = of_parse_phandle(dev->of_node, phandle, 0);
	if (!node)
		return ERR_PTR(-ENODEV);

	if (!of_device_is_available(node) || !of_match_node(msm_dbm_id_table, node)) {
		of_node_put(node);
		return ERR_PTR(-ENODEV);
	}
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	/* The link holds off supplier removal until the consumer has unbound. */
	device_lock(&pdev->dev);
	if (pdev->dev.driver == &msm_dbm_driver.driver && platform_get_drvdata(pdev)) {
		if (device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
			dbm = platform_get_drvdata(pdev);
		else
			dbm = ERR_PTR(-EINVAL);
	}
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return dbm;
}
EXPORT_SYMBOL_GPL(usb_get_dbm_by_phandle);

MODULE_DESCRIPTION("MSM USB DBM driver");
MODULE_LICENSE("GPL");
