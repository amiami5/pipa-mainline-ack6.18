// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi Pad 6 NU1665 magnetic attachment input.
 * Board/polarity reference: MiCode pipa-t-oss and pipa 4.19 live DT.
 * Bounded TX sessions report real pen telemetry; no firmware updates.
 */
#include <linux/gpio/consumer.h>
#include <linux/capability.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power/pipa-pen-test.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/sched/signal.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

struct nu1665_hall {
	struct device *dev;
	struct gpio_desc *hall[2];
	struct mutex lock;
	struct mutex power_lock;
	struct delayed_work auto_work;
	bool auto_enabled, auto_running, stopping;
	int raw[2];
	struct gpio_desc *tx, *boost;
	struct regmap *chip;
	struct power_supply *test_battery;
	int version_result;
	unsigned int version;
	unsigned int crc;
	u32 tx_flags;
	unsigned int snapshots, soc, milliamps, millivolts, temperature;
	u8 pen_mac[6];
	bool configured, fully_charged;
	int tx_result;
};

static const struct regmap_config nu1665_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0xffff,
};

/* Telemetry reads are serialized by the session power lock. */
static int nu1665_tx_snapshot(struct nu1665_hall *hall)
{
	u8 info[42];
	unsigned int value;
	int i, ret;

	ret = regmap_write(hall->chip, 0x0000, 0x88);
	if (ret)
		return ret;
	ret = regmap_write(hall->chip, 0x0060, 1);
	if (ret)
		return ret;
	msleep(20);
	for (i = 0; i < ARRAY_SIZE(info); i++) {
		ret = regmap_read(hall->chip, 0x1200 + i, &value);
		if (ret)
			return ret;
		info[i] = value;
	}
	hall->soc = info[9];
	hall->milliamps = info[16] | info[17] << 8;
	hall->millivolts = info[18] | info[19] << 8;
	hall->temperature = info[14] | info[15] << 8;
	memcpy(hall->pen_mac, info + 36, sizeof(hall->pen_mac));
	hall->snapshots++;
	dev_info(hall->dev, "TX sample soc=%u current=%u voltage=%u temp=%u\n",
		 hall->soc, hall->milliamps, hall->millivolts, hall->temperature);
	if (hall->milliamps > 500)
		return -ERANGE;
	if (hall->soc <= 100 && memchr_inv(hall->pen_mac, 0, sizeof(hall->pen_mac)))
		return pipa_pen_publish(hall->test_battery, hall->soc, 4, hall->pen_mac);
	return 0;
}

