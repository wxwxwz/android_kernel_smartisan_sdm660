// SPDX-License-Identifier: GPL-2.0-only
/* OS105 rear lens. The factory actuator uses a signed 12-bit DAC. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>

struct lc898214 {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler handler;
	struct v4l2_ctrl *focus;
	struct regulator *vdd;
	struct regmap *map;
	int infinity, macro;
};

static bool lc898214_valid(const u8 *data, unsigned int len)
{
	unsigned int i, sum = 0;

	if ((data[0] & 3) != 1)
		return false;
	for (i = 0; i < len; i++)
		sum += data[i];
	return sum == get_unaligned_be16(data + len);
}

static int lc898214_calibrate(struct lc898214 *vcm)
{
	struct nvmem_cell *cell;
	size_t len;
	u8 *data;
	int inf, macro, range;
	int ret = -EBADMSG;

	cell = nvmem_cell_get(vcm->sd.dev, "focus-calibration");
	if (IS_ERR(cell))
		return PTR_ERR(cell);
	data = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(data))
		return PTR_ERR(data);
	if (len != 0x44 || !lc898214_valid(data, 0x34) ||
	    !lc898214_valid(data + 0x36, 0x0c))
		goto out;
	inf = get_unaligned_be16(data + 0x3a);
	macro = get_unaligned_be16(data + 0x3c);
	/* Early modules from supplier 0x0b store both codes biased by 512. */
	if (data[0x12] == 0x0b && data[0x2a] <= 0x30) {
		inf -= 512;
		macro -= 512;
	}
	if (inf < 0 || macro <= inf || macro > 1023)
		goto out;
	range = macro - inf;
	vcm->infinity = max(0, inf - DIV_ROUND_UP(range, 10));
	vcm->macro = min(1023, macro + range / 10);
	ret = 0;
out:
	kfree(data);
	return ret;
}

static inline struct lc898214 *lc898214_from_dev(struct device *dev)
{
	return container_of(dev_get_drvdata(dev), struct lc898214, sd);
}

static int lc898214_position(struct lc898214 *vcm, int focus)
{
	int code = vcm->infinity + DIV_ROUND_CLOSEST(focus * (vcm->macro - vcm->infinity), 1023);
	u16 dac = (u16)(2047 - 4 * code) << 4;

	return cci_write(vcm->map, CCI_REG16(0xa0), dac, NULL);
}

static int lc898214_suspend(struct device *dev)
{
	struct lc898214 *vcm = lc898214_from_dev(dev);
	int ret;

	ret = lc898214_position(vcm, 0);
	if (ret)
		dev_dbg(dev, "lens park returned %d\n", ret);
	fsleep(1000);
	return regulator_disable(vcm->vdd);
}

static int lc898214_resume(struct device *dev)
{
	struct lc898214 *vcm = lc898214_from_dev(dev);
	int ret;

	if (!vcm->macro)
		return -ENODATA;
	ret = regulator_enable(vcm->vdd);
	if (ret)
		return ret;
	fsleep(1000);
	ret = cci_write(vcm->map, CCI_REG8(0xe0), 1, NULL);
	if (!ret) {
		fsleep(1000);
		ret = lc898214_position(vcm, vcm->focus->cur.val);
	}
	if (ret)
		regulator_disable(vcm->vdd);
	return ret;
}

static int lc898214_set_focus(struct v4l2_ctrl *ctrl)
{
	struct lc898214 *vcm = container_of(ctrl->handler, struct lc898214, handler);
	int ret;

	ret = pm_runtime_get_if_in_use(vcm->sd.dev);
	if (ret <= 0)
		return ret;
	ret = lc898214_position(vcm, ctrl->val);
	pm_runtime_put(vcm->sd.dev);
	return ret;
}

static const struct v4l2_ctrl_ops lc898214_ctrl_ops = {
	.s_ctrl = lc898214_set_focus,
};

