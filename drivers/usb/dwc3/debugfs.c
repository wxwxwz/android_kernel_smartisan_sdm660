// SPDX-License-Identifier: GPL-2.0
/*
 * debugfs.c - DesignWare USB3 DRD Controller DebugFS file
 *
 * Copyright (C) 2010-2011 Texas Instruments Incorporated - https://www.ti.com
 *
 * Authors: Felipe Balbi <balbi@ti.com>,
 *	    Sebastian Andrzej Siewior <bigeasy@linutronix.de>
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/ptrace.h>
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/delay.h>
#include <linux/uaccess.h>

#include <linux/usb/ch9.h>

#include "core.h"
#include "gadget.h"
#include "io.h"
#include "debug.h"

#define DWC3_LSP_MUX_UNSELECTED 0xfffff

#define dump_register(nm)				\
{							\
	.name	= __stringify(nm),			\
	.offset	= DWC3_ ##nm,				\
}

#define dump_ep_register_set(n)			\
	{					\
		.name = "DEPCMDPAR2("__stringify(n)")",	\
		.offset = DWC3_DEPCMDPAR2(n),	\
	},					\
	{					\
		.name = "DEPCMDPAR1("__stringify(n)")",	\
		.offset = DWC3_DEPCMDPAR1(n),	\
	},					\
	{					\
		.name = "DEPCMDPAR0("__stringify(n)")",	\
		.offset = DWC3_DEPCMDPAR0(n),	\
	},					\
	{					\
		.name = "DEPCMD("__stringify(n)")",	\
		.offset = DWC3_DEPCMD(n),		\
	}


static const struct debugfs_reg32 dwc3_regs[] = {
	dump_register(GSBUSCFG0),
	dump_register(GSBUSCFG1),
	dump_register(GTXTHRCFG),
	dump_register(GRXTHRCFG),
	dump_register(GCTL),
	dump_register(GEVTEN),
	dump_register(GSTS),
	dump_register(GUCTL1),
	dump_register(GSNPSID),
	dump_register(GGPIO),
	dump_register(GUID),
	dump_register(GUCTL),
	dump_register(GBUSERRADDR0),
	dump_register(GBUSERRADDR1),
	dump_register(GPRTBIMAP0),
	dump_register(GPRTBIMAP1),
	dump_register(GHWPARAMS0),
	dump_register(GHWPARAMS1),
	dump_register(GHWPARAMS2),
	dump_register(GHWPARAMS3),
	dump_register(GHWPARAMS4),
	dump_register(GHWPARAMS5),
	dump_register(GHWPARAMS6),
	dump_register(GHWPARAMS7),
	dump_register(GDBGFIFOSPACE),
	dump_register(GDBGLTSSM),
	dump_register(GDBGBMU),
	dump_register(GPRTBIMAP_HS0),
	dump_register(GPRTBIMAP_HS1),
	dump_register(GPRTBIMAP_FS0),
	dump_register(GPRTBIMAP_FS1),
	dump_register(GUCTL2),
	dump_register(VER_NUMBER),
	dump_register(VER_TYPE),

	dump_register(GUSB2PHYCFG(0)),
	dump_register(GUSB2PHYCFG(1)),
	dump_register(GUSB2PHYCFG(2)),
	dump_register(GUSB2PHYCFG(3)),
	dump_register(GUSB2PHYCFG(4)),
	dump_register(GUSB2PHYCFG(5)),
	dump_register(GUSB2PHYCFG(6)),
	dump_register(GUSB2PHYCFG(7)),
	dump_register(GUSB2PHYCFG(8)),
	dump_register(GUSB2PHYCFG(9)),
	dump_register(GUSB2PHYCFG(10)),
	dump_register(GUSB2PHYCFG(11)),
	dump_register(GUSB2PHYCFG(12)),
	dump_register(GUSB2PHYCFG(13)),
	dump_register(GUSB2PHYCFG(14)),
	dump_register(GUSB2PHYCFG(15)),

	dump_register(GUSB2I2CCTL(0)),
	dump_register(GUSB2I2CCTL(1)),
	dump_register(GUSB2I2CCTL(2)),
	dump_register(GUSB2I2CCTL(3)),
	dump_register(GUSB2I2CCTL(4)),
	dump_register(GUSB2I2CCTL(5)),
	dump_register(GUSB2I2CCTL(6)),
	dump_register(GUSB2I2CCTL(7)),
	dump_register(GUSB2I2CCTL(8)),
	dump_register(GUSB2I2CCTL(9)),
	dump_register(GUSB2I2CCTL(10)),
	dump_register(GUSB2I2CCTL(11)),
	dump_register(GUSB2I2CCTL(12)),
	dump_register(GUSB2I2CCTL(13)),
	dump_register(GUSB2I2CCTL(14)),
	dump_register(GUSB2I2CCTL(15)),

	dump_register(GUSB2PHYACC(0)),
	dump_register(GUSB2PHYACC(1)),
	dump_register(GUSB2PHYACC(2)),
	dump_register(GUSB2PHYACC(3)),
	dump_register(GUSB2PHYACC(4)),
	dump_register(GUSB2PHYACC(5)),
	dump_register(GUSB2PHYACC(6)),
	dump_register(GUSB2PHYACC(7)),
	dump_register(GUSB2PHYACC(8)),
	dump_register(GUSB2PHYACC(9)),
	dump_register(GUSB2PHYACC(10)),
	dump_register(GUSB2PHYACC(11)),
	dump_register(GUSB2PHYACC(12)),
	dump_register(GUSB2PHYACC(13)),
	dump_register(GUSB2PHYACC(14)),
	dump_register(GUSB2PHYACC(15)),

	dump_register(GUSB3PIPECTL(0)),
	dump_register(GUSB3PIPECTL(1)),
	dump_register(GUSB3PIPECTL(2)),
	dump_register(GUSB3PIPECTL(3)),
	dump_register(GUSB3PIPECTL(4)),
	dump_register(GUSB3PIPECTL(5)),
	dump_register(GUSB3PIPECTL(6)),
	dump_register(GUSB3PIPECTL(7)),
	dump_register(GUSB3PIPECTL(8)),
	dump_register(GUSB3PIPECTL(9)),
	dump_register(GUSB3PIPECTL(10)),
	dump_register(GUSB3PIPECTL(11)),
	dump_register(GUSB3PIPECTL(12)),
	dump_register(GUSB3PIPECTL(13)),
	dump_register(GUSB3PIPECTL(14)),
	dump_register(GUSB3PIPECTL(15)),

	dump_register(GTXFIFOSIZ(0)),
	dump_register(GTXFIFOSIZ(1)),
	dump_register(GTXFIFOSIZ(2)),
	dump_register(GTXFIFOSIZ(3)),
	dump_register(GTXFIFOSIZ(4)),
	dump_register(GTXFIFOSIZ(5)),
	dump_register(GTXFIFOSIZ(6)),
	dump_register(GTXFIFOSIZ(7)),
	dump_register(GTXFIFOSIZ(8)),
	dump_register(GTXFIFOSIZ(9)),
	dump_register(GTXFIFOSIZ(10)),
	dump_register(GTXFIFOSIZ(11)),
	dump_register(GTXFIFOSIZ(12)),
	dump_register(GTXFIFOSIZ(13)),
	dump_register(GTXFIFOSIZ(14)),
	dump_register(GTXFIFOSIZ(15)),
	dump_register(GTXFIFOSIZ(16)),
	dump_register(GTXFIFOSIZ(17)),
	dump_register(GTXFIFOSIZ(18)),
	dump_register(GTXFIFOSIZ(19)),
	dump_register(GTXFIFOSIZ(20)),
	dump_register(GTXFIFOSIZ(21)),
	dump_register(GTXFIFOSIZ(22)),
	dump_register(GTXFIFOSIZ(23)),
	dump_register(GTXFIFOSIZ(24)),
	dump_register(GTXFIFOSIZ(25)),
	dump_register(GTXFIFOSIZ(26)),
	dump_register(GTXFIFOSIZ(27)),
	dump_register(GTXFIFOSIZ(28)),
	dump_register(GTXFIFOSIZ(29)),
	dump_register(GTXFIFOSIZ(30)),
	dump_register(GTXFIFOSIZ(31)),

	dump_register(GRXFIFOSIZ(0)),
	dump_register(GRXFIFOSIZ(1)),
	dump_register(GRXFIFOSIZ(2)),
	dump_register(GRXFIFOSIZ(3)),
	dump_register(GRXFIFOSIZ(4)),
	dump_register(GRXFIFOSIZ(5)),
	dump_register(GRXFIFOSIZ(6)),
	dump_register(GRXFIFOSIZ(7)),
	dump_register(GRXFIFOSIZ(8)),
	dump_register(GRXFIFOSIZ(9)),
	dump_register(GRXFIFOSIZ(10)),
	dump_register(GRXFIFOSIZ(11)),
	dump_register(GRXFIFOSIZ(12)),
	dump_register(GRXFIFOSIZ(13)),
	dump_register(GRXFIFOSIZ(14)),
	dump_register(GRXFIFOSIZ(15)),
	dump_register(GRXFIFOSIZ(16)),
	dump_register(GRXFIFOSIZ(17)),
	dump_register(GRXFIFOSIZ(18)),
	dump_register(GRXFIFOSIZ(19)),
	dump_register(GRXFIFOSIZ(20)),
	dump_register(GRXFIFOSIZ(21)),
	dump_register(GRXFIFOSIZ(22)),
	dump_register(GRXFIFOSIZ(23)),
	dump_register(GRXFIFOSIZ(24)),
	dump_register(GRXFIFOSIZ(25)),
	dump_register(GRXFIFOSIZ(26)),
	dump_register(GRXFIFOSIZ(27)),
	dump_register(GRXFIFOSIZ(28)),
	dump_register(GRXFIFOSIZ(29)),
	dump_register(GRXFIFOSIZ(30)),
	dump_register(GRXFIFOSIZ(31)),

	dump_register(GEVNTADRLO(0)),
	dump_register(GEVNTADRHI(0)),
	dump_register(GEVNTSIZ(0)),
	dump_register(GEVNTCOUNT(0)),

	dump_register(GHWPARAMS8),
	dump_register(GUCTL3),
	dump_register(GFLADJ),
	dump_register(DCFG),
	dump_register(DCTL),
	dump_register(DEVTEN),
	dump_register(DSTS),
	dump_register(DGCMDPAR),
	dump_register(DGCMD),
	dump_register(DALEPENA),

	dump_ep_register_set(0),
	dump_ep_register_set(1),
	dump_ep_register_set(2),
	dump_ep_register_set(3),
	dump_ep_register_set(4),
	dump_ep_register_set(5),
	dump_ep_register_set(6),
	dump_ep_register_set(7),
	dump_ep_register_set(8),
	dump_ep_register_set(9),
	dump_ep_register_set(10),
	dump_ep_register_set(11),
	dump_ep_register_set(12),
	dump_ep_register_set(13),
	dump_ep_register_set(14),
	dump_ep_register_set(15),
	dump_ep_register_set(16),
	dump_ep_register_set(17),
	dump_ep_register_set(18),
	dump_ep_register_set(19),
	dump_ep_register_set(20),
	dump_ep_register_set(21),
	dump_ep_register_set(22),
	dump_ep_register_set(23),
	dump_ep_register_set(24),
	dump_ep_register_set(25),
	dump_ep_register_set(26),
	dump_ep_register_set(27),
	dump_ep_register_set(28),
	dump_ep_register_set(29),
	dump_ep_register_set(30),
	dump_ep_register_set(31),

	dump_register(OCFG),
	dump_register(OCTL),
	dump_register(OEVT),
	dump_register(OEVTEN),
	dump_register(OSTS),
};

static void dwc3_host_lsp(struct seq_file *s)
{
	struct dwc3		*dwc = s->private;
	bool			dbc_enabled;
	u32			sel;
	u32			reg;
	u32			val;

	dbc_enabled = !!(dwc->hwparams.hwparams1 & DWC3_GHWPARAMS1_ENDBC);

	sel = dwc->dbg_lsp_select;
	if (sel == DWC3_LSP_MUX_UNSELECTED) {
		seq_puts(s, "Write LSP selection to print for host\n");
		return;
	}

	reg = DWC3_GDBGLSPMUX_HOSTSELECT(sel);

	dwc3_writel(dwc, DWC3_GDBGLSPMUX, reg);
	val = dwc3_readl(dwc, DWC3_GDBGLSP);
	seq_printf(s, "GDBGLSP[%d] = 0x%08x\n", sel, val);

	if (dbc_enabled && sel < 256) {
		reg |= DWC3_GDBGLSPMUX_ENDBC;
		dwc3_writel(dwc, DWC3_GDBGLSPMUX, reg);
		val = dwc3_readl(dwc, DWC3_GDBGLSP);
		seq_printf(s, "GDBGLSP_DBC[%d] = 0x%08x\n", sel, val);
	}
}

static void dwc3_gadget_lsp(struct seq_file *s)
{
	struct dwc3		*dwc = s->private;
	int			i;
	u32			reg;

	for (i = 0; i < 16; i++) {
		reg = DWC3_GDBGLSPMUX_DEVSELECT(i);
		dwc3_writel(dwc, DWC3_GDBGLSPMUX, reg);
		reg = dwc3_readl(dwc, DWC3_GDBGLSP);
		seq_printf(s, "GDBGLSP[%d] = 0x%08x\n", i, reg);
	}
}

static int dwc3_lsp_show(struct seq_file *s, void *unused)
{
	struct dwc3		*dwc = s->private;
	unsigned int		current_mode;
	unsigned long		flags;
	u32			reg;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = dwc3_readl(dwc, DWC3_GSTS);
	current_mode = DWC3_GSTS_CURMOD(reg);

	switch (current_mode) {
	case DWC3_GSTS_CURMOD_HOST:
		dwc3_host_lsp(s);
		break;
	case DWC3_GSTS_CURMOD_DEVICE:
		dwc3_gadget_lsp(s);
		break;
	default:
		seq_puts(s, "Mode is unknown, no LSP register printed\n");
		break;
	}
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_lsp_open(struct inode *inode, struct file *file)
{
	return single_open(file, dwc3_lsp_show, inode->i_private);
}

static ssize_t dwc3_lsp_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct seq_file		*s = file->private_data;
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	char			buf[32] = { 0 };
	u32			sel;
	int			ret;

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	ret = kstrtouint(buf, 0, &sel);
	if (ret)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	dwc->dbg_lsp_select = sel;
	spin_unlock_irqrestore(&dwc->lock, flags);

	return count;
}

static const struct file_operations dwc3_lsp_fops = {
	.open			= dwc3_lsp_open,
	.write			= dwc3_lsp_write,
	.read			= seq_read,
	.llseek			= seq_lseek,
	.release		= single_release,
};

static int dwc3_mode_show(struct seq_file *s, void *unused)
{
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	u32			reg;
	u32			mode;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = dwc3_readl(dwc, DWC3_GCTL);
	spin_unlock_irqrestore(&dwc->lock, flags);

	mode = DWC3_GCTL_PRTCAP(reg);
	switch (mode) {
	case DWC3_GCTL_PRTCAP_HOST:
	case DWC3_GCTL_PRTCAP_DEVICE:
	case DWC3_GCTL_PRTCAP_OTG:
		seq_printf(s, "%s\n", dwc3_mode_string(mode));
		break;
	default:
		seq_printf(s, "UNKNOWN %08x\n", mode);
	}

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, dwc3_mode_show, inode->i_private);
}

static ssize_t dwc3_mode_write(struct file *file,
		const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct seq_file		*s = file->private_data;
	struct dwc3		*dwc = s->private;
	u32			mode = 0;
	char			buf[32] = { 0 };

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	if (dwc->dr_mode != USB_DR_MODE_OTG)
		return count;

	if (!strncmp(buf, "host", 4))
		mode = DWC3_GCTL_PRTCAP_HOST;

	if (!strncmp(buf, "device", 6))
		mode = DWC3_GCTL_PRTCAP_DEVICE;

	if (!strncmp(buf, "otg", 3))
		mode = DWC3_GCTL_PRTCAP_OTG;

	dwc3_set_mode(dwc, mode);

	return count;
}

static const struct file_operations dwc3_mode_fops = {
	.open			= dwc3_mode_open,
	.write			= dwc3_mode_write,
	.read			= seq_read,
	.llseek			= seq_lseek,
	.release		= single_release,
};

static int dwc3_testmode_show(struct seq_file *s, void *unused)
{
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	u32			reg;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = dwc3_readl(dwc, DWC3_DCTL);
	reg &= DWC3_DCTL_TSTCTRL_MASK;
	reg >>= 1;
	spin_unlock_irqrestore(&dwc->lock, flags);

	switch (reg) {
	case 0:
		seq_puts(s, "no test\n");
		break;
	case USB_TEST_J:
		seq_puts(s, "test_j\n");
		break;
	case USB_TEST_K:
		seq_puts(s, "test_k\n");
		break;
	case USB_TEST_SE0_NAK:
		seq_puts(s, "test_se0_nak\n");
		break;
	case USB_TEST_PACKET:
		seq_puts(s, "test_packet\n");
		break;
	case USB_TEST_FORCE_ENABLE:
		seq_puts(s, "test_force_enable\n");
		break;
	default:
		seq_printf(s, "UNKNOWN %d\n", reg);
	}

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_testmode_open(struct inode *inode, struct file *file)
{
	return single_open(file, dwc3_testmode_show, inode->i_private);
}

static ssize_t dwc3_testmode_write(struct file *file,
		const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct seq_file		*s = file->private_data;
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	u32			testmode = 0;
	char			buf[32] = { 0 };
	int			ret;

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	if (!strncmp(buf, "test_j", 6))
		testmode = USB_TEST_J;
	else if (!strncmp(buf, "test_k", 6))
		testmode = USB_TEST_K;
	else if (!strncmp(buf, "test_se0_nak", 12))
		testmode = USB_TEST_SE0_NAK;
	else if (!strncmp(buf, "test_packet", 11))
		testmode = USB_TEST_PACKET;
	else if (!strncmp(buf, "test_force_enable", 17))
		testmode = USB_TEST_FORCE_ENABLE;
	else
		testmode = 0;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	dwc3_gadget_set_test_mode(dwc, testmode);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return count;
}

static const struct file_operations dwc3_testmode_fops = {
	.open			= dwc3_testmode_open,
	.write			= dwc3_testmode_write,
	.read			= seq_read,
	.llseek			= seq_lseek,
	.release		= single_release,
};

static int dwc3_link_state_show(struct seq_file *s, void *unused)
{
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	enum dwc3_link_state	state;
	u32			reg;
	u8			speed;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = dwc3_readl(dwc, DWC3_GSTS);
	if (DWC3_GSTS_CURMOD(reg) != DWC3_GSTS_CURMOD_DEVICE) {
		seq_puts(s, "Not available\n");
		spin_unlock_irqrestore(&dwc->lock, flags);
		pm_runtime_put_sync(dwc->dev);
		return 0;
	}

	reg = dwc3_readl(dwc, DWC3_DSTS);
	state = DWC3_DSTS_USBLNKST(reg);
	speed = reg & DWC3_DSTS_CONNECTSPD;

	seq_printf(s, "%s\n", (speed >= DWC3_DSTS_SUPERSPEED) ?
		   dwc3_gadget_link_string(state) :
		   dwc3_gadget_hs_link_string(state));
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_link_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, dwc3_link_state_show, inode->i_private);
}

static ssize_t dwc3_link_state_write(struct file *file,
		const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct seq_file		*s = file->private_data;
	struct dwc3		*dwc = s->private;
	unsigned long		flags;
	enum dwc3_link_state	state = 0;
	char			buf[32] = { 0 };
	u32			reg;
	u8			speed;
	int			ret;

	if (copy_from_user(&buf, ubuf, min_t(size_t, sizeof(buf) - 1, count)))
		return -EFAULT;

	if (!strncmp(buf, "SS.Disabled", 11))
		state = DWC3_LINK_STATE_SS_DIS;
	else if (!strncmp(buf, "Rx.Detect", 9))
		state = DWC3_LINK_STATE_RX_DET;
	else if (!strncmp(buf, "SS.Inactive", 11))
		state = DWC3_LINK_STATE_SS_INACT;
	else if (!strncmp(buf, "Recovery", 8))
		state = DWC3_LINK_STATE_RECOV;
	else if (!strncmp(buf, "Compliance", 10))
		state = DWC3_LINK_STATE_CMPLY;
	else if (!strncmp(buf, "Loopback", 8))
		state = DWC3_LINK_STATE_LPBK;
	else
		return -EINVAL;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = dwc3_readl(dwc, DWC3_GSTS);
	if (DWC3_GSTS_CURMOD(reg) != DWC3_GSTS_CURMOD_DEVICE) {
		spin_unlock_irqrestore(&dwc->lock, flags);
		pm_runtime_put_sync(dwc->dev);
		return -EINVAL;
	}

	reg = dwc3_readl(dwc, DWC3_DSTS);
	speed = reg & DWC3_DSTS_CONNECTSPD;

	if (speed < DWC3_DSTS_SUPERSPEED &&
	    state != DWC3_LINK_STATE_RECOV) {
		spin_unlock_irqrestore(&dwc->lock, flags);
		pm_runtime_put_sync(dwc->dev);
		return -EINVAL;
	}

	dwc3_gadget_set_link_state(dwc, state);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return count;
}

static const struct file_operations dwc3_link_state_fops = {
	.open			= dwc3_link_state_open,
	.write			= dwc3_link_state_write,
	.read			= seq_read,
	.llseek			= seq_lseek,
	.release		= single_release,
};

struct dwc3_ep_file_map {
	const char name[25];
	const struct file_operations *const fops;
};

static int dwc3_tx_fifo_size_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			mdwidth;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_TXFIFO);

	/* Convert to bytes */
	mdwidth = dwc3_mdwidth(dwc);

	val *= mdwidth;
	val >>= 3;
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_rx_fifo_size_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			mdwidth;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_RXFIFO);

	/* Convert to bytes */
	mdwidth = dwc3_mdwidth(dwc);

	val *= mdwidth;
	val >>= 3;
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_tx_request_queue_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_TXREQQ);
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_rx_request_queue_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_RXREQQ);
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_rx_info_queue_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_RXINFOQ);
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_descriptor_fetch_queue_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_DESCFETCHQ);
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_event_queue_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u32			val;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	val = dwc3_core_fifo_space(dep, DWC3_EVENTQ);
	seq_printf(s, "%u\n", val);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_transfer_type_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;

	spin_lock_irqsave(&dwc->lock, flags);
	if (!(dep->flags & DWC3_EP_ENABLED) || !dep->endpoint.desc) {
		seq_puts(s, "--\n");
		goto out;
	}

	switch (usb_endpoint_type(dep->endpoint.desc)) {
	case USB_ENDPOINT_XFER_CONTROL:
		seq_puts(s, "control\n");
		break;
	case USB_ENDPOINT_XFER_ISOC:
		seq_puts(s, "isochronous\n");
		break;
	case USB_ENDPOINT_XFER_BULK:
		seq_puts(s, "bulk\n");
		break;
	case USB_ENDPOINT_XFER_INT:
		seq_puts(s, "interrupt\n");
		break;
	default:
		seq_puts(s, "--\n");
	}

