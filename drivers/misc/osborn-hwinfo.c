// SPDX-License-Identifier: GPL-2.0-only
/* Factory osborn PCB straps and hwinfo sysfs ABI. */
#include <linux/gpio/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/osborn_hwinfo.h>
#include <smartisan/hwinfo.h>
#include <soc/qcom/boot_stats.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/smem.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

static int product_id = -1, hw_id = -1;
static struct kobject *hwinfo;
#define HWINFO_VALUE_LEN 100
static DEFINE_MUTEX(hwinfo_lock);
static char hwinfo_values[HWINFO_MAX][HWINFO_VALUE_LEN];
static const char * const hwinfo_names[HWINFO_MAX] = {
	[CPU_TYPE] = "CPU_TYPE", [emmc_sn] = "emmc_sn",
	[emmc_manufacturer] = "emmc_manufacturer", [emmc_capacity] = "emmc_capacity",
	[ufs_manufacturer] = "ufs_manufacturer", [ufs_capacity] = "ufs_capacity",
	[ufs_version] = "ufs_version", [lpddr_manufacturer] = "lpddr_manufacturer",
	[LCD_MFR] = "LCD_MFR", [TP_MFR] = "TP_MFR", [FP_MFR] = "FP_MFR",
	[BATTARY_MFR] = "BATTARY_MFR", [nfc_support] = "nfc_support",
	[version_id] = "version_id", [secboot_version] = "secboot_version",
	[pon_reason] = "pon_reason",
};
static void hwinfo_set(enum HWINFO_E id, const char *value)
{
	strscpy(hwinfo_values[id], value ?: "", HWINFO_VALUE_LEN);
}

int smartisan_hwinfo_register(enum HWINFO_E id, char *name)
{
	if ((unsigned int)id >= HWINFO_MAX || !name)
		return -EINVAL;
	if (!of_machine_is_compatible("smartisan,osborn"))
		return -ENODEV;
	guard(mutex)(&hwinfo_lock);
	/* Factory registration accepts at most 19 characters. */
	strscpy(hwinfo_values[id], name, 20);
	return 0;
}
EXPORT_SYMBOL(smartisan_hwinfo_register);

static int __init osborn_serialno(char *src)
{
	if (src)
		strscpy(hwinfo_values[emmc_sn], src, HWINFO_VALUE_LEN);
	return 1;
}
__setup("androidboot.serialno=", osborn_serialno);

static const char *hwinfo_emmc_vendor(u32 mid)
{
	switch (mid) {
	case 17: case 0x98: return "Toshiba";
	case 19: return "Micron";
	case 69: return "Sandisk";
	case 21: case 0xce: return "Samsung";
	case 0x90: case 0xad: return "Hynix";
	default: return "Unknown";
	}
}

void osborn_hwinfo_set_emmc(u32 manfid, u64 sectors)
{
	if (!of_machine_is_compatible("smartisan,osborn") || !sectors)
		return;
	guard(mutex)(&hwinfo_lock);
	hwinfo_set(emmc_manufacturer, hwinfo_emmc_vendor(manfid));
	/* Original reports disk sectors divided by 2^21 (GiB labelled GB). */
	snprintf(hwinfo_values[emmc_capacity], HWINFO_VALUE_LEN,
		 "%lluGB", sectors >> 21);
}
EXPORT_SYMBOL_GPL(osborn_hwinfo_set_emmc);

void osborn_hwinfo_set_ufs_disk(const char *vendor, u64 sectors)
{
	if (!of_machine_is_compatible("smartisan,osborn") || !sectors)
		return;
	guard(mutex)(&hwinfo_lock);
	snprintf(hwinfo_values[ufs_manufacturer], HWINFO_VALUE_LEN, "%.8s", vendor);
	snprintf(hwinfo_values[ufs_capacity], HWINFO_VALUE_LEN, "%lluGB", sectors >> 21);
}
EXPORT_SYMBOL_GPL(osborn_hwinfo_set_ufs_disk);

