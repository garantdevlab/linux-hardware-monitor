// SPDX-License-Identifier: GPL-2.0-only
/* Experimental sensor reads through ASUSHW on the ASUS B350-F BIOS 6203. */
#include <linux/dmi.h>
#include <linux/hex.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/wmi.h>

#define ASUSHW_GUID "466747A0-70EC-11DE-8A39-0800200C9A66"
#define ASUSHW_READ_SIO_BATCH 0x4252494f /* BRIO */
#define ASUSHW_READ_HWM_BATCH 0x4252484d /* BRHM */
#define ASUSHW_BATCH_MAX 16
#define IT8665_PME 0x04
#define IT8665_GPIO 0x07
#define IT8665_F3 0xf3
#define IT8665_ECLK BIT(2)

struct register_address {
	u8 bank;
	u8 index;
};

enum sample_offset {
	HWM_ID,
	HWM_FAN_MAIN,
	HWM_FAN_MODE,
	HWM_FAN_DIV,
	HWM_FAN_FIRST,
	HWM_CONFIG = HWM_FAN_FIRST + 12,
	HWM_TEMP_FIRST,
	HWM_VOLT_FIRST = HWM_TEMP_FIRST + 6,
};

/* Fan counter pairs, temperature codes, then uncalibrated ADC voltages. */
static const struct register_address hwm_registers[] = {
	{ 0, 0x58 }, { 0, 0x13 }, { 0, 0x0c }, { 0, 0x0b },
	{ 0, 0x0d }, { 0, 0x18 }, { 0, 0x0e }, { 0, 0x19 }, { 0, 0x0f }, { 0, 0x1a },
	{ 0, 0x80 }, { 0, 0x81 }, { 0, 0x82 }, { 0, 0x83 }, { 0, 0x93 }, { 0, 0x94 },
	{ 0, 0x00 },
	{ 0, 0x29 }, { 0, 0x2a }, { 0, 0x2b }, { 0, 0x2c }, { 0, 0x2d }, { 0, 0x2e },
	{ 0, 0x20 }, { 0, 0x21 }, { 0, 0x22 }, { 0, 0x23 }, { 0, 0x24 },
	{ 0, 0x25 }, { 0, 0x26 }, { 0, 0x27 }, { 0, 0x28 },
};

struct it8665_data {
	struct wmi_device *wdev;
	struct mutex lock;
	unsigned long next_update;
	int update_error;
	u8 values[ARRAY_SIZE(hwm_registers)];
	u8 revision;
	u8 muxed_fans;
	u8 visible_fans;
};

static int read_batch(struct wmi_device *wdev, u32 method,
		      const struct register_address *registers, size_t count, u8 *values)
{
	u8 request[2 + 8 * ASUSHW_BATCH_MAX] = {};
	struct wmi_buffer reply;
	struct wmi_buffer input = { .data = request };
	const u8 *result;
	size_t i;
	int ret;

	if (!count || count > ASUSHW_BATCH_MAX)
		return -EINVAL;
	/*
	 * AML STOH expects a UTF-16LE byte count followed by hex pairs.
	 * Its limit check is applied to byte pairs before decoding registers.
	 */
	request[0] = 8 * count;
	input.length = 2 + 8 * count;
	for (i = 0; i < count; i++) {
		request[2 + 8 * i] = hex_asc_upper_hi(registers[i].bank);
		request[4 + 8 * i] = hex_asc_upper_lo(registers[i].bank);
		request[6 + 8 * i] = hex_asc_upper_hi(registers[i].index);
		request[8 + 8 * i] = hex_asc_upper_lo(registers[i].index);
	}
	ret = wmidev_invoke_method(wdev, 0, method, &input, &reply);
	if (ret)
		return ret;

	/* AML HTOS returns a length-prefixed UTF-16LE hex byte for each reply. */
	result = reply.data;
	ret = -EPROTO;
	if (reply.length < 2 + count * 4 || result[0] != count * 4 || result[1])
		goto out;
	for (i = 0; i < count; i++) {
		const u8 *pair = result + 2 + i * 4;
		int hi = hex_to_bin(pair[0]);
		int lo = hex_to_bin(pair[2]);

		if (hi < 0 || lo < 0 || pair[1] || pair[3])
			goto out;
		values[i] = (hi << 4) | lo;
	}
	ret = 0;
out:
	kfree(reply.data);
	return ret;
}