static int nu1665_tx_trial(void *data)
{
	struct nu1665_hall *hall = data;
	unsigned long started = jiffies;
	unsigned long end = started + msecs_to_jiffies(hall->auto_running ? 1800000 : 10000);
	unsigned long next_sample = jiffies;
	unsigned long last_valid = started, last_progress = started;
	unsigned int full_count = 0, last_soc = 255;
	unsigned int value;
	u32 flags;
	int ret, stop, raw3, raw4, i;

	raw3 = gpiod_get_raw_value_cansleep(hall->hall[0]);
	raw4 = gpiod_get_raw_value_cansleep(hall->hall[1]);
	if (raw3 < 0 || raw4 < 0)
		return raw3 < 0 ? raw3 : raw4;
	if (raw3 && raw4)
		return -ENODEV;
	ret = regmap_write(hall->chip, 0x0063, 1);
	if (ret)
		goto disable;
	while (time_before(jiffies, end)) {
		if (READ_ONCE(hall->stopping) ||
		    (hall->auto_running && !READ_ONCE(hall->auto_enabled))) {
			ret = -ECANCELED;
			break;
		}
		if (!hall->configured && time_after(jiffies, started + msecs_to_jiffies(10000))) {
			ret = -ETIMEDOUT;
			break;
		}
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}
		raw3 = gpiod_get_raw_value_cansleep(hall->hall[0]);
		raw4 = gpiod_get_raw_value_cansleep(hall->hall[1]);
		if (raw3 < 0 || raw4 < 0) {
			ret = raw3 < 0 ? raw3 : raw4;
			break;
		}
		if (raw3 && raw4) {
			ret = -ENODEV;
			break;
		}
		flags = 0;
		for (i = 0; i < 4; i++) {
			ret = regmap_read(hall->chip, 0x0020 + i, &value);
			if (ret)
				goto disable;
			flags |= (u32)value << (8 * i);
		}
		if (flags) {
			hall->tx_flags |= flags;
			dev_info(hall->dev, "TX trial IRQ flags=0x%08x\n", flags);
			ret = regmap_write(hall->chip, 0x0000, 0x68);
			if (ret)
				break;
			ret = regmap_write(hall->chip, 0x0060, 1);
			if (ret)
				break;
			/* EPT, external ping, or undocumented events: stop immediately. */
			if (flags & (BIT(0) | BIT(6) | ~GENMASK(8, 0))) {
				ret = -ECONNABORTED;
				break;
			}
			if (flags & BIT(4)) {
				/* Same FOD gain/offset command as pipa 4.19. */
				ret = regmap_read_poll_timeout(hall->chip, 0x0025,
					value, value != 0x55, 1000, 100000);
				if (ret)
					break;
				ret = regmap_write(hall->chip, 0x0000, 0x23);
				if (!ret)
					ret = regmap_write(hall->chip, 0x0001, 1);
				if (!ret)
					ret = regmap_write(hall->chip, 0x0002, 94);
				if (!ret)
					ret = regmap_write(hall->chip, 0x0003, 0);
				if (!ret)
					ret = regmap_write(hall->chip, 0x0060, 4);
				if (ret)
					break;
				hall->configured = true;
				msleep(50);
			}
		}
		if (hall->configured && time_after_eq(jiffies, next_sample)) {
			ret = nu1665_tx_snapshot(hall);
			if (ret)
				break;
			if (hall->soc <= 100) {
				last_valid = jiffies;
				if (hall->soc != last_soc) {
					last_soc = hall->soc;
					last_progress = jiffies;
				}
			}
			/* Raw SOC only: UI 100 also represents raw 99. */
			full_count = hall->soc == 100 ? full_count + 1 : 0;
			if (full_count >= 6) {
				hall->fully_charged = true;
				break;
			}
			if (time_after(jiffies, last_valid + msecs_to_jiffies(30000)) ||
			    time_after(jiffies, last_progress + msecs_to_jiffies(600000))) {
				ret = -ETIMEDOUT;
				break;
			}
			if (hall->temperature > 45) {
				ret = -ERANGE;
				break;
			}
			/* Bootstrap promptly; only slow down after real SOC and BLE identity. */
			if (hall->soc > 100 ||
			    !memchr_inv(hall->pen_mac, 0, sizeof(hall->pen_mac)))
				next_sample = jiffies + msecs_to_jiffies(100);
			else
				next_sample = jiffies +
					msecs_to_jiffies(hall->auto_running ? 2000 : 1000);
		}
		msleep(100);
	}
	if (!ret && !hall->configured)
		ret = -ETIMEDOUT;
disable:
	stop = regmap_write(hall->chip, 0x0063, 0);
	return stop ? stop : ret;
}

static int nu1665_run_tx_test(struct nu1665_hall *hall, bool automatic)
{
	struct power_supply *battery;
	int ret;

	if (!mutex_trylock(&hall->power_lock))
		return -EBUSY;
	if (READ_ONCE(hall->stopping)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	hall->auto_running = automatic;
	hall->configured = false;
	hall->fully_charged = false;
	hall->tx_flags = 0;
	hall->snapshots = 0;
	hall->soc = 255;
	memset(hall->pen_mac, 0, sizeof(hall->pen_mac));
	battery = power_supply_get_by_name("battery");
	if (!battery) {
		ret = -ENODEV;
		goto out;
	}
	hall->test_battery = battery;
	ret = pipa_pen_run_test(battery, hall->tx, hall->boost, hall->chip,
			       &hall->version, &hall->crc, nu1665_tx_trial, hall);
	pipa_pen_publish(battery, -1, 2, NULL);
	hall->test_battery = NULL;
	power_supply_put(battery);
out:
	hall->auto_running = false;
	hall->tx_result = ret;
	mutex_unlock(&hall->power_lock);
	return ret;
}
static ssize_t tx_test_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	ret = nu1665_run_tx_test(dev_get_drvdata(dev), false);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(tx_test);

static ssize_t tx_result_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&hall->power_lock);
	ret = sysfs_emit(buf,
		"error=%d configured=%u flags=0x%08x samples=%u soc=%u current=%u voltage=%u temp=%u mac=%pM\n",
		hall->tx_result, hall->configured, hall->tx_flags, hall->snapshots,
		hall->soc, hall->milliamps, hall->millivolts, hall->temperature,
		hall->pen_mac);
	mutex_unlock(&hall->power_lock);
	return ret;
}
static DEVICE_ATTR_RO(tx_result);

