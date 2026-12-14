// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan OS105 NXU8010 RGBW color sensor. */
#include <linux/delay.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

/* Stock /dev/nxu8010_dev ABI has swapped _IOR sizes: data ioctl
 * encodes one byte but actually copies four signed 16-bit values, and
 * chipid encodes the RGBW struct but copies a single byte.
 */
struct nxu8010_rgbw {
	s16 red, green, blue, white;
};
#define NXU_IOCTL_INIT _IO('n', 0x01)
#define NXU_IOCTL_DATA _IOR('n', 0x02, u8)
#define NXU_IOCTL_CHIPID _IOR('n', 0x03, struct nxu8010_rgbw)
#define NXU_RETRIES 3
#define NXU_VDD_UV 2800000

struct nxu8010 {
	struct i2c_client *client;
	struct regulator *vdd;
	struct mutex lock;
	struct kref ref;
	struct miscdevice misc;
	u16 channels[4];
	unsigned long valid_until;
	unsigned int users;
	u8 reg_address;
	bool valid, powered, manual, dead;
	bool vdd_vote;
};

/* Single original board sensor exposes platform driver attributes. */
static DEFINE_MUTEX(nxu_legacy_lock);
static struct nxu8010 *nxu_legacy;
static void nxu_free(struct kref *ref)
{
	kfree(container_of(ref, struct nxu8010, ref));
}
static void nxu_put(void *data)
{
	struct nxu8010 *sensor = data;

	kref_put(&sensor->ref, nxu_free);
}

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

/* Hardware helpers; caller serialises every operation with sensor->lock. */
static int nxu_write(struct nxu8010 *sensor, u8 address, u8 value)
{
	u8 buf[] = {address, value};
	int ret = i2c_master_send(sensor->client, buf, sizeof(buf));

	return ret == sizeof(buf) ? 0 : (ret < 0 ? ret : -EIO);
}

static int nxu_read(struct nxu8010 *sensor, u8 address, u8 *buf, size_t len)
{
	int ret = i2c_master_send(sensor->client, &address, 1);

	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	ret = i2c_master_recv(sensor->client, buf, len);
	return ret == len ? 0 : (ret < 0 ? ret : -EIO);
}

/* Called with sensor->lock held, independently of the VDD enable state. */
static int nxu_release_vdd_vote(struct nxu8010 *sensor)
{
	int ret;

	if (!sensor->vdd_vote)
		return 0;
	ret = regulator_set_voltage(sensor->vdd, 0, INT_MAX);
	if (!ret)
		sensor->vdd_vote = false;
	return ret;
}

static int nxu_power_on(struct nxu8010 *sensor)
{
	int ret;

	if (sensor->powered)
		return 0;
	/* PM660L L3 is shared; only vote for the stock 2.8V while active. */
	ret = regulator_set_voltage(sensor->vdd, NXU_VDD_UV, NXU_VDD_UV);
	if (ret)
		return ret;
	sensor->vdd_vote = true;
	ret = regulator_enable(sensor->vdd);
	if (ret) {
		nxu_release_vdd_vote(sensor);
		return ret;
	}
	sensor->powered = true;
	msleep(20);
	return 0;
}

static int nxu_power_off(struct nxu8010 *sensor)
{
	int ret;

	sensor->valid = false;
	if (sensor->powered) {
		ret = regulator_disable(sensor->vdd);
		if (ret)
			return ret;
		sensor->powered = false;
	}
	return nxu_release_vdd_vote(sensor);
}

static void nxu_power_cleanup(void *data)
{
	struct nxu8010 *sensor = data;
	int ret;

	guard(mutex)(&sensor->lock);
	sensor->dead = true;
	ret = nxu_power_off(sensor);
	if (ret)
		dev_warn(&sensor->client->dev, "NXU supply cleanup: %d\n", ret);
}

static int nxu_init_regs(struct nxu8010 *sensor)
{
	int i, ret;

	if (!sensor->powered)
		return -EHOSTDOWN;
	sensor->valid = false;
	for (i = 0; i < ARRAY_SIZE(nxu8010_init); i++) {
		ret = nxu_write(sensor, nxu8010_init[i][0], nxu8010_init[i][1]);
		if (ret)
			return ret;
	}
	return 0;
}