static u8 enabled_fans(const struct it8665_data *data)
{
	u8 enabled = (data->values[HWM_FAN_MAIN] >> 4) & 7;

	if (data->values[HWM_FAN_MODE] & BIT(4))
		enabled |= BIT(3);
	if (data->values[HWM_FAN_MODE] & BIT(5))
		enabled |= BIT(4);
	if (data->values[HWM_FAN_DIV] & BIT(3))
		enabled |= BIT(5);
	return enabled & ~data->muxed_fans;
}

static bool native_monitor_present(void)
{
	/* The it87 platform ID is the PME base (0x290) in decimal. */
	struct device *native = bus_find_device_by_name(&platform_bus_type, NULL, "it87.656");

	if (!native)
		return false;
	put_device(native);
	return true;
}

static int read_hwm_batch(struct it8665_data *data, size_t offset)
{
	static const struct register_address eclk_reg = { IT8665_PME, IT8665_F3 };
	u8 control;
	int ret;

	/*
	 * BRHM temporarily clears ECLK and sets it on exit. Only call it
	 * when that exit state matches the firmware's current setting.
	 */
	ret = read_batch(data->wdev, ASUSHW_READ_SIO_BATCH, &eclk_reg, 1, &control);
	if (ret)
		return ret;
	if (!(control & IT8665_ECLK))
		return -EBUSY;
	return read_batch(data->wdev, ASUSHW_READ_HWM_BATCH, hwm_registers + offset,
			  ASUSHW_BATCH_MAX, data->values + offset);
}

static int refresh(struct it8665_data *data)
{
	int ret;

	static_assert(HWM_CONFIG == ASUSHW_BATCH_MAX);
	static_assert(ARRAY_SIZE(hwm_registers) == 2 * ASUSHW_BATCH_MAX);
	if (time_before(jiffies, data->next_update))
		return data->update_error;

	ret = native_monitor_present() ? -EBUSY : read_hwm_batch(data, 0);
	if (!ret && data->values[HWM_ID] != 0x90)
		ret = -ENODATA;
	if (!ret)
		ret = read_hwm_batch(data, HWM_CONFIG);
	if (!ret && (data->values[HWM_CONFIG] & (BIT(7) | BIT(0))) != BIT(0))
		ret = -ENODATA;
	data->update_error = ret;
	data->next_update = jiffies + HZ;
	return ret;
}

static umode_t it8665_visible(const void *drvdata, enum hwmon_sensor_types type,
			     u32 attr, int channel)
{
	const struct it8665_data *data = drvdata;

	if (type == hwmon_fan && attr == hwmon_fan_input)
		return data->visible_fans & BIT(channel) ? 0444 : 0;
	if ((type == hwmon_temp && attr == hwmon_temp_input) ||
	    (type == hwmon_in && attr == hwmon_in_input))
		return 0444;
	return 0;
}

static int it8665_read(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *value)
{
	struct it8665_data *data = dev_get_drvdata(dev);
	int ret;
	u16 count;

	mutex_lock(&data->lock);
	ret = refresh(data);
	if (ret)
		goto out;

	switch (type) {
	case hwmon_fan:
		count = data->values[HWM_FAN_FIRST + 2 * channel] |
			(data->values[HWM_FAN_FIRST + 2 * channel + 1] << 8);
		if (!count || !(enabled_fans(data) & BIT(channel))) {
			ret = -ENODATA;
			break;
		}
		*value = count == U16_MAX ? 0 : 675000 / count;
		break;
	case hwmon_temp:
		*value = 1000 * (s8)data->values[HWM_TEMP_FIRST + channel];
		if (*value == -128000)
			ret = -ENODATA;
		break;
	case hwmon_in:
		*value = DIV_ROUND_CLOSEST(data->values[HWM_VOLT_FIRST + channel] * 109, 10);
		break;
	default:
		ret = -EOPNOTSUPP;
	}
out:
	mutex_unlock(&data->lock);
	return ret;
}

static ssize_t chip_revision_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct it8665_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "0x%02x\n", data->revision);
}
static DEVICE_ATTR_RO(chip_revision);