static void nu1665_auto_work(struct work_struct *work)
{
	struct nu1665_hall *hall = container_of(to_delayed_work(work),
					     struct nu1665_hall, auto_work);
	int raw3, raw4, ret;

	if (!READ_ONCE(hall->auto_enabled) || READ_ONCE(hall->stopping))
		return;
	raw3 = gpiod_get_raw_value_cansleep(hall->hall[0]);
	raw4 = gpiod_get_raw_value_cansleep(hall->hall[1]);
	if (raw3 < 0 || raw4 < 0 || (raw3 && raw4))
		return;
	ret = nu1665_run_tx_test(hall, true);
	dev_info(hall->dev, "automatic pen session finished: %d\n", ret);
	/* No wake alarm: check an attached full pen when the system next runs. */
	if (!ret && READ_ONCE(hall->auto_enabled) && !READ_ONCE(hall->stopping)) {
		mod_delayed_work(system_freezable_wq, &hall->auto_work,
				 msecs_to_jiffies(hall->fully_charged ? 1800000 : 2000));
		return;
	}
	if ((ret == -EBUSY || ret == -ENODEV) &&
	    READ_ONCE(hall->auto_enabled) && !READ_ONCE(hall->stopping))
		mod_delayed_work(system_freezable_wq, &hall->auto_work,
				 msecs_to_jiffies(2000));
}

static void nu1665_auto_stop(void *data)
{
	struct nu1665_hall *hall = data;

	WRITE_ONCE(hall->stopping, true);
	cancel_delayed_work_sync(&hall->auto_work);
	/* Also wait for an explicit diagnostic to complete its power unwind. */
	mutex_lock(&hall->power_lock);
	mutex_unlock(&hall->power_lock);
}

static void nu1665_shutdown(struct i2c_client *client)
{
	nu1665_auto_stop(i2c_get_clientdata(client));
}

static ssize_t auto_enable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(hall->auto_enabled));
}

static ssize_t auto_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	bool enable;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;
	if (READ_ONCE(hall->stopping))
		return -ESHUTDOWN;
	WRITE_ONCE(hall->auto_enabled, enable);
	if (enable)
		mod_delayed_work(system_freezable_wq, &hall->auto_work,
				 msecs_to_jiffies(250));
	else
		cancel_delayed_work_sync(&hall->auto_work);
	return count;
}
static DEVICE_ATTR_RW(auto_enable);