static int nxu_begin(struct nxu8010 *sensor)
{
	int i, ret, off;

	for (i = 0; i < NXU_RETRIES; i++) {
		ret = nxu_power_on(sensor);
		if (ret)
			continue;
		ret = nxu_init_regs(sensor);
		if (!ret)
			return 0;
		off = nxu_power_off(sensor);
		if (off)
			return off;
	}
	return ret;
}

static int nxu_level(struct nxu8010 *sensor, unsigned int level)
{
	u8 regs[] = {0x08, 0x0e, 0x14, 0x1a};
	u8 gain, time;
	int i, ret;

	if (level != 1 && level != 2)
		return -EINVAL;
	if (!sensor->powered)
		return -EHOSTDOWN;
	sensor->valid = false;
	gain = level == 1 ? 0x08 : 0x05;
	time = level == 1 ? 0x0a : 0x05;
	ret = nxu_write(sensor, 0x34, 0x00);
	if (!ret)
		ret = nxu_write(sensor, 0x00, 0x22);
	if (!ret)
		ret = nxu_write(sensor, 0x00, 0x02);
	if (!ret)
		ret = nxu_write(sensor, 0x07, time);
	for (i = 0; !ret && i < ARRAY_SIZE(regs); i++)
		ret = nxu_write(sensor, regs[i], gain);
	if (!ret)
		ret = nxu_write(sensor, 0x34, 0x03);
	return ret;
}

static int nxu_read_channels(struct nxu8010 *sensor, int values[4], bool paired)
{
	int i, ret, error = 0;

	for (i = 0; i < 4; i++) {
		u8 reg = 0x20 + i * 2, buf[2];

		if (!sensor->powered) {
			ret = -EHOSTDOWN;
		} else if (paired) {
			ret = nxu_read(sensor, reg, buf, 2);
		} else {
			/* Exact single-byte sequence used by the original HAL. */
			ret = nxu_read(sensor, reg, buf, 1);
			if (!ret)
				ret = nxu_read(sensor, reg + 1, buf + 1, 1);
		}
		if (ret) {
			values[i] = -1;
			if (!error)
				error = ret;
		} else {
			values[i] = get_unaligned_le16(buf);
		}
	}
	return error;
}

static bool nxu_factory_nonzero(const int values[4])
{
	return values[0] > 0 && values[1] > 0 &&
	       values[2] > 0 && values[3] > 0;
}

/* Original values: up to 3 power/initialise/sample attempts, 500ms
 * conversion latency, non-zero channel requirement. Do not impose that
 * factory-test filter on IIO/raw ioctl (dark readings may legitimately be 0).
 */
static int nxu_measure(struct nxu8010 *sensor, int values[4], bool factory)
{
	int i, ret, off;
	bool was_powered = sensor->powered;

	if (was_powered) {
		ret = nxu_read_channels(sensor, values, !factory);
		if (!ret && factory && !nxu_factory_nonzero(values))
			ret = -ENODATA;
		return ret;
	}
	for (i = 0; i < NXU_RETRIES; i++) {
		ret = nxu_power_on(sensor);
		if (ret)
			continue;
		ret = nxu_init_regs(sensor);
		if (!ret) {
			msleep(500);
			ret = nxu_read_channels(sensor, values, !factory);
			if (!ret && factory && !nxu_factory_nonzero(values))
				ret = -ENODATA;
		}
		off = nxu_power_off(sensor);
		if (off)
			return off;
		if (!ret)
			return 0;
	}
	return ret;
}

static int nxu8010_read_raw(struct iio_dev *indio_dev,
			    const struct iio_chan_spec *chan,
			    int *val, int *val2, long mask)
{
	struct nxu8010 *sensor = *(struct nxu8010 **)iio_priv(indio_dev);
	int values[4], i, ret = 0;

	guard(mutex)(&sensor->lock);
	if (sensor->dead)
		return -ENODEV;
	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;
	if (!sensor->valid || time_after_eq(jiffies, sensor->valid_until)) {
		sensor->valid = false;
		ret = nxu_measure(sensor, values, false);
		if (ret)
			return ret;
		for (i = 0; i < 4; i++)
			sensor->channels[i] = values[i];
		sensor->valid = true;
		sensor->valid_until = jiffies + HZ / 2;
	}
	*val = sensor->channels[chan->address];
	return IIO_VAL_INT;
}

