// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE TD4310 panel on the Smartisan OS105. Command data from the vendor
 * device tree, Copyright (c) 2013, The Linux Foundation.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct td4310 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset;
	struct regulator_bulk_data *supplies;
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

static const struct td4310_cmd td4310_on[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 128, 0x11, 0x00),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x51, 0xff),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x24),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x55, 0x82),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x04),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xd6, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xb6, 0x33, 0x5f, 0x81, 0x82, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe4, 0x01),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xe4, 0x01, 0x00, 0x00, 0x3e),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xc1, 0x04, 0x40, 0x00, 0xff, 0x5f, 0x6b, 0x89,
		   0xb0, 0x6a, 0x85, 0x0f, 0xa3, 0xfc, 0xff, 0xff,
		   0xff, 0x65, 0x84, 0x1f, 0x2c, 0x65, 0xcb, 0xb0,
		   0xf6, 0xfe, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x40, 0x02, 0x22, 0x02, 0x06,
		   0x0a, 0x00, 0x00, 0x01, 0x00, 0x05, 0x00, 0x00,
		   0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xcb, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x11, 0xf0, 0x00, 0x0d, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xb8, 0x67, 0x4b, 0x08, 0x00, 0x04, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xb9, 0x99, 0x4b, 0x09, 0x00, 0x07, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xba, 0xbb, 0x43, 0x19, 0x00, 0x09, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xce, 0x55, 0x40, 0x60, 0x78, 0x87, 0x94, 0x9e,
		   0xab, 0xb8, 0xc4, 0xcd, 0xd6, 0xde, 0xe5, 0xec,
		   0xf3, 0xff, 0x00, 0xe3, 0x04, 0x04, 0x42, 0x04,
		   0x69, 0x5a),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xca, 0x1d, 0xfc, 0xfc, 0xfc, 0x00, 0xf3, 0xfe,
		   0xe4, 0x00, 0xe4, 0xf4, 0xf4, 0x00, 0xe4, 0x00,
		   0x00, 0x00, 0xc5, 0xfb, 0x00, 0x00, 0xf7, 0x9f,
		   0x6b, 0x61, 0xa1, 0x69, 0x5b, 0x4d, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf9, 0x64),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 32, 0x29, 0x00),
};

static const struct td4310_cmd td4310_off[] = {
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x28, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xc1, 0x04, 0x40, 0x00, 0xff, 0xff, 0xff, 0xff,
		   0xff, 0xea, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		   0xff, 0xff, 0xff, 0xff, 0x7f, 0xf5, 0xff, 0xff,
		   0xff, 0xff, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x40, 0x02, 0x22, 0x02, 0x06,
		   0x0a, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
		   0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
		   0xcb, 0xff, 0xff, 0xff, 0xff, 0x0f, 0xfc, 0x76,
		   0xe0, 0xf6, 0x03, 0x11, 0xf0, 0x00, 0x0d, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00),
	TD4310_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03),
	TD4310_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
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

static void td4310_power_off(struct td4310 *ctx, int num_enabled)
{
	while (num_enabled > 0) {
		struct regulator_bulk_data *rail = &ctx->supplies[--num_enabled];
		int ret = regulator_disable(rail->consumer);

		if (ret)
			dev_err(&ctx->dsi->dev, "Failed to disable %s: %d\n",
				rail->supply, ret);
	}
}

static int td4310_prepare(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);
	int i, ret;

	/* The panel requires I/O, positive bias, then negative bias. */
	for (i = 0; i < ARRAY_SIZE(td4310_supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			dev_err(panel->dev, "Failed to enable %s: %d\n",
				ctx->supplies[i].supply, ret);
			goto power_off;
		}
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

	ret = td4310_send(ctx, td4310_on, ARRAY_SIZE(td4310_on), MIPI_DSI_MSG_USE_LPM);
	if (ret) {
		gpiod_set_value_cansleep(ctx->reset, 1);
		goto power_off;
	}
	dev_info(panel->dev, "Panel initialization completed (%zu DSI commands)\n",
		 ARRAY_SIZE(td4310_on));
	return 0;

power_off:
	td4310_power_off(ctx, i);
	return ret;
}

static int td4310_disable(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);

	/* The host schedules HS commands during a running video frame. */
	if (panel->prepared &&
	    !td4310_send(ctx, td4310_off, ARRAY_SIZE(td4310_off), 0))
		dev_info(panel->dev, "Panel shutdown completed (%zu DSI commands)\n",
			 ARRAY_SIZE(td4310_off));

	/* Unprepare will reset the panel even if the link failed. */
	return 0;
}

static int td4310_unprepare(struct drm_panel *panel)
{
	struct td4310 *ctx = container_of(panel, struct td4310, panel);

	gpiod_set_value_cansleep(ctx->reset, 1);
	td4310_power_off(ctx, ARRAY_SIZE(td4310_supplies));
	return 0;
}

static const struct drm_display_mode td4310_mode = {
	.clock = (1080 + 60 + 2 + 20) * (2160 + 4 + 2 + 4) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 60,
	.hsync_end = 1080 + 60 + 2,
	.htotal = 1080 + 60 + 2 + 20,
	.vdisplay = 2160,
	.vsync_start = 2160 + 4,
	.vsync_end = 2160 + 4 + 2,
	.vtotal = 2160 + 4 + 2 + 4,
	.width_mm = 68,
	.height_mm = 136,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int td4310_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &td4310_mode);
}

static const struct drm_panel_funcs td4310_funcs = {
	.prepare = td4310_prepare,
	.disable = td4310_disable,
	.unprepare = td4310_unprepare,
	.get_modes = td4310_get_modes,
};

static int td4310_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct td4310 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct td4310, panel, &td4310_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	ctx->dsi = dsi;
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
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach DSI\n");
	}
	return 0;
}

static void td4310_remove(struct mipi_dsi_device *dsi)
{
	struct td4310 *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id td4310_of_match[] = {
	{ .compatible = "boe,td4310-osborn" },
	{ }
};
MODULE_DEVICE_TABLE(of, td4310_of_match);

static struct mipi_dsi_driver td4310_driver = {
	.probe = td4310_probe,
	.remove = td4310_remove,
	.driver = {
		.name = "panel-boe-td4310-osborn",
		.of_match_table = td4310_of_match,
	},
};
module_mipi_dsi_driver(td4310_driver);

MODULE_DESCRIPTION("BOE TD4310 DSI panel for Smartisan OS105");
MODULE_LICENSE("GPL");
