// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 camera modules, full-resolution factory CSI-2 mode. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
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
	u32 format, pixel_rate;
	s64 link_freq;
	bool word_data;
	struct osborn_reg_list init, mode, start, stop;
	struct osborn_power_list power_on, power_off;
};

#include "osborn-camera-modes.h"

struct osborn_camera {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler controls;
	const struct osborn_module *module;
	struct i2c_client *eeprom;
	struct nvmem_device *nvmem;
	struct regmap *map;
	struct gpio_desc *reset, *digital, *analog_gpio;
	struct regulator *io, *analog;
	struct clk *clock;
	bool io_on, analog_on, clock_on;
};

static struct osborn_camera *to_camera(struct v4l2_subdev *sd)
{
	return container_of(sd, struct osborn_camera, sd);
}

static int osborn_set_rail(struct regulator *reg, bool *active, bool enable)
{
	int ret;

	if (*active == enable)
		return 0;
	ret = enable ? regulator_enable(reg) : regulator_disable(reg);
	if (!ret)
		*active = enable;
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
		ret = osborn_set_rail(cam->io, &cam->io_on, on);
		break;
	case ANALOG_RAIL:
		ret = osborn_set_rail(cam->analog, &cam->analog_on, on);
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
	const struct osborn_power_list *seq = &cam->module->power_off;
	int first_err = 0;
	size_t i;

	for (i = 0; i < seq->count; i++) {
		int ret = osborn_power_step(cam, &seq->steps[i]);

		if (ret && !first_err)
			first_err = ret;
	}
	return first_err;
}

static int osborn_power_on(struct device *dev)
{
	struct osborn_camera *cam = to_camera(dev_get_drvdata(dev));
	const struct osborn_power_list *seq = &cam->module->power_on;
	size_t i;
	int ret;

	for (i = 0; i < seq->count; i++) {
		ret = osborn_power_step(cam, &seq->steps[i]);
		if (ret) {
			osborn_power_off(dev);
			return ret;
		}
	}
	return 0;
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
		ret = osborn_power_on(dev);
		if (ret)
			return dev_err_probe(dev, ret, "%s power up\n", module->name);
		ret = cci_read(cam->map, CCI_REG16(module->id_reg), &id, NULL);
		off_ret = osborn_power_off(dev);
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

static int osborn_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct osborn_camera *cam = to_camera(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sd->dev);
	if (ret < 0)
		return ret;
	ret = osborn_write_list(cam, &cam->module->init);
	if (!ret)
		ret = osborn_write_list(cam, &cam->module->mode);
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

	pm_runtime_put_sync(sd->dev);
	return ret;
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

/* Reset, MCLK and IO power are shared with the module's factory EEPROM. */
static int osborn_eeprom_read(void *priv, unsigned int off, void *val, size_t len)
{
	struct osborn_camera *cam = priv;
	struct i2c_client *client = cam->eeprom;
	u8 *out = val;
	int ret;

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
	pm_runtime_put_sync(cam->sd.dev);
	return ret;
}

static int osborn_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct osborn_camera *cam;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *frequency;
	struct nvmem_config nvmem = {
		.dev = dev, .owner = THIS_MODULE, .type = NVMEM_TYPE_EEPROM,
		.size = 8192, .stride = 1, .word_size = 1,
		.read_only = true, .root_only = true, .reg_read = osborn_eeprom_read,
	};
	const struct osborn_module *module = i2c_get_match_data(client);
	u32 addr;
	int ret;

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
	ret = device_property_read_u32(dev, "smartisan,eeprom-address", &addr);
	if (ret || addr > 0x7f)
		return -EINVAL;
	cam->eeprom = devm_i2c_new_dummy_device(dev, client->adapter, addr);
	if (IS_ERR(cam->eeprom))
		return dev_err_probe(dev, PTR_ERR(cam->eeprom), "EEPROM address\n");

	ret = osborn_identify(cam);
	if (ret)
		return ret;
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	v4l2_ctrl_handler_init(&cam->controls, 4);
	frequency = v4l2_ctrl_new_int_menu(&cam->controls, NULL, V4L2_CID_LINK_FREQ,
					  0, 0, &module->link_freq);
	if (frequency)
		frequency->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(&cam->controls, NULL, V4L2_CID_PIXEL_RATE, module->pixel_rate,
			  module->pixel_rate, 1, module->pixel_rate);
	ret = v4l2_fwnode_device_parse(dev, &props);
	if (!ret)
		ret = v4l2_ctrl_new_fwnode_properties(&cam->controls, NULL, &props);
	if (ret || cam->controls.error) {
		ret = ret ?: cam->controls.error;
		goto free_controls;
	}
	cam->sd.ctrl_handler = &cam->controls;
	cam->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&cam->sd.entity, 1, &cam->pad);
	if (ret)
		goto free_controls;
	ret = v4l2_subdev_init_finalize(&cam->sd);
	if (ret)
		goto free_entity;
	nvmem.name = module->name;
	nvmem.id = NVMEM_DEVID_NONE;
	nvmem.priv = cam;
	cam->nvmem = nvmem_register(&nvmem);
	if (IS_ERR(cam->nvmem)) {
		ret = PTR_ERR(cam->nvmem);
		goto cleanup_sd;
	}
	ret = v4l2_async_register_subdev_sensor(&cam->sd);
	if (!ret) {
		dev_info(dev, "%s chip ID %#04x, %ux%u RAW10\n",
			 module->name, module->id, module->width, module->height);
		return 0;
	}
	nvmem_unregister(cam->nvmem);
cleanup_sd:
	v4l2_subdev_cleanup(&cam->sd);
free_entity:
	media_entity_cleanup(&cam->sd.entity);
free_controls:
	v4l2_ctrl_handler_free(&cam->controls);
	pm_runtime_disable(dev);
	return ret;
}

static void osborn_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct osborn_camera *cam = to_camera(sd);

	v4l2_async_unregister_subdev(sd);
	nvmem_unregister(cam->nvmem);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&cam->controls);
	pm_runtime_disable(sd->dev);
	if (!pm_runtime_status_suspended(sd->dev))
		osborn_power_off(sd->dev);
	pm_runtime_set_suspended(sd->dev);
}

static const struct dev_pm_ops osborn_camera_pm_ops = {
	SET_RUNTIME_PM_OPS(osborn_power_off, osborn_power_on, NULL)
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
