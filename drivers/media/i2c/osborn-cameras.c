// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 camera modules, full-resolution factory CSI-2 mode. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

struct osborn_reg {
	u16 address, value;
};

struct osborn_reg_list {
	const struct osborn_reg *regs;
	size_t count;
};

enum osborn_supply {
	RESET, ANALOG_GPIO, DIGITAL_GPIO, IO_RAIL, ANALOG_RAIL, CLOCK
};

struct osborn_power_step {
	enum osborn_supply supply;
	bool enabled;
	u8 delay_ms;
};

struct osborn_power_list {
	const struct osborn_power_step *steps;
	size_t count;
};

struct osborn_module {
	const char *name;
	u16 id_reg, id, width, height;
	u16 line_length, frame_length, exposure_default;
	u8 lanes, exposure_margin;
	u32 format, pixel_rate;
	s64 link_freq;
	bool word_data;
	struct osborn_reg_list init, mode, start, stop;
	struct osborn_power_list power_on, power_off, eeprom_on, eeprom_off;
};

#include "osborn-camera-modes.h"

struct osborn_camera {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler controls;
	/* Keep the grouped shutter and analogue gain controls together. */
	union {
		struct {
			struct v4l2_ctrl *exposure, *gain;
		};
		struct v4l2_ctrl *exposure_cluster[2];
	};
	const struct osborn_module *module;
	struct i2c_client *eeprom;
	u32 eeprom_size;
	struct nvmem_device *nvmem;
	struct regmap *map;
	struct gpio_desc *reset, *digital, *analog_gpio;
	struct regulator *io, *analog;
	struct clk *clock;
	bool io_on, analog_on, clock_on;
	bool eeprom_requested, eeprom_powered;
};

static struct osborn_camera *to_camera(struct v4l2_subdev *sd)
{
	return container_of(sd, struct osborn_camera, sd);
}

static int osborn_set_rail(struct regulator *reg, bool *active, bool enable, int uv)
{
	int ret;

	if (*active == enable)
		return 0;
	if (enable && uv) {
		ret = regulator_set_voltage(reg, uv, uv);
		if (ret)
			return ret;
	}
	ret = enable ? regulator_enable(reg) : regulator_disable(reg);
	if (!ret)
		*active = enable;
	if (!*active && uv) {
		int err = regulator_set_voltage(reg, 0, INT_MAX);

		if (!ret)
			ret = err;
	}
	return ret;
}

static int osborn_power_step(struct osborn_camera *cam,
			     const struct osborn_power_step *step)
{
	bool on = step->enabled;
	int ret = 0;

	switch (step->supply) {
	case RESET:
		ret = gpiod_set_value_cansleep(cam->reset, on);
		break;
	case ANALOG_GPIO:
		ret = gpiod_set_value_cansleep(cam->analog_gpio, on);
		break;
	case DIGITAL_GPIO:
		ret = gpiod_set_value_cansleep(cam->digital, on);
		break;
	case IO_RAIL:
		/* EEPROM2 requests exactly 1.8 V on the shared PM660 L11. */
		ret = osborn_set_rail(cam->io, &cam->io_on, on,
				      cam->eeprom_powered && cam->module == &s5k3p8sp ?
				      1800000 : 0);
		break;
	case ANALOG_RAIL:
		/* PM660L L3 is shared with the colour sensor. Only request
		 * the rear module's cam_v_custom2 voltage while powered.
		 */
		ret = osborn_set_rail(cam->analog, &cam->analog_on, on, 2800000);
		break;
	case CLOCK:
		if (cam->clock_on == on)
			break;
		if (on)
			ret = clk_prepare_enable(cam->clock);
		else
			clk_disable_unprepare(cam->clock);
		if (!ret)
			cam->clock_on = on;
		break;
	}
	if (step->delay_ms)
		fsleep(step->delay_ms * 1000);
	return ret;
}

