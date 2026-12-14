// SPDX-License-Identifier: GPL-2.0-only
/*
 * TD4310 panel variants on the Smartisan osborn. Command data from the vendor
 * device tree, Copyright (c) 2013, The Linux Foundation.
 */

#include <linux/osborn_hwinfo.h>
#include <linux/backlight.h>
#include <linux/leds.h>
#include <linux/fb.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/workqueue.h>
#include <linux/kobject.h>
#include <linux/regulator/consumer.h>
#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/panel-osborn.h>

struct td4310_desc;

struct td4310 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset;
	struct regulator_bulk_data *supplies;
	const struct td4310_desc *desc;
	/* Serialize panel command sequences with the image controls. */
	struct mutex lock;
	struct delayed_work status_work;
	struct notifier_block fb_notifier;
	bool panel_dead;
	bool fb_blanked;
	bool initialized;
	unsigned int supplies_enabled;
	bool active;
	bool eye_care;
	bool unknown_id;
	unsigned int sre_mode;
	unsigned int pending_level;
	unsigned int glove_level;
	void *glove_data;
	int (*set_glove)(void *, int, bool);
	unsigned int panel_force_dead;
	int thermal_level;
};

static const struct regulator_bulk_data td4310_supplies[] = {
	{ .supply = "iovcc", .init_load_uA = 32000 },
	{ .supply = "vsp", .init_load_uA = 100000 },
	{ .supply = "vsn", .init_load_uA = 100000 },
};

struct td4310_cmd {
	u8 type;
	u8 delay_ms;
	u8 len;
	const u8 *data;
};

#define TD4310_CMD(_type, _delay, ...) { \
	.type = _type, .delay_ms = _delay, \
	.len = sizeof((const u8[]){ __VA_ARGS__ }), \
	.data = (const u8[]){ __VA_ARGS__ }, \
}

static const struct td4310_cmd boe_on[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 128, 0x11, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x51, 0xff),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x24),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x55, 0x82),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x04),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xd6, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb6, 0x33, 0x5f, 0x81, 0x82, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01, 0x00, 0x00, 0x3e),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xc1, 0x04, 0x40, 0x00, 0xff, 0x5f, 0x6b, 0x89, 0xb0, 0x6a, 0x85,
		   0x0f, 0xa3, 0xfc, 0xff, 0xff, 0xff, 0x65, 0x84, 0x1f, 0x2c, 0x65,
		   0xcb, 0xb0, 0xf6, 0xfe, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x40, 0x02, 0x22, 0x02, 0x06, 0x0a, 0x00, 0x00, 0x01,
		   0x00, 0x05, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xcb, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x11, 0xf0, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb8, 0x67, 0x4b, 0x08, 0x00, 0x04, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb9, 0x99, 0x4b, 0x09, 0x00, 0x07, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xba, 0xbb, 0x43, 0x19, 0x00, 0x09, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xce, 0x55, 0x40, 0x60, 0x78, 0x87, 0x94, 0x9e, 0xab, 0xb8, 0xc4,
		   0xcd, 0xd6, 0xde, 0xe5, 0xec, 0xf3, 0xff, 0x00, 0xe3, 0x04, 0x04,
		   0x42, 0x04, 0x69, 0x5a),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xca, 0x1d, 0xfc, 0xfc, 0xfc, 0x00, 0xf3, 0xfe, 0xe4, 0x00, 0xe4,
		   0xf4, 0xf4, 0x00, 0xe4, 0x00, 0x00, 0x00, 0xc5, 0xfb, 0x00, 0x00,
		   0xf7, 0x9f, 0x6b, 0x61, 0xa1, 0x69, 0x5b, 0x4d, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf9, 0x64),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 32, 0x29, 0x00),
};

static const struct td4310_cmd boe_off[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x28, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xc1, 0x04, 0x40, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xea, 0xff,
		   0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f, 0xf5,
		   0xff, 0xff, 0xff, 0xff, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x40, 0x02, 0x22, 0x02, 0x06, 0x0a, 0x00, 0x00, 0x01,
		   0x00, 0x01, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xcb, 0xff, 0xff, 0xff, 0xff, 0x0f, 0xfc, 0x76, 0xe0, 0xf6, 0x03,
		   0x11, 0xf0, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
};

