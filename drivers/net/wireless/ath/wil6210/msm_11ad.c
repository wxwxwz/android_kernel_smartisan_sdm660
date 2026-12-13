// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015-2017, The Linux Foundation. All rights reserved.
 *
 * Platform callbacks for an already enumerated MSM WiGig endpoint.
 * PCI core owns the host bridge, IOMMU and PCI state save/restore.
 */
#include <linux/interconnect.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include "wil_platform.h"
#include "msm_11ad.h"

#define WIGIG_VENDOR	0x1ae9
#define WIGIG_DEVICE	0x0310

struct msm11ad_board {
	struct list_head list;
	struct device_node *node;
	struct device_node *parent;
};

struct msm11ad_ctx {
	struct pci_dev *pcidev;
	struct platform_device *pdev;
	struct icc_path *path;
	u32 *vectors;
	int num_usecases;
	bool keep_radio_on_during_sleep;
	bool restore_d3cold;
	struct wil_platform_rops rops;
	void *wil_handle;
};

/* Built before pci_register_driver(), freed after pci_unregister_driver(). */
static LIST_HEAD(dev_list);

void msm_11ad_modexit(void)
{
	struct msm11ad_board *board, *next;

	list_for_each_entry_safe(board, next, &dev_list, list) {
		list_del(&board->list);
		of_node_put(board->parent);
		of_node_put(board->node);
		kfree(board);
	}
}

int __init msm_11ad_modinit(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, "qcom,wil6210") {
		struct msm11ad_board *board;
		struct device_node *parent;

		if (!of_device_is_available(np))
			continue;
		parent = of_parse_phandle(np, "qcom,pcie-parent", 0);
		if (!parent || !of_device_is_available(parent)) {
			of_node_put(parent);
			continue;
		}
		board = kzalloc(sizeof(*board), GFP_KERNEL);
		if (!board) {
			of_node_put(parent);
			of_node_put(np);
			msm_11ad_modexit();
			return -ENOMEM;
		}
		board->parent = parent;
		board->node = of_node_get(np);
		list_add_tail(&board->list, &dev_list);
	}
	return 0;
}

static struct device_node *msm_11ad_match(struct pci_dev *pcidev)
{
	struct pci_bus *bus = pcidev->bus;
	struct msm11ad_board *board;

	if (pcidev->vendor != WIGIG_VENDOR || pcidev->device != WIGIG_DEVICE)
		return NULL;
	while (bus->parent)
		bus = bus->parent;

	list_for_each_entry(board, &dev_list, list)
		if (board->parent == pci_bus_to_OF_node(bus))
			return board->node;
	return NULL;
}

static int msm_11ad_init_bus(struct msm11ad_ctx *ctx, struct device_node *np)
{
	const char *prop = "qcom,msm-bus,vectors-KBps";
	u32 paths, cases;
	int count;

	if (!of_property_present(np, "interconnects"))
		return 0;
	ctx->pdev = of_find_device_by_node(np);
	if (!ctx->pdev)
		return -EPROBE_DEFER;
	ctx->path = of_icc_get_by_index(&ctx->pdev->dev, 0);
	if (IS_ERR(ctx->path))
		return PTR_ERR(ctx->path);
	if (!ctx->path || !of_property_present(np, prop))
		return 0;

	/* Legacy vectors are (master, slave, average KB/s, peak KB/s). */
	count = of_property_count_u32_elems(np, prop);
	if (count <= 0 || count % 4 ||
	    of_property_read_u32(np, "qcom,msm-bus,num-paths", &paths) || paths != 1 ||
	    of_property_read_u32(np, "qcom,msm-bus,num-cases", &cases) || cases != count / 4)
		return -EINVAL;
	ctx->vectors = kcalloc(count, sizeof(u32), GFP_KERNEL);
	if (!ctx->vectors)
		return -ENOMEM;
	ctx->num_usecases = cases;
	return of_property_read_u32_array(np, prop, ctx->vectors, count);
}