out:
	spin_unlock_irqrestore(&dwc->lock, flags);

	return 0;
}

static int dwc3_trb_ring_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	int			i;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	if (dep->number <= 1) {
		seq_puts(s, "--\n");
		goto out;
	}

	seq_puts(s, "buffer_addr,size,type,ioc,isp_imi,csp,chn,lst,hwo\n");

	for (i = 0; i < DWC3_TRB_NUM; i++) {
		struct dwc3_trb *trb = &dep->trb_pool[i];
		unsigned int type = DWC3_TRBCTL_TYPE(trb->ctrl);

		seq_printf(s, "%08x%08x,%d,%s,%d,%d,%d,%d,%d,%d       %c%c\n",
				trb->bph, trb->bpl, trb->size,
				dwc3_trb_type_string(type),
				!!(trb->ctrl & DWC3_TRB_CTRL_IOC),
				!!(trb->ctrl & DWC3_TRB_CTRL_ISP_IMI),
				!!(trb->ctrl & DWC3_TRB_CTRL_CSP),
				!!(trb->ctrl & DWC3_TRB_CTRL_CHN),
				!!(trb->ctrl & DWC3_TRB_CTRL_LST),
				!!(trb->ctrl & DWC3_TRB_CTRL_HWO),
				dep->trb_enqueue == i ? 'E' : ' ',
				dep->trb_dequeue == i ? 'D' : ' ');
	}