void osborn_hwinfo_set_ufs_version(u16 version)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	guard(mutex)(&hwinfo_lock);
	hwinfo_set(ufs_version, version == 0x200 ? "UFS2.0" :
				version == 0x210 ? "UFS2.1" : "unknown");
}
EXPORT_SYMBOL_GPL(osborn_hwinfo_set_ufs_version);

void osborn_hwinfo_set_panel(const char *panel)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	guard(mutex)(&hwinfo_lock);
	hwinfo_set(LCD_MFR, panel);
	hwinfo_set(TP_MFR, panel);
}
EXPORT_SYMBOL_GPL(osborn_hwinfo_set_panel);

void osborn_hwinfo_set_battery_id(int ohms)
{
	if (!of_machine_is_compatible("smartisan,osborn"))
		return;
	guard(mutex)(&hwinfo_lock);
	hwinfo_set(BATTARY_MFR, ohms < 0 ? NULL : ohms >= 85000 ? "SCUD" : "ATL");
}
EXPORT_SYMBOL_GPL(osborn_hwinfo_set_battery_id);

/* Stock boot_shared_imem_cookie_type (AArch64 layout), read-only subset. */
struct osborn_boot_cookie {
	u32 magic, version;
	u64 etb, l2;
	u32 a64_padding, uefi, ddr, abnormal, reset, rpm, debug;
	u64 boot_log;
	u32 boot_log_size, boot_fail, sbl_error, offline_dump_flag;
	u64 kernel_log, log_first, log_next, pon;
	u32 secure_boot, offline_dump_happen, limit_ddr, offline_dump_mol;
	u32 if_has_ufs;
};
static_assert(offsetof(struct osborn_boot_cookie, pon) == 104);
static_assert(offsetof(struct osborn_boot_cookie, secure_boot) == 112);
static_assert(offsetof(struct osborn_boot_cookie, if_has_ufs) == 128);

static const char *hwinfo_pon_name(u32 pon)
{
	switch (pon & 0xff) {
	case 0x10: return "usb charger";
	case 0x01: return "soft reboot";
	case 0x11: return "usb + reboot";
	case 0x80: return "power key";
	case 0x81: return "hard reset";
	default: return "unknow";
	}
}

static struct regmap *hwinfo_boot_cookie_map(void)
{
	struct regmap *map;
	u32 magic, version;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return ERR_PTR(-ENODEV);
	/* Both original boards use qcom,msm-imem @0x146bf000. ACK uses
	 * the existing sdm630-imem syscon for this same resource.
	 * Never write the firmware cookie or kernel log physical pointers.
	 */
	map = syscon_regmap_lookup_by_compatible("qcom,sdm630-imem");
	if (IS_ERR(map))
		return map;
	if (regmap_read(map, offsetof(struct osborn_boot_cookie, magic), &magic) ||
	    regmap_read(map, offsetof(struct osborn_boot_cookie, version), &version))
		return ERR_PTR(-EIO);
	/* No magic value is published in the factory source. Reject obvious
	 * absent/uninitialised data rather than report false security status.
	 */
	if (!magic || magic == U32_MAX || !version || version == U32_MAX)
		return ERR_PTR(-ENODATA);
	return map;
}

u32 get_ufs_flag(void)
{
	struct regmap *map = hwinfo_boot_cookie_map();
	u32 flag;

	if (IS_ERR(map) ||
	    regmap_read(map, offsetof(struct osborn_boot_cookie, if_has_ufs), &flag))
		return 0;
	/* The original UFS driver recognizes precisely these two values. */
	return flag == 0x01 || flag == 0x11 ? flag : 0;
}
EXPORT_SYMBOL(get_ufs_flag);

#ifdef CONFIG_MSM_BOOT_STATS
static_assert(offsetof(struct boot_shared_imem_cookie_type, pon_reason) ==
	      offsetof(struct osborn_boot_cookie, pon));
static_assert(offsetof(struct boot_shared_imem_cookie_type, is_enable_secure_boot) ==
	      offsetof(struct osborn_boot_cookie, secure_boot));