static int ops_bus_request(void *handle, u32 kbps)
{
	struct msm11ad_ctx *ctx = handle;
	u32 min_kbps = U32_MAX;
	int vote = 0, i;

	if (!ctx->vectors)
		return icc_set_bw(ctx->path, 0, kbps);

	/* Select the smallest sufficient peak. Case zero is the fallback. */
	for (i = 0; i < ctx->num_usecases; i++) {
		u32 usecase_kbps = ctx->vectors[4 * i + 3];

		if (usecase_kbps >= kbps && usecase_kbps < min_kbps) {
			min_kbps = usecase_kbps;
			vote = i;
		}
	}
	return icc_set_bw(ctx->path, ctx->vectors[4 * vote + 2],
			  ctx->vectors[4 * vote + 3]);
}

static bool ops_keep_radio_on_during_sleep(void *handle)
{
	struct msm11ad_ctx *ctx = handle;

	return ctx->keep_radio_on_during_sleep;
}

static int ops_suspend(void *handle, bool keep_device_power)
{
	struct msm11ad_ctx *ctx = handle;

	/* PCI PM will enter D3hot after this callback, once DMA is idle. */
	if (keep_device_power) {
		if (!ctx->keep_radio_on_during_sleep)
			return -EOPNOTSUPP;
		pci_clear_master(ctx->pcidev);
	}
	return 0;
}

static int ops_resume(void *handle, bool device_powered_on)
{
	struct msm11ad_ctx *ctx = handle;

	if (device_powered_on)
		pci_set_master(ctx->pcidev);
	return 0;
}

static int ops_notify(void *handle, enum wil_platform_event evt)
{
	struct msm11ad_ctx *ctx = handle;

	/* The interrupt worker has already collected the firmware dump. */
	if (evt == WIL_PLATFORM_EVT_FW_CRASH)
		return ctx->rops.fw_recovery(ctx->wil_handle);

	/* ASPM is managed by PCI core. FW_RDY has no clock action on MSM. */
	return 0;
}

static void ops_uninit(void *handle)
{
	struct msm11ad_ctx *ctx = handle;

	if (ctx->restore_d3cold)
		pci_d3cold_enable(ctx->pcidev);
	if (!IS_ERR_OR_NULL(ctx->path))
		icc_put(ctx->path);
	if (ctx->pdev)
		put_device(&ctx->pdev->dev);
	kfree(ctx->vectors);
	kfree(ctx);
}

void *msm_11ad_dev_init(struct device *dev, struct wil_platform_ops *ops,
			const struct wil_platform_rops *rops, void *wil_handle)
{
	struct pci_dev *pcidev = to_pci_dev(dev);
	struct device_node *np = msm_11ad_match(pcidev);
	struct msm11ad_ctx *ctx;
	int ret;

	if (!np)
		return ops;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->pcidev = pcidev;
	ret = msm_11ad_init_bus(ctx, np);
	if (ret) {
		ops_uninit(ctx);
		return ERR_PTR(ret);
	}
	ctx->keep_radio_on_during_sleep = pcidev->pm_cap &&
		!(pcidev->dev_flags & PCI_DEV_FLAGS_NO_D3) &&
		of_property_read_bool(np, "qcom,keep-radio-on-during-sleep");
	if (ctx->keep_radio_on_during_sleep && !pcidev->no_d3cold) {
		pci_d3cold_disable(pcidev);
		ctx->restore_d3cold = true;
	}

	if (rops) {
		ctx->rops = *rops;
		ctx->wil_handle = wil_handle;
		if (rops->fw_recovery)
			ops->notify = ops_notify;
	}
	if (ctx->path)
		ops->bus_request = ops_bus_request;
	ops->suspend = ops_suspend;
	ops->resume = ops_resume;
	ops->uninit = ops_uninit;
	ops->keep_radio_on_during_sleep = ops_keep_radio_on_during_sleep;
	return ctx;
}