out:
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

static int dwc3_ep_info_register_show(struct seq_file *s, void *unused)
{
	struct dwc3_ep		*dep = s->private;
	struct dwc3		*dwc = dep->dwc;
	unsigned long		flags;
	u64			ep_info;
	u32			lower_32_bits;
	u32			upper_32_bits;
	u32			reg;
	int			ret;

	ret = pm_runtime_resume_and_get(dwc->dev);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&dwc->lock, flags);
	reg = DWC3_GDBGLSPMUX_EPSELECT(dep->number);
	dwc3_writel(dwc, DWC3_GDBGLSPMUX, reg);

	lower_32_bits = dwc3_readl(dwc, DWC3_GDBGEPINFO0);
	upper_32_bits = dwc3_readl(dwc, DWC3_GDBGEPINFO1);

	ep_info = ((u64)upper_32_bits << 32) | lower_32_bits;
	seq_printf(s, "0x%016llx\n", ep_info);
	spin_unlock_irqrestore(&dwc->lock, flags);

	pm_runtime_put_sync(dwc->dev);

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(dwc3_tx_fifo_size);
DEFINE_SHOW_ATTRIBUTE(dwc3_rx_fifo_size);
DEFINE_SHOW_ATTRIBUTE(dwc3_tx_request_queue);
DEFINE_SHOW_ATTRIBUTE(dwc3_rx_request_queue);
DEFINE_SHOW_ATTRIBUTE(dwc3_rx_info_queue);
DEFINE_SHOW_ATTRIBUTE(dwc3_descriptor_fetch_queue);
DEFINE_SHOW_ATTRIBUTE(dwc3_event_queue);
DEFINE_SHOW_ATTRIBUTE(dwc3_transfer_type);
DEFINE_SHOW_ATTRIBUTE(dwc3_trb_ring);
DEFINE_SHOW_ATTRIBUTE(dwc3_ep_info_register);

