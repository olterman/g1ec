// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * g1ec_hwmon - hwmon driver for the TECNO MEGA MINI GAMING G1 (board G01RA)
 *
 * The EC protocol and register map are derived from
 * https://github.com/vlinkevych/megamini-g1-toolkit (MIT). The userspace
 * g1ec tool in this repository validates the same registers.
 *
 * The vendor exposes the controller through the "EC2" host interface at
 * command port 0x6C / data port 0x68. That window is not used by the kernel
 * ACPI EC driver (0x62/0x66), so we drive it directly with inb()/outb().
 *
 * Exposes:
 *   fan1_input     intake fan RPM          (0x9A/0x9B)
 *   fan2_input     radiator fan RPM        (0x9C/0x9D)
 *   pwm1           intake duty, 0-255      (0xA1, 0-100 %)
 *   pwm2           radiator duty, 0-255    (0xA3, 0-100 %)
 *   pwm1_enable    0 = board auto, 1 = manual   (0xA0)
 *   pwm2_enable    0 = board auto, 1 = manual   (0xA2)
 *   temp1_input    CPU sensor, mC          (0x72)
 *   temp2_input    power-delivery sensor, mC (0x77)
 *   rgb_backlight  0/1 backlight, driver-specific attribute (0x2C)
 *
 * The driver always returns both fans to the board's own curve on unload,
 * suspend and probe failure. Do not run the userspace g1ec daemon at the
 * same time as this module.
 */

#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/types.h>

#define DRV_NAME "g1ec_hwmon"
#define HWMON_NAME "g1ec"

#define EC_CMD_PORT 0x6C
#define EC_DATA_PORT 0x68
#define EC_REGION_START 0x68
#define EC_REGION_LEN 8 /* 0x68..0x6F; 0x70 (RTC) is not included */

#define EC_CMD_READ 0x80
#define EC_CMD_WRITE 0x81
#define EC_STATUS_OBF 0x01
#define EC_STATUS_IBF 0x02

#define EC_POLL_US 20
#define EC_TIMEOUT_US 20000

#define REG_RGB 0x2C
#define REG_CPU_TEMP 0x72
#define REG_BOARD_TEMP 0x73
#define REG_PD_TEMP 0x77
#define REG_FAN1_RPM_H 0x9A
#define REG_FAN1_RPM_L 0x9B
#define REG_FAN2_RPM_H 0x9C
#define REG_FAN2_RPM_L 0x9D
#define REG_FAN1_MODE 0xA0
#define REG_FAN1_DUTY 0xA1
#define REG_FAN2_MODE 0xA2
#define REG_FAN2_DUTY 0xA3

#define MANUAL_DEFAULT_DUTY 50 /* used when pwmN_enable=1 has no prior duty */

struct g1ec_data {
	struct mutex lock;
	bool manual[2];
	u8 duty[2];
};

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Load on hardware that does not match the DMI table");

/* ------------------------------------------------------------- EC access */

static int ec_wait(u8 mask, u8 want)
{
	unsigned int waited = 0;

	while (waited < EC_TIMEOUT_US) {
		u8 status = inb(EC_CMD_PORT);

		if ((status & mask) == want)
			return 0;
		udelay(EC_POLL_US);
		waited += EC_POLL_US;
	}
	return -ETIMEDOUT;
}

/* Caller must hold data->lock. */
static int ec_read_locked(u8 reg, u8 *value)
{
	int ret;

	ret = ec_wait(EC_STATUS_IBF, 0);
	if (ret)
		return ret;
	outb(EC_CMD_READ, EC_CMD_PORT);

	ret = ec_wait(EC_STATUS_IBF, 0);
	if (ret)
		return ret;
	outb(reg, EC_DATA_PORT);

	ret = ec_wait(EC_STATUS_OBF, EC_STATUS_OBF);
	if (ret)
		return ret;
	*value = inb(EC_DATA_PORT);
	return 0;
}

