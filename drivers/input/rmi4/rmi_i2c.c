// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 */

#include <drm/drm_panel.h>
#include <drm/panel-osborn.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/rmi.h>
#include <linux/of.h>
#include <linux/osborn_hwinfo.h>
#include <linux/delay.h>
#include <linux/regulator/consumer.h>
#include "rmi_driver.h"

#define BUFFER_SIZE_INCREMENT 32

/**
 * struct rmi_i2c_xport - stores information for i2c communication
 *
 * @xport: The transport interface structure
 * @client: The I2C client device structure
 *
 * @page_mutex: Locks current page to avoid changing pages in unexpected ways.
 * @page: Keeps track of the current virtual page
 *
 * @tx_buf: Buffer used for transmitting data to the sensor over i2c.
 * @tx_buf_size: Size of the buffer
 *
 * @supplies: Array of voltage regulators
 * @startup_delay: Milliseconds to pause after powering up the regulators
 * @follower: Panel controlling the shared reset/power sequence, if present
 * @panel_powered: Touch sensor resumed by the panel callbacks
 * @panel_supplies: Number of enabled supply references held by the follower
 */
struct rmi_i2c_xport {
	struct rmi_transport_dev xport;
	struct i2c_client *client;

	struct mutex page_mutex;
	int page;

	u8 *tx_buf;
	size_t tx_buf_size;

	struct regulator_bulk_data supplies[2];
	unsigned int num_supplies;
	u32 startup_delay;
	struct drm_panel_follower follower;
	bool panel_powered;
	unsigned int panel_supplies;
	bool osborn_dsx;
};

#define RMI_PAGE_SELECT_REGISTER 0xff
#define RMI_I2C_PAGE(addr) (((addr) >> 8) & 0xff)

/*
 * The Osborn TDDI can NACK while coming out of reset. Retry the complete
 * transaction, including the address phase of a combined read. The two
 * production boards specify no alternate bootloader address.
 */
static int rmi_i2c_xfer(struct rmi_i2c_xport *rmi_i2c,
			struct i2c_msg *msgs, int count)
{
	int i, ret;

	for (i = 0; i < 10; i++) {
		ret = i2c_transfer(rmi_i2c->client->adapter, msgs, count);
		if (ret == count)
			return 0;
		if (!rmi_i2c->osborn_dsx)
			return ret < 0 ? ret : -EIO;
		msleep(20);
	}

	/* A failed page write may still have moved the sensor's cursor. */
	rmi_i2c->page = -1;
	return -EIO;
}

static int rmi_i2c_send(struct rmi_i2c_xport *rmi_i2c, u8 *buf, size_t len)
{
	struct i2c_client *client = rmi_i2c->client;
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = client->flags & I2C_M_TEN,
		.len = len,
		.buf = buf,
	};

	return rmi_i2c_xfer(rmi_i2c, &msg, 1);
}

/*
 * rmi_set_page - Set RMI page
 * @xport: The pointer to the rmi_transport_dev struct
 * @page: The new page address.
 *
 * RMI devices have 16-bit addressing, but some of the transport
 * implementations (like SMBus) only have 8-bit addressing. So RMI implements
 * a page address at 0xff of every page so we can reliable page addresses
 * every 256 registers.
 *
 * The page_mutex lock must be held when this function is entered.
 *
 * Returns zero on success, non-zero on failure.
 */
static int rmi_set_page(struct rmi_i2c_xport *rmi_i2c, u8 page)
{
	struct i2c_client *client = rmi_i2c->client;
	u8 txbuf[2] = {RMI_PAGE_SELECT_REGISTER, page};
	int retval;

	retval = rmi_i2c_send(rmi_i2c, txbuf, sizeof(txbuf));
	if (retval) {
		dev_err(&client->dev,
			"%s: set page failed: %d.", __func__, retval);
		return retval;
	}

	rmi_i2c->page = page;
	return 0;
}