static const struct drm_display_mode boe_mode = {
	.clock = 151292,
	.hdisplay = 1080,
	.hsync_start = 1140,
	.hsync_end = 1142,
	.htotal = 1162,
	.vdisplay = 2160,
	.vsync_start = 2164,
	.vsync_end = 2166,
	.vtotal = 2170,
	.width_mm = 68,
	.height_mm = 136,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct td4310_cmd tianma_on[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 128, 0x11, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x51, 0xff),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x24),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x55, 0x82),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x04),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xd6, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb6, 0x33, 0x5f, 0x81, 0x82, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01, 0x00, 0x00, 0x3e),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb8, 0x67, 0x4b, 0x06, 0x00, 0x04, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb9, 0x99, 0x4b, 0x07, 0x00, 0x07, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xba, 0xbb, 0x43, 0x17, 0x00, 0x09, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xce, 0x55, 0x40, 0x60, 0x78, 0x87, 0x94, 0x9e, 0xab, 0xb8, 0xc4,
		   0xcd, 0xd6, 0xde, 0xe5, 0xec, 0xf3, 0xff, 0x00, 0xe3, 0x04, 0x04,
		   0x42, 0x04, 0x69, 0x5a),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xca, 0x1d, 0xfc, 0xfc, 0xfc, 0x00, 0xf3, 0xfe, 0xe4, 0x00, 0xe4,
		   0xf4, 0xf4, 0x00, 0xe4, 0x00, 0x00, 0x00, 0xc5, 0xfb, 0x00, 0x00,
		   0xf7, 0x9f, 0x6b, 0x61, 0xa1, 0x6b, 0x59, 0x4d, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf9, 0x64),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 32, 0x29, 0x00),
};

static const struct td4310_cmd tianma_off[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x28, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
};

static const struct drm_display_mode tianma_mode = {
	.clock = 151214, /* 1144 x 2203 x 60 Hz, nearest kHz */
	.hdisplay = 1080,
	.hsync_start = 1124,
	.hsync_end = 1126,
	.htotal = 1144,
	.vdisplay = 2160,
	.vsync_start = 2168,
	.vsync_end = 2170,
	.vtotal = 2203,
	.width_mm = 68,
	.height_mm = 136,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct td4310_cmd txd_on[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 128, 0x11, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x51, 0xff),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x24),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x55, 0x82),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x04),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xd6, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb6, 0x33, 0x5f, 0x81, 0x82, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01, 0x00, 0x00, 0x3e),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb8, 0x67, 0x4b, 0x08, 0x00, 0x04, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb9, 0x99, 0x4b, 0x09, 0x00, 0x07, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xba, 0xbb, 0x43, 0x19, 0x00, 0x09, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xce, 0x55, 0x40, 0x60, 0x78, 0x87, 0x94, 0x9e, 0xab, 0xb8, 0xc4,
		   0xcd, 0xd6, 0xde, 0xe5, 0xec, 0xf3, 0xff, 0x00, 0xe3, 0x04, 0x04,
		   0x42, 0x04, 0x69, 0x5a),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xca, 0x1d, 0xfc, 0xfc, 0xfc, 0x00, 0xf3, 0xfa, 0xe4, 0x00, 0xe4,
		   0xf4, 0xf4, 0x00, 0xe4, 0x00, 0x00, 0x00, 0xc5, 0xfb, 0x00, 0x00,
		   0xf7, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf9, 0x64),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 32, 0x29, 0x00),
};

static const struct td4310_cmd txd_off[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x28, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
};

static const struct drm_display_mode txd_mode = {
	.clock = 151292,
	.hdisplay = 1080,
	.hsync_start = 1140,
	.hsync_end = 1142,
	.htotal = 1162,
	.vdisplay = 2160,
	.vsync_start = 2164,
	.vsync_end = 2166,
	.vtotal = 2170,
	.width_mm = 68,
	.height_mm = 136,
	.type = DRM_MODE_TYPE_DRIVER,
};

struct td4310_sequence {
	const struct td4310_cmd *cmds;
	size_t count;
};

struct td4310_ie {
	struct td4310_sequence eye, eye_restore, sre, sre_exit;
};

#include "panel-boe-td4310-osborn-ie.h"

struct td4310_desc {
	const struct td4310_ie *ie;
	const struct td4310_cmd *on;
	size_t num_on;
	const struct td4310_cmd *off;
	size_t num_off;
	const struct drm_display_mode *mode;
};

static const struct td4310_desc boe_desc = {
	.on = boe_on,
	.num_on = ARRAY_SIZE(boe_on),
	.off = boe_off,
	.num_off = ARRAY_SIZE(boe_off),
	.mode = &boe_mode,
	.ie = &boe_ie,
};

static const struct td4310_desc tianma_desc = {
	.on = tianma_on,
	.num_on = ARRAY_SIZE(tianma_on),
	.off = tianma_off,
	.num_off = ARRAY_SIZE(tianma_off),
	.mode = &tianma_mode,
	.ie = &tianma_ie,
};

