// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2007-2016, Synaptics Incorporated
 * Copyright (C) 2016 Zodiac Inflight Innovations
 */

#include "linux/device.h"
#include <linux/kernel.h>
#include <linux/rmi.h>
#include <linux/firmware.h>
#include <linux/unaligned.h>
#include <linux/bitops.h>
#include <linux/of.h>

#include "rmi_driver.h"
#include "rmi_f34.h"

DEFINE_FREE(device_unlock, struct device *, device_unlock(_T))

static int rmi_f34_write_bootloader_id(struct f34_data *f34)
{
	struct rmi_function *fn = f34->fn;
	struct rmi_device *rmi_dev = fn->rmi_dev;
	u8 bootloader_id[F34_BOOTLOADER_ID_LEN];
	int ret;

	ret = rmi_read_block(rmi_dev, fn->fd.query_base_addr,
			     bootloader_id, sizeof(bootloader_id));
	if (ret) {
		dev_err(&fn->dev, "%s: Reading bootloader ID failed: %d\n",
				__func__, ret);
		return ret;
	}

	rmi_dbg(RMI_DEBUG_FN, &fn->dev, "%s: writing bootloader id '%c%c'\n",
			__func__, bootloader_id[0], bootloader_id[1]);

	ret = rmi_write_block(rmi_dev,
			      fn->fd.data_base_addr + F34_BLOCK_DATA_OFFSET,
			      bootloader_id, sizeof(bootloader_id));
	if (ret) {
		dev_err(&fn->dev, "Failed to write bootloader ID: %d\n", ret);
		return ret;
	}

	return 0;
}