static int nxu_open(struct inode *inode, struct file *file)
{
	struct nxu8010 *sensor = container_of(file->private_data, struct nxu8010, misc);

	guard(mutex)(&sensor->lock);
	if (sensor->dead)
		return -ENODEV;
	kref_get(&sensor->ref);
	sensor->users++;
	file->private_data = sensor;
	return nonseekable_open(inode, file);
}

static int nxu_release(struct inode *inode, struct file *file)
{
	struct nxu8010 *sensor = file->private_data;

	scoped_guard(mutex, &sensor->lock) {
		if (!--sensor->users && !sensor->dead && !sensor->manual)
			nxu_power_off(sensor);
	}
	nxu_put(sensor);
	return 0;
}

static int nxu_chipid(struct nxu8010 *sensor, u8 *id)
{
	bool temporary = !sensor->powered;
	int ret, off;

	if (temporary) {
		ret = nxu_begin(sensor);
		if (ret)
			return ret;
	}
	ret = nxu_read(sensor, 0x2a, id, 1);
	if (temporary) {
		off = nxu_power_off(sensor);
		if (off && !ret)
			ret = off;
	}
	return ret;
}

static long nxu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct nxu8010 *sensor = file->private_data;
	void __user *user = (void __user *)arg;
	struct nxu8010_rgbw rgbw;
	int values[4], ret;
	u8 id;

	guard(mutex)(&sensor->lock);
	if (sensor->dead)
		return -ENODEV;
	switch (cmd) {
	case NXU_IOCTL_INIT:
		ret = nxu_begin(sensor);
		if (!ret)
			msleep(500);
		return ret;
	case NXU_IOCTL_DATA:
		ret = sensor->powered ? nxu_read_channels(sensor, values, false) :
					nxu_measure(sensor, values, false);
		if (ret)
			return ret;
		rgbw = (struct nxu8010_rgbw) {
			.red = values[0], .green = values[1],
			.blue = values[2], .white = values[3],
		};
		return copy_to_user(user, &rgbw, sizeof(rgbw)) ? -EFAULT : 0;
	case NXU_IOCTL_CHIPID:
		ret = nxu_chipid(sensor, &id);
		if (ret)
			return ret;
		return copy_to_user(user, &id, sizeof(id)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations nxu_fops = {
	.owner = THIS_MODULE, .open = nxu_open, .release = nxu_release,
	.unlocked_ioctl = nxu_ioctl, .compat_ioctl = compat_ptr_ioctl,
};

enum nxu_attr {
	NXU_REG, NXU_REGVALUE, NXU_LEVEL1, NXU_LEVEL2, NXU_VALUES, NXU_VALUES2,
	NXU_CHIPID, NXU_POWERON, NXU_READDATA, NXU_POWEROFF, NXU_CODE,
	NXU_SLEEP, NXU_AWAKE, NXU_ADCON, NXU_ADCOFF, NXU_FASTMMI,
};

static ssize_t nxu_attr_show(enum nxu_attr attr, char *buf)
{
	struct nxu8010 *sensor;
	int val[4], ret;
	u8 byte;

	guard(mutex)(&nxu_legacy_lock);
	sensor = nxu_legacy;
	if (!sensor)
		return -ENODEV;
	guard(mutex)(&sensor->lock);
	if (sensor->dead)
		return -ENODEV;

	switch (attr) {
	case NXU_REG:
		ret = nxu_init_regs(sensor);
		return sysfs_emit(buf, "%sInitialized...\n", ret ? "No " : "");
	case NXU_REGVALUE:
		if (!sensor->powered)
			return -EHOSTDOWN;
		ret = nxu_read(sensor, sensor->reg_address, &byte, 1);
		return ret ? ret : sysfs_emit(buf, "Read Register addr=0x%02x, value=0x%02x\n",
						sensor->reg_address, byte);
	case NXU_LEVEL1: case NXU_LEVEL2:
		ret = nxu_level(sensor, attr == NXU_LEVEL1 ? 1 : 2);
		return sysfs_emit(buf, "%sLevel%d\n", ret ? "No " : "",
				  attr == NXU_LEVEL1 ? 1 : 2);
	case NXU_VALUES:
		ret = nxu_measure(sensor, val, true);
		if (ret || val[1] >= val[3])
			return sysfs_emit(buf, "-1 -1 -1 -1\n");
		break;
	case NXU_READDATA:
		ret = nxu_read_channels(sensor, val, false);
		if (ret)
			return sysfs_emit(buf, "-1 -1 -1 -1\n");
		break;
	case NXU_VALUES2:
		nxu_read_channels(sensor, val, true);
		break;
	case NXU_CHIPID:
		ret = nxu_chipid(sensor, &byte);
		return sysfs_emit(buf, "%d\n", ret ? -1 : byte);
	case NXU_POWERON:
		ret = nxu_begin(sensor);
		sensor->manual = !ret;
		return sysfs_emit(buf, "%d\n", !ret);
	case NXU_POWEROFF:
		sensor->manual = false;
		ret = nxu_power_off(sensor);
		return sysfs_emit(buf, "%d\n", !ret);
	case NXU_CODE: case NXU_FASTMMI:
		if (!sensor->powered)
			return -EHOSTDOWN;
		if (attr == NXU_FASTMMI) {
			ret = nxu_init_regs(sensor);
			if (ret)
				return ret;
		}
		ret = nxu_read(sensor, attr == NXU_CODE ? 0x2a : 0x06, &byte, 1);
		return ret ? ret : sysfs_emit(buf, "0x%02x\n", byte);
	case NXU_SLEEP:
		sensor->valid = false;
		ret = sensor->powered ? nxu_write(sensor, 0x34, 0x00) : -EHOSTDOWN;
		if (!ret)
			ret = nxu_write(sensor, 0x00, 0x22);
		return sysfs_emit(buf, "%ssleep\n", ret ? "No " : "");
	case NXU_AWAKE:
		sensor->valid = false;
		ret = sensor->powered ? nxu_write(sensor, 0x00, 0x02) : -EHOSTDOWN;
		return sysfs_emit(buf, "%sawake\n", ret ? "No " : "");
	case NXU_ADCON: case NXU_ADCOFF:
		sensor->valid = false;
		ret = sensor->powered ? nxu_write(sensor, 0x34,
				attr == NXU_ADCON ? 0x03 : 0x00) : -EHOSTDOWN;
		return sysfs_emit(buf, "%sadc%s\n", ret ? "No " : "",
				  attr == NXU_ADCON ? "on" : "off");
	default:
		return -EINVAL;
	}
	return sysfs_emit(buf, "%d %d %d %d\n", val[0], val[1], val[2], val[3]);
}

static ssize_t reg_store(struct device_driver *drv, const char *buf, size_t count)
{
	struct nxu8010 *sensor;
	unsigned int reg, val;
	char extra;
	int ret;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	if (sscanf(buf, "%x %x %c", &reg, &val, &extra) != 2 ||
	    reg > U8_MAX || val > U8_MAX)
		return -EINVAL;
	guard(mutex)(&nxu_legacy_lock);
	sensor = nxu_legacy;
	if (!sensor)
		return -ENODEV;
	guard(mutex)(&sensor->lock);
	if (!sensor->powered)
		return -EHOSTDOWN;
	sensor->valid = false;
	ret = nxu_write(sensor, reg, val);
	return ret ? ret : count;
}

static ssize_t regvalue_store(struct device_driver *drv, const char *buf, size_t count)
{
	struct nxu8010 *sensor;
	u8 reg;
	int ret = kstrtou8(buf, 0, &reg);

	if (ret)
		return ret;
	guard(mutex)(&nxu_legacy_lock);
	sensor = nxu_legacy;
	if (!sensor)
		return -ENODEV;
	guard(mutex)(&sensor->lock);
	sensor->reg_address = reg;
	return count;
}

#define NXU_SHOW(name, id) \
static ssize_t name##_show(struct device_driver *drv, char *buf) \
{ return nxu_attr_show(id, buf); }

#define NXU_RO(name, id) \
NXU_SHOW(name, id) \
static DRIVER_ATTR_RO(name)

NXU_SHOW(reg, NXU_REG)
NXU_SHOW(regvalue, NXU_REGVALUE)
static DRIVER_ATTR_RW(reg);
static DRIVER_ATTR_RW(regvalue);
NXU_RO(level1, NXU_LEVEL1);
NXU_RO(level2, NXU_LEVEL2);
NXU_RO(values, NXU_VALUES);
NXU_RO(values2, NXU_VALUES2);
NXU_RO(chipid, NXU_CHIPID);
NXU_RO(poweron, NXU_POWERON);
NXU_RO(readdata, NXU_READDATA);
NXU_RO(poweroff, NXU_POWEROFF);
NXU_RO(code, NXU_CODE);
NXU_RO(sleep, NXU_SLEEP);
NXU_RO(awake, NXU_AWAKE);
NXU_RO(adcon, NXU_ADCON);
NXU_RO(adcoff, NXU_ADCOFF);
NXU_RO(fastmmi, NXU_FASTMMI);

static struct attribute *nxu_legacy_attrs[] = {
	&driver_attr_reg.attr, &driver_attr_regvalue.attr,
	&driver_attr_level1.attr, &driver_attr_level2.attr,
	&driver_attr_values.attr, &driver_attr_values2.attr,
	&driver_attr_chipid.attr, &driver_attr_poweron.attr,
	&driver_attr_readdata.attr, &driver_attr_poweroff.attr,
	&driver_attr_code.attr, &driver_attr_sleep.attr,
	&driver_attr_awake.attr, &driver_attr_adcon.attr,
	&driver_attr_adcoff.attr, &driver_attr_fastmmi.attr, NULL,
};
ATTRIBUTE_GROUPS(nxu_legacy);

/* Preserve /sys/bus/platform/drivers/nxu8010/ without fabricating a
 * second hardware device or manually registering an I2C bus client.
 */
static struct platform_driver nxu_legacy_driver = {
	.driver = { .name = "nxu8010", .groups = nxu_legacy_groups },
};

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
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct nxu8010 *sensor;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	sensor = kzalloc(sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	kref_init(&sensor->ref);
	ret = devm_add_action_or_reset(dev, nxu_put, sensor);
	if (ret)
		return ret;
	sensor->client = client;
	mutex_init(&sensor->lock);
	sensor->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(sensor->vdd))
		return dev_err_probe(dev, PTR_ERR(sensor->vdd), "vdd supply\n");
	ret = devm_add_action_or_reset(dev, nxu_power_cleanup, sensor);
	if (ret)
		return ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(struct nxu8010 *));
	if (!indio_dev)
		return -ENOMEM;
	*(struct nxu8010 **)iio_priv(indio_dev) = sensor;
	indio_dev->name = "nxu8010";
	indio_dev->info = &nxu8010_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = nxu8010_channels;
	indio_dev->num_channels = ARRAY_SIZE(nxu8010_channels);

	guard(mutex)(&nxu_legacy_lock);
	if (nxu_legacy)
		return -EBUSY;
	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return ret;
	sensor->misc.minor = MISC_DYNAMIC_MINOR;
	sensor->misc.name = "nxu8010_dev";
	sensor->misc.fops = &nxu_fops;
	sensor->misc.parent = dev;
	ret = misc_register(&sensor->misc);
	if (ret)
		return ret;
	i2c_set_clientdata(client, sensor);
	nxu_legacy = sensor;
	return 0;
}