static const struct td4310_desc txd_desc = {
	.on = txd_on,
	.num_on = ARRAY_SIZE(txd_on),
	.off = txd_off,
	.num_off = ARRAY_SIZE(txd_off),
	.mode = &txd_mode,
	.ie = &txd_ie,
};

static int td4310_send(struct td4310 *ctx, const struct td4310_cmd *cmds,
		       size_t count, u16 flags)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	size_t i;

	for (i = 0; i < count; i++) {
		/* The panel uses generic long packets even for two-byte writes. */
		const struct mipi_dsi_msg msg = {
			.channel = dsi->channel,
			.type = cmds[i].type,
			.flags = flags,
			.tx_buf = cmds[i].data,
			.tx_len = cmds[i].len,
		};
		ssize_t ret;

		ret = dsi->host->ops->transfer(dsi->host, &msg);
		/* MSM returns a positive DMA packet size for a sent command. */
		if (!ret)
			ret = -EIO;
		if (ret < 0) {
			dev_err(&dsi->dev, "DSI command %zu (0x%02x) failed: %zd\n",
				i, cmds[i].data[0], ret);
			return ret;
		}

		if (cmds[i].delay_ms)
			msleep(cmds[i].delay_ms);
	}
	return 0;
}

/* Factory msm_fb_ie_level display commands. Glove mode is a touch control. */
enum td4310_level {
	TD4310_EYE = 10,
	TD4310_EYE_RESTORE = 18,
	TD4310_SRE = 96,
	TD4310_SRE_EXIT = 178,
};

static const struct td4310_sequence *td4310_sequence_for(struct td4310 *ctx,
							unsigned int level)
{
	const struct td4310_ie *ie = ctx->desc->ie;

	switch (level) {
	case TD4310_EYE:
		return &ie->eye;
	case TD4310_EYE_RESTORE:
		return &ie->eye_restore;
	case TD4310_SRE:
		return &ie->sre;
	case TD4310_SRE_EXIT:
		return &ie->sre_exit;
	default:
		return NULL;
	}
}

static int td4310_apply_level(struct td4310 *ctx, unsigned int level)
{
	const struct td4310_sequence *seq = td4310_sequence_for(ctx, level);
	int ret;

	if (!seq)
		return -EINVAL;

	ret = td4310_send(ctx, seq->cmds, seq->count, MIPI_DSI_MSG_USE_LPM);
	if (ret)
		return ret;

	if (level == TD4310_EYE || level == TD4310_EYE_RESTORE)
		ctx->eye_care = level == TD4310_EYE;
	else
		ctx->sre_mode = level;

	return 0;
}

static ssize_t msm_fb_ie_level_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);

	/* The stock readback reports the last SRE selection only. */
	guard(mutex)(&ctx->lock);
	return sysfs_emit(buf, "%u\n", ctx->sre_mode);
}

static int td4310_panel_id(const struct td4310 *ctx)
{
	if (ctx->unknown_id)
		return -1;
	return ctx->desc == &boe_desc ? 13 : ctx->desc == &txd_desc ? 12 : 11;
}

static int td4310_set_level(struct td4310 *ctx, unsigned int level)
{
	/* The touch command survives panel resets independently of SRE. */
	if (level == 260 || level == 261) {
		int id = td4310_panel_id(ctx);

		if (id < 0)
			return -ENODEV;
		guard(mutex)(&ctx->lock);
		ctx->glove_level = level;
		if (!ctx->set_glove)
			return 0;
		return ctx->set_glove(ctx->glove_data, id, level == 261);
	}

	if (!td4310_sequence_for(ctx, level))
		return -EINVAL;

	guard(mutex)(&ctx->lock);
	if (!ctx->active) {
		/* Defer the last request until the next panel enable. */
		ctx->pending_level = level;
		return 0;
	}

	return td4310_apply_level(ctx, level);
}

static ssize_t msm_fb_ie_level_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	unsigned int level;
	int ret;

	ret = kstrtouint(buf, 10, &level);
	if (ret)
		return ret;
	ret = td4310_set_level(dev_get_drvdata(dev), level);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(msm_fb_ie_level);

/*
 * The factory fbdev command addresses the one built-in panel. Serialize
 * its users with unbind so an ioctl cannot retain a detached DSI device.
 */
static DEFINE_MUTEX(td4310_primary_lock);
static struct td4310 *td4310_primary;