static int rmi_i2c_write_block(struct rmi_transport_dev *xport, u16 addr,
			       const void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	size_t tx_size = len + 1;
	int retval;

	if (len >= U16_MAX)
		return -EMSGSIZE;

	mutex_lock(&rmi_i2c->page_mutex);

	if (!rmi_i2c->tx_buf || rmi_i2c->tx_buf_size < tx_size) {
		if (rmi_i2c->tx_buf)
			devm_kfree(&client->dev, rmi_i2c->tx_buf);
		rmi_i2c->tx_buf_size = tx_size + BUFFER_SIZE_INCREMENT;
		rmi_i2c->tx_buf = devm_kzalloc(&client->dev,
					       rmi_i2c->tx_buf_size,
					       GFP_KERNEL);
		if (!rmi_i2c->tx_buf) {
			rmi_i2c->tx_buf_size = 0;
			retval = -ENOMEM;
			goto exit;
		}
	}

	rmi_i2c->tx_buf[0] = addr & 0xff;
	memcpy(rmi_i2c->tx_buf + 1, buf, len);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = rmi_i2c_send(rmi_i2c, rmi_i2c->tx_buf, tx_size);

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"write %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

static int rmi_i2c_read_block(struct rmi_transport_dev *xport, u16 addr,
			      void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	u8 addr_offset = addr & 0xff;
	int retval;
	struct i2c_msg msgs[] = {
		{
			.addr	= client->addr,
			.len	= sizeof(addr_offset),
			.buf	= &addr_offset,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		},
	};

	if (len > U16_MAX)
		return -EMSGSIZE;

	mutex_lock(&rmi_i2c->page_mutex);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = rmi_i2c_xfer(rmi_i2c, msgs, ARRAY_SIZE(msgs));

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"read %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

static const struct rmi_transport_ops rmi_i2c_ops = {
	.write_block	= rmi_i2c_write_block,
	.read_block	= rmi_i2c_read_block,
};

#ifdef CONFIG_OF
static const struct of_device_id rmi_i2c_of_match[] = {
	{ .compatible = "syna,rmi4-i2c" },
	{},
};
MODULE_DEVICE_TABLE(of, rmi_i2c_of_match);
#endif

static void rmi_i2c_regulator_bulk_disable(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;

	regulator_bulk_disable(rmi_i2c->num_supplies,
			       rmi_i2c->supplies);
}

static void rmi_i2c_unregister_transport(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;

	if (rmi_i2c->xport.rmi_dev)
		rmi_unregister_transport_device(&rmi_i2c->xport);
}

static int rmi_i2c_register_sensor(struct rmi_i2c_xport *rmi_i2c)
{
	struct i2c_client *client = rmi_i2c->client;
	int error;

	/*
	 * Setting the page to zero will (a) make sure the PSR is in a
	 * known state, and (b) make sure we can talk to the device.
	 */
	error = rmi_set_page(rmi_i2c, 0);
	if (error) {
		dev_err(&client->dev, "Failed to set page select to 0\n");
		return error;
	}

	dev_info(&client->dev, "registering I2C-connected sensor\n");

	error = rmi_register_transport_device(&rmi_i2c->xport);
	if (error) {
		rmi_i2c->xport.rmi_dev = NULL;
		dev_err(&client->dev, "failed to register sensor: %d\n", error);
	}
	return error;
}

/* Stock DSX glove control addresses depend on the display assembly. */
static int osborn_rmi_set_glove(void *context, int lcd_id, bool enable)
{
	struct rmi_device *rmi_dev = context;
	struct rmi_driver_data *data;
	u16 addr;

	switch (lcd_id) {
	case 11: /* Tianma */
		addr = 0x1b;
		break;
	case 12: /* TXD */
		addr = 0x1c;
		break;
	case 13: /* BOE */
		addr = 0x19;
		break;
	default:
		return -ENODEV;
	}

	guard(device)(&rmi_dev->dev);
	if (!device_is_bound(&rmi_dev->dev))
		return -ENODEV;
	data = dev_get_drvdata(&rmi_dev->dev);
	if (!data || data->bootloader_mode)
		return -EBUSY;
	return rmi_write(rmi_dev, addr, enable ? 0x25 : 0x05);
}

static void rmi_i2c_invalidate_page(struct rmi_i2c_xport *rmi_i2c)
{
	guard(mutex)(&rmi_i2c->page_mutex);
	rmi_i2c->page = -1;
}

/* Only the DRM follower and its post-detach devres action use these refs. */
static int rmi_i2c_panel_supply_off(struct rmi_i2c_xport *rmi_i2c)
{
	while (rmi_i2c->panel_supplies) {
		int ret = regulator_disable(
			rmi_i2c->supplies[rmi_i2c->panel_supplies - 1].consumer);

		if (ret)
			return ret;
		rmi_i2c->panel_supplies--;
	}
	return 0;
}

static void rmi_i2c_panel_supply_cleanup(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;
	int ret = rmi_i2c_panel_supply_off(rmi_i2c);

	if (ret)
		dev_warn(rmi_i2c->xport.dev, "Failed to release panel supplies: %d\n", ret);
}

static int rmi_i2c_panel_enabled(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c = container_of(follower, struct rmi_i2c_xport,
						     follower);
	struct rmi_device *rmi_dev = rmi_i2c->xport.rmi_dev;
	int error;

	if (!follower->panel->prepared)
		return -EIO;

	if (rmi_i2c->panel_powered)
		return 0;
	while (rmi_i2c->panel_supplies < rmi_i2c->num_supplies) {
		error = regulator_enable(
			rmi_i2c->supplies[rmi_i2c->panel_supplies].consumer);
		if (error) {
			rmi_i2c_panel_supply_cleanup(rmi_i2c);
			return error;
		}
		rmi_i2c->panel_supplies++;
	}

	msleep(rmi_i2c->startup_delay);
	if (!rmi_dev) {
		rmi_i2c->xport.pdata.panel_native_axes =
			osborn_panel_native_touch_axes(follower->panel);
		error = rmi_i2c_register_sensor(rmi_i2c);
		if (!error) {
			rmi_dev = rmi_i2c->xport.rmi_dev;
			guard(device)(&rmi_dev->dev);
			if (!device_is_bound(&rmi_dev->dev))
				error = -ENODEV;
		}
		if (error && rmi_dev) {
			rmi_unregister_transport_device(&rmi_i2c->xport);
			rmi_i2c->xport.rmi_dev = NULL;
		}
	} else {
		/* A panel reset also returns the I2C page selector to its default. */
		rmi_i2c_invalidate_page(rmi_i2c);

		guard(device)(&rmi_dev->dev);
		if (device_is_bound(&rmi_dev->dev))
			error = rmi_driver_reset_resume(rmi_dev);
		else
			error = -ENODEV;
	}

	if (error) {
		rmi_i2c_panel_supply_cleanup(rmi_i2c);
		return error;
	}
	rmi_i2c->panel_powered = true;
	if (rmi_i2c->osborn_dsx) {
		error = osborn_td4310_glove_handler(follower->panel, rmi_dev,
						    osborn_rmi_set_glove);
		if (error)
			dev_warn(&rmi_dev->dev, "Glove setup failed: %d\n", error);
	}

	return 0;
}

static int rmi_i2c_panel_disabling(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c = container_of(follower, struct rmi_i2c_xport,
						     follower);
	struct rmi_device *rmi_dev = rmi_i2c->xport.rmi_dev;
	int error = 0, power_error;

	if (!rmi_i2c->panel_powered)
		return rmi_i2c_panel_supply_off(rmi_i2c);

	if (rmi_i2c->osborn_dsx)
		osborn_td4310_glove_handler(follower->panel, rmi_dev, NULL);

	scoped_guard(device, &rmi_dev->dev) {
		if (device_is_bound(&rmi_dev->dev)) {
			struct rmi_driver_data *data = dev_get_drvdata(&rmi_dev->dev);

			error = rmi_driver_suspend(rmi_dev, false);
			if (data->input && data->input->mt) {
				if (rmi_i2c->osborn_dsx) {
					unsigned int slot;

					/* Factory suspend lifts every contact. */
					for (slot = 0; slot < data->input->mt->num_slots; slot++) {
						input_mt_slot(data->input, slot);
						input_mt_report_slot_state(data->input,
									  MT_TOOL_FINGER, false);
					}
				} else {
					input_mt_drop_unused(data->input);
				}
				input_mt_sync_frame(data->input);
				input_sync(data->input);
			}
		}
	}
	rmi_i2c->panel_powered = false;
	power_error = rmi_i2c_panel_supply_off(rmi_i2c);

	return error ?: power_error;
}

static const struct drm_panel_follower_funcs rmi_i2c_panel_funcs = {
	.panel_enabled = rmi_i2c_panel_enabled,
	.panel_disabling = rmi_i2c_panel_disabling,
};

static int rmi_i2c_probe(struct i2c_client *client)
{
	struct rmi_device_platform_data *pdata;
	struct rmi_device_platform_data *client_pdata =
					dev_get_platdata(&client->dev);
	struct rmi_i2c_xport *rmi_i2c;
	int error;

	rmi_i2c = devm_kzalloc(&client->dev, sizeof(struct rmi_i2c_xport),
				GFP_KERNEL);
	if (!rmi_i2c)
		return -ENOMEM;

	pdata = &rmi_i2c->xport.pdata;

	if (!client->dev.of_node && client_pdata)
		*pdata = *client_pdata;

	pdata->irq = client->irq;

	rmi_dbg(RMI_DEBUG_XPORT, &client->dev, "Probing %s.\n",
			dev_name(&client->dev));

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev,
			"adapter does not support required functionality\n");
		return -ENODEV;
	}

	/* A TDDI panel follower can have no independently switched rails. */
	if (!drm_is_panel_follower(&client->dev) ||
	    of_property_present(client->dev.of_node, "vdd-supply") ||
	    of_property_present(client->dev.of_node, "vio-supply")) {
		rmi_i2c->supplies[0].supply = "vdd";
		rmi_i2c->supplies[1].supply = "vio";
		rmi_i2c->num_supplies = ARRAY_SIZE(rmi_i2c->supplies);
		error = devm_regulator_bulk_get(&client->dev,
					       rmi_i2c->num_supplies,
					       rmi_i2c->supplies);
		if (error < 0)
			return error;
	}

	of_property_read_u32(client->dev.of_node, "syna,startup-delay-ms",
			     &rmi_i2c->startup_delay);

	rmi_i2c->client = client;
	rmi_i2c->osborn_dsx = of_machine_is_compatible("smartisan,osborn") &&
		of_device_is_compatible(client->dev.of_node, "syna,rmi4-i2c");
	mutex_init(&rmi_i2c->page_mutex);

	rmi_i2c->xport.dev = &client->dev;
	rmi_i2c->xport.proto_name = "i2c";
	rmi_i2c->xport.ops = &rmi_i2c_ops;

	i2c_set_clientdata(client, rmi_i2c);

	if (drm_is_panel_follower(&client->dev)) {
		error = devm_add_action_or_reset(&client->dev, rmi_i2c_panel_supply_cleanup,
						 rmi_i2c);
		if (error)
			return error;

		/* Detach the follower before unregistering the RMI device. */
		error = devm_add_action_or_reset(&client->dev, rmi_i2c_unregister_transport,
						 rmi_i2c);
		if (error)
			return error;

		rmi_i2c->follower.funcs = &rmi_i2c_panel_funcs;
		return devm_drm_panel_add_follower(&client->dev, &rmi_i2c->follower);
	}

	error = regulator_bulk_enable(rmi_i2c->num_supplies,
				       rmi_i2c->supplies);
	if (error < 0)
		return error;

	error = devm_add_action_or_reset(&client->dev,
					  rmi_i2c_regulator_bulk_disable,
					  rmi_i2c);
	if (error)
		return error;

	msleep(rmi_i2c->startup_delay);

	error = rmi_i2c_register_sensor(rmi_i2c);
	if (error)
		return error;

	error = devm_add_action_or_reset(&client->dev,
					  rmi_i2c_unregister_transport,
					  rmi_i2c);
	if (error)
		return error;

	return 0;
}