/* Caller must hold data->lock. */
static int ec_write_locked(u8 reg, u8 value)
{
	int ret;

	ret = ec_wait(EC_STATUS_IBF, 0);
	if (ret)
		return ret;
	outb(EC_CMD_WRITE, EC_CMD_PORT);

	ret = ec_wait(EC_STATUS_IBF, 0);
	if (ret)
		return ret;
	outb(reg, EC_DATA_PORT);

	ret = ec_wait(EC_STATUS_IBF, 0);
	if (ret)
		return ret;
	outb(value, EC_DATA_PORT);

	return 0;
}

static int g1ec_read_reg(struct g1ec_data *data, u8 reg, u8 *value)
{
	int ret;

	mutex_lock(&data->lock);
	ret = ec_read_locked(reg, value);
	mutex_unlock(&data->lock);
	return ret;
}

static int g1ec_write_reg(struct g1ec_data *data, u8 reg, u8 value)
{
	int ret;

	mutex_lock(&data->lock);
	ret = ec_write_locked(reg, value);
	mutex_unlock(&data->lock);
	return ret;
}

static int g1ec_read_fan_rpm(struct g1ec_data *data, int channel, long *val)
{
	u8 hi, lo;
	int ret;

	mutex_lock(&data->lock);
	ret = ec_read_locked(channel ? REG_FAN2_RPM_H : REG_FAN1_RPM_H, &hi);
	if (!ret)
		ret = ec_read_locked(channel ? REG_FAN2_RPM_L : REG_FAN1_RPM_L, &lo);
	mutex_unlock(&data->lock);
	if (ret)
		return ret;

	*val = ((long)hi << 8) | lo;
	if (*val >= 0xFFFF)
		*val = 0;
	return 0;
}

static int g1ec_read_duty(struct g1ec_data *data, int channel, u8 *duty)
{
	return g1ec_read_reg(data, channel ? REG_FAN2_DUTY : REG_FAN1_DUTY,
			     duty);
}

static int g1ec_read_mode(struct g1ec_data *data, int channel, u8 *mode)
{
	return g1ec_read_reg(data, channel ? REG_FAN2_MODE : REG_FAN1_MODE,
			     mode);
}

static int g1ec_write_mode_duty(struct g1ec_data *data, int channel, u8 mode,
				u8 duty)
{
	u8 mode_reg = channel ? REG_FAN2_MODE : REG_FAN1_MODE;
	u8 duty_reg = channel ? REG_FAN2_DUTY : REG_FAN1_DUTY;
	int ret;

	mutex_lock(&data->lock);
	ret = ec_write_locked(mode_reg, mode);
	if (!ret)
		ret = ec_write_locked(duty_reg, duty);
	mutex_unlock(&data->lock);
	return ret;
}

static int g1ec_set_manual(struct g1ec_data *data, int channel, u8 duty)
{
	int ret = g1ec_write_mode_duty(data, channel, 1, duty);

	if (!ret) {
		data->manual[channel] = true;
		data->duty[channel] = duty;
	}
	return ret;
}

static int g1ec_set_auto(struct g1ec_data *data, int channel)
{
	int ret = g1ec_write_mode_duty(data, channel, 0, 0);

	if (!ret) {
		data->manual[channel] = false;
		data->duty[channel] = 0;
	}
	return ret;
}

/* Cheap "is this the G1 EC?" check, mirroring the userspace probe. */
static int g1ec_validate(struct g1ec_data *data)
{
	u8 temp = 0, mode = 0;
	long rpm = 0;

	if (g1ec_read_reg(data, REG_CPU_TEMP, &temp) || temp == 0 || temp > 120)
		return -ENODEV;

	if (g1ec_read_fan_rpm(data, 0, &rpm) || rpm > 12000)
		return -ENODEV;
	if (g1ec_read_fan_rpm(data, 1, &rpm) || rpm > 12000)
		return -ENODEV;

	if (g1ec_read_mode(data, 0, &mode) || mode > 1)
		return -ENODEV;

	return 0;
}