int osborn_td4310_set_level(unsigned int level)
{
	guard(mutex)(&td4310_primary_lock);
	if (!td4310_primary)
		return -ENODEV;
	return td4310_set_level(td4310_primary, level);
}
EXPORT_SYMBOL_GPL(osborn_td4310_set_level);

static ssize_t show_panel_id_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d", td4310_panel_id(ctx));
}
static DEVICE_ATTR_RO(show_panel_id);

static ssize_t show_panel_regid_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);
	ssize_t ret;
	u8 id;

	guard(mutex)(&ctx->lock);
	if (!ctx->active || !ctx->initialized)
		return -EHOSTDOWN;

	ret = mipi_dsi_dcs_read(ctx->dsi, 0xda, &id, sizeof(id));
	if (ret != sizeof(id))
		return ret < 0 ? ret : -EIO;
	if (id >= 0x80 && id <= 0x82)
		id = 11 + id - 0x80;

	return sysfs_emit(buf, "%u\n", id);
}
static DEVICE_ATTR_RO(show_panel_regid);

static ssize_t msm_fb_panel_status_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);
	const char *status = "suspend";
	u8 mode = 0;

	guard(mutex)(&ctx->lock);
	if (ctx->active && ctx->initialized) {
		int ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);

		status = !ret && mode == 0x1c ? "alive" : "dead";
	}
	return sysfs_emit(buf, "panel_status=%s\n", status);
}

/* The factory test counts successful background checks, not sysfs reads. */
static ssize_t msm_fb_panel_status_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct td4310 *ctx = dev_get_drvdata(dev);
	unsigned int checks;
	int ret;

	ret = kstrtouint(buf, 0, &checks);
	if (ret)
		return ret;

	guard(mutex)(&ctx->lock);
	ctx->panel_force_dead = checks;
	return count;
}
static DEVICE_ATTR_RW(msm_fb_panel_status);

static const char *td4310_panel_name(const struct td4310 *ctx)
{
	if (ctx->desc == &boe_desc)
		return "boe td4310 1080p video mode fhd dsi panel";
	if (ctx->desc == &txd_desc)
		return "txd td4310 1080p video mode fhd dsi panel";
	return "tianma td4310 1080p video mode fhd dsi panel";
}

static ssize_t msm_fb_type_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	return sysfs_emit(buf, "mipi dsi video panel\n");
}
static DEVICE_ATTR_RO(msm_fb_type);

static ssize_t msm_fb_panel_info_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);
	int fps = drm_mode_vrefresh(ctx->desc->mode);

	/* All three TD4310 variants use one fixed-rate, full-frame DSI link. */
	return sysfs_emit(buf,
		"pu_en=0\nxstart=0\nwalign=0\nystart=0\nhalign=0\n"
		"min_w=0\nmin_h=0\nroi_merge=0\ndyn_fps_en=0\n"
		"min_fps=%d\nmax_fps=%d\npanel_name=%s\n"
		"primary_panel=1\nis_pluggable=0\ndisplay_id=\n"
		"is_cec_supported=0\nis_pingpong_split=0\n"
		"dfps_porch_mode=0\npu_roi_cnt=0\ndual_dsi=0\n"
		"is_hdr_enabled=0\npeak_brightness=0\n"
		"blackness_level=0\naverage_brightness=0\n"
		"white_chromaticity_x=0\nwhite_chromaticity_y=0\n"
		"red_chromaticity_x=0\nred_chromaticity_y=0\n"
		"green_chromaticity_x=0\ngreen_chromaticity_y=0\n"
		"blue_chromaticity_x=0\nblue_chromaticity_y=0\n"
		"panel_orientation=0\n", fps, fps, td4310_panel_name(ctx));
}
static DEVICE_ATTR_RO(msm_fb_panel_info);

static ssize_t show_blank_event_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);

	guard(mutex)(&ctx->lock);
	return sysfs_emit(buf, "panel_power_on = %d\n", ctx->active);
}
static DEVICE_ATTR_RO(show_blank_event);

/* MDSS relays thermal hints to polling clients without changing the WLED. */
static ssize_t msm_fb_thermal_level_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct td4310 *ctx = dev_get_drvdata(dev);

	return sysfs_emit(buf, "thermal_level=%d\n", READ_ONCE(ctx->thermal_level));
}

static ssize_t msm_fb_thermal_level_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct td4310 *ctx = dev_get_drvdata(dev);
	int ret, level;

	ret = kstrtoint(buf, 10, &level);
	if (ret)
		return ret;

	WRITE_ONCE(ctx->thermal_level, level);
	sysfs_notify(&dev->kobj, NULL, "msm_fb_thermal_level");
	return count;
}
static DEVICE_ATTR_RW(msm_fb_thermal_level);