static void nxu8010_remove(struct i2c_client *client)
{
	struct nxu8010 *sensor = i2c_get_clientdata(client);

	misc_deregister(&sensor->misc);
	guard(mutex)(&nxu_legacy_lock);
	nxu_legacy = NULL;
	guard(mutex)(&sensor->lock);
	sensor->dead = true;
	if (nxu_power_off(sensor))
		dev_warn(&client->dev, "NXU supply disable failed\n");
}

static const struct of_device_id nxu8010_of_match[] = {
	{ .compatible = "nxu8010" },
	{}
};
MODULE_DEVICE_TABLE(of, nxu8010_of_match);

static struct i2c_driver nxu8010_driver = {
	.driver = { .name = "nxu8010", .of_match_table = nxu8010_of_match },
	.probe = nxu8010_probe, .remove = nxu8010_remove,
};
static int __init nxu8010_driver_init(void)
{
	int ret = platform_driver_register(&nxu_legacy_driver);

	if (ret)
		return ret;
	ret = i2c_add_driver(&nxu8010_driver);
	if (ret)
		platform_driver_unregister(&nxu_legacy_driver);
	return ret;
}
module_init(nxu8010_driver_init);

static void __exit nxu8010_driver_exit(void)
{
	i2c_del_driver(&nxu8010_driver);
	platform_driver_unregister(&nxu_legacy_driver);
}
module_exit(nxu8010_driver_exit);

MODULE_DESCRIPTION("NXU8010 RGBW color sensor");
MODULE_LICENSE("GPL");
