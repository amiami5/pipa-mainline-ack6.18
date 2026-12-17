// SPDX-License-Identifier: GPL-2.0-only
/* Legacy userspace temperature mailbox; never invent a sensor reading. */
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>
#include "thermal_core.h"

static DEFINE_MUTEX(message_lock);
static struct device *message_dev;
static char board_temp[128];
static char ambient_temp[128];

static ssize_t read_message(char *buf, const char *value)
{
	ssize_t ret;

	mutex_lock(&message_lock);
	ret = *value ? sysfs_emit(buf, "%s", value) : -ENODATA;
	mutex_unlock(&message_lock);
	return ret;
}

static ssize_t write_message(char *value, const char *buf, size_t count)
{
	if (!count || count >= 128 || memchr(buf, '\0', count))
		return -EINVAL;
	mutex_lock(&message_lock);
	memcpy(value, buf, count);
	value[count] = '\0';
	mutex_unlock(&message_lock);
	return count;
}

#define MESSAGE_ATTR(name, value) \
static ssize_t name##_show(struct device *dev, \
		struct device_attribute *attr, char *buf) \
{ return read_message(buf, value); } \
static ssize_t name##_store(struct device *dev, \
		struct device_attribute *attr, const char *buf, size_t count) \
{ return write_message(value, buf, count); } \
static DEVICE_ATTR(name, 0664, name##_show, name##_store)

MESSAGE_ATTR(board_sensor_temp, board_temp);
MESSAGE_ATTR(ambient_sensor_temp, ambient_temp);

static ssize_t board_sensor_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "VIRTUAL-SENSOR\n");
}
static DEVICE_ATTR_RO(board_sensor);

static ssize_t ambient_sensor_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "ABT-SENSOR\n");
}
static DEVICE_ATTR_RO(ambient_sensor);

static struct attribute *message_attrs[] = {
	&dev_attr_board_sensor.attr, &dev_attr_ambient_sensor.attr,
	&dev_attr_board_sensor_temp.attr, &dev_attr_ambient_sensor_temp.attr,
	NULL,
};
ATTRIBUTE_GROUPS(message);

static int message_probe(struct platform_device *pdev)
{
	struct thermal_zone_device *tz;

	tz = thermal_zone_get_zone_by_name("battery");
	if (IS_ERR(tz))
		return dev_err_probe(&pdev->dev, -EPROBE_DEFER,
				     "waiting for battery thermal zone\n");
	message_dev = device_create_with_groups(tz->device.class, NULL, 0,
			NULL, message_groups, "thermal_message");
	return PTR_ERR_OR_ZERO(message_dev);
}

static void message_remove(struct platform_device *pdev)
{
	device_unregister(message_dev);
}
static struct platform_driver message_driver = {
	.probe = message_probe,
	.remove = message_remove,
	.driver = { .name = "pipa-thermal-message" },
};
static struct platform_device *message_platform;

static int __init message_init(void)
{
	int ret;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return -ENODEV;
	ret = platform_driver_register(&message_driver);
	if (ret)
		return ret;
	message_platform = platform_device_register_simple(
			"pipa-thermal-message", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(message_platform)) {
		ret = PTR_ERR(message_platform);
		platform_driver_unregister(&message_driver);
		return ret;
	}
	return 0;
}

static void __exit message_exit(void)
{
	platform_device_unregister(message_platform);
	platform_driver_unregister(&message_driver);
}
late_initcall(message_init);
module_exit(message_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Pipa legacy userspace thermal message ABI");
