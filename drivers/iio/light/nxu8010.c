// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 NXU8010 RGBW color sensor. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

struct nxu8010 {
	struct i2c_client *client;
	struct regulator_bulk_data supplies[2];
	struct mutex lock;
	u16 channels[4];
	unsigned long valid_until;
	bool valid;
};

/* OS105 conversion settings from its original NXU8010 driver. */
static const u8 nxu8010_init[][2] = {
	{ 0x01, 0x08 }, { 0x00, 0x02 }, { 0x02, 0x00 }, { 0x03, 0x70 },
	{ 0x04, 0x28 }, { 0x05, 0x00 }, { 0x06, 0x40 }, { 0x07, 0x0a },
	{ 0x30, 0x0c }, { 0x31, 0x00 }, { 0x32, 0x00 }, { 0x33, 0x00 },
	{ 0x08, 0x08 }, { 0x09, 0x18 }, { 0x0a, 0x00 }, { 0x0b, 0x00 },
	{ 0x0c, 0x00 }, { 0x0d, 0x00 }, { 0x0e, 0x08 }, { 0x0f, 0x18 },
	{ 0x10, 0x00 }, { 0x11, 0x00 }, { 0x12, 0x00 }, { 0x13, 0x00 },
	{ 0x14, 0x08 }, { 0x15, 0x18 }, { 0x16, 0x00 }, { 0x17, 0x00 },
	{ 0x18, 0x00 }, { 0x19, 0x00 }, { 0x1a, 0x08 }, { 0x1b, 0x18 },
	{ 0x1c, 0x00 }, { 0x1d, 0x00 }, { 0x1e, 0x00 }, { 0x1f, 0x00 },
	{ 0x35, 0x15 }, { 0x50, 0x01 }, { 0x51, 0x23 }, { 0x52, 0x45 },
	{ 0x53, 0x67 }, { 0x54, 0x89 }, { 0x55, 0xab }, { 0x56, 0xcd },
	{ 0x57, 0xef }, { 0x41, 0x00 }, { 0x40, 0x01 }, { 0x01, 0x04 },
	{ 0x34, 0x00 }, { 0x00, 0x22 }, { 0x00, 0x02 }, { 0x07, 0x0a },
	{ 0x08, 0x08 }, { 0x0e, 0x08 }, { 0x14, 0x08 }, { 0x1a, 0x08 },
	{ 0x34, 0x03 },
};

static int nxu8010_sample(struct nxu8010 *sensor)
{
	struct i2c_client *client = sensor->client;
	u16 channels[4];
	int i, ret, power_ret;
	u8 reg;

	ret = regulator_bulk_enable(ARRAY_SIZE(sensor->supplies), sensor->supplies);
	if (ret)
		return ret;
	msleep(20);
	for (i = 0; i < ARRAY_SIZE(nxu8010_init); i++) {
		reg = nxu8010_init[i][0];
		ret = i2c_master_send(client, nxu8010_init[i], 2);
		if (ret != 2) {
			ret = ret < 0 ? ret : -EIO;
			goto xfer_error;
		}
	}

	msleep(500);
	for (i = 0; i < ARRAY_SIZE(channels); i++) {
		u8 sample[2];

		reg = 0x20 + 2 * i;

		ret = i2c_master_send(client, &reg, 1);
		if (ret != 1) {
			ret = ret < 0 ? ret : -EIO;
			goto xfer_error;
		}
		ret = i2c_master_recv(client, sample, sizeof(sample));
		if (ret != sizeof(sample)) {
			ret = ret < 0 ? ret : -EIO;
			goto xfer_error;
		}
		channels[i] = get_unaligned_le16(sample);
	}
	memcpy(sensor->channels, channels, sizeof(channels));
	ret = 0;
	sensor->valid = true;
	sensor->valid_until = jiffies + HZ / 2;

	goto power_down;

xfer_error:
	dev_err_ratelimited(&client->dev, "transfer at register %#02x failed: %d\n",
			    reg, ret);
power_down:
	power_ret = regulator_bulk_disable(ARRAY_SIZE(sensor->supplies), sensor->supplies);
	return ret ? ret : power_ret;
}

static int nxu8010_read_raw(struct iio_dev *indio_dev,
			    const struct iio_chan_spec *chan,
			    int *val, int *val2, long mask)
{
	struct nxu8010 *sensor = iio_priv(indio_dev);
	int ret = 0;

	mutex_lock(&sensor->lock);
	if (!sensor->valid || time_after_eq(jiffies, sensor->valid_until)) {
		sensor->valid = false;
		ret = nxu8010_sample(sensor);
	}
	if (!ret)
		*val = sensor->channels[chan->address];
	mutex_unlock(&sensor->lock);
	return ret ? ret : IIO_VAL_INT;
}

#define NXU_CHANNEL(_modifier, _index) {			\
	.type = IIO_INTENSITY, .modified = 1,			\
	.channel2 = IIO_MOD_LIGHT_ ## _modifier,		\
	.address = _index, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
}

static const struct iio_chan_spec nxu8010_channels[] = {
	NXU_CHANNEL(RED, 0), NXU_CHANNEL(GREEN, 1),
	NXU_CHANNEL(BLUE, 2), NXU_CHANNEL(CLEAR, 3),
};

static const struct iio_info nxu8010_info = {
	.read_raw = nxu8010_read_raw,
};

static int nxu8010_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct nxu8010 *sensor;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*sensor));
	if (!indio_dev)
		return -ENOMEM;
	sensor = iio_priv(indio_dev);
	sensor->client = client;
	sensor->supplies[0].supply = "vdd";
	sensor->supplies[1].supply = "vddio";
	ret = devm_regulator_bulk_get(&client->dev, ARRAY_SIZE(sensor->supplies),
				      sensor->supplies);
	if (ret)
		return dev_err_probe(&client->dev, ret, "supplies\n");
	mutex_init(&sensor->lock);
	indio_dev->name = "nxu8010";
	indio_dev->info = &nxu8010_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = nxu8010_channels;
	indio_dev->num_channels = ARRAY_SIZE(nxu8010_channels);
	return devm_iio_device_register(&client->dev, indio_dev);
}

static const struct of_device_id nxu8010_of_match[] = {
	{ .compatible = "nxu8010" },
	{}
};
MODULE_DEVICE_TABLE(of, nxu8010_of_match);

static struct i2c_driver nxu8010_driver = {
	.driver = { .name = "nxu8010", .of_match_table = nxu8010_of_match },
	.probe = nxu8010_probe,
};
module_i2c_driver(nxu8010_driver);

MODULE_DESCRIPTION("NXU8010 RGBW color sensor");
MODULE_LICENSE("GPL");