static struct attribute *td4310_attrs[] = {
	&dev_attr_msm_fb_type.attr,
	&dev_attr_msm_fb_panel_info.attr,
	&dev_attr_show_blank_event.attr,
	&dev_attr_msm_fb_thermal_level.attr,
	&dev_attr_msm_fb_ie_level.attr,
	&dev_attr_show_panel_id.attr,
	&dev_attr_show_panel_regid.attr,
	&dev_attr_msm_fb_panel_status.attr,
	NULL,
};
static const struct attribute_group td4310_group = {
	.attrs = td4310_attrs,
};

#if IS_REACHABLE(CONFIG_LEDS_CLASS)
/* Factory 8-bit LED ABI alongside the native 12-bit WLED backlight. */
struct td4310_lcd_led {
	struct led_classdev cdev;
	struct backlight_device *backlight;
	const u16 *curve;
};

static const u16 td4310_gamma_tm[] = {
	0, 10, 21, 38, 138, 168, 190, 270,
	340, 410, 490, 550, 600, 680, 810, 900,
	1005, 1135, 1245, 1385, 1529, 1672, 1845, 2030,
	2230, 2425, 2633, 2799, 3123, 3304, 3534, 3786,
	4095,
};

static const u16 td4310_gamma_txd[] = {
	0, 12, 24, 43, 146, 168, 190, 275,
	354, 425, 515, 568, 620, 712, 845, 945,
	1055, 1195, 1315, 1442, 1599, 1762, 1948, 2125,
	2265, 2475, 2673, 2820, 3120, 3300, 3530, 3780,
	4095,
};

static const u16 td4310_gamma_boe[] = {
	0, 12, 24, 43, 148, 170, 193, 278,
	358, 430, 518, 573, 626, 719, 855, 958,
	1060, 1200, 1330, 1465, 1640, 1778, 1988, 2160,
	2315, 2518, 2730, 2865, 3165, 3360, 3590, 3845,
	4095,
};

static u16 td4310_luminance(const u16 *curve, unsigned int value)
{
	unsigned int i;

	if (!value)
		return 0;
	if (value >= LED_FULL)
		return 4095;
	value = max(value, 10U);
	if (!curve)
		return DIV_ROUND_CLOSEST(value * 4095U, LED_FULL);
	i = value / 8;
	return curve[i] + (curve[i + 1] - curve[i]) * (value % 8) / 8;
}

static int td4310_lcd_set(struct led_classdev *cdev, enum led_brightness value)
{
	struct td4310_lcd_led *led = container_of(cdev, struct td4310_lcd_led, cdev);

	return backlight_device_set_brightness(led->backlight,
					       td4310_luminance(led->curve, value));
}

/* Reflect writes through the native backlight interface as well. */
static enum led_brightness td4310_lcd_get(struct led_classdev *cdev)
{
	struct td4310_lcd_led *led = container_of(cdev, struct td4310_lcd_led, cdev);
	unsigned int level = READ_ONCE(led->backlight->props.brightness);
	unsigned int lo = 10, hi = LED_FULL;