static const struct dwc3_ep_file_map dwc3_ep_file_map[] = {
	{ "tx_fifo_size", &dwc3_tx_fifo_size_fops, },
	{ "rx_fifo_size", &dwc3_rx_fifo_size_fops, },
	{ "tx_request_queue", &dwc3_tx_request_queue_fops, },
	{ "rx_request_queue", &dwc3_rx_request_queue_fops, },
	{ "rx_info_queue", &dwc3_rx_info_queue_fops, },
	{ "descriptor_fetch_queue", &dwc3_descriptor_fetch_queue_fops, },
	{ "event_queue", &dwc3_event_queue_fops, },
	{ "transfer_type", &dwc3_transfer_type_fops, },
	{ "trb_ring", &dwc3_trb_ring_fops, },
	{ "GDBGEPINFO", &dwc3_ep_info_register_fops, },
};

/* The factory event and endpoint views belong to a controller, not a role.
 * Do not keep request or endpoint addresses in historical records.
 */
#define OSBORN_EVENT_COUNT 2048
#define OSBORN_REQUEST_LIMIT 1024

static unsigned int ep_addr_rxdbg_mask = 1;
module_param(ep_addr_rxdbg_mask, uint, 0644);
static unsigned int ep_addr_txdbg_mask = 1;
module_param(ep_addr_txdbg_mask, uint, 0644);