static int osborn_power_off(struct device *dev)
{
	struct osborn_camera *cam = to_camera(dev_get_drvdata(dev));
	const struct osborn_power_list *seq = cam->eeprom_powered ?
		&cam->module->eeprom_off : &cam->module->power_off;
	int first_err = 0;
	size_t i;

	for (i = 0; i < seq->count; i++) {
		int ret = osborn_power_step(cam, &seq->steps[i]);

		if (ret && !first_err)
			first_err = ret;
	}
	if (!first_err)
		cam->eeprom_powered = false;
	return first_err;
}

static int osborn_power_on(struct device *dev)
{
	struct osborn_camera *cam = to_camera(dev_get_drvdata(dev));
	const struct osborn_power_list *seq;
	size_t i;
	int ret;

	/* Pair suspend with the sequence which actually brought up the rails. */
	cam->eeprom_powered = READ_ONCE(cam->eeprom_requested);
	seq = cam->eeprom_powered ? &cam->module->eeprom_on : &cam->module->power_on;
	for (i = 0; i < seq->count; i++) {
		ret = osborn_power_step(cam, &seq->steps[i]);
		if (ret) {
			osborn_power_off(dev);
			return ret;
		}
	}
	return 0;
}

static int osborn_runtime_suspend(struct device *dev)
{
	int ret = osborn_power_off(dev);

	if (ret || !of_machine_is_compatible("smartisan,osborn"))
		return ret;

	/* The rails are off even if the optional sleep state failed. */
	ret = pinctrl_pm_select_sleep_state(dev);
	if (ret)
		dev_warn(dev, "failed to select camera sleep pins: %d\n", ret);

	return 0;
}

static int osborn_runtime_resume(struct device *dev)
{
	int ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return osborn_power_on(dev);

	ret = pinctrl_pm_select_default_state(dev);
	if (ret)
		return ret;

	ret = osborn_power_on(dev);
	if (ret)
		pinctrl_pm_select_sleep_state(dev);

	return ret;
}

static int osborn_identify(struct osborn_camera *cam)
{
	struct device *dev = cam->sd.dev;
	const struct osborn_module *module = cam->module;
	unsigned int attempt;
	u64 id;
	int ret, off_ret;

	/* The factory driver power-cycles between chip ID attempts. */
	for (attempt = 1; attempt <= 3; attempt++) {
		if (attempt > 1)
			msleep(20);
		ret = osborn_runtime_resume(dev);
		if (ret)
			return dev_err_probe(dev, ret, "%s power up\n", module->name);
		ret = cci_read(cam->map, CCI_REG16(module->id_reg), &id, NULL);
		off_ret = osborn_runtime_suspend(dev);
		if (off_ret)
			return dev_err_probe(dev, off_ret, "%s power down\n", module->name);
		if (!ret && id == module->id)
			return 0;
		if (ret)
			dev_warn(dev, "%s chip ID read attempt %u returned %d\n",
				 module->name, attempt, ret);
		else {
			dev_warn(dev, "%s chip ID attempt %u returned %#llx\n",
				 module->name, attempt, id);
			ret = -ENODEV;
		}
	}
	return ret;
}