static int rmi_f34_command(struct f34_data *f34, u8 command,
			   unsigned int timeout, bool write_bl_id)
{
	struct rmi_function *fn = f34->fn;
	struct rmi_device *rmi_dev = fn->rmi_dev;
	int ret;

	if (write_bl_id) {
		ret = rmi_f34_write_bootloader_id(f34);
		if (ret)
			return ret;
	}

	init_completion(&f34->v5.cmd_done);

	ret = rmi_read(rmi_dev, f34->v5.ctrl_address, &f34->v5.status);
	if (ret) {
		dev_err(&f34->fn->dev,
			"%s: Failed to read cmd register: %d (command %#02x)\n",
			__func__, ret, command);
		return ret;
	}

	f34->v5.status |= command & 0x0f;

	ret = rmi_write(rmi_dev, f34->v5.ctrl_address, f34->v5.status);
	if (ret < 0) {
		dev_err(&f34->fn->dev,
			"Failed to write F34 command %#02x: %d\n",
			command, ret);
		return ret;
	}

	if (!wait_for_completion_timeout(&f34->v5.cmd_done,
				msecs_to_jiffies(timeout))) {

		ret = rmi_read(rmi_dev, f34->v5.ctrl_address, &f34->v5.status);
		if (ret) {
			dev_err(&f34->fn->dev,
				"%s: cmd %#02x timed out: %d\n",
				__func__, command, ret);
			return ret;
		}

		if (f34->v5.status & 0x7f) {
			dev_err(&f34->fn->dev,
				"%s: cmd %#02x timed out, status: %#02x\n",
				__func__, command, f34->v5.status);
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static irqreturn_t rmi_f34_attention(int irq, void *ctx)
{
	struct rmi_function *fn = ctx;
	struct f34_data *f34 = dev_get_drvdata(&fn->dev);
	int ret;
	u8 status;

	if (f34->bl_version == 6)
		return IRQ_HANDLED;

	if (f34->bl_version == 5) {
		ret = rmi_read(f34->fn->rmi_dev, f34->v5.ctrl_address,
			       &status);
		rmi_dbg(RMI_DEBUG_FN, &fn->dev, "%s: status: %#02x, ret: %d\n",
			__func__, status, ret);

		if (!ret && !(status & 0x7f))
			complete(&f34->v5.cmd_done);
	} else {
		ret = rmi_read_block(f34->fn->rmi_dev,
					f34->fn->fd.data_base_addr +
						V7_COMMAND_OFFSET,
					&status, sizeof(status));
		rmi_dbg(RMI_DEBUG_FN, &f34->fn->dev, "%s: cmd: %#02x, ret: %d\n",
			__func__, status, ret);

		if (!ret && status == CMD_V7_IDLE)
			complete(&f34->v7.cmd_done);
	}

	return IRQ_HANDLED;
}

static int rmi_f34_write_blocks(struct f34_data *f34, const void *data,
				int block_count, u8 command)
{
	struct rmi_function *fn = f34->fn;
	struct rmi_device *rmi_dev = fn->rmi_dev;
	u16 address = fn->fd.data_base_addr + F34_BLOCK_DATA_OFFSET;
	u8 start_address[] = { 0, 0 };
	int i;
	int ret;

	ret = rmi_write_block(rmi_dev, fn->fd.data_base_addr,
			      start_address, sizeof(start_address));
	if (ret) {
		dev_err(&fn->dev, "Failed to write initial zeros: %d\n", ret);
		return ret;
	}

	for (i = 0; i < block_count; i++) {
		ret = rmi_write_block(rmi_dev, address,
				      data, f34->v5.block_size);
		if (ret) {
			dev_err(&fn->dev,
				"failed to write block #%d: %d\n", i, ret);
			return ret;
		}

		ret = rmi_f34_command(f34, command, F34_IDLE_WAIT_MS, false);
		if (ret) {
			dev_err(&fn->dev,
				"Failed to write command for block #%d: %d\n",
				i, ret);
			return ret;
		}

		rmi_dbg(RMI_DEBUG_FN, &fn->dev, "wrote block %d of %d\n",
			i + 1, block_count);

		data += f34->v5.block_size;
		f34->update_progress += f34->v5.block_size;
		rmi_f34_report_progress(f34);
	}

	return 0;
}

static int rmi_f34_write_firmware(struct f34_data *f34, const void *data)
{
	return rmi_f34_write_blocks(f34, data, f34->v5.fw_blocks,
				    F34_WRITE_FW_BLOCK);
}

static int rmi_f34_write_config(struct f34_data *f34, const void *data)
{
	return rmi_f34_write_blocks(f34, data, f34->v5.config_blocks,
				    F34_WRITE_CONFIG_BLOCK);
}

static int rmi_f34_enable_flash(struct f34_data *f34)
{
	return rmi_f34_command(f34, F34_ENABLE_FLASH_PROG,
			       F34_ENABLE_WAIT_MS, true);
}

static int rmi_f34_flash_firmware(struct f34_data *f34,
				  const struct rmi_f34_firmware *syn_fw)
{
	struct rmi_function *fn = f34->fn;
	u32 image_size = le32_to_cpu(syn_fw->image_size);
	u32 config_size = le32_to_cpu(syn_fw->config_size);
	int ret;

	f34->update_progress = 0;
	f34->update_size = image_size + config_size;

	if (image_size) {
		dev_info(&fn->dev, "Erasing firmware...\n");
		ret = rmi_f34_command(f34, F34_ERASE_ALL,
				      F34_ERASE_WAIT_MS, true);
		if (ret)
			return ret;

		dev_info(&fn->dev, "Writing firmware (%d bytes)...\n",
			 image_size);
		ret = rmi_f34_write_firmware(f34, syn_fw->data);
		if (ret)
			return ret;
	}

	if (config_size) {
		/*
		 * We only need to erase config if we haven't updated
		 * firmware.
		 */
		if (!image_size) {
			dev_info(&fn->dev, "Erasing config...\n");
			ret = rmi_f34_command(f34, F34_ERASE_CONFIG,
					      F34_ERASE_WAIT_MS, true);
			if (ret)
				return ret;
		}

		dev_info(&fn->dev, "Writing config (%d bytes)...\n",
			 config_size);
		ret = rmi_f34_write_config(f34, &syn_fw->data[image_size]);
		if (ret)
			return ret;
	}

	return 0;
}

static int rmi_f34_update_firmware(struct f34_data *f34,
				   const struct firmware *fw)
{
	const struct rmi_f34_firmware *syn_fw =
				(const struct rmi_f34_firmware *)fw->data;
	u32 image_size = le32_to_cpu(syn_fw->image_size);
	u32 config_size = le32_to_cpu(syn_fw->config_size);

	BUILD_BUG_ON(offsetof(struct rmi_f34_firmware, data) !=
			F34_FW_IMAGE_OFFSET);

	rmi_dbg(RMI_DEBUG_FN, &f34->fn->dev,
		"FW size:%zd, checksum:%08x, image_size:%d, config_size:%d\n",
		fw->size,
		le32_to_cpu(syn_fw->checksum),
		image_size, config_size);

	rmi_dbg(RMI_DEBUG_FN, &f34->fn->dev,
		"FW bootloader_id:%02x, product_id:%.*s, info: %02x%02x\n",
		syn_fw->bootloader_version,
		(int)sizeof(syn_fw->product_id), syn_fw->product_id,
		syn_fw->product_info[0], syn_fw->product_info[1]);

	if (image_size && image_size != f34->v5.fw_blocks * f34->v5.block_size) {
		dev_err(&f34->fn->dev,
			"Bad firmware image: fw size %d, expected %d\n",
			image_size, f34->v5.fw_blocks * f34->v5.block_size);
		return -EILSEQ;
	}

	if (config_size &&
	    config_size != f34->v5.config_blocks * f34->v5.block_size) {
		dev_err(&f34->fn->dev,
			"Bad firmware image: config size %d, expected %d\n",
			config_size,
			f34->v5.config_blocks * f34->v5.block_size);
		return -EILSEQ;
	}

	if (image_size && !config_size) {
		dev_err(&f34->fn->dev, "Bad firmware image: no config data\n");
		return -EILSEQ;
	}

	dev_info(&f34->fn->dev, "Firmware image OK\n");

	guard(mutex)(&f34->v5.flash_mutex);
	return rmi_f34_flash_firmware(f34, syn_fw);
}

static ssize_t rmi_driver_bootloader_id_show(struct device *dev,
					     struct device_attribute *dattr,
					     char *buf)
{
	struct rmi_driver_data *data = dev_get_drvdata(dev);
	struct rmi_function *fn;
	struct f34_data *f34;

	if (!device_trylock(dev))
		return -EBUSY;
	struct device *locked __free(device_unlock) = dev;
	fn = data->f34_container;
	if (!fn)
		return -ENODEV;
	if (!device_trylock(&fn->dev))
		return -EBUSY;
	struct device *child __free(device_unlock) = &fn->dev;

	f34 = dev_get_drvdata(&fn->dev);
	if (!f34)
		return -ENODEV;

	if (f34->bl_version == 5 || f34->bl_version == 6)
		return sysfs_emit(buf, "%c%c\n",
				  f34->bootloader_id[0],
				  f34->bootloader_id[1]);
	else
		return sysfs_emit(buf, "V%d.%d\n",
				  f34->bootloader_id[1],
				  f34->bootloader_id[0]);
}

static DEVICE_ATTR(bootloader_id, 0444, rmi_driver_bootloader_id_show, NULL);

static ssize_t rmi_driver_configuration_id_show(struct device *dev,
						struct device_attribute *dattr,
						char *buf)
{
	struct rmi_driver_data *data = dev_get_drvdata(dev);
	struct rmi_function *fn;
	struct f34_data *f34;

	if (!device_trylock(dev))
		return -EBUSY;
	struct device *locked __free(device_unlock) = dev;
	fn = data->f34_container;
	if (!fn)
		return -ENODEV;
	if (!device_trylock(&fn->dev))
		return -EBUSY;
	struct device *child __free(device_unlock) = &fn->dev;

	f34 = dev_get_drvdata(&fn->dev);
	if (!f34)
		return -ENODEV;


	return sysfs_emit(buf, "%s\n", f34->configuration_id);
}

static DEVICE_ATTR(configuration_id, 0444,
		   rmi_driver_configuration_id_show, NULL);

static int rmi_firmware_update(struct rmi_driver_data *data,
			       const struct firmware *fw)
{
	struct rmi_device *rmi_dev = data->rmi_dev;
	struct device *dev = &rmi_dev->dev;
	struct f34_data *f34;
	int ret, flash_ret;

	if (!data->f34_container) {
		dev_warn(dev, "%s: No F34 present!\n", __func__);
		return -ENODEV;
	}

	f34 = dev_get_drvdata(&data->f34_container->dev);
	if (!f34) {
		dev_warn(dev, "%s: No valid F34 present!\n", __func__);
		return -ENODEV;
	}

	if (f34->bl_version >= 7) {
		if (data->pdt_props & HAS_BSR) {
			dev_err(dev, "%s: LTS not supported\n", __func__);
			return -ENODEV;
		}
	} else if (f34->bl_version == 6) {
		return -EOPNOTSUPP;
	} else if (f34->bl_version != 5) {
		dev_warn(dev, "F34 V%d not supported!\n",
			 data->f34_container->fd.function_version);
		return -ENODEV;
	}

	/* Enter flash mode */
	if (f34->bl_version >= 7)
		ret = rmi_f34v7_start_reflash(f34, fw);
	else
		ret = rmi_f34_enable_flash(f34);
	if (ret)
		return ret;

	rmi_disable_irq(rmi_dev, false);

	/* Tear down functions and re-probe */
	rmi_free_function_list(rmi_dev);

	ret = rmi_probe_interrupts(data);
	if (ret)
		goto restore;

	ret = rmi_init_functions(data);
	if (ret)
		goto restore;

	if (!data->bootloader_mode || !data->f34_container) {
		dev_warn(dev, "%s: No F34 present or not in bootloader!\n",
				__func__);
		ret = -EINVAL;
		goto restore;
	}

	rmi_enable_irq(rmi_dev, false);

	f34 = dev_get_drvdata(&data->f34_container->dev);

	if (!f34) {
		ret = -ENODEV;
		goto restore;
	}

	if (f34->bl_version == 6) {
		ret = -EOPNOTSUPP;
		goto restore;
	}

	/* Perform firmware update */
	if (f34->bl_version >= 7)
		ret = rmi_f34v7_do_reflash(f34, fw);
	else
		ret = rmi_f34_update_firmware(f34, fw);

restore:
	/* Even a failed bootloader probe must try to restore normal input. */
	flash_ret = ret;
	if (ret)
		dev_err(dev, "Firmware update failed, status: %d\n", ret);

	rmi_disable_irq(rmi_dev, false);
	rmi_free_function_list(rmi_dev);

	ret = rmi_scan_pdt(rmi_dev, NULL, rmi_initial_reset);
	if (ret < 0) {
		dev_warn(dev, "RMI reset failed: %d\n", ret);
		if (!flash_ret)
			flash_ret = ret;
	}

	ret = rmi_probe_interrupts(data);
	if (ret)
		return flash_ret ?: ret;

	ret = rmi_init_functions(data);
	if (ret)
		return flash_ret ?: ret;

	rmi_enable_irq(rmi_dev, false);
	ret = rmi_enable_sensor(rmi_dev);
	if (!ret && data->bootloader_mode)
		ret = -EIO;

	return flash_ret ?: ret;
}

static ssize_t rmi_driver_update_fw_store(struct device *dev,
					  struct device_attribute *dattr,
					  const char *buf, size_t count)
{
	struct rmi_driver_data *data = dev_get_drvdata(dev);
	char fw_name[NAME_MAX];
	size_t copy_count = count;
	int error;

	if (count == 0 || count >= NAME_MAX)
		return -EINVAL;

	if (buf[count - 1] == '\0' || buf[count - 1] == '\n')
		copy_count -= 1;

	memcpy(fw_name, buf, copy_count);
	fw_name[copy_count] = '\0';

	const struct firmware *fw __free(firmware) = NULL;
	error = request_firmware(&fw, fw_name, dev);
	if (error)
		return error;

	/* Exclude panel power transitions, concurrent updates and removal. */
	if (!device_trylock(dev))
		return -EBUSY;
	if (!READ_ONCE(data->enabled)) {
		device_unlock(dev);
		return -EHOSTDOWN;
	}
	dev_info(dev, "Flashing %s\n", fw_name);
	WRITE_ONCE(data->fw_update_status, 0);
	error = rmi_firmware_update(data, fw);
	WRITE_ONCE(data->fw_update_status, error);
	device_unlock(dev);
	if (error)
		return error;

	return count;
}

static DEVICE_ATTR(update_fw, 0200, NULL, rmi_driver_update_fw_store);

static ssize_t rmi_driver_update_fw_status_show(struct device *dev,
						struct device_attribute *dattr,
						char *buf)
{
	struct rmi_driver_data *data = dev_get_drvdata(dev);

	/* F34 is replaced twice while the update is running. */
	return sysfs_emit(buf, "%d\n", READ_ONCE(data->fw_update_status));
}

static DEVICE_ATTR(update_fw_status, 0444,
		   rmi_driver_update_fw_status_show, NULL);

static struct attribute *rmi_firmware_attrs[] = {
	&dev_attr_bootloader_id.attr,
	&dev_attr_configuration_id.attr,
	&dev_attr_update_fw.attr,
	&dev_attr_update_fw_status.attr,
	NULL
};

static umode_t rmi_firmware_visible(struct kobject *kobj,
				    struct attribute *attr, int index)
{
	struct rmi_driver_data *data = dev_get_drvdata(kobj_to_dev(kobj));

	/* The Osborn version 1 handler exposes queries, never flashing. */
	if (attr == &dev_attr_update_fw.attr && data->f34_container &&
	    data->f34_container->fd.function_version == 1 &&
	    of_machine_is_compatible("smartisan,osborn"))
		return 0;

	return attr->mode;
}

static const struct attribute_group rmi_firmware_attr_group = {
	.is_visible = rmi_firmware_visible,
	.attrs = rmi_firmware_attrs,
};

static int rmi_f34v5_probe(struct f34_data *f34)
{
	struct rmi_function *fn = f34->fn;
	u8 f34_queries[9];
	bool has_config_id;
	int error;

	f34->bl_version = 5;

	error = rmi_read_block(fn->rmi_dev, fn->fd.query_base_addr,
			       f34_queries, sizeof(f34_queries));
	if (error) {
		dev_err(&fn->dev, "%s: Failed to query properties\n",
			__func__);
		return error;
	}

	snprintf(f34->bootloader_id, sizeof(f34->bootloader_id),
		 "%c%c", f34_queries[0], f34_queries[1]);

	mutex_init(&f34->v5.flash_mutex);
	init_completion(&f34->v5.cmd_done);

	f34->v5.block_size = get_unaligned_le16(&f34_queries[3]);
	f34->v5.fw_blocks = get_unaligned_le16(&f34_queries[5]);
	f34->v5.config_blocks = get_unaligned_le16(&f34_queries[7]);
	f34->v5.ctrl_address = fn->fd.data_base_addr + F34_BLOCK_DATA_OFFSET +
		f34->v5.block_size;
	has_config_id = f34_queries[2] & (1 << 2);

	rmi_dbg(RMI_DEBUG_FN, &fn->dev, "Bootloader ID: %s\n",
		f34->bootloader_id);
	rmi_dbg(RMI_DEBUG_FN, &fn->dev, "Block size: %d\n",
		f34->v5.block_size);
	rmi_dbg(RMI_DEBUG_FN, &fn->dev, "FW blocks: %d\n",
		f34->v5.fw_blocks);
	rmi_dbg(RMI_DEBUG_FN, &fn->dev, "CFG blocks: %d\n",
		f34->v5.config_blocks);

	if (has_config_id) {
		error = rmi_read_block(fn->rmi_dev, fn->fd.control_base_addr,
				       f34_queries, sizeof(f34_queries));
		if (error) {
			dev_err(&fn->dev, "Failed to read F34 config ID\n");
			return error;
		}

		snprintf(f34->configuration_id, sizeof(f34->configuration_id),
			 "%02x%02x%02x%02x",
			 f34_queries[0], f34_queries[1],
			 f34_queries[2], f34_queries[3]);

		rmi_dbg(RMI_DEBUG_FN, &fn->dev, "Configuration ID: %s\n",
			f34->configuration_id);
	}

	return 0;
}

/* Version 1 uses the v6 register layout, not the v7 partition table.
 * This path exposes queries only. Firmware writes require a v6 TDDI
 * sequencer that also handles the panel configuration.
 */
static int rmi_f34v6_probe(struct f34_data *f34)
{
	struct rmi_function *fn = f34->fn;
	struct rmi_device *rmi = fn->rmi_dev;
	struct f34v5_data *v6 = &f34->v5;
	u16 base = fn->fd.query_base_addr;
	u8 props, buf[10];
	int ret, off = 4, len = 4;

	f34->bl_version = 6;
	ret = rmi_read_block(rmi, base, f34->bootloader_id, 2);
	if (ret)
		return ret;
	ret = rmi_read_block(rmi, base + 2, buf, 2);
	if (ret)
		return ret;
	v6->block_size = get_unaligned_le16(buf);
	if (!v6->block_size)
		return -EINVAL;

	ret = rmi_read(rmi, base + 1, &props);
	if (ret)
		return ret;
	if (props & BIT(3))
		len += 2;
	if (props & BIT(4))
		len += 2;
	if (props & BIT(5))
		len += 2;
	ret = rmi_read_block(rmi, base + 3, buf, len);
	if (ret)
		return ret;
	v6->fw_blocks = get_unaligned_le16(buf);
	v6->config_blocks = get_unaligned_le16(buf + 2);
	if (props & BIT(3)) {
		v6->pm_blocks = get_unaligned_le16(buf + off);
		off += 2;
	}
	if (props & BIT(4)) {
		v6->bl_blocks = get_unaligned_le16(buf + off);
		off += 2;
	}
	if (props & BIT(5))
		v6->display_blocks = get_unaligned_le16(buf + off);

	if (props & BIT(7)) {
		/* V6 uses one query index per two-byte count. Only advertised
		 * entries consume an index. Bits 1 and 2 have no size field.
		 */
		u16 * const counts[] = {
			&v6->guest_blocks, NULL, NULL, &v6->force_blocks,
			&v6->lockdown_blocks, &v6->lcm_blocks, &v6->oem_blocks,
		};
		unsigned int bit;
		u16 query = base + 5;

		ret = rmi_read(rmi, base + 4, &props);
		if (ret)
			return ret;
		for (bit = 0; bit < ARRAY_SIZE(counts); bit++) {
			if (!counts[bit] || !(props & BIT(bit)))
				continue;
			ret = rmi_read_block(rmi, query++, buf, 2);
			if (ret)
				return ret;
			*counts[bit] = get_unaligned_le16(buf);
		}
	}

	/* DSX reads the four control bytes even without has_config_id. */
	ret = rmi_read_block(rmi, fn->fd.control_base_addr, buf, 4);
	if (ret)
		return ret;
	v6->config_id_last = buf[3];
	snprintf(f34->configuration_id, sizeof(f34->configuration_id),
		 "%02x%02x%02x%02x", buf[0], buf[1], buf[2], buf[3]);
	return 0;
}

static int rmi_f34_probe(struct rmi_function *fn)
{
	struct f34_data *f34;
	u8 version = fn->fd.function_version;
	int error;

	f34 = devm_kzalloc(&fn->dev, sizeof(struct f34_data), GFP_KERNEL);
	if (!f34)
		return -ENOMEM;

	f34->fn = fn;

	if (!version)
		error = rmi_f34v5_probe(f34);
	else if (version == 1 && of_machine_is_compatible("smartisan,osborn"))
		error = rmi_f34v6_probe(f34);
	else
		error = rmi_f34v7_probe(f34);
	if (error)
		return error;

	dev_set_drvdata(&fn->dev, f34);

	return 0;
}

static ssize_t osborn_f34_show(struct device *dev, struct device_attribute *attr,
			       char *buf);

static DEVICE_ATTR(config_id, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(blocksize, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(fwblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(configblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(permconfigblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(blconfigblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(dispconfigblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(guestcodeblockcount, 0444, osborn_f34_show, NULL);
static DEVICE_ATTR(uppblockcount, 0444, osborn_f34_show, NULL);

static ssize_t osborn_f34_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct device *parent = dev->parent;
	struct rmi_driver_data *data;
	struct f34_data *f34;
	ssize_t ret = -ENODEV;

	if (!device_trylock(parent))
		return -EBUSY;
	data = dev_get_drvdata(parent);
	if (!data || !data->f34_container)
		goto out;
	if (!device_trylock(&data->f34_container->dev)) {
		ret = -EBUSY;
		goto out;
	}
	f34 = dev_get_drvdata(&data->f34_container->dev);
	if (!f34 || f34->bl_version != 6)
		goto unlock_fn;

	if (attr == &dev_attr_config_id)
		ret = sysfs_emit(buf, "%x\n", f34->v5.config_id_last);
	else if (attr == &dev_attr_blocksize)
		ret = sysfs_emit(buf, "%u\n", f34->v5.block_size);
	else if (attr == &dev_attr_fwblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.fw_blocks);
	else if (attr == &dev_attr_configblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.config_blocks);
	else if (attr == &dev_attr_permconfigblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.pm_blocks);
	else if (attr == &dev_attr_blconfigblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.bl_blocks);
	else if (attr == &dev_attr_dispconfigblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.display_blocks);
	else if (attr == &dev_attr_guestcodeblockcount)
		ret = sysfs_emit(buf, "%u\n", f34->v5.guest_blocks);
	else if (attr == &dev_attr_uppblockcount)
		/* Utility parameters exist only in the later partition map. */
		ret = sysfs_emit(buf, "0\n");
unlock_fn:
	device_unlock(&data->f34_container->dev);
out:
	device_unlock(parent);
	return ret;
}

static struct attribute *osborn_f34_attrs[] = {
	&dev_attr_config_id.attr,
	&dev_attr_blocksize.attr,
	&dev_attr_fwblockcount.attr,
	&dev_attr_configblockcount.attr,
	&dev_attr_permconfigblockcount.attr,
	&dev_attr_blconfigblockcount.attr,
	&dev_attr_dispconfigblockcount.attr,
	&dev_attr_guestcodeblockcount.attr,
	&dev_attr_uppblockcount.attr,
	NULL
};
ATTRIBUTE_GROUPS(osborn_f34);

static bool osborn_f34_input(struct rmi_device *rmi_dev)
{
	return !rmi_dev->xport->input && of_machine_is_compatible("smartisan,osborn") &&
	       of_device_is_compatible(rmi_dev->xport->dev->of_node, "syna,rmi4-i2c");
}

int rmi_f34_create_sysfs(struct rmi_device *rmi_dev)
{
	struct rmi_driver_data *data = dev_get_drvdata(&rmi_dev->dev);
	int ret;

	data->fw_update_status = data->f34_container &&
		dev_get_drvdata(&data->f34_container->dev) ? 0 : -ENODEV;
	ret = sysfs_create_group(&rmi_dev->dev.kobj, &rmi_firmware_attr_group);
	if (ret || !osborn_f34_input(rmi_dev))
		return ret;

	ret = sysfs_create_groups(&data->input->dev.kobj, osborn_f34_groups);
	if (ret)
		sysfs_remove_group(&rmi_dev->dev.kobj, &rmi_firmware_attr_group);
	return ret;
}

void rmi_f34_remove_sysfs(struct rmi_device *rmi_dev)
{
	struct rmi_driver_data *data = dev_get_drvdata(&rmi_dev->dev);

	if (osborn_f34_input(rmi_dev))
		sysfs_remove_groups(&data->input->dev.kobj, osborn_f34_groups);
	sysfs_remove_group(&rmi_dev->dev.kobj, &rmi_firmware_attr_group);
}

struct rmi_function_handler rmi_f34_handler = {
	.driver = {
		.name = "rmi4_f34",
	},
	.func = 0x34,
	.probe = rmi_f34_probe,
	.attention = rmi_f34_attention,
};