	if (!level)
		return LED_OFF;
	while (lo < hi) {
		unsigned int mid = (lo + hi) / 2;

		if (td4310_luminance(led->curve, mid) < level)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static int td4310_register_lcd_led(struct td4310 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	struct td4310_lcd_led *led;

	if (!ctx->panel.backlight || ctx->panel.backlight->props.max_brightness != 4095)
		return 0;
	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;
	led->backlight = ctx->panel.backlight;
	led->curve = ctx->unknown_id ? NULL :
		     ctx->desc == &boe_desc ? td4310_gamma_boe :
		     ctx->desc == &txd_desc ? td4310_gamma_txd : td4310_gamma_tm;
	led->cdev.name = "lcd-backlight";
	led->cdev.flags = LED_RETAIN_AT_SHUTDOWN | LED_REJECT_NAME_CONFLICT;
	led->cdev.max_brightness = LED_FULL;
	led->cdev.brightness_set_blocking = td4310_lcd_set;
	led->cdev.brightness_get = td4310_lcd_get;
	return devm_led_classdev_register(dev, &led->cdev);
}
#else
static int td4310_register_lcd_led(struct td4310 *ctx)
{
	return 0;
}
#endif

static int td4310_power_off(struct td4310 *ctx)
{
	while (ctx->supplies_enabled) {
		struct regulator_bulk_data *rail = &ctx->supplies[ctx->supplies_enabled - 1];
		int ret = regulator_disable(rail->consumer);

		if (ret) {
			dev_err(&ctx->dsi->dev, "Failed to disable %s: %d\n",
				rail->supply, ret);
			/* Keep this reference and its lower-order dependencies. */
			return ret;
		}
		ctx->supplies_enabled--;
	}
	return 0;
}

static int td4310_prepare(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);
	int i, ret;

	guard(mutex)(&ctx->lock);
	/* The panel requires I/O, positive bias, then negative bias. */
	for (i = ctx->supplies_enabled; i < ARRAY_SIZE(td4310_supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			dev_err(panel->dev, "Failed to enable %s: %d\n",
				ctx->supplies[i].supply, ret);
			goto power_off;
		}
		ctx->supplies_enabled++;
	}
	usleep_range(10000, 11000);

	/* RESET_N physical levels are high for 2 ms, low for 2 ms, then high. */
	ret = gpiod_direction_output(ctx->reset, 0);
	if (ret)
		goto power_off;
	usleep_range(2000, 2500);
	gpiod_set_value_cansleep(ctx->reset, 1);
	usleep_range(2000, 2500);
	gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(3000, 3500);

	ret = td4310_send(ctx, ctx->desc->on, ctx->desc->num_on, MIPI_DSI_MSG_USE_LPM);
	if (ret) {
		gpiod_set_value_cansleep(ctx->reset, 1);
		goto power_off;
	}
	ctx->initialized = true;
	dev_info(panel->dev, "Panel initialization completed (%zu DSI commands)\n",
		 ctx->desc->num_on);
	return 0;

power_off:
	td4310_power_off(ctx);
	return ret;
}

#define TD4310_STATUS_MS 3000
#define TD4310_STATUS_MIN_MS 50

static int td4310_interval = TD4310_STATUS_MS;
static int td4310_status_disable = -1;

static int td4310_set_interval(const char *val, const struct kernel_param *kp)
{
	int interval, ret;

	ret = kstrtoint(val, 0, &interval);
	if (ret)
		return ret;
	if (interval < TD4310_STATUS_MIN_MS)
		return -EINVAL;

	WRITE_ONCE(*(int *)kp->arg, interval);
	return 0;
}

static const struct kernel_param_ops td4310_interval_ops = {
	.set = td4310_set_interval,
	.get = param_get_int,
};
module_param_cb(interval, &td4310_interval_ops, &td4310_interval, 0644);
MODULE_PARM_DESC(interval, "Panel status polling interval in ms (minimum 50)");
module_param_named(dsi_status_disable, td4310_status_disable, int, 0644);
MODULE_PARM_DESC(dsi_status_disable, "Disable periodic panel status checks when set to 1");

static void td4310_arm_status(struct td4310 *ctx)
{
	if (READ_ONCE(td4310_status_disable) != 1)
		schedule_delayed_work(&ctx->status_work,
				      msecs_to_jiffies(READ_ONCE(td4310_interval)));
}

/* Handle successful fbdev DPMS changes as well as native DRM power cycles. */
static int td4310_fb_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct td4310 *ctx = container_of(nb, struct td4310, fb_notifier);
	struct fb_event *ev = data;
	int blank;

	if (event != OSBORN_FB_EVENT_BLANK || !ev || !ev->info || !ev->data ||
	    ev->info->node || !(ev->info->flags & FBINFO_OSBORN_LCD))
		return NOTIFY_DONE;

	blank = *(int *)ev->data;
	guard(mutex)(&ctx->lock);
	ctx->fb_blanked = blank != FB_BLANK_UNBLANK;
	if (ctx->fb_blanked || READ_ONCE(td4310_status_disable) == 1) {
		cancel_delayed_work(&ctx->status_work);
	} else if (ctx->active && ctx->initialized) {
		ctx->panel_dead = false;
		td4310_arm_status(ctx);
	}
	return NOTIFY_OK;
}

static void td4310_unregister_fb(void *data)
{
	fb_unregister_client(data);
}

/* U3ProKernel checks DCS power mode in HS video mode on all three panels. */