static int osborn_write_list(struct osborn_camera *cam,
			     const struct osborn_reg_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++) {
		u16 addr = list->regs[i].address;
		int ret = cci_write(cam->map, cam->module->word_data ?
				    CCI_REG16(addr) : CCI_REG8(addr),
				    list->regs[i].value, NULL);

		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Unlike its init and mode tables, S5K3P8SP fill_exposure_array uses
 * byte transactions. All three modules latch the high byte first.
 */
static void osborn_write_pair(struct osborn_camera *cam, u16 addr, u16 value, int *err)
{
	cci_write(cam->map, CCI_REG8(addr), value >> 8, err);
	cci_write(cam->map, CCI_REG8(addr + 1), value & 0xff, err);
}

static int osborn_apply_exposure(struct osborn_camera *cam, bool restoring)
{
	u16 lines = restoring ? cam->exposure->cur.val : cam->exposure->val;
	u16 gain = restoring ? cam->gain->cur.val : cam->gain->val;
	int ret, release;
	u16 addr;

	ret = cci_write(cam->map, CCI_REG8(0x0104), 1, NULL);
	if (ret)
		return ret;
	if (cam->module != &imx386)
		osborn_write_pair(cam, 0x0340, cam->module->frame_length, &ret);
	osborn_write_pair(cam, 0x0202, lines, &ret);
	osborn_write_pair(cam, 0x0204, gain, &ret);

	/* S5K4E8 updates four digital gain channels with the analogue gain.
	 * The analogue-only range exposed here keeps each at unity (Q8).
	 */
	if (cam->module == &s5k4e8)
		for (addr = 0x020e; addr <= 0x0214; addr += 2)
			osborn_write_pair(cam, addr, 0x0100, &ret);

	/* Always release an acquired hold, including on a partial write. */
	release = cci_write(cam->map, CCI_REG8(0x0104), 0, NULL);
	return ret ?: release;
}

static int osborn_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct osborn_camera *cam = container_of(ctrl->handler, struct osborn_camera,
						 controls);

	/* The shared state lock protects the stream's runtime PM reference.
	 * A concurrent calibration read may power an uninitialised sensor.
	 */
	if (!v4l2_subdev_is_streaming(&cam->sd))
		return 0;
	return osborn_apply_exposure(cam, false);
}

static const struct v4l2_ctrl_ops osborn_ctrl_ops = {
	.s_ctrl = osborn_set_ctrl,
};

static int osborn_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct osborn_camera *cam = to_camera(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sd->dev);
	if (ret < 0)
		return ret;
	/* A third-party runtime PM reference may have delayed EEPROM suspend.
	 * Never program a sensor with only the calibration rails enabled.
	 */
	if (cam->eeprom_powered) {
		pm_runtime_put_sync(sd->dev);
		return -EBUSY;
	}
	ret = osborn_write_list(cam, &cam->module->init);
	if (!ret)
		ret = osborn_write_list(cam, &cam->module->mode);
	if (!ret)
		ret = osborn_apply_exposure(cam, true);
	if (!ret)
		ret = osborn_write_list(cam, &cam->module->start);
	if (ret) {
		osborn_write_list(cam, &cam->module->stop);
		pm_runtime_put_sync(sd->dev);
	}
	return ret;
}

static int osborn_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct osborn_camera *cam = to_camera(sd);
	int ret = osborn_write_list(cam, &cam->module->stop);

	/* V4L2 keeps the stream active on error and can retry stream-off. */
	if (ret)
		return ret;
	pm_runtime_put_sync(sd->dev);
	return 0;
}

static int osborn_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	const struct osborn_module *module = to_camera(sd)->module;
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);

	fmt->width = module->width;
	fmt->height = module->height;
	fmt->code = module->format;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
	return 0;
}

static int osborn_enum_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index || code->pad)
		return -EINVAL;
	code->code = to_camera(sd)->module->format;
	return 0;
}

static int osborn_enum_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_frame_size_enum *size)
{
	const struct osborn_module *module = to_camera(sd)->module;

	if (size->index || size->pad || size->code != module->format)
		return -EINVAL;
	size->min_width = size->max_width = module->width;
	size->min_height = size->max_height = module->height;
	return 0;
}

static const struct v4l2_subdev_pad_ops osborn_pad_ops = {
	.enum_mbus_code = osborn_enum_code,
	.enum_frame_size = osborn_enum_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = v4l2_subdev_get_fmt,
	.enable_streams = osborn_enable_streams,
	.disable_streams = osborn_disable_streams,
};

static const struct v4l2_subdev_video_ops osborn_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_ops osborn_ops = {
	.pad = &osborn_pad_ops,
	.video = &osborn_video_ops,
};

static const struct v4l2_subdev_internal_ops osborn_internal_ops = {
	.init_state = osborn_init_state,
};