static int lc898214_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct lc898214 *vcm = container_of(sd, struct lc898214, sd);
	int ret = 0;

	/*
	 * The sensor registers the nvmem provider independently. Read it
	 * before runtime resume so a deferred provider or transient CCI
	 * failure can be retried without latching a runtime PM error.
	 */
	v4l2_ctrl_lock(vcm->focus);
	if (!vcm->macro)
		ret = lc898214_calibrate(vcm);
	if (!ret)
		ret = pm_runtime_resume_and_get(sd->dev);
	v4l2_ctrl_unlock(vcm->focus);
	return ret;
}

static int lc898214_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put(sd->dev);
	return 0;
}

static const struct v4l2_subdev_internal_ops lc898214_internal_ops = {
	.open = lc898214_open,
	.close = lc898214_close,
};

static const struct v4l2_subdev_ops lc898214_ops = {};

static int lc898214_probe(struct i2c_client *client)
{
	struct lc898214 *vcm;
	int ret;

	vcm = devm_kzalloc(&client->dev, sizeof(*vcm), GFP_KERNEL);
	if (!vcm)
		return -ENOMEM;
	vcm->vdd = devm_regulator_get(&client->dev, "vdd");
	if (IS_ERR(vcm->vdd))
		return dev_err_probe(&client->dev, PTR_ERR(vcm->vdd), "VCM supply\n");
	ret = regulator_set_load(vcm->vdd, 200000);
	if (ret)
		return dev_err_probe(&client->dev, ret, "VCM load vote\n");
	vcm->map = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(vcm->map))
		return PTR_ERR(vcm->map);
	v4l2_i2c_subdev_init(&vcm->sd, client, &lc898214_ops);
	vcm->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	vcm->sd.internal_ops = &lc898214_internal_ops;
	vcm->sd.entity.function = MEDIA_ENT_F_LENS;
	v4l2_ctrl_handler_init(&vcm->handler, 1);
	vcm->focus = v4l2_ctrl_new_std(&vcm->handler, &lc898214_ctrl_ops,
				       V4L2_CID_FOCUS_ABSOLUTE, 0, 1023, 1, 0);
	ret = vcm->handler.error;
	if (ret)
		goto free_handler;
	vcm->sd.ctrl_handler = &vcm->handler;
	ret = media_entity_pads_init(&vcm->sd.entity, 0, NULL);
	if (ret)
		goto free_handler;
	pm_runtime_set_suspended(&client->dev);
	pm_runtime_enable(&client->dev);
	ret = v4l2_async_register_subdev(&vcm->sd);
	if (!ret)
		return 0;
	pm_runtime_disable(&client->dev);
	media_entity_cleanup(&vcm->sd.entity);
free_handler:
	v4l2_ctrl_handler_free(&vcm->handler);
	return ret;
}

static void lc898214_remove(struct i2c_client *client)
{
	struct lc898214 *vcm = lc898214_from_dev(&client->dev);

	v4l2_async_unregister_subdev(&vcm->sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		lc898214_suspend(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	media_entity_cleanup(&vcm->sd.entity);
	v4l2_ctrl_handler_free(&vcm->handler);
}

static const struct dev_pm_ops lc898214_pm_ops = {
	SET_RUNTIME_PM_OPS(lc898214_suspend, lc898214_resume, NULL)
};

static const struct of_device_id lc898214_match[] = {
	{ .compatible = "onnn,lc898214xc-os105" },
	{}
};
MODULE_DEVICE_TABLE(of, lc898214_match);
static struct i2c_driver lc898214_driver = {
	.driver = {
		.name = "lc898214xc",
		.of_match_table = lc898214_match,
		.pm = &lc898214_pm_ops,
	},
	.probe = lc898214_probe,
	.remove = lc898214_remove,
};
module_i2c_driver(lc898214_driver);
MODULE_DESCRIPTION("Smartisan OS105 LC898214XC autofocus");
MODULE_LICENSE("GPL");