static void td4310_check_status(struct work_struct *work)
{
	struct td4310 *ctx = container_of(to_delayed_work(work),
					  struct td4310, status_work);
	char *envp[] = { "PANEL_ALIVE=0", NULL };
	u8 mode = 0;
	int ret;

	guard(mutex)(&ctx->lock);
	if (!ctx->active || !ctx->initialized || ctx->fb_blanked ||
	    READ_ONCE(td4310_status_disable) == 1)
		return;

	ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);
	if (!ret && mode == 0x1c) {
		td4310_arm_status(ctx);
		/* A simulated failure leaves the next check armed, as on MDSS. */
		if (!ctx->panel_force_dead || --ctx->panel_force_dead)
			return;
	} else {
		/* Only a new unblank restarts polling after a failed read. */
		dev_err(&ctx->dsi->dev, "DSI status read failed: %d, mode %#02x\n",
			ret, mode);
	}

	ctx->panel_dead = true;
	if (!osborn_fb_report_panel_dead())
		kobject_uevent_env(&ctx->dsi->dev.kobj, KOBJ_CHANGE, envp);
}

static int td4310_enable(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);
	int ret;

	guard(mutex)(&ctx->lock);
	if (!panel->prepared || ctx->supplies_enabled != ARRAY_SIZE(td4310_supplies))
		return -EIO;

	/* A disable may have sent sleep-in without cutting the supplies. */
	if (!ctx->initialized) {
		ret = td4310_send(ctx, ctx->desc->on, ctx->desc->num_on,
				  MIPI_DSI_MSG_USE_LPM);
		if (ret)
			return ret;
		ctx->initialized = true;
	}

	/* MDSS restores eye care on wake before any deferred SRE command. */
	if (ctx->eye_care && ctx->pending_level != TD4310_EYE &&
	    ctx->pending_level != TD4310_EYE_RESTORE) {
		ret = td4310_apply_level(ctx, TD4310_EYE);
		if (ret)
			return ret;
	}
	if (ctx->pending_level) {
		ret = td4310_apply_level(ctx, ctx->pending_level);
		if (ret)
			return ret;
		ctx->pending_level = 0;
	}

	ctx->panel_dead = false;
	ctx->fb_blanked = false;
	ctx->active = true;
	sysfs_notify(&ctx->dsi->dev.kobj, NULL, "show_blank_event");
	td4310_arm_status(ctx);
	return 0;
}

static int td4310_disable(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);

	/* Close the fb notifier and worker rearm path before draining. */
	scoped_guard(mutex, &ctx->lock)
		ctx->active = false;
	cancel_delayed_work_sync(&ctx->status_work);
	guard(mutex)(&ctx->lock);
	sysfs_notify(&ctx->dsi->dev.kobj, NULL, "show_blank_event");
	ctx->initialized = false;
	/* The host schedules HS commands during a running video frame. */
	if (panel->prepared &&
	    !td4310_send(ctx, ctx->desc->off, ctx->desc->num_off, 0))
		dev_info(panel->dev, "Panel shutdown completed (%zu DSI commands)\n",
			 ctx->desc->num_off);

	/* Unprepare will reset the panel even if the link failed. */
	return 0;
}

static int td4310_unprepare(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);

	/* Close the fb notifier and worker rearm path before draining. */
	scoped_guard(mutex, &ctx->lock)
		ctx->active = false;
	cancel_delayed_work_sync(&ctx->status_work);
	guard(mutex)(&ctx->lock);
	ctx->initialized = false;
	gpiod_set_value_cansleep(ctx->reset, 1);
	return td4310_power_off(ctx);
}

static int td4310_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);

	return drm_connector_helper_get_modes_fixed(connector, ctx->desc->mode);
}

static const struct drm_panel_funcs td4310_funcs = {
	.prepare = td4310_prepare,
	.enable = td4310_enable,
	.disable = td4310_disable,
	.unprepare = td4310_unprepare,
	.get_modes = td4310_get_modes,
};

/*
 * The RMI follower installs its handler only after reset and removes it
 * before suspend. Drain writes under the same lock on follower removal.
 */
int osborn_td4310_glove_handler(struct drm_panel *panel, void *data,
				int (*set)(void *, int, bool))
{
	struct td4310 *ctx;

	if (panel->funcs != &td4310_funcs)
		return -ENODEV;
	ctx = container_of(panel, struct td4310, panel);
	guard(mutex)(&ctx->lock);
	if (ctx->glove_data && ctx->glove_data != data)
		return -EBUSY;
	ctx->glove_data = set ? data : NULL;
	ctx->set_glove = set;
	if (!set || !ctx->glove_level)
		return 0;
	return set(data, td4310_panel_id(ctx), ctx->glove_level == 261);
}
EXPORT_SYMBOL_GPL(osborn_td4310_glove_handler);

/* Only the TXD assembly (factory lcd_id 12) uses inverted touch axes. */
bool osborn_panel_native_touch_axes(const struct drm_panel *panel)
{
	if (panel->funcs != &td4310_funcs)
		return false;

	return container_of_const(panel, struct td4310, panel)->desc != &txd_desc;
}
EXPORT_SYMBOL_GPL(osborn_panel_native_touch_axes);