static struct attribute *it8665_attrs[] = {
	&dev_attr_chip_revision.attr,
	NULL,
};
ATTRIBUTE_GROUPS(it8665);

static const struct hwmon_ops it8665_ops = {
	.is_visible = it8665_visible,
	.read = it8665_read,
};
static const struct hwmon_channel_info * const it8665_channels[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT,
			   HWMON_T_INPUT, HWMON_T_INPUT, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT),
	NULL,
};
static const struct hwmon_chip_info it8665_info = {
	.ops = &it8665_ops,
	.info = it8665_channels,
};

static int it8665_probe(struct wmi_device *wdev, const void *context)
{
	enum config_offset { ID_HI, ID_LO, REV, ACTIVE, BASE_HI, BASE_LO, GPIO26, GPIO27, GPIO2D, GPIOD3 };
	static const struct register_address config_regs[] = {
		{ IT8665_PME, 0x20 }, { IT8665_PME, 0x21 }, { IT8665_PME, 0x22 },
		{ IT8665_PME, 0x30 }, { IT8665_PME, 0x60 }, { IT8665_PME, 0x61 },
		{ IT8665_GPIO, 0x26 }, { IT8665_GPIO, 0x27 }, { IT8665_GPIO, 0x2d }, { IT8665_GPIO, 0xd3 },
	};
	struct device *dev = &wdev->dev;
	u8 config[ARRAY_SIZE(config_regs)];
	struct it8665_data *data;
	struct device *hwmon;
	int ret;

	if (!dmi_match(DMI_BOARD_VENDOR, "ASUSTeK COMPUTER INC.") ||
	    !dmi_match(DMI_BOARD_NAME, "ROG STRIX B350-F GAMING") ||
	    !dmi_match(DMI_BIOS_VERSION, "6203") ||
	    strcmp(dev_name(dev), ASUSHW_GUID) || wmidev_instance_count(wdev) != 1)
		return -ENODEV;

	if (native_monitor_present())
		return dev_err_probe(dev, -EBUSY, "Native it87 device already present at 0x290\n");

	ret = read_batch(wdev, ASUSHW_READ_SIO_BATCH, config_regs, ARRAY_SIZE(config_regs), config);
	if (ret)
		return dev_err_probe(dev, ret, "ASUSHW Super I/O identification failed\n");
	if (config[ID_HI] != 0x86 || config[ID_LO] != 0x65 || !(config[ACTIVE] & BIT(0)) ||
	    config[BASE_HI] != 0x02 || config[BASE_LO] != 0x90)
		return dev_err_probe(dev, -ENODEV, "Expected active IT8665E PME at 0x290\n");

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->wdev = wdev;
	data->revision = config[REV] & 0x0f;
	if (config[GPIO2D] & BIT(4))
		data->muxed_fans |= BIT(1);
	if (config[GPIO27] & BIT(7))
		data->muxed_fans |= BIT(2);
	if (config[GPIOD3] & BIT(3))
		data->muxed_fans |= BIT(3);
	if (!(config[GPIO26] & BIT(4)))
		data->muxed_fans |= BIT(4);
	if (config[GPIOD3] & BIT(1))
		data->muxed_fans |= BIT(5);
	mutex_init(&data->lock);
	data->next_update = jiffies;
	ret = refresh(data);
	if (ret)
		return dev_err_probe(dev, ret, "ASUSHW HWM check failed (ECLK, method reply or monitor identity)\n");
	data->visible_fans = enabled_fans(data);

	hwmon = devm_hwmon_device_register_with_info(dev, "it8665", data, &it8665_info, it8665_groups);
	if (IS_ERR(hwmon))
		return PTR_ERR(hwmon);
	dev_info(dev, "Experimental IT8665E rev 0x%02x via ASUSHW\n", data->revision);
	return 0;
}

static const struct wmi_device_id it8665_ids[] = {
	{ ASUSHW_GUID },
	{}
};

static struct wmi_driver it8665_driver = {
	.driver.name = "lhm_it8665_wmi",
	.id_table = it8665_ids,
	.probe = it8665_probe,
};
/* Deliberately no module alias: load only for an explicit experiment. */
module_wmi_driver(it8665_driver);

MODULE_DESCRIPTION("Experimental IT8665E hwmon via ASUS B350-F WMI");
MODULE_LICENSE("GPL");