static_assert(offsetof(struct boot_shared_imem_cookie_type, if_has_ufs) ==
	      offsetof(struct osborn_boot_cookie, if_has_ufs));

u64 get_boot_reason(void)
{
	struct regmap *map = hwinfo_boot_cookie_map();
	u32 words[2];

	if (IS_ERR(map) ||
	    regmap_bulk_read(map, offsetof(struct osborn_boot_cookie, pon),
			     words, ARRAY_SIZE(words)))
		return 0;
	return (u64)words[1] << 32 | words[0];
}

u32 get_secure_boot_value(void)
{
	struct regmap *map = hwinfo_boot_cookie_map();
	u32 secure;

	if (IS_ERR(map) ||
	    regmap_read(map, offsetof(struct osborn_boot_cookie, secure_boot), &secure))
		return U32_MAX;
	return secure;
}
#endif

static void hwinfo_read_boot_cookie(void)
{
	struct regmap *map = hwinfo_boot_cookie_map();
	u32 pon, secure;

	if (IS_ERR(map) ||
	    regmap_read(map, offsetof(struct osborn_boot_cookie, pon), &pon) ||
	    regmap_read(map, offsetof(struct osborn_boot_cookie, secure_boot), &secure))
		return;
	guard(mutex)(&hwinfo_lock);
	hwinfo_set(pon_reason, hwinfo_pon_name(pon));
	if (secure <= 1)
		hwinfo_set(secboot_version, secure ? "SE" : "NSE");
}

static const char * const revisions[] = {
	"EVT1", "EVT1.5", "DVT1", "DVT1.5", "DVT2", "DVT2", "RELEASE", "RELEASE"
};
int get_nfc_support(void);
int get_nfc_support(void)
{
	int p = READ_ONCE(product_id), h = READ_ONCE(hw_id);
	if (p < 0 || h < 0)
		return -EPROBE_DEFER;
	return p == 3 || (p == 2 && (h == 1 || h == 2));
}
EXPORT_SYMBOL_GPL(get_nfc_support);
int get_hw_version_id(void);
int get_hw_version_id(void)
{
	return READ_ONCE(hw_id);
}
EXPORT_SYMBOL_GPL(get_hw_version_id);

static int read_straps(struct device *dev, const char *name, int count)
{
	struct gpio_descs *gpios;
	int i, value = 0, ret;
	gpios = devm_gpiod_get_array(dev, name, GPIOD_IN);
	if (IS_ERR(gpios))
		return PTR_ERR(gpios);
	if (gpios->ndescs != count)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		ret = gpiod_get_value_cansleep(gpios->desc[i]);
		if (ret < 0)
			return ret;
		value = (value << 1) | ret;
	}
	return value;
}
static ssize_t hwinfo_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	int i;

	guard(mutex)(&hwinfo_lock);
	for (i = 0; i < HWINFO_MAX; i++)
		if (!strcmp(hwinfo_names[i], attr->attr.name))
			return sysfs_emit(buf, "%s=%s \n", attr->attr.name,
				 hwinfo_values[i][0] ? hwinfo_values[i] : "unknown");
	return -EINVAL;
}

#define HWINFO_ATTR(_name) static struct kobj_attribute hwinfo_##_name = \
	__ATTR(_name, 0444, hwinfo_show, NULL)
HWINFO_ATTR(CPU_TYPE);
HWINFO_ATTR(emmc_sn);
HWINFO_ATTR(emmc_manufacturer);
HWINFO_ATTR(emmc_capacity);
HWINFO_ATTR(ufs_manufacturer);
HWINFO_ATTR(ufs_capacity);
HWINFO_ATTR(ufs_version);
HWINFO_ATTR(lpddr_manufacturer);
HWINFO_ATTR(LCD_MFR);
HWINFO_ATTR(TP_MFR);
HWINFO_ATTR(FP_MFR);
HWINFO_ATTR(BATTARY_MFR);
HWINFO_ATTR(nfc_support);
HWINFO_ATTR(version_id);
HWINFO_ATTR(secboot_version);
HWINFO_ATTR(pon_reason);