/* ---------------------------------------------------------------- hwmon */

static umode_t g1ec_is_visible(const void *drvdata,
			       enum hwmon_sensor_types type,
			       u32 attr, int channel)
{
	switch (type) {
	case hwmon_chip:
		return 0444;
	case hwmon_fan:
	case hwmon_temp:
		return 0444;
	case hwmon_pwm:
		if (attr == hwmon_pwm_input || attr == hwmon_pwm_enable)
			return 0644;
		return 0;
	default:
		return 0;
	}
}

static int g1ec_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, long *val)
{
	struct g1ec_data *data = dev_get_drvdata(dev);
	u8 v;
	int ret;

	switch (type) {
	case hwmon_fan:
		if (attr != hwmon_fan_input)
			return -EOPNOTSUPP;
		return g1ec_read_fan_rpm(data, channel, val);

	case hwmon_temp:
		if (attr != hwmon_temp_input)
			return -EOPNOTSUPP;
		ret = g1ec_read_reg(data, channel ? REG_PD_TEMP : REG_CPU_TEMP, &v);
		if (ret)
			return ret;
		if (v == 0 || v > 120)
			return -ENODATA;
		*val = (long)v * 1000;
		return 0;

	case hwmon_pwm:
		if (attr == hwmon_pwm_input) {
			ret = g1ec_read_duty(data, channel, &v);
			if (ret)
				return ret;
			*val = DIV_ROUND_CLOSEST((long)v * 255, 100);
			return 0;
		}
		if (attr == hwmon_pwm_enable) {
			ret = g1ec_read_mode(data, channel, &v);
			if (ret)
				return ret;
			*val = v ? 1 : 0;
			return 0;
		}
		return -EOPNOTSUPP;

	default:
		return -EOPNOTSUPP;
	}
}

static int g1ec_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long val)
{
	struct g1ec_data *data = dev_get_drvdata(dev);
	long duty;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	if (attr == hwmon_pwm_input) {
		if (val < 0 || val > 255)
			return -EINVAL;
		duty = DIV_ROUND_CLOSEST(val * 100, 255);
		return g1ec_set_manual(data, channel, (u8)duty);
	}

	if (attr == hwmon_pwm_enable) {
		if (val == 0)
			return g1ec_set_auto(data, channel);
		if (val == 1) {
			u8 duty = data->duty[channel];

			if (duty == 0)
				duty = MANUAL_DEFAULT_DUTY;
			return g1ec_set_manual(data, channel, duty);
		}
		return -EINVAL;
	}

	return -EOPNOTSUPP;
}

static const struct hwmon_ops g1ec_hwmon_ops = {
	.is_visible = g1ec_is_visible,
	.read = g1ec_hwmon_read,
	.write = g1ec_hwmon_write,
};

/*
 * The EC exposes the RGB backlight as a single on/off bit (0x2C). hwmon has no
 * lighting class, so expose it as a driver-specific attribute next to the
 * standard fan/pwm/temp files.
 */
static ssize_t rgb_backlight_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct g1ec_data *data = dev_get_drvdata(dev);
	u8 value;
	int ret;

	ret = g1ec_read_reg(data, REG_RGB, &value);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", value ? 1 : 0);
}

static ssize_t rgb_backlight_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct g1ec_data *data = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	ret = g1ec_write_reg(data, REG_RGB, on ? 1 : 0);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(rgb_backlight);

static struct attribute *g1ec_extra_attrs[] = {
	&dev_attr_rgb_backlight.attr,
	NULL
};

static const struct attribute_group g1ec_extra_group = {
	.attrs = g1ec_extra_attrs,
};

static const struct attribute_group *g1ec_extra_groups[] = {
	&g1ec_extra_group,
	NULL
};

static const struct hwmon_channel_info *const g1ec_channel_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
				HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_chip_info g1ec_chip_info = {
	.ops = &g1ec_hwmon_ops,
	.info = g1ec_channel_info,
};