static int rmi_i2c_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->follower.funcs)
		return 0;

	ret = rmi_driver_suspend(rmi_i2c->xport.rmi_dev, true);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	regulator_bulk_disable(rmi_i2c->num_supplies,
			       rmi_i2c->supplies);

	return ret;
}

static int rmi_i2c_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->follower.funcs)
		return 0;

	ret = regulator_bulk_enable(rmi_i2c->num_supplies,
				    rmi_i2c->supplies);
	if (ret)
		return ret;

	msleep(rmi_i2c->startup_delay);
	/* Restoring the supplies can reset the hardware's page selector. */
	rmi_i2c_invalidate_page(rmi_i2c);

	ret = rmi_driver_resume(rmi_i2c->xport.rmi_dev, true);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	return ret;
}

static int rmi_i2c_runtime_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->follower.funcs)
		return 0;

	ret = rmi_driver_suspend(rmi_i2c->xport.rmi_dev, false);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	regulator_bulk_disable(rmi_i2c->num_supplies,
			       rmi_i2c->supplies);

	return 0;
}

static int rmi_i2c_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->follower.funcs)
		return 0;

	ret = regulator_bulk_enable(rmi_i2c->num_supplies,
				    rmi_i2c->supplies);
	if (ret)
		return ret;

	msleep(rmi_i2c->startup_delay);
	/* Restoring the supplies can reset the hardware's page selector. */
	rmi_i2c_invalidate_page(rmi_i2c);

	ret = rmi_driver_resume(rmi_i2c->xport.rmi_dev, false);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	return 0;
}

static const struct dev_pm_ops rmi_i2c_pm = {
	SYSTEM_SLEEP_PM_OPS(rmi_i2c_suspend, rmi_i2c_resume)
	RUNTIME_PM_OPS(rmi_i2c_runtime_suspend, rmi_i2c_runtime_resume, NULL)
};

static const struct i2c_device_id rmi_id[] = {
	{ "rmi4_i2c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rmi_id);

static struct i2c_driver rmi_i2c_driver = {
	.driver = {
		.name	= "rmi4_i2c",
		.pm	= pm_ptr(&rmi_i2c_pm),
		.of_match_table = of_match_ptr(rmi_i2c_of_match),
	},
	.id_table	= rmi_id,
	.probe		= rmi_i2c_probe,
};

module_i2c_driver(rmi_i2c_driver);

MODULE_AUTHOR("Christopher Heiny <cheiny@synaptics.com>");
MODULE_AUTHOR("Andrew Duggan <aduggan@synaptics.com>");
MODULE_DESCRIPTION("RMI I2C driver");
MODULE_LICENSE("GPL");