/* A setup packet fits the two 32-bit payload words of one record. */
static const char osborn_setup_name[] = "SETUP";
#define OSBORN_SETUP_FMT "%02X %02X %04X %04X %u"
#define OSBORN_SETUP_FIELDS(a, b) \
	((u32)(a) & 0xff), (((u32)(a) >> 8) & 0xff), ((u32)(a) >> 16), \
	((b) & 0xffff), ((b) >> 16)

enum osborn_payload {
	OSBORN_NUMBER,
	OSBORN_QUEUE_IRQ,
	OSBORN_QUEUE_NOIRQ,
	OSBORN_REGISTER,
	OSBORN_TEXT,
};

struct dwc3_osborn_record {
	u64 us;
	const char *name; /* static strings in the DWC3 driver */
	u32 value;
	int status;
	u8 ep;
	u8 payload;
	char extra[14];
};

struct dwc3_osborn_debug {
	/* Live endpoints and selector protected by dwc->lock. */
	struct dwc3_ep *active[DWC3_ENDPOINTS_NUM];
	unsigned int selected;
	spinlock_t lock;
	unsigned int next;
	bool tty;
	struct dwc3_osborn_record ring[OSBORN_EVENT_COUNT];
};

static bool dwc3_event_selected(u8 ep)
{
	unsigned int mask;

	if (ep == 0xff)
		return true;
	if (ep >= DWC3_ENDPOINTS_NUM)
		return false;
	mask = ep & 1 ? READ_ONCE(ep_addr_txdbg_mask) : READ_ONCE(ep_addr_rxdbg_mask);
	return mask & BIT(ep >> 1);
}

static void dwc3_osborn_record_event(struct dwc3 *dwc, u8 ep, const char *name,
				     int status, u32 value,
				     enum osborn_payload payload, const char *extra)
{
	struct dwc3_osborn_debug *dbg;
	struct dwc3_osborn_record *r;
	unsigned long flags;

	if (!dwc->int_stats || !dwc->int_stats->osborn || !dwc3_event_selected(ep))
		return;

	dbg = dwc->int_stats->osborn;
	spin_lock_irqsave(&dbg->lock, flags);
	r = &dbg->ring[dbg->next];
	r->us = ktime_to_us(ktime_get());
	r->ep = ep;
	r->name = name;
	r->status = status;
	r->value = value;
	r->payload = payload;
	if (payload == OSBORN_TEXT)
		snprintf(r->extra, sizeof(r->extra), "%s", extra);
	dbg->next = (dbg->next + 1) % OSBORN_EVENT_COUNT;
	spin_unlock_irqrestore(&dbg->lock, flags);

	if (!READ_ONCE(dbg->tty))
		return;

	if (payload == OSBORN_REGISTER)
		dev_notice_ratelimited(dwc->dev, "%s = 0x%08x\n", name, value);
	else if (payload == OSBORN_TEXT)
		dev_notice_ratelimited(dwc->dev, "%02X %-12s %d %.13s\n",
				       ep, name, status, extra);
	else if (payload == OSBORN_QUEUE_IRQ || payload == OSBORN_QUEUE_NOIRQ)
		dev_notice_ratelimited(dwc->dev, "%02X %-12s %d %d %u\n",
				       ep, name, status, payload == OSBORN_QUEUE_IRQ, value);
	else if (name == osborn_setup_name)
		dev_notice_ratelimited(dwc->dev, "00 SETUP " OSBORN_SETUP_FMT "\n",
				       OSBORN_SETUP_FIELDS(status, value));
	else
		dev_notice_ratelimited(dwc->dev, "%02X %-12s %d %u\n",
				       ep, name, status, value);
}

void dwc3_osborn_event(struct dwc3 *dwc, u8 ep, const char *name,
		       int status, u32 value)
{
	dwc3_osborn_record_event(dwc, ep, name, status, value, OSBORN_NUMBER, NULL);
}

void dwc3_osborn_queue(struct dwc3 *dwc, u8 ep, const char *name,
		       int status, bool irq, u32 length)
{
	dwc3_osborn_record_event(dwc, ep, name, status, length,
				 irq ? OSBORN_QUEUE_IRQ : OSBORN_QUEUE_NOIRQ, NULL);
}

void dwc3_osborn_print(struct dwc3 *dwc, u8 ep, const char *name,
		       int status, const char *extra)
{
	dwc3_osborn_record_event(dwc, ep, name, status, 0, OSBORN_TEXT, extra);
}

void dwc3_osborn_reg(struct dwc3 *dwc, const char *name, u32 value)
{
	dwc3_osborn_record_event(dwc, 0xff, name, 0, value, OSBORN_REGISTER, NULL);
}