static struct attribute *attrs[] = {
	&hwinfo_CPU_TYPE.attr, &hwinfo_emmc_sn.attr,
	&hwinfo_emmc_manufacturer.attr, &hwinfo_emmc_capacity.attr,
	&hwinfo_ufs_manufacturer.attr, &hwinfo_ufs_capacity.attr,
	&hwinfo_ufs_version.attr, &hwinfo_lpddr_manufacturer.attr,
	&hwinfo_LCD_MFR.attr, &hwinfo_TP_MFR.attr,
	&hwinfo_FP_MFR.attr, &hwinfo_BATTARY_MFR.attr,
	&hwinfo_nfc_support.attr, &hwinfo_version_id.attr,
	&hwinfo_secboot_version.attr, &hwinfo_pon_reason.attr, NULL,
};
static const struct attribute_group hwinfo_group = { .attrs = attrs };
extern bool osborn_goodix_fitted(void);
extern bool osborn_fpc_fitted(void);
static int hwinfo_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int p, h, ret;
	void *smem;
	size_t sz;
	const char *dram = "Unknown";

	p = read_straps(dev, "product-id", 2);
	if (p < 0)
		return p;
	h = read_straps(dev, "hw-id", 3);
	if (h < 0)
		return h;
	smem = qcom_smem_get(QCOM_SMEM_HOST_ANY, 136, &sz);
	if (IS_ERR(smem) && PTR_ERR(smem) == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (!IS_ERR(smem) && sz >= 4) {
		switch (get_unaligned_le32(smem) & 0xff) {
		case 0xff: case 3: dram = "Micron"; break;
		case 6: dram = "Hynix"; break;
		case 1: dram = "Samsung"; break;
		}
	}
	WRITE_ONCE(product_id, p);
	WRITE_ONCE(hw_id, h);
	scoped_guard(mutex, &hwinfo_lock) {
		hwinfo_set(CPU_TYPE, of_machine_is_compatible("qcom,sdm660") ?
				     "sdm660" : "sdm630");
		hwinfo_set(FP_MFR, osborn_goodix_fitted() ? "goodix" :
				     osborn_fpc_fitted() ? "fpc" : "unkonwn fp");
		hwinfo_set(lpddr_manufacturer, dram);
		snprintf(hwinfo_values[version_id], HWINFO_VALUE_LEN,
			 "%03d:%s:0x%x", p, revisions[h], p << 4 | h);
		snprintf(hwinfo_values[nfc_support], HWINFO_VALUE_LEN,
			 "%d", get_nfc_support());
	}
	hwinfo_read_boot_cookie();
	hwinfo = kobject_create_and_add("hwinfo", NULL);
	if (!hwinfo) {
		ret = -ENOMEM;
		goto clear;
	}
	ret = sysfs_create_group(hwinfo, &hwinfo_group);
	if (!ret)
		return 0;
	kobject_put(hwinfo);
clear:
	WRITE_ONCE(product_id, -1);
	WRITE_ONCE(hw_id, -1);
	return ret;
}
static void hwinfo_remove(struct platform_device *pdev)
{
	sysfs_remove_group(hwinfo, &hwinfo_group);
	kobject_put(hwinfo);
	WRITE_ONCE(product_id, -1);
	WRITE_ONCE(hw_id, -1);
}
static const struct of_device_id hwinfo_of[] = {
	{ .compatible = "smartisan,osborn-hwinfo" }, { }
};
MODULE_DEVICE_TABLE(of, hwinfo_of);
static struct platform_driver hwinfo_driver = {
	.probe = hwinfo_probe, .remove = hwinfo_remove,
	.driver = { .name = "osborn-hwinfo", .of_match_table = hwinfo_of },
};
module_platform_driver(hwinfo_driver);
MODULE_LICENSE("GPL");