static int osborn_check_endpoint(struct device *dev, const struct osborn_module *module)
{
	struct v4l2_fwnode_endpoint ep = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct fwnode_handle *endpoint;
	unsigned long match;
	int ret;

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!endpoint)
		return dev_err_probe(dev, -EINVAL, "missing CSI endpoint\n");
	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &ep);
	fwnode_handle_put(endpoint);
	if (ret)
		return dev_err_probe(dev, ret, "invalid CSI endpoint\n");
	if (ep.bus.mipi_csi2.num_data_lanes != module->lanes)
		ret = dev_err_probe(dev, -EINVAL, "expected %u data lanes\n", module->lanes);
	else
		ret = v4l2_link_freq_to_bitmap(dev, ep.link_frequencies,
					       ep.nr_of_link_frequencies, &module->link_freq,
					       1, &match);
	v4l2_fwnode_endpoint_free(&ep);
	return ret;
}

static int osborn_nvmem_read(void *priv, unsigned int off, void *val, size_t len);

static int osborn_eeprom_read(void *priv, unsigned int off, void *val, size_t len)
{
	struct osborn_camera *cam = priv;
	struct i2c_client *client = cam->eeprom;
	u8 *out = val;
	int ret, power_ret;

	if (off > cam->eeprom_size || len > cam->eeprom_size - off)
		return -EINVAL;
	if (!len)
		return 0;

	ret = pm_runtime_resume_and_get(cam->sd.dev);
	if (ret < 0)
		return ret;
	while (len) {
		u8 address[] = { off >> 8, off };
		/* SDM660 CCI can return at most 12 bytes per READ command. */
		u16 count = min_t(size_t, len, 8);
		struct i2c_msg msgs[] = {
			{ .addr = client->addr, .buf = address, .len = 2 },
			{ .addr = client->addr, .flags = I2C_M_RD, .buf = out, .len = count },
		};

		ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret != ARRAY_SIZE(msgs)) {
			if (ret >= 0)
				ret = -EIO;
			break;
		}
		off += count;
		out += count;
		len -= count;
		ret = 0;
	}
	power_ret = pm_runtime_put_sync(cam->sd.dev);
	return ret ?: min(power_ret, 0);
}