static int dwc3_events_show(struct seq_file *s, void *unused)
{
	struct dwc3 *dwc = s->private;
	struct dwc3_osborn_debug *dbg = dwc->int_stats->osborn;
	struct dwc3_osborn_record *copy;
	unsigned long flags;
	unsigned int i, start;

	copy = kvmalloc(sizeof(dbg->ring), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	spin_lock_irqsave(&dbg->lock, flags);
	memcpy(copy, dbg->ring, sizeof(dbg->ring));
	start = dbg->next;
	spin_unlock_irqrestore(&dbg->lock, flags);

	for (i = 0; i < OSBORN_EVENT_COUNT; i++) {
		struct dwc3_osborn_record *r = &copy[(start + i) % OSBORN_EVENT_COUNT];
		u32 rem;
		u64 sec;

		if (!r->name)
			continue;
		if (r->payload == OSBORN_REGISTER) {
			seq_printf(s, "%s = 0x%08x\n", r->name, r->value);
			continue;
		}
		sec = div_u64_rem(r->us, USEC_PER_SEC, &rem);
		if (r->name == osborn_setup_name) {
			seq_printf(s, "[%5llu.%06u] 00 SETUP " OSBORN_SETUP_FMT "\n",
				   sec, rem, OSBORN_SETUP_FIELDS(r->status, r->value));
			continue;
		}
		seq_printf(s, "[%5llu.%06u] \t? %02X %-12s %4i ?\t",
			   sec, rem, r->ep, r->name, r->status);
		if (r->payload == OSBORN_TEXT)
			seq_printf(s, "%s\n", r->extra);
		else if (r->payload == OSBORN_QUEUE_IRQ || r->payload == OSBORN_QUEUE_NOIRQ)
			seq_printf(s, "%d %u\n", r->payload == OSBORN_QUEUE_IRQ, r->value);
		else
			seq_printf(s, "%u\n", r->value);
	}
	kvfree(copy);
	return 0;
}

void dwc3_osborn_setup(struct dwc3 *dwc, const struct usb_ctrlrequest *ctrl)
{
	u32 first, second;

	if (!dwc->is_osborn)
		return;

	first = ctrl->bRequestType | (ctrl->bRequest << 8) |
		((u32)le16_to_cpu(ctrl->wValue) << 16);
	second = le16_to_cpu(ctrl->wIndex) | ((u32)le16_to_cpu(ctrl->wLength) << 16);
	dwc3_osborn_event(dwc, 0, osborn_setup_name, first, second);
}

static ssize_t dwc3_events_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *pos)
{
	struct dwc3 *dwc = file_inode(file)->i_private;
	u8 tty;
	int ret;

	ret = kstrtou8_from_user(buf, count, 0, &tty);
	if (ret || tty > 1)
		return ret ?: -EINVAL;
	WRITE_ONCE(dwc->int_stats->osborn->tty, !!tty);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(dwc3_events);

static ssize_t dwc3_select_ep(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	struct dwc3 *dwc = file_inode(file)->i_private;
	struct dwc3_osborn_debug *dbg = dwc->int_stats->osborn;
	char input[24], trailing;
	unsigned int num, dir, ep;
	unsigned long flags;

	if (!count || count >= sizeof(input))
		return -EINVAL;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	input[count] = 0;
	if (sscanf(input, "%2u %1u %c", &num, &dir, &trailing) != 2 ||
	    num >= DWC3_ENDPOINTS_NUM / 2 || dir > 1)
		return -EINVAL;
	ep = 2 * num + dir;
	spin_lock_irqsave(&dwc->lock, flags);
	if (!dbg->active[ep]) {
		spin_unlock_irqrestore(&dwc->lock, flags);
		return -EINVAL;
	}
	dbg->selected = ep;
	spin_unlock_irqrestore(&dwc->lock, flags);
	return count;
}

enum dwc3_ep_view { VIEW_PENDING, VIEW_STARTED, VIEW_TRBS };

struct dwc3_request_sample {
	u32 length;
	int status;
	unsigned int num_sgs;
	unsigned int num_trbs;
};

static int dwc3_ep_view_show(struct seq_file *s, enum dwc3_ep_view view)
{
	struct dwc3 *dwc = s->private;
	struct dwc3_osborn_debug *dbg = dwc->int_stats->osborn;
	struct dwc3_ep *dep;
	struct dwc3_request *req;
	struct dwc3_request_sample *sample;
	struct dwc3_trb *trbs;
	struct list_head *head;
	unsigned long flags;
	unsigned int i, n = 0, ep, state;
	u8 enqueue, dequeue;
	bool truncated = false;
	void *data;

	data = kvmalloc(view == VIEW_TRBS ? sizeof(*trbs) * DWC3_TRB_NUM :
			sizeof(*sample) * OSBORN_REQUEST_LIMIT, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	trbs = data;
	sample = data;
	spin_lock_irqsave(&dwc->lock, flags);
	ep = dbg->selected;
	dep = dbg->active[ep];
	if (!dep || (view == VIEW_TRBS && (ep < 2 || !dep->trb_pool))) {
		spin_unlock_irqrestore(&dwc->lock, flags);
		kvfree(data);
		return 0;
	}
	state = dep->flags;
	enqueue = dep->trb_enqueue;
	dequeue = dep->trb_dequeue;
	if (view == VIEW_TRBS) {
		memcpy(trbs, dep->trb_pool, sizeof(*trbs) * DWC3_TRB_NUM);
	} else {
		head = view == VIEW_STARTED ? &dep->started_list : &dep->pending_list;
		list_for_each_entry(req, head, list) {
			if (n == OSBORN_REQUEST_LIMIT) {
				truncated = true;
				break;
			}
			sample[n].length = req->request.length;
			sample[n].status = req->request.status;
			sample[n].num_sgs = req->request.num_sgs;
			sample[n++].num_trbs = req->num_trbs;
		}
	}
	spin_unlock_irqrestore(&dwc->lock, flags);

	seq_printf(s, "ep%u%s ", ep / 2, ep & 1 ? "in" : "out");
	if (view == VIEW_TRBS) {
		seq_printf(s, "trb pool: flags:0x%x freeslot:%u busyslot:%u\n",
			   state, enqueue, dequeue);
		for (i = 0; i < DWC3_TRB_NUM; i++)
			seq_printf(s, "trb:%u size:0x%x ctrl:%x\n",
				   i, trbs[i].size, trbs[i].ctrl);
	} else {
		seq_printf(s, "%s: flags:0x%x\n",
			   view == VIEW_STARTED ? "queued reqs to HW" : "request list", state);
		for (i = 0; i < n; i++)
			seq_printf(s, "req:%u len:%u sts:%d num_sgs:%u trbs:%u\n",
				   i, sample[i].length, sample[i].status,
				   sample[i].num_sgs, sample[i].num_trbs);
		if (truncated)
			seq_puts(s, "truncated\n");
	}
	kvfree(data);
	return 0;
}

#define DWC3_EP_VIEW(name, type)						\
static int name##_show(struct seq_file *s, void *unused)			\
{										\
	return dwc3_ep_view_show(s, type);					\
}										\
static ssize_t name##_write(struct file *file, const char __user *buf,	\
			    size_t count, loff_t *pos)				\
{										\
	return dwc3_select_ep(file, buf, count, pos);				\
}										\
DEFINE_SHOW_STORE_ATTRIBUTE(name)

DWC3_EP_VIEW(dwc3_requests, VIEW_PENDING);
DWC3_EP_VIEW(dwc3_queued_reqs, VIEW_STARTED);
DWC3_EP_VIEW(dwc3_trbs, VIEW_TRBS);

static void dwc3_free_osborn_debug(void *data)
{
	kvfree(data);
}

static void dwc3_init_osborn_debug(struct dwc3 *dwc, struct dentry *root)
{
	struct dwc3_osborn_debug *dbg;

	if (!dwc->is_osborn)
		return;
	dbg = kvzalloc(sizeof(*dbg), GFP_KERNEL);
	if (!dbg || devm_add_action_or_reset(dwc->dev, dwc3_free_osborn_debug, dbg))
		return;

	spin_lock_init(&dbg->lock);
	dwc->int_stats->osborn = dbg;
	debugfs_create_file("events", 0600, root, dwc, &dwc3_events_fops);
	debugfs_create_file("requests", 0600, root, dwc, &dwc3_requests_fops);
	debugfs_create_file("queued_reqs", 0600, root, dwc, &dwc3_queued_reqs_fops);
	debugfs_create_file("trbs", 0600, root, dwc, &dwc3_trbs_fops);
}

void dwc3_debugfs_create_endpoint_dir(struct dwc3_ep *dep)
{
	struct dentry		*dir;
	int			i;

	if (dep->dwc->int_stats && dep->dwc->int_stats->osborn) {
		guard(spinlock_irqsave)(&dep->dwc->lock);
		dep->dwc->int_stats->osborn->active[dep->number] = dep;
	}
	dir = debugfs_create_dir(dep->name, dep->dwc->debug_root);
	for (i = 0; i < ARRAY_SIZE(dwc3_ep_file_map); i++) {
		const struct file_operations *fops = dwc3_ep_file_map[i].fops;
		const char *name = dwc3_ep_file_map[i].name;

		debugfs_create_file(name, 0444, dir, dep, fops);
	}
}

void dwc3_debugfs_remove_endpoint_dir(struct dwc3_ep *dep)
{
	if (dep->dwc->int_stats && dep->dwc->int_stats->osborn) {
		guard(spinlock_irqsave)(&dep->dwc->lock);
		dep->dwc->int_stats->osborn->active[dep->number] = NULL;
	}
	debugfs_lookup_and_remove(dep->name, dep->dwc->debug_root);
}

struct dwc3_int_sample {
	struct dwc3_irq_log log;
	struct dwc3 *dwc;
	struct dwc3_int_counts current_counts;
	struct dwc3_int_counts previous;
	u64 elapsed;
};

static const char * const dwc3_ep_names[] = {
	[DWC3_DEPEVT_XFERCOMPLETE] = "xfercomplete",
	[DWC3_DEPEVT_XFERINPROGRESS] = "xferinprogress",
	[DWC3_DEPEVT_XFERNOTREADY] = "xfernotready",
	[DWC3_DEPEVT_RXTXFIFOEVT] = "rxtxfifoevent",
	[DWC3_DEPEVT_STREAMEVT] = "streamevent",
	[DWC3_DEPEVT_EPCMDCMPLT] = "epcmdcomplt",
	[16] = "control_data",
	[17] = "control_status",
};

static const char * const dwc3_dev_names[16] = {
	[DWC3_DEVICE_EVENT_DISCONNECT] = "disconnect",
	[DWC3_DEVICE_EVENT_RESET] = "reset",
	[DWC3_DEVICE_EVENT_CONNECT_DONE] = "connect",
	[DWC3_DEVICE_EVENT_LINK_STATUS_CHANGE] = "link_status_change",
	[DWC3_DEVICE_EVENT_WAKEUP] = "wakeup",
	[DWC3_DEVICE_EVENT_HIBER_REQ] = "hiber_req",
	[DWC3_DEVICE_EVENT_SUSPEND] = "suspend",
	[DWC3_DEVICE_EVENT_SOF] = "sof",
	[DWC3_DEVICE_EVENT_ERRATIC_ERROR] = "erratic_error",
	[DWC3_DEVICE_EVENT_CMD_CMPL] = "cmdcmplt",
	[DWC3_DEVICE_EVENT_OVERFLOW] = "overflow",
};

static void dwc3_print_rate(struct seq_file *s, const char *name,
			    u64 count, u64 delta, u64 elapsed)
{
	seq_printf(s, "%s:%llu @ %lluHz\n", name, count,
		   mul_u64_u64_div_u64(delta, NSEC_PER_SEC, elapsed));
}

static int dwc3_int_events_show(struct seq_file *s, void *unused)
{
	struct dwc3_int_sample *sample = s->private;
	struct dwc3_int_stats *stats = sample->dwc->int_stats;
	unsigned long flags;
	u64 now, unknown = 0;
	int i, j;

	/* Keep one snapshot across seq_file retries and seeks. */
	if (!sample->elapsed) {
		spin_lock_irqsave(&sample->dwc->lock, flags);
		now = ktime_get_ns();
		sample->elapsed = max_t(u64, 1, now - stats->stamp);
		sample->log = stats->log;
		sample->current_counts = stats->counts;
		sample->previous = stats->previous;
		stats->previous = stats->counts;
		stats->stamp = now;
		spin_unlock_irqrestore(&sample->dwc->lock, flags);
	}

	for (i = 0; i < DWC3_ENDPOINTS_NUM; i++) {
		u64 *a = sample->current_counts.ep[i];
		u64 *b = sample->previous.ep[i];
		u64 total = 0, delta = 0, other = 0, diff = 0;

		for (j = 0; j < 16; j++) {
			total += a[j];
			delta += a[j] - b[j];
		}
		if (!total)
			continue;
		seq_printf(s, "\n===== dbg_ep_events for EP(%d) ep%d%s =====\n",
			   i, i / 2, i & 1 ? "in" : "out");
		for (j = 0; j < ARRAY_SIZE(dwc3_ep_names); j++) {
			if (!dwc3_ep_names[j]) {
				other += a[j];
				diff += a[j] - b[j];
				continue;
			}
			dwc3_print_rate(s, dwc3_ep_names[j], a[j], a[j] - b[j],
					sample->elapsed);
		}
		/* Kept for the OEM reader. Only epcmdcomplt has an event ID. */
		if (stats->osborn)
			dwc3_print_rate(s, "cmdcmplt", 0, 0, sample->elapsed);
		dwc3_print_rate(s, "unknown", other, diff, sample->elapsed);
		dwc3_print_rate(s, "total", total, delta, sample->elapsed);
	}
	for (j = 0; j < ARRAY_SIZE(dwc3_dev_names); j++) {
		const char *name = dwc3_dev_names[j];
		u64 count = sample->current_counts.dev[j];

		/* Event 6 changes meaning at 2.30a. Both keys exist on Osborn. */
		if (j == DWC3_DEVICE_EVENT_SUSPEND) {
			if (stats->osborn)
				seq_printf(s, "%s:0\n", stats->eopf ? "suspend" : "eopf");
			if (stats->eopf)
				name = "eopf";
		}
		if (name)
			seq_printf(s, "%s:%llu\n", name, count);
		else
			unknown += count;
	}
	seq_printf(s, "l1_remote_wakeup_cnt : %llu\n",
		   sample->current_counts.l1_remote_wakeup_cnt);
	if (stats->osborn) {
		/* U3ProKernel declares but never increments this reserved field. */
		seq_printf(s, "vendor_dev_test_lmp:0\n");
		seq_printf(s, "ep_cmd_timeout_cnt : %llu\n",
			   sample->current_counts.ep_cmd_timeout_cnt);
	}
	seq_printf(s, "unknown_event:%llu\n", unknown);
	seq_printf(s, "\n== Last %d interrupts stats ==\n", DWC3_IRQ_HISTORY);
	for (i = 0; i < 5; i++) {
		static const char * const labels[] = {
			"@ time (us)", "hard irq time (us)", "events count",
			"bh handled count", "irq thread time (us)",
		};

		seq_printf(s, "%s:", labels[i]);
		for (j = 0; j < DWC3_IRQ_HISTORY; j++) {
			unsigned int index = (sample->log.next + j) % DWC3_IRQ_HISTORY;
			const struct dwc3_irq_batch *b = &sample->log.batch[index];
			u64 fields[] = { div_u64(b->start_ns, NSEC_PER_USEC),
					 div_u64(b->hard_ns, NSEC_PER_USEC),
					 b->queued, b->handled,
					 div_u64(b->thread_ns, NSEC_PER_USEC) };

			seq_printf(s, "\t%llu", fields[i]);
		}
		seq_printf(s, "\n");
	}
	return 0;
}

static int dwc3_int_events_open(struct inode *inode, struct file *file)
{
	struct dwc3_int_sample *sample;
	int ret;

	sample = kvzalloc(sizeof(*sample), GFP_KERNEL);
	if (!sample)
		return -ENOMEM;
	sample->dwc = inode->i_private;
	ret = single_open(file, dwc3_int_events_show, sample);
	if (ret)
		kvfree(sample);
	return ret;
}

static int dwc3_int_events_release(struct inode *inode, struct file *file)
{
	struct seq_file *s = file->private_data;

	kvfree(s->private);
	return single_release(inode, file);
}

static ssize_t dwc3_int_events_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *pos)
{
	struct dwc3 *dwc = file_inode(file)->i_private;
	struct dwc3_int_stats *stats = dwc->int_stats;
	unsigned long flags;
	u8 value;
	int ret;

	ret = kstrtou8_from_user(buf, count, 0, &value);
	if (ret || value)
		return ret ?: -EINVAL;
	spin_lock_irqsave(&dwc->lock, flags);
	memset(&stats->counts, 0, sizeof(stats->counts));
	memset(&stats->previous, 0, sizeof(stats->previous));
	memset(&stats->log, 0, sizeof(stats->log));
	stats->stamp = ktime_get_ns();
	stats->cleared_ns = stats->stamp;
	spin_unlock_irqrestore(&dwc->lock, flags);
	return count;
}