static int td4310_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct td4310 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct td4310, panel, &td4310_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->status_work, td4310_check_status);
	ctx->dsi = dsi;
	ctx->desc = device_get_match_data(dev);
	if (!ctx->desc) {
		struct gpio_desc *id0, *id1;
		int a, b;

		id0 = devm_gpiod_get_index(dev, "panel-id", 0, GPIOD_IN);
		if (IS_ERR(id0))
			return dev_err_probe(dev, PTR_ERR(id0), "Panel ID 0\n");
		id1 = devm_gpiod_get_index(dev, "panel-id", 1, GPIOD_IN);
		if (IS_ERR(id1))
			return dev_err_probe(dev, PTR_ERR(id1), "Panel ID 1\n");
		a = gpiod_get_value_cansleep(id0);
		b = gpiod_get_value_cansleep(id1);
		if (a < 0 || b < 0)
			return a < 0 ? a : b;
		/* Original mdss_dsi_pref_prim_panel() maps 01/10/00 to A/B/C. */
		/* Unknown straps use Tianma timing but retain the linear curve. */
		ctx->unknown_id = a && b;
		if (!a && !b)
			ctx->desc = &boe_desc;
		else if (a && !b)
			ctx->desc = &txd_desc;
		else
			ctx->desc = &tianma_desc;
	}
	ctx->panel.prepare_prev_first = true;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(td4310_supplies),
					    td4310_supplies, &ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get panel supplies\n");
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "Failed to get reset GPIO\n");
	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;
	mipi_dsi_set_drvdata(dsi, ctx);
	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret) {
		disable_delayed_work_sync(&ctx->status_work);
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach DSI\n");
	}
	ret = sysfs_create_group(&dev->kobj, &td4310_group);
	if (ret) {
		disable_delayed_work_sync(&ctx->status_work);
		mipi_dsi_detach(dsi);
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to register image controls\n");
	}
	ret = td4310_register_lcd_led(ctx);
	if (ret)
		dev_warn(dev, "Failed to register lcd-backlight alias: %d\n", ret);

	ctx->fb_notifier.notifier_call = td4310_fb_event;
	ret = fb_register_client(&ctx->fb_notifier);
	if (!ret)
		ret = devm_add_action_or_reset(dev, td4310_unregister_fb, &ctx->fb_notifier);
	if (ret)
		dev_warn(dev, "Failed to register fbdev ESD notifier: %d\n", ret);

	osborn_hwinfo_set_panel(td4310_panel_name(ctx));
	scoped_guard(mutex, &td4310_primary_lock) {
		if (!td4310_primary)
			td4310_primary = ctx;
	}
	return 0;
}

static void td4310_shutdown(struct mipi_dsi_device *dsi)
{
	struct td4310 *ctx = mipi_dsi_get_drvdata(dsi);

	scoped_guard(mutex, &td4310_primary_lock) {
		if (td4310_primary == ctx)
			td4310_primary = NULL;
	}
	disable_delayed_work_sync(&ctx->status_work);
}

static void td4310_remove(struct mipi_dsi_device *dsi)
{
	struct td4310 *ctx = mipi_dsi_get_drvdata(dsi);

	td4310_shutdown(dsi);
	sysfs_remove_group(&dsi->dev.kobj, &td4310_group);
	/* A failed prepare is not paired with DRM unprepare. */
	scoped_guard(mutex, &ctx->panel.follower_lock) {
		guard(mutex)(&ctx->lock);
		if (!ctx->panel.prepared && ctx->supplies_enabled) {
			gpiod_set_value_cansleep(ctx->reset, 1);
			td4310_power_off(ctx);
		}
	}
	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id td4310_of_match[] = {
	{ .compatible = "smartisan,osborn-td4310" },
	{ .compatible = "boe,td4310-osborn", .data = &boe_desc },
	{ .compatible = "tianma,td4310-osborn", .data = &tianma_desc },
	{ .compatible = "txd,td4310-osborn", .data = &txd_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, td4310_of_match);

static struct mipi_dsi_driver td4310_driver = {
	.probe = td4310_probe,
	.remove = td4310_remove,
	.shutdown = td4310_shutdown,
	.driver = {
		.name = "panel-boe-td4310-osborn",
		.of_match_table = td4310_of_match,
	},
};
module_mipi_dsi_driver(td4310_driver);

MODULE_DESCRIPTION("TD4310 DSI panels for Smartisan osborn");
MODULE_LICENSE("GPL");
