// SPDX-License-Identifier: GPL-2.0-only
/* Pipa subset of Xiaomi's 4.19 touchfeature ABI for pen connection policy.
 * Unsupported touch modes deliberately return an error, not fake success.
 */
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>

#include "nt36xxx.h"

static DEFINE_MUTEX(pen_compat_lock);
static struct class *pen_touch_class;
static struct device *pen_touch_device;
static bool pen_compat_online;
static bool pen_active;
static bool pen_generation_two;
static bool pen_generation_one;
static int pen_mode_value;
static struct kobject *touchpanel_kobj;

static ssize_t pen_connect_strategy_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(pen_active));
}
static DEVICE_ATTR_RO(pen_connect_strategy);

/* Standard Power HAL node; shares mode14 state and lock ordering. */
static ssize_t double_tap_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	ssize_t ret;

	mutex_lock(&pen_compat_lock);
	if (!pen_compat_online || !ts)
		ret = -ENODEV;
	else
		ret = sysfs_emit(buf, "%u\n", !!READ_ONCE(ts->db_wakeup));
	mutex_unlock(&pen_compat_lock);
	return ret;
}

static ssize_t double_tap_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;
	mutex_lock(&pen_compat_lock);
	if (!pen_compat_online || !ts) {
		ret = -ENODEV;
		goto out;
	}
	mutex_lock(&ts->lock);
	ts->db_wakeup = enabled;
	mutex_unlock(&ts->lock);
	dev_info(&ts->client->dev, "pipa-gesture: power HAL requested=%u\n",
		 enabled);
	ret = count;
out:
	mutex_unlock(&pen_compat_lock);
	return ret;
}

static struct kobj_attribute double_tap_attr =
	__ATTR(double_tap, 0644, double_tap_show, double_tap_store);

static long nvt_pen_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int values[256];
	void __user *argp = (void __user *)arg;
	int operation = _IOC_NR(cmd), ret = 0, value;
	bool connected;
	char *envp[] = { "SOURCE=sysfs", NULL };

	if (copy_from_user(values, argp, sizeof(values)))
		return -EFAULT;
	if (values[0] != 20 && values[0] != 14)
		return -EOPNOTSUPP;
	mutex_lock(&pen_compat_lock);
	if (!pen_compat_online || !ts) {
		ret = -ENODEV;
		goto out;
	}
	if (values[0] == 14) {
		mutex_lock(&ts->lock);
		switch (operation) {
		case 0:
			if (values[1] < 0 || values[1] > 1)
				ret = -EINVAL;
			else {
				ts->db_wakeup = values[1];
				values[0] = 0;
			}
			break;
		case 1:
			values[0] = ts->db_wakeup;
			break;
		case 2:
		case 3:
			values[0] = 0;
			break;
		case 4:
			values[0] = 1;
			break;
		default:
			ret = -EOPNOTSUPP;
			break;
		}
		mutex_unlock(&ts->lock);
		if (!ret && copy_to_user(argp, values, sizeof(values)))
			ret = -EFAULT;
		goto out;
	}
	switch (operation) {
	case 0: /* SET_CUR_VALUE: stock generation in low nibble, state above. */
		value = values[1];
		if (value < -1 || value > 255) {
			ret = -EINVAL;
			break;
		}
		if ((value & 0xf) == 2)
			pen_generation_two = value >= 0 && (value >> 4);
		else if ((value & 0xf) == 1)
			pen_generation_one = value >= 0 && (value >> 4);
		connected = pen_generation_two && !pen_generation_one;
		mutex_lock(&ts->lock);
		ts->pen_input_dev_enable = connected;
		ret = disable_pen_input_device(false);
		if (ts->pen_input_dev) {
			input_report_key(ts->pen_input_dev, BTN_TOUCH, 0);
			input_report_key(ts->pen_input_dev, BTN_TOOL_PEN, 0);
			input_report_abs(ts->pen_input_dev, ABS_PRESSURE, 0);
			input_sync(ts->pen_input_dev);
		}
		mutex_unlock(&ts->lock);
		if (ret < 0)
			break;
		pen_mode_value = value;
		WRITE_ONCE(pen_active, connected && !ts->pen_is_charge);
		kobject_uevent_env(&pen_touch_device->kobj, KOBJ_CHANGE, envp);
		sysfs_notify(&pen_touch_device->kobj, NULL, "pen_connect_strategy");
		dev_info(&ts->client->dev, "pipa-pen: mode=%02x active=%u\n",
			 value, pen_active);
		values[0] = 0;
		break;
	case 1: /* GET_CUR_VALUE */
		values[0] = pen_mode_value;
		break;
	case 2: /* GET_DEF_VALUE */
		values[0] = 0;
		break;
	case 3: /* GET_MIN_VALUE */
		values[0] = -1;
		break;
	case 4: /* GET_MAX_VALUE */
		values[0] = 255;
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}
	if (!ret && copy_to_user(argp, values, sizeof(values)))
		ret = -EFAULT;
out:
	mutex_unlock(&pen_compat_lock);
	return ret;
}

static const struct file_operations nvt_pen_fops = {
	.owner = THIS_MODULE,
	.open = nonseekable_open,
	.unlocked_ioctl = nvt_pen_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice nvt_pen_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xiaomi-touch",
	.fops = &nvt_pen_fops,
	.mode = 0660,
};

int nvt_xiaomi_pen_init(void)
{
	int ret;

	pen_touch_class = class_create("touch");
	if (IS_ERR(pen_touch_class))
		return PTR_ERR(pen_touch_class);
	pen_touch_device = device_create(pen_touch_class, NULL, 0, NULL, "touch_dev");
	if (IS_ERR(pen_touch_device)) {
		ret = PTR_ERR(pen_touch_device);
		goto destroy_class;
	}
	ret = device_create_file(pen_touch_device, &dev_attr_pen_connect_strategy);
	if (ret)
		goto destroy_device;
	ret = misc_register(&nvt_pen_misc);
	if (ret)
		goto remove_file;
	touchpanel_kobj = kobject_create_and_add("touchpanel", NULL);
	if (!touchpanel_kobj) {
		ret = -ENOMEM;
		goto deregister_misc;
	}
	ret = sysfs_create_file(touchpanel_kobj, &double_tap_attr.attr);
	if (ret) {
		kobject_put(touchpanel_kobj);
		touchpanel_kobj = NULL;
		goto deregister_misc;
	}
	mutex_lock(&pen_compat_lock);
	pen_compat_online = true;
	mutex_unlock(&pen_compat_lock);
	return 0;

deregister_misc:
	misc_deregister(&nvt_pen_misc);
remove_file:
	device_remove_file(pen_touch_device, &dev_attr_pen_connect_strategy);
destroy_device:
	device_destroy(pen_touch_class, 0);
destroy_class:
	class_destroy(pen_touch_class);
	return ret;
}

void nvt_xiaomi_pen_exit(void)
{
	mutex_lock(&pen_compat_lock);
	if (!pen_compat_online) {
		mutex_unlock(&pen_compat_lock);
		return;
	}
	pen_compat_online = false;
	mutex_unlock(&pen_compat_lock);
	sysfs_remove_file(touchpanel_kobj, &double_tap_attr.attr);
	kobject_put(touchpanel_kobj);
	touchpanel_kobj = NULL;
	misc_deregister(&nvt_pen_misc);
	device_remove_file(pen_touch_device, &dev_attr_pen_connect_strategy);
	device_destroy(pen_touch_class, 0);
	class_destroy(pen_touch_class);
}