static const struct file_operations dwc3_int_events_fops = {
	.owner = THIS_MODULE,
	.open = dwc3_int_events_open,
	.read = seq_read,
	.write = dwc3_int_events_write,
	.llseek = seq_lseek,
	.release = dwc3_int_events_release,
};

void dwc3_debugfs_init(struct dwc3 *dwc)
{
	struct dentry		*root;

	dwc->regset = kzalloc(sizeof(*dwc->regset), GFP_KERNEL);
	if (!dwc->regset)
		return;

	dwc->dbg_lsp_select = DWC3_LSP_MUX_UNSELECTED;

	dwc->regset->regs = dwc3_regs;
	dwc->regset->nregs = ARRAY_SIZE(dwc3_regs);
	dwc->regset->base = dwc->regs - DWC3_GLOBALS_REGS_START;
	dwc->regset->dev = dwc->dev;

	root = debugfs_create_dir(dev_name(dwc->dev), usb_debug_root);
	dwc->debug_root = root;
	if (IS_ENABLED(CONFIG_USB_DWC3_GADGET) || IS_ENABLED(CONFIG_USB_DWC3_DUAL_ROLE)) {
		dwc->int_stats = devm_kzalloc(dwc->dev, sizeof(*dwc->int_stats), GFP_KERNEL);
		if (dwc->int_stats) {
			dwc3_init_osborn_debug(dwc, root);
			dwc->int_stats->stamp = ktime_get_ns();
			dwc->int_stats->eopf = DWC3_VER_IS_PRIOR(DWC3, 230A);
			debugfs_create_file("int_events", 0644, root, dwc,
					    &dwc3_int_events_fops);
		}
	}
	debugfs_create_regset32("regdump", 0444, root, dwc->regset);
	debugfs_create_file("lsp_dump", 0644, root, dwc, &dwc3_lsp_fops);

	if (IS_ENABLED(CONFIG_USB_DWC3_DUAL_ROLE))
		debugfs_create_file("mode", 0644, root, dwc,
				    &dwc3_mode_fops);

	if (IS_ENABLED(CONFIG_USB_DWC3_DUAL_ROLE) ||
			IS_ENABLED(CONFIG_USB_DWC3_GADGET)) {
		debugfs_create_file("testmode", 0644, root, dwc,
				&dwc3_testmode_fops);
		debugfs_create_file("link_state", 0644, root, dwc,
				    &dwc3_link_state_fops);
	}
}

void dwc3_debugfs_exit(struct dwc3 *dwc)
{
	debugfs_lookup_and_remove(dev_name(dwc->dev), usb_debug_root);
	kfree(dwc->regset);
}