static int osborn_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct osborn_camera *cam;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *frequency;
	struct nvmem_config nvmem = {
		.dev = dev, .owner = THIS_MODULE, .type = NVMEM_TYPE_EEPROM,
		.stride = 1, .word_size = 1,
		.read_only = true, .root_only = true, .reg_read = osborn_nvmem_read,
	};
	const struct osborn_module *module = i2c_get_match_data(client);
	unsigned int hblank, vblank;
	u32 addr;
	int ret;

	if (!module)
		return -ENODEV;
	ret = osborn_check_endpoint(dev, module);
	if (ret)
		return ret;
	cam = devm_kzalloc(dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;
	cam->module = module;
	v4l2_i2c_subdev_init(&cam->sd, client, &osborn_ops);
	cam->sd.internal_ops = &osborn_internal_ops;
	cam->sd.flags = V4L2_SUBDEV_FL_HAS_DEVNODE;
	cam->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	cam->map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(cam->map))
		return PTR_ERR(cam->map);
	cam->clock = devm_clk_get(dev, NULL);
	if (IS_ERR(cam->clock))
		return dev_err_probe(dev, PTR_ERR(cam->clock), "MCLK\n");
	ret = clk_set_rate(cam->clock, 24000000);
	if (ret || clk_get_rate(cam->clock) != 24000000)
		return dev_err_probe(dev, ret ?: -EINVAL, "24 MHz MCLK\n");
	cam->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(cam->reset))
		return dev_err_probe(dev, PTR_ERR(cam->reset), "reset GPIO\n");
	cam->digital = devm_gpiod_get(dev, "digital-enable", GPIOD_OUT_LOW);
	if (IS_ERR(cam->digital))
		return dev_err_probe(dev, PTR_ERR(cam->digital), "digital GPIO\n");
	cam->io = devm_regulator_get(dev, "iovdd");
	if (IS_ERR(cam->io))
		return dev_err_probe(dev, PTR_ERR(cam->io), "IO supply\n");
	/* Stock cam_vio load, accounted by the core only while enabled. */
	ret = regulator_set_load(cam->io, 105000);
	if (ret)
		return dev_err_probe(dev, ret, "IO load vote\n");
	if (module == &imx386) {
		cam->analog = devm_regulator_get(dev, "avdd");
		if (IS_ERR(cam->analog))
			return dev_err_probe(dev, PTR_ERR(cam->analog), "analog supply\n");
	}
	if (module == &s5k4e8) {
		cam->analog_gpio = devm_gpiod_get(dev, "analog-enable", GPIOD_OUT_LOW);
		if (IS_ERR(cam->analog_gpio))
			return dev_err_probe(dev, PTR_ERR(cam->analog_gpio), "analog GPIO\n");
	}
	/*
	 * The factory EEPROM read map is supplied by userspace, not the
	 * slot number. Only expose a linear two-byte-addressable region
	 * when its address and length are explicitly known.
	 */
	if (device_property_present(dev, "smartisan,eeprom-size")) {
		ret = device_property_read_u32(dev, "smartisan,eeprom-size",
					       &cam->eeprom_size);
		if (ret || !cam->eeprom_size || cam->eeprom_size > 0x10000)
			return -EINVAL;
		ret = device_property_read_u32(dev, "smartisan,eeprom-address", &addr);
		if (ret || addr < 0x08 || addr > 0x77)
			return -EINVAL;
		cam->eeprom = devm_i2c_new_dummy_device(dev, client->adapter, addr);
		if (IS_ERR(cam->eeprom))
			return dev_err_probe(dev, PTR_ERR(cam->eeprom), "EEPROM address\n");
	} else if (device_property_present(dev, "smartisan,eeprom-address")) {
		dev_warn(dev, "EEPROM size unknown, skipping calibration provider\n");
	}

	ret = osborn_identify(cam);
	if (ret)
		return ret;
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	ret = v4l2_ctrl_handler_init(&cam->controls, 8);
	if (ret)
		goto free_controls;
	frequency = v4l2_ctrl_new_int_menu(&cam->controls, NULL, V4L2_CID_LINK_FREQ,
					  0, 0, &module->link_freq);
	if (frequency)
		frequency->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(&cam->controls, NULL, V4L2_CID_PIXEL_RATE, module->pixel_rate,
			  module->pixel_rate, 1, module->pixel_rate);
	/* Report array timing (vt_pixel_clk), not the RAW10 output bit rate. */
	hblank = module->line_length - module->width;
	vblank = module->frame_length - module->height;
	v4l2_ctrl_new_std(&cam->controls, NULL, V4L2_CID_HBLANK, hblank, hblank, 1, hblank);
	v4l2_ctrl_new_std(&cam->controls, NULL, V4L2_CID_VBLANK, vblank, vblank, 1, vblank);
	cam->exposure = v4l2_ctrl_new_std(&cam->controls, &osborn_ctrl_ops,
					 V4L2_CID_EXPOSURE, 1,
					 module->frame_length - module->exposure_margin,
					 1, module->exposure_default);
	/* IMX386 gain = 512 / (512 - code), clamped to 1x..16x. */
	if (module == &imx386)
		cam->gain = v4l2_ctrl_new_std(&cam->controls, &osborn_ctrl_ops,
					     V4L2_CID_ANALOGUE_GAIN, 0, 480, 1, 0);
	else
		/* Samsung register units are 1/32x. S5K4E8 stops one code
		 * below 16x, whereas S5K3P8SP accepts the full 16x.
		 */
		cam->gain = v4l2_ctrl_new_std(&cam->controls, &osborn_ctrl_ops,
					     V4L2_CID_ANALOGUE_GAIN, 32,
					     module == &s5k4e8 ? 511 : 512, 1, 32);
	ret = v4l2_fwnode_device_parse(dev, &props);
	if (!ret)
		ret = v4l2_ctrl_new_fwnode_properties(&cam->controls, NULL, &props);
	if (ret || cam->controls.error) {
		ret = ret ?: cam->controls.error;
		goto free_controls;
	}
	v4l2_ctrl_cluster(ARRAY_SIZE(cam->exposure_cluster), cam->exposure_cluster);
	cam->sd.ctrl_handler = &cam->controls;
	cam->sd.state_lock = cam->controls.lock;
	cam->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&cam->sd.entity, 1, &cam->pad);
	if (ret)
		goto free_controls;
	ret = v4l2_subdev_init_finalize(&cam->sd);
	if (ret)
		goto free_entity;
	if (cam->eeprom) {
		nvmem.size = cam->eeprom_size;
		nvmem.name = module->name;
		nvmem.id = NVMEM_DEVID_NONE;
		nvmem.priv = cam;
		cam->nvmem = nvmem_register(&nvmem);
		if (IS_ERR(cam->nvmem)) {
			ret = PTR_ERR(cam->nvmem);
			goto cleanup_sd;
		}
	}
	ret = v4l2_async_register_subdev_sensor(&cam->sd);
	if (!ret) {
		dev_info(dev, "%s chip ID %#04x, %ux%u RAW10\n",
			 module->name, module->id, module->width, module->height);
		return 0;
	}
	if (cam->nvmem)
		nvmem_unregister(cam->nvmem);