static ssize_t version_test_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	struct power_supply *battery;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	if (!mutex_trylock(&hall->power_lock))
		return -EBUSY;
	if (READ_ONCE(hall->stopping)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	battery = power_supply_get_by_name("battery");
	if (!battery) {
		ret = -ENODEV;
		goto out;
	}
	ret = pipa_pen_read_version(battery, hall->tx, hall->boost,
				    hall->chip, &hall->version, &hall->crc);
	power_supply_put(battery);
out:
	hall->version_result = ret;
	mutex_unlock(&hall->power_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(version_test);

static ssize_t version_result_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	ssize_t ret;

	mutex_lock(&hall->power_lock);
	ret = sysfs_emit(buf, "error=%d version=0x%02x crc=0x%02x\n",
			 hall->version_result, hall->version, hall->crc);
	mutex_unlock(&hall->power_lock);
	return ret;
}
static DEVICE_ATTR_RO(version_result);

static int nu1665_hall_sample(struct nu1665_hall *hall, bool notify)
{
	char hall3[24], hall4[24], attached[24];
	char miui_hall3[40], miui_hall4[40];
	char *env[6];
	int raw[2], ret = 0;
	bool changed, was_attached;

	mutex_lock(&hall->lock);
	raw[0] = gpiod_get_raw_value_cansleep(hall->hall[0]);
	if (raw[0] < 0) {
		ret = raw[0];
		goto out;
	}
	raw[1] = gpiod_get_raw_value_cansleep(hall->hall[1]);
	if (raw[1] < 0) {
		ret = raw[1];
		goto out;
	}
	was_attached = !hall->raw[0] || !hall->raw[1];
	changed = raw[0] != hall->raw[0] || raw[1] != hall->raw[1];
	hall->raw[0] = raw[0];
	hall->raw[1] = raw[1];
	if (changed && notify) {
		env[0] = hall3;
		env[1] = hall4;
		env[2] = attached;
		env[3] = miui_hall3;
		env[4] = miui_hall4;
		env[5] = NULL;
		snprintf(hall3, sizeof(hall3), "PEN_HALL3=%d", raw[0]);
		snprintf(hall4, sizeof(hall4), "PEN_HALL4=%d", raw[1]);
		snprintf(attached, sizeof(attached), "PEN_ATTACHED=%d",
			 !raw[0] || !raw[1]);
		/* MIUI observes these names and treats either raw zero as attached. */
		snprintf(miui_hall3, sizeof(miui_hall3),
			 "POWER_SUPPLY_PEN_HALL3=%d", raw[0]);
		snprintf(miui_hall4, sizeof(miui_hall4),
			 "POWER_SUPPLY_PEN_HALL4=%d", raw[1]);
		sysfs_notify(&hall->dev->kobj, NULL, "reverse_chg_hall3");
		sysfs_notify(&hall->dev->kobj, NULL, "reverse_chg_hall4");
		sysfs_notify(&hall->dev->kobj, NULL, "pen_attached");
		kobject_uevent_env(&hall->dev->kobj, KOBJ_CHANGE, env);
		dev_info(hall->dev, "pen hall3=%d hall4=%d attached=%d\n",
			 raw[0], raw[1], !raw[0] || !raw[1]);
	}
	if (notify && changed && !READ_ONCE(hall->stopping)) {
		if (!raw[0] || !raw[1]) {
			if (!was_attached && READ_ONCE(hall->auto_enabled))
				mod_delayed_work(system_freezable_wq, &hall->auto_work,
						 msecs_to_jiffies(250));
		} else {
			cancel_delayed_work(&hall->auto_work);
		}
	}
out:
	mutex_unlock(&hall->lock);
	return ret;
}

static irqreturn_t nu1665_hall_irq(int irq, void *data)
{
	struct nu1665_hall *hall = data;
	int ret;

	ret = nu1665_hall_sample(hall, true);
	if (ret)
		dev_err_ratelimited(hall->dev, "hall read failed: %d\n", ret);
	return IRQ_HANDLED;
}

static ssize_t reverse_chg_hall3_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	int ret = gpiod_get_raw_value_cansleep(hall->hall[0]);

	return ret < 0 ? ret : sysfs_emit(buf, "%d\n", ret);
}
static DEVICE_ATTR_RO(reverse_chg_hall3);

static ssize_t reverse_chg_hall4_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	int ret = gpiod_get_raw_value_cansleep(hall->hall[1]);

	return ret < 0 ? ret : sysfs_emit(buf, "%d\n", ret);
}
static DEVICE_ATTR_RO(reverse_chg_hall4);

static ssize_t pen_attached_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct nu1665_hall *hall = dev_get_drvdata(dev);
	int raw3, raw4;

	raw3 = gpiod_get_raw_value_cansleep(hall->hall[0]);
	if (raw3 < 0)
		return raw3;
	raw4 = gpiod_get_raw_value_cansleep(hall->hall[1]);
	return raw4 < 0 ? raw4 : sysfs_emit(buf, "%d\n", !raw3 || !raw4);
}
static DEVICE_ATTR_RO(pen_attached);