/* ------------------------------------------------------------- platform */

static int g1ec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct g1ec_data *data;
	struct device *hwmon;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	mutex_init(&data->lock);

	if (!request_muxed_region(EC_REGION_START, EC_REGION_LEN, DRV_NAME))
		return -EBUSY;

	ret = g1ec_validate(data);
	if (ret) {
		dev_err(dev, "EC at 0x%02x/0x%02x does not look like the G1 controller\n",
			EC_CMD_PORT, EC_DATA_PORT);
		release_region(EC_REGION_START, EC_REGION_LEN);
		return ret;
	}

	/* Start from the board curve; do not inherit a stale manual state. */
	g1ec_set_auto(data, 0);
	g1ec_set_auto(data, 1);

	dev_set_drvdata(dev, data);

	hwmon = devm_hwmon_device_register_with_info(dev, HWMON_NAME, data,
						     &g1ec_chip_info,
						     g1ec_extra_groups);
	if (IS_ERR(hwmon)) {
		release_region(EC_REGION_START, EC_REGION_LEN);
		return PTR_ERR(hwmon);
	}

	dev_info(dev, "G1 EC fan/RGB controller registered (hwmon '%s')\n",
		 HWMON_NAME);
	return 0;
}

static void g1ec_remove(struct platform_device *pdev)
{
	struct g1ec_data *data = dev_get_drvdata(&pdev->dev);

	/* Never leave the fans in a manual state after unload. */
	g1ec_set_auto(data, 0);
	g1ec_set_auto(data, 1);
	release_region(EC_REGION_START, EC_REGION_LEN);
}

static int g1ec_suspend(struct device *dev)
{
	struct g1ec_data *data = dev_get_drvdata(dev);

	g1ec_set_auto(data, 0);
	g1ec_set_auto(data, 1);
	return 0;
}

static int g1ec_resume(struct device *dev)
{
	struct g1ec_data *data = dev_get_drvdata(dev);
	int ret = 0;

	if (data->manual[0])
		ret = g1ec_set_manual(data, 0, data->duty[0]);
	if (!ret && data->manual[1])
		ret = g1ec_set_manual(data, 1, data->duty[1]);
	return ret;
}

static SIMPLE_DEV_PM_OPS(g1ec_pm_ops, g1ec_suspend, g1ec_resume);

static struct platform_driver g1ec_driver = {
	.probe = g1ec_probe,
	.remove = g1ec_remove,
	.driver = {
		.name = DRV_NAME,
		.pm = &g1ec_pm_ops,
	},
};

static const struct dmi_system_id g1ec_dmi[] = {
	{
		.ident = "TECNO MEGA MINI GAMING G1",
		.matches = {
			DMI_MATCH(DMI_PRODUCT_NAME, "MEGA MINI GAMING G1"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, g1ec_dmi);

static struct platform_device *g1ec_pdev;

static int __init g1ec_init(void)
{
	int ret;

	if (!force && !dmi_check_system(g1ec_dmi)) {
		pr_info(DRV_NAME ": unsupported hardware (use force=1 to override)\n");
		return -ENODEV;
	}

	ret = platform_driver_register(&g1ec_driver);
	if (ret)
		return ret;

	g1ec_pdev = platform_device_register_simple(DRV_NAME, -1, NULL, 0);
	if (IS_ERR(g1ec_pdev)) {
		platform_driver_unregister(&g1ec_driver);
		return PTR_ERR(g1ec_pdev);
	}

	return 0;
}

static void __exit g1ec_exit(void)
{
	platform_device_unregister(g1ec_pdev);
	platform_driver_unregister(&g1ec_driver);
}

module_init(g1ec_init);
module_exit(g1ec_exit);

MODULE_AUTHOR("g1ec contributors");
MODULE_DESCRIPTION("Fan/RGB hwmon driver for the TECNO MEGA MINI GAMING G1");
MODULE_LICENSE("GPL");