cleanup_sd:
	v4l2_subdev_cleanup(&cam->sd);
free_entity:
	media_entity_cleanup(&cam->sd.entity);
free_controls:
	v4l2_ctrl_handler_free(&cam->controls);
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		osborn_runtime_suspend(dev);
	pm_runtime_set_suspended(dev);
	return ret;
}

static int osborn_nvmem_read(void *priv, unsigned int off, void *val, size_t len)
{
	struct osborn_camera *cam = priv;
	struct v4l2_subdev_state *state;
	int ret;

	/*
	 * Serialize against stream on/off and control writes. A live stream
	 * already holds the PM reference, so a read borrows its rails without
	 * changing reset or clocks. Cold reads use the EEPROM's own sequence.
	 */
	state = v4l2_subdev_lock_and_get_active_state(&cam->sd);
	WRITE_ONCE(cam->eeprom_requested, !v4l2_subdev_is_streaming(&cam->sd));
	ret = osborn_eeprom_read(priv, off, val, len);
	WRITE_ONCE(cam->eeprom_requested, false);
	v4l2_subdev_unlock_state(state);
	return ret;
}

static void osborn_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct osborn_camera *cam = to_camera(sd);
	struct v4l2_subdev_state *state;

	v4l2_async_unregister_subdev(sd);
	if (cam->nvmem)
		nvmem_unregister(cam->nvmem);
	state = v4l2_subdev_lock_and_get_active_state(sd);
	if (v4l2_subdev_is_streaming(sd)) {
		osborn_write_list(cam, &cam->module->stop);
		pm_runtime_put_noidle(sd->dev);
	}
	v4l2_subdev_unlock_state(state);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&cam->controls);
	pm_runtime_disable(sd->dev);
	if (!pm_runtime_status_suspended(sd->dev))
		osborn_runtime_suspend(sd->dev);
	pm_runtime_set_suspended(sd->dev);
}

static const struct dev_pm_ops osborn_camera_pm_ops = {
	SET_RUNTIME_PM_OPS(osborn_runtime_suspend, osborn_runtime_resume, NULL)
};

static const struct of_device_id osborn_camera_match[] = {
	{ .compatible = "sony,imx386", .data = &imx386 },
	{ .compatible = "samsung,s5k4e8", .data = &s5k4e8 },
	{ .compatible = "samsung,s5k3p8sp", .data = &s5k3p8sp },
	{}
};
MODULE_DEVICE_TABLE(of, osborn_camera_match);

static struct i2c_driver osborn_camera_driver = {
	.driver = {
		.name = "osborn-cameras",
		.of_match_table = osborn_camera_match,
		.pm = &osborn_camera_pm_ops,
	},
	.probe = osborn_probe,
	.remove = osborn_remove,
};
module_i2c_driver(osborn_camera_driver);
MODULE_DESCRIPTION("Smartisan OS105 camera modules");
MODULE_LICENSE("GPL");