static struct attribute *nu1665_hall_attrs[] = {
	&dev_attr_auto_enable.attr,
	&dev_attr_tx_test.attr,
	&dev_attr_tx_result.attr,
	&dev_attr_version_test.attr,
	&dev_attr_version_result.attr,
	&dev_attr_reverse_chg_hall3.attr,
	&dev_attr_reverse_chg_hall4.attr,
	&dev_attr_pen_attached.attr,
	NULL,
};
static const struct attribute_group nu1665_hall_group = {
	.attrs = nu1665_hall_attrs,
};

static int nu1665_hall_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nu1665_hall *hall;
	const char * const names[] = { "hall3", "hall4" };
	int i, irq, ret;

	hall = devm_kzalloc(dev, sizeof(*hall), GFP_KERNEL);
	if (!hall)
		return -ENOMEM;
	hall->dev = dev;
	hall->raw[0] = -1;
	hall->raw[1] = -1;
	mutex_init(&hall->power_lock);
	mutex_init(&hall->lock);
	INIT_DELAYED_WORK(&hall->auto_work, nu1665_auto_work);
	hall->auto_enabled = true;
	i2c_set_clientdata(client, hall);
	hall->version_result = -ENODATA;
	hall->tx_result = -ENODATA;
	hall->soc = 255;
	hall->tx = devm_gpiod_get(dev, "tx", GPIOD_OUT_LOW);
	if (IS_ERR(hall->tx))
		return dev_err_probe(dev, PTR_ERR(hall->tx), "cannot get TX GPIO\n");
	hall->boost = devm_gpiod_get(dev, "boost", GPIOD_OUT_LOW);
	if (IS_ERR(hall->boost))
		return dev_err_probe(dev, PTR_ERR(hall->boost), "cannot get boost GPIO\n");
	hall->chip = devm_regmap_init_i2c(client, &nu1665_regmap_config);
	if (IS_ERR(hall->chip))
		return dev_err_probe(dev, PTR_ERR(hall->chip), "cannot create regmap\n");
	for (i = 0; i < ARRAY_SIZE(hall->hall); i++) {
		hall->hall[i] = devm_gpiod_get(dev, names[i], GPIOD_IN);
		if (IS_ERR(hall->hall[i]))
			return dev_err_probe(dev, PTR_ERR(hall->hall[i]),
					     "cannot get %s\n", names[i]);
	}
	ret = nu1665_hall_sample(hall, false);
	if (ret)
		return dev_err_probe(dev, ret, "initial hall read failed\n");
	/* IRQ devres is allocated last, so it is freed before sysfs/driver data. */
	ret = devm_device_add_group(dev, &nu1665_hall_group);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, nu1665_auto_stop, hall);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(hall->hall); i++) {
		irq = gpiod_to_irq(hall->hall[i]);
		if (irq < 0)
			return dev_err_probe(dev, irq, "cannot map %s IRQ\n",
					     names[i]);
		ret = devm_request_threaded_irq(dev, irq, NULL, nu1665_hall_irq,
			IRQF_ONESHOT | IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
			dev_name(dev), hall);
		if (ret)
			return dev_err_probe(dev, ret, "cannot request %s IRQ\n",
					     names[i]);
	}
	/* Resample after IRQ registration to cover attachment during probe. */
	ret = nu1665_hall_sample(hall, true);
	if (ret)
		return ret;
	/* Replay an already attached pen after Android's consumers start. */
	mod_delayed_work(system_freezable_wq, &hall->auto_work,
			 msecs_to_jiffies(15000));
	dev_info(dev, "magnetic input ready; automatic sessions capped at 30min; full check enabled\n");
	return 0;
}

static const struct of_device_id nu1665_hall_of_match[] = {
	{ .compatible = "nuvolta,rx1665" },
	{ }
};
MODULE_DEVICE_TABLE(of, nu1665_hall_of_match);

static struct i2c_driver nu1665_hall_driver = {
	.driver = {
		.name = "nu1665-pipa-hall",
		.of_match_table = nu1665_hall_of_match,
	},
	.probe = nu1665_hall_probe,
	.shutdown = nu1665_shutdown,
};
module_i2c_driver(nu1665_hall_driver);

MODULE_DESCRIPTION("Pipa NU1665 magnetic attachment input");
MODULE_LICENSE("GPL");
