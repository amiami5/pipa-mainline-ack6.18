// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only view of the PM8150B fuel gauge left running by pipa firmware.
 * Register layout and scaling follow Qualcomm's downstream fg-reg.h and
 * fg-util.c (Copyright 2016-2021, The Linux Foundation).
 * Gauge/profile/SRAM remain read-only. A root-only explicit diagnostic can
 * temporarily coordinate the USB PHY and issue one SMB5 APSD rerun command.
 * A conservative attach-scoped DCP policy and a bounded diagnostic manage
 * USB input limits. QC is restricted to explicit, bounded diagnostics;
 * user FCC controls cannot exceed the firmware ceiling. FV/PD are not set.
 */
#include <linux/bitops.h>
#include <linux/gpio/consumer.h>
#include <linux/power/pipa-pen-test.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/phy/phy.h>
#include <linux/phy/phy-qcom-pipa.h>
#include <linux/iio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <linux/unaligned.h>

struct pipa_fg {
	int last_quick_charge_type;
	struct class *xm_power_class;
	struct device *xm_charger;
	struct device *xm_wireless;
	unsigned int pen_soc, pen_state;
	u64 pen_mac;
	struct regmap *regmap;
	struct power_supply *psy;
	struct power_supply *usb;
	struct iio_channel *batt_therm;
	struct iio_channel *slave_therm;
	struct iio_channel *usb_voltage;
	struct iio_channel *usb_current;
	struct iio_channel *conn_therm;
	struct iio_channel *chg_temp;
	struct delayed_work work;
	struct delayed_work policy_work;
	struct wakeup_source *policy_ws;
	struct device *dev;
	atomic_t attach_seq;
	unsigned int policy_seq, retry_seq, retries, ramp_count, policy_icl, policy_fcc;
	unsigned int transient_errors, fault_recoveries, cooldown_polls;
	unsigned int non_eligible_polls;
	unsigned int policy_saved[4];
	unsigned int dcp_limit_ma;
	bool auto_enabled, policy_active, policy_blocked, policy_stopped;
	bool policy_idle_usb;
	bool tcpm_owned;
	bool auto_pd_enabled;
	int qc_probe_error;
	unsigned int qc_probe_status, qc_probe_result;
	int qc_probe_min_uv, qc_probe_max_uv, qc_probe_abort_uv;
	int qc_trial_min_uv, qc_trial_max_uv, qc_trial_last_uv;
	unsigned int user_fcc_ceiling_ua;
	bool user_paused;
	struct phy *usb_phy;
	struct mutex apsd_lock;
	struct mutex pen_lock;
	u32 base;
};

/* Explicit diagnostic only: no automatic retries, ICL or QC voltage writes.
 * Caller must use wireless ADB; USB data is unavailable during detection.
 */
static int pipa_rerun_apsd(struct pipa_fg *fg)
{
	struct device *dev = fg->dev;
	unsigned int present, type, stat, seq;
	int ret, end_ret, i;
	bool saw_busy = false;
	if (fg->tcpm_owned)
		return -EBUSY;
	if (!mutex_trylock(&fg->apsd_lock))
		return -EBUSY;
	pm_stay_awake(dev);
	seq = atomic_read(&fg->attach_seq);
	if (fg->policy_active || fg->policy_stopped) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = regmap_read(fg->regmap, 0x1310, &present);
	if (ret || !(present & BIT(4)) || seq != atomic_read(&fg->attach_seq)) {
		if (!ret)
			ret = -ENODEV;
		goto unlock;
	}
	ret = regmap_read(fg->regmap, 0x1308, &type);
	if (ret)
		goto unlock;
	/* Only diagnose FLOAT. Never disturb a recognized USB/QC source. */
	if ((type & GENMASK(6, 0)) != BIT(4)) {
		ret = -EALREADY;
		goto unlock;
	}
	/* Do not touch a source-role or detached Type-C port. */
	ret = regmap_read(fg->regmap, 0x150b, &stat);
	if (ret)
		goto unlock;
	if (!(stat & BIT(0)) || (stat & BIT(6))) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = phy_init(fg->usb_phy);
	if (ret)
		goto unlock;
	ret = phy_power_on(fg->usb_phy);
	if (ret)
		goto exit_phy;
	ret = phy_set_mode_ext(fg->usb_phy, PHY_MODE_USB_DEVICE, PIPA_USB_APSD_BEGIN);
	if (ret)
		goto power_off;
	msleep(500);
	ret = regmap_read(fg->regmap, 0x1310, &present);
	if (ret || !(present & BIT(4)) || seq != atomic_read(&fg->attach_seq)) {
		if (!ret)
			ret = -ENODEV;
		goto restore;
	}
	/* E404 CMD_APSD_REG/APSD_RERUN_BIT: command, not a persistent policy. */
	ret = regmap_update_bits(fg->regmap, 0x1341, BIT(0), BIT(0));
	if (ret)
		goto restore;
	/* Require a fresh busy-to-done transition, not the previous done latch. */
	ret = -ETIMEDOUT;
	for (i = 0; i < 600; i++) {
		ret = regmap_read(fg->regmap, 0x1310, &present);
		if (ret || !(present & BIT(4)) || seq != atomic_read(&fg->attach_seq)) {
			if (!ret)
				ret = -ENODEV;
			break;
		}
		ret = regmap_read(fg->regmap, 0x1307, &stat);
		if (ret)
			break;
		if (!(stat & BIT(0)))
			saw_busy = true;
		if (saw_busy && (stat & BIT(0))) {
			ret = regmap_read(fg->regmap, 0x1308, &type);
			if (!ret)
				dev_info(dev, "APSD diagnostic result=%#x\n", type);
			break;
		}
		ret = -ETIMEDOUT;
		usleep_range(5000, 6000);
	}
restore:
	end_ret = phy_set_mode_ext(fg->usb_phy, PHY_MODE_USB_DEVICE, PIPA_USB_APSD_END);
	if (!ret)
		ret = end_ret;
power_off:
	phy_power_off(fg->usb_phy);
exit_phy:
	phy_exit(fg->usb_phy);
unlock:
	pm_relax(dev);
	mutex_unlock(&fg->apsd_lock);
	return ret;
}

static ssize_t rerun_apsd_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret || !enabled)
		return -EINVAL;
	ret = pipa_rerun_apsd(dev_get_drvdata(dev));
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(rerun_apsd);

/* TCPM publishes its accepted contract after PS_RDY. A CC advertisement
 * alone is not permission for this diagnostic to increase SMB input ICL.
 */
static int pipa_pd_contract_check(int *contract_uv)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int ret;

	psy = power_supply_get_by_name("tcpm-source-psy-c440000.spmi:pmic@2:typec@1500");
	if (!psy)
		return -ENODEV;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (!ret && val.intval != 1)
		ret = -ENODEV;
	if (!ret) {
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE, &val);
		if (!ret && val.intval != POWER_SUPPLY_USB_TYPE_PD &&
		    val.intval != POWER_SUPPLY_USB_TYPE_PD_PPS)
			ret = -EOPNOTSUPP;
	}
	if (!ret) {
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_MAX, &val);
		if (!ret && val.intval != 5000000 && val.intval != 9000000)
			ret = -ERANGE;
		if (!ret)
			*contract_uv = val.intval;
	}
	if (!ret) {
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &val);
		if (!ret && (val.intval < 1500000 || val.intval > 5000000))
			ret = -EOPNOTSUPP;
	}
	power_supply_put(psy);
	return ret;
}

/* Return advertised Type-C Rp current (uA) when TCPM reports non-PD USB_C
 * at 1.5A or higher; matches 4.19 TYPEC_MEDIUM/HIGH handling.
 */
static int pipa_tcpm_typec_max_ua(void)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int ret, ua = 0;

	psy = power_supply_get_by_name("tcpm-source-psy-c440000.spmi:pmic@2:typec@1500");
	if (!psy)
		return 0;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (!ret && val.intval == 1)
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE, &val);
	if (!ret && val.intval == POWER_SUPPLY_USB_TYPE_C)
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &val);
	if (!ret && val.intval >= 1500000)
		ua = min(val.intval, 3000000);
	power_supply_put(psy);
	return ua;
}

/* Bounded input-current experiment. PD mode never runs APSD or QC writes. */
static int pipa_icl_trial_check_mode(struct pipa_fg *fg, bool pd)
{
	static const unsigned int pd_regs[] = { 0x1360, 0x1344, 0x1150, 0x1362 };
	static const unsigned int pd_masks[] = { 0x0f, 0x0f, 0xff, BIT(6) | BIT(5) | BIT(2) };
	static const unsigned int pd_values[] = { 0x0c, 0, 8, 0 };
	unsigned int value;
	int ret, uv, main_temp, slave_temp, conn_temp, chg_temp, i;
	int contract_uv = 5000000;
	bool typec_fallback = false;

	if (fg->tcpm_owned != pd)
		return -EBUSY;
	if (pd) {
		ret = pipa_pd_contract_check(&contract_uv);
		if (ret) {
			/* Fallback for non-PD 5V DCP wall chargers or Type-C
			 * 1.5A/3A Rp advertisements when TCPM owns port.
			 */
			unsigned int apsd_type = 0;

			if (pipa_tcpm_typec_max_ua() >= 1500000) {
				contract_uv = 5000000;
				pd = false;
				typec_fallback = true;
			} else if (!regmap_read(fg->regmap, 0x1308, &apsd_type) &&
				   (apsd_type & GENMASK(6, 0)) == BIT(3)) {
				contract_uv = 5000000;
				pd = false;
			} else {
				return ret;
			}
		}
		/* The TCPM probe checks these before allowing negotiation. Keep
		 * verifying the wide input window,9V-capable FSW and noQCowner.
		 */
		for (i = 0; i < ARRAY_SIZE(pd_regs); i++) {
			ret = regmap_read(fg->regmap, pd_regs[i], &value);
			if (ret || (value & pd_masks[i]) != pd_values[i])
				return ret ?: -EBUSY;
		}
	}
	ret = regmap_read(fg->regmap, 0x1310, &value);
	if (ret)
		return ret;
	if (!(value & BIT(4)))
		return -ENODEV;
	if (value & (BIT(3) | BIT(2) | BIT(0))) {
		dev_warn_ratelimited(fg->psy->dev.parent, "DCP check input fault=%#x\n", value);
		return -ERANGE;
	}
	ret = regmap_read(fg->regmap, 0x110b, &value);
	if (ret)
		return ret;
	if ((value & (BIT(4) | BIT(0))) != (BIT(4) | BIT(0)))
		return -EBUSY;
	ret = regmap_read(fg->regmap, 0x1308, &value);
	if (ret)
		return ret;
	if (!pd && !typec_fallback && (value & GENMASK(6, 0)) != BIT(3))
		return -EOPNOTSUPP;
	ret = regmap_read(fg->regmap, 0x150b, &value);
	if (ret)
		return ret;
	if (!(value & BIT(0)) || (value & BIT(6)))
		return -EBUSY;
	ret = regmap_read(fg->regmap, 0x1340, &value);
	if (ret)
		return ret;
	if (value & BIT(0))
		return -EBUSY;
	ret = regmap_read(fg->regmap, 0x1380, &value);
	if (ret)
		return ret;
	if (!(value & BIT(2))) /* Keep the existing hardware AICL enabled. */
		return -EBUSY;
	ret = regmap_read(fg->regmap, 0x1007, &value);
	if (ret)
		return ret;
	if (value & BIT(1)) {
		dev_warn_ratelimited(fg->psy->dev.parent, "DCP check battery OV=%#x\n", value);
		return -ERANGE;
	}
	ret = regmap_read(fg->regmap, 0x100d, &value);
	if (ret)
		return ret;
	/*
	 * Allow soft-cool (BIT(4), <=15C) and apply stock 4.19 JEITA ranges
	 * (fg-gen4-batterydata-pipa-sunwoda-8840mah.dtsi) via ADC5 temperature.
	 * Hard cold/overheat and soft warm remain blocked.
	 */
	if (value & (GENMASK(5, 0) & ~BIT(4))) {
		dev_warn_ratelimited(fg->psy->dev.parent, "DCP check JEITA=%#x\n", value);
		return -ERANGE;
	}
	ret = iio_read_channel_processed(fg->usb_voltage, &uv);
	if (ret < 0)
		return ret;
	if (uv < (contract_uv == 9000000 ? 8000000 : 4500000) ||
	    uv > (contract_uv == 9000000 ? 9600000 : 5500000)) {
		dev_warn_ratelimited(fg->psy->dev.parent, "DCP check VBUS=%duV\n", uv);
		return -ERANGE;
	}
	ret = iio_read_channel_processed(fg->batt_therm, &main_temp);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->slave_therm, &slave_temp);
	if (ret < 0)
		return ret;
	/* ADC5 temperatures are milli-Celsius; follow stock 4.19 >0C..48C bounds. */
	if (min(main_temp, slave_temp) <= 0 ||
	    max(main_temp, slave_temp) > 48000) {
		dev_warn_ratelimited(fg->psy->dev.parent,
			"DCP check temperatures=%d/%dmC\n", main_temp, slave_temp);
		return -ERANGE;
	}
	ret = iio_read_channel_processed(fg->conn_therm, &conn_temp);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->chg_temp, &chg_temp);
	if (ret < 0)
		return ret;
	/* Hard cutoffs above the stepped thermal throttling band (stock 50C conn). */
	if (conn_temp < 0 || conn_temp > 50000 ||
	    chg_temp < 0 || chg_temp > 75000) {
		dev_warn_ratelimited(fg->dev, "DCP check connector/charger=%d/%dmC\n",
				     conn_temp, chg_temp);
		return -ERANGE;
	}
	return 0;
}

/* Higher ICL characterization requires an exact9V/2A accepted contract. */
static int pipa_pd_2a_trial_check(struct pipa_fg *fg)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int ret;

	ret = pipa_icl_trial_check_mode(fg, true);
	if (ret)
		return ret;
	psy = power_supply_get_by_name("tcpm-source-psy-c440000.spmi:pmic@2:typec@1500");
	if (!psy)
		return -ENODEV;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_MAX, &val);
	if (!ret && val.intval != 9000000)
		ret = -ERANGE;
	if (!ret) {
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &val);
		if (!ret && val.intval != 2000000)
			ret = -EOPNOTSUPP;
	}
	power_supply_put(psy);
	return ret;
}

static int pipa_icl_trial_check(struct pipa_fg *fg)
{
	return pipa_icl_trial_check_mode(fg, false);
}

static int pipa_pd_fcc_trial_check(struct pipa_fg *fg)
{
	struct iio_channel *channels[] = { fg->batt_therm, fg->slave_therm,
					 fg->conn_therm, fg->chg_temp };
	static const int low[] = { 20000, 20000, 0, 0 };
	static const int high[] = { 38000, 38000, 40000, 60000 };
	int ret, temp, i;

	ret = pipa_pd_2a_trial_check(fg);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(channels); i++) {
		ret = iio_read_channel_processed(channels[i], &temp);
		if (ret < 0)
			return ret;
		if (temp < low[i] || temp > high[i])
			return -ERANGE;
	}
	return 0;
}

static ssize_t pipa_icl_trial_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count, bool pd, bool fcc_trial)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	static const unsigned int regs[] = { 0x1370, 0x1366, 0x1342, 0x1365 };
	static const unsigned int masks[] = { 0xff, BIT(0), BIT(0), BIT(4) };
	unsigned int saved[ARRAY_SIZE(regs)], max_icl, aicl, verify, ceiling, seq;
	unsigned int saved_fcc = 0;
	bool fcc_touched = false;
	int ret, restore_ret = 0, rc, i;

	/* Legacy "1" selects the validated1A trial. PD-only2000 requires
	 * exact9V/2A and adds bounded1.75A/2A steps; automatic policy unchanged.
	 */
	ret = kstrtouint(buf, 0, &ceiling);
	if (ret || (ceiling != 1 && ceiling != 1000 && ceiling != 1500 &&
		    !(pd && ceiling == 2000)))
		return -EINVAL;
	if (ceiling == 1)
		ceiling = 1000;
	if (fcc_trial && (!pd || ceiling != 2000))
		return -EINVAL;
	if (!mutex_trylock(&fg->apsd_lock))
		return -EBUSY;
	seq = atomic_read(&fg->attach_seq);
	if (fg->auto_enabled || (pd && fg->auto_pd_enabled) || fg->policy_stopped) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = pipa_icl_trial_check_mode(fg, pd);
	if (ret)
		goto unlock;
	if (ceiling == 2000) {
		ret = pipa_pd_2a_trial_check(fg);
		if (ret)
			goto unlock;
	}
	if (fcc_trial) {
		ret = pipa_pd_fcc_trial_check(fg);
		if (ret)
			goto unlock;
		ret = regmap_read(fg->regmap, 0x1061, &saved_fcc);
		if (ret || saved_fcc != 40) {
			ret = ret ?: -EBUSY;
			goto unlock;
		}
	}
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = regmap_read(fg->regmap, regs[i], &saved[i]);
		if (ret)
			goto unlock;
	}
	/* Experiment only from the known500mA baseline. */
	if (saved[0] != 10) {
		ret = -EBUSY;
		goto unlock;
	}
	pm_stay_awake(dev);
	/* Short characterization only:2.5A FCC, never a new automatic limit.
	 * Preserve the known2A baseline for every exit, including failed writes.
	 */
	if (fcc_trial) {
		fcc_touched = true;
		ret = regmap_write(fg->regmap, 0x1061, 50);
		if (!ret) {
			ret = regmap_read(fg->regmap, 0x1061, &verify);
			if (!ret && verify != 50)
				ret = -EIO;
		}
		if (ret)
			goto restore;
	}
	/* E404 SW_OVERRIDE_HC_MODE: configure ICL before enabling HC mode.
	 * Preserve USB2/USB3 bits and all unrelated fields. No suspend override.
	 */
	ret = regmap_write(fg->regmap, 0x1370, 15); /*750mA,50mA steps*/
	if (ret)
		goto restore;
	ret = regmap_update_bits(fg->regmap, 0x1366, BIT(0), BIT(0));
	if (ret)
		goto restore;
	ret = regmap_update_bits(fg->regmap, 0x1342, BIT(0), 0);
	if (ret)
		goto restore;
	ret = regmap_update_bits(fg->regmap, 0x1365, BIT(4), BIT(4));
	if (ret)
		goto restore;
	for (i = 0; i < (ceiling == 2000 ? 160 : 120); i++) {
		msleep(250);
		if (seq != atomic_read(&fg->attach_seq)) {
			ret = -ENODEV;
			break;
		}
		ret = fcc_trial ? pipa_pd_fcc_trial_check(fg) :
			ceiling == 2000 ? pipa_pd_2a_trial_check(fg) :
			pipa_icl_trial_check_mode(fg, pd);
		if (ret)
			break;
		if (fcc_trial) {
			ret = regmap_read(fg->regmap, 0x1061, &verify);
			if (ret || verify != 50) {
				ret = ret ?: -EBUSY;
				break;
			}
		}
		if (i == 19) {
			ret = regmap_write(fg->regmap, 0x1370, 20); /*1A ceiling*/
			if (ret)
				break;
		}
		if (ceiling >= 1500 && (i == 39 || i == 59)) {
			ret = regmap_write(fg->regmap, 0x1370,
					   i == 39 ? 25 : 30);
			if (ret)
				break;
		}
		if (ceiling == 2000 && (i == 79 || i == 99)) {
			ret = regmap_write(fg->regmap, 0x1370,
					   i == 79 ? 35 : 40);
			if (ret)
				break;
		}
		if (i % 4 == 3) {
			ret = regmap_read(fg->regmap, 0x1106, &max_icl);
			if (ret)
				break;
			ret = regmap_read(fg->regmap, 0x1108, &aicl);
			if (ret)
				break;
			dev_info(dev, "%s input trial step=%d max=%u aicl=%u uA\n",
				 pd ? "PD" : "DCP", i, max_icl * 50000, aicl * 50000);
		}
	}
restore:
	/* Lower the current first, then restore each modified mode field. */
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		rc = regmap_update_bits(fg->regmap, regs[i], masks[i], saved[i]);
		if (!rc) {
			rc = regmap_read(fg->regmap, regs[i], &verify);
			if (!rc && (verify & masks[i]) != (saved[i] & masks[i]))
				rc = -EIO;
		}
		if (rc && !restore_ret)
			restore_ret = rc;
	}
	if (fcc_touched) {
		rc = regmap_write(fg->regmap, 0x1061, saved_fcc);
		if (!rc) {
			rc = regmap_read(fg->regmap, 0x1061, &verify);
			if (!rc && verify != saved_fcc)
				rc = -EIO;
		}
		if (rc && !restore_ret)
			restore_ret = rc;
	}
	pm_relax(dev);
	if (restore_ret) {
		dev_err(dev, "%s input trial restoration failed: %d\n",
			pd ? "PD" : "DCP", restore_ret);
		/* Last resort: do not intentionally leave an unverified HC limit. */
		rc = regmap_update_bits(fg->regmap, 0x1340, BIT(0), BIT(0));
		dev_err(dev, "%s input trial fallback input suspend result=%d\n",
			pd ? "PD" : "DCP", rc);
		ret = restore_ret;
	} else {
		dev_info(dev, "%s input trial restored500mA baseline, result=%d\n",
			 pd ? "PD" : "DCP", ret);
	}
unlock:
	mutex_unlock(&fg->apsd_lock);
	return ret ? ret : count;
}

static ssize_t trial_dcp_icl_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return pipa_icl_trial_store(dev, attr, buf, count, false, false);
}
static DEVICE_ATTR_WO(trial_dcp_icl);

static ssize_t trial_pd_icl_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	return pipa_icl_trial_store(dev, attr, buf, count, true, false);
}
static DEVICE_ATTR_WO(trial_pd_icl);

static ssize_t trial_pd_fcc2500_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret || !enabled)
		return -EINVAL;
	return pipa_icl_trial_store(dev, attr, "2000", count, true, true);
}
static DEVICE_ATTR_WO(trial_pd_fcc2500);

static int pipa_user_charge_guard(struct pipa_fg *fg);

static int pipa_qc_update(struct pipa_fg *fg, unsigned int reg,
			  unsigned int mask, unsigned int value)
{
	unsigned int verify;
	int ret = regmap_update_bits(fg->regmap, reg, mask, value);

	if (!ret) {
		ret = regmap_read(fg->regmap, reg, &verify);
		if (!ret && (verify & mask) != (value & mask))
			ret = -EIO;
	}
	return ret;
}

/* apsd_lock held; no other charging owner can run during the bounded trial. */
static int pipa_qc_trial_check(struct pipa_fg *fg, unsigned int seq,
			       bool transition, int *uv)
{
	unsigned int value;
	int ret;

	if (seq != atomic_read(&fg->attach_seq))
		return -ENODEV;
	ret = regmap_read(fg->regmap, 0x1310, &value);
	if (ret || !(value & BIT(4)))
		return ret ?: -ENODEV;
	ret = iio_read_channel_processed(fg->usb_voltage, uv);
	if (ret < 0)
		return ret;
	fg->qc_trial_last_uv = *uv;
	fg->qc_trial_min_uv = fg->qc_trial_min_uv ?
		min(fg->qc_trial_min_uv, *uv) : *uv;
	fg->qc_trial_max_uv = max(fg->qc_trial_max_uv, *uv);
	if (value & (BIT(3) | BIT(2) | BIT(0))) {
		dev_warn(fg->dev, "QC2 trial input fault=%#x VBUS=%duV\n", value, *uv);
		return -ERANGE;
	}
	if (*uv < (transition ? 4750000 : 8500000) || *uv > 9500000) {
		dev_warn(fg->dev, "QC2 trial unexpected VBUS=%duV transition=%d\n", *uv, transition);
		return -ERANGE;
	}
	ret = regmap_read(fg->regmap, 0x150b, &value);
	if (ret || !(value & BIT(0)) || (value & BIT(6)))
		return ret ?: -EBUSY;
	ret = regmap_read(fg->regmap, 0x1340, &value);
	if (ret || (value & BIT(0)))
		return ret ?: -EBUSY;
	ret = regmap_read(fg->regmap, 0x1380, &value);
	if (ret || !(value & BIT(2)))
		return ret ?: -EBUSY;
	ret = pipa_user_charge_guard(fg);
	if (ret)
		return ret;
	return 0;
}

/* E404 QC2 requests9V and limits ICL to1.4A. Reproduce only a short,
 * explicitly requested ramp, preserving firmware FCC/FV and hardware AICL.
 */
static int pipa_qc_trial_9v(struct pipa_fg *fg, unsigned int seq)
{
	unsigned int value;
	int ret, uv, i, target;

	ret = regmap_read(fg->regmap, 0x1042, &value);
	if (ret || !(value & BIT(0)))
		return ret ?: -EBUSY;
	ret = pipa_user_charge_guard(fg);
	if (ret)
		return ret;
	/* Keep the inherited wide range and clear the PD forced-voltage
	 * override for QC2. The OEM0x07 comparison did not fix the ramp.
	 */
	ret = regmap_read(fg->regmap, 0x1360, &value);
	if (ret || (value & 0x0f) != 0x0c)
		return ret ?: -EOPNOTSUPP;
	/* E404 freq_9V1050kHz -> doubled2100kHz lookup code8. */
	ret = pipa_qc_update(fg, 0x1150, 0xff, 8);
	if (!ret)
		ret = pipa_qc_update(fg, 0x135b, GENMASK(7, 6), BIT(6));
	if (!ret)
		ret = pipa_qc_update(fg, 0x1344, 0x0f, 0);
	if (!ret && seq != atomic_read(&fg->attach_seq))
		ret = -ENODEV;
	if (!ret)
		ret = regmap_write(fg->regmap, 0x1343, BIT(4));
	if (ret)
		return ret;
	for (i = 0; i < 30; i++) {
		unsigned int rt, hv, cmd, opt, allowance, range;
		int trace_ret;

		msleep(100);
		ret = pipa_qc_trial_check(fg, seq, true, &uv);
		/* Bounded explicit diagnostic only; do not change voltage policy.
		 * Capture the transition before cleanup restores the saved fields.
		 */
		trace_ret = regmap_read(fg->regmap, 0x1310, &rt);
		if (!trace_ret)
			trace_ret = regmap_read(fg->regmap, 0x1309, &hv);
		if (!trace_ret)
			trace_ret = regmap_read(fg->regmap, 0x1343, &cmd);
		if (!trace_ret)
			trace_ret = regmap_read(fg->regmap, 0x1362, &opt);
		if (!trace_ret)
			trace_ret = regmap_read(fg->regmap, 0x1344, &allowance);
		if (!trace_ret)
			trace_ret = regmap_read(fg->regmap, 0x1360, &range);
		if (!trace_ret)
			dev_info(fg->dev, "QC2 trace step=%d check=%d uv=%d rt=%#x hv=%#x cmd=%#x opt=%#x allowance=%#x range=%#x\n",
				 i, ret, fg->qc_trial_last_uv, rt, hv, cmd, opt, allowance, range);
		else
			dev_info(fg->dev, "QC2 trace step=%d check=%d read_error=%d\n",
				 i, ret, trace_ret);
		if (ret)
			return ret;
		if (uv >= 8500000)
			break;
	}
	if (i == 30)
		return -ETIMEDOUT;
	ret = regmap_read(fg->regmap, 0x1309, &value);
	if (ret || (value & GENMASK(2, 0)) != BIT(1))
		return ret ?: -EIO;
	ret = pipa_qc_update(fg, 0x1366, BIT(0), BIT(0));
	if (!ret)
		ret = pipa_qc_update(fg, 0x1342, BIT(0), 0);
	if (!ret)
		ret = pipa_qc_update(fg, 0x1365, BIT(4), BIT(4));
	if (ret)
		return ret;
	for (i = 0; i < 80; i++) {
		ret = pipa_qc_trial_check(fg, seq, false, &uv);
		if (ret)
			return ret;
		target = i < 20 ? 10 : i < 40 ? 15 : i < 60 ? 20 : 28;
		if (!(i % 20)) {
			ret = pipa_qc_update(fg, 0x1370, 0xff, target);
			if (ret)
				return ret;
			dev_info(fg->dev, "QC2 trial VBUS=%duV ICL=%dmA\n", uv, target * 50);
		}
		msleep(250);
	}
	return 0;
}

/* Explicit root diagnostic: identify at500mA/5V, optionally test QC2 at9V,
 * then restore the attachment's saved configuration. No automatic fast
 * charging, or FCC/FV/chargepump programming, is enabled here.
 */
static int pipa_qc_probe(struct pipa_fg *fg, bool trial_9v)
{
	static const unsigned int regs[] = { 0x1344, 0x135b, 0x1362,
					    0x1150, 0x1370, 0x1366, 0x1342, 0x1365 };
	static const unsigned int masks[] = { 0x0f, GENMASK(7, 6), BIT(6) | BIT(5) | BIT(2),
					     0xff, 0xff, BIT(0), BIT(0), BIT(4) };
	static const unsigned int settings[] = { BIT(0), 0, BIT(6) | BIT(2) };
	unsigned int saved[ARRAY_SIZE(regs)], seq, value, status = 0, result = 0;
	unsigned int last_status = ~0U, last_result = ~0U;
	unsigned int qc2_samples = 0, qc3_samples = 0;
	bool busy = false, initialized = false, powered = false, owned = false;
	bool changed = false;
	int i, ret, rc, restore_error = 0, uv;

	if (!mutex_trylock(&fg->apsd_lock))
		return -EBUSY;
	pm_stay_awake(fg->dev);
	fg->qc_probe_status = 0;
	fg->qc_probe_result = 0;
	fg->qc_probe_min_uv = 0;
	fg->qc_probe_max_uv = 0;
	fg->qc_probe_abort_uv = 0;
	fg->qc_trial_min_uv = 0;
	fg->qc_trial_max_uv = 0;
	fg->qc_trial_last_uv = 0;
	seq = atomic_read(&fg->attach_seq);
	if (fg->auto_enabled || fg->policy_active || fg->policy_stopped) {
		ret = -EBUSY;
		goto out;
	}
	ret = pipa_icl_trial_check(fg);
	if (ret)
		goto out;
	ret = regmap_read(fg->regmap, 0x1370, &value);
	if (ret || value != 10) {
		if (!ret)
			ret = -EBUSY;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = regmap_read(fg->regmap, regs[i], &saved[i]);
		if (ret)
			goto out;
	}
	/* Never take over an existing QC/PD owner or a forced high-voltage path. */
	if ((saved[2] & masks[2]) || (saved[0] & 0x0f) > 1) {
		ret = -EBUSY;
		goto out;
	}
	ret = phy_init(fg->usb_phy);
	if (ret)
		goto out;
	initialized = true;
	ret = phy_power_on(fg->usb_phy);
	if (ret)
		goto cleanup;
	powered = true;
	ret = phy_set_mode_ext(fg->usb_phy, PHY_MODE_USB_DEVICE, PIPA_USB_APSD_BEGIN);
	if (ret)
		goto cleanup;
	owned = true;
	msleep(500);
	if (seq != atomic_read(&fg->attach_seq)) {
		ret = -ENODEV;
		goto cleanup;
	}
	ret = pipa_icl_trial_check(fg);
	if (ret)
		goto cleanup;
	changed = true;
	/* E404 USBIN_ADAPTER_ALLOW_OVERRIDE=FORCE_5V and QC2 maximum=5V.
	 * Enable detection/authentication, explicitly keeping autonomous off.
	 */
	for (i = 0; i < ARRAY_SIZE(settings); i++) {
		ret = regmap_update_bits(fg->regmap, regs[i], masks[i], settings[i]);
		if (!ret) {
			ret = regmap_read(fg->regmap, regs[i], &value);
			if (!ret && (value & masks[i]) != settings[i])
				ret = -EIO;
		}
		if (ret)
			goto cleanup;
	}
	if (!ret)
		ret = regmap_write(fg->regmap, 0x1341, BIT(0));
	if (ret)
		goto cleanup;
	ret = -ETIMEDOUT;
	for (i = 0; i < 120; i++) {
		if (seq != atomic_read(&fg->attach_seq)) {
			ret = -ENODEV;
			break;
		}
		ret = regmap_read(fg->regmap, 0x1310, &value);
		if (ret || !(value & BIT(4))) {
			if (!ret)
				ret = -ENODEV;
			break;
		}
		ret = regmap_read(fg->regmap, 0x1307, &status);
		if (!ret)
			ret = regmap_read(fg->regmap, 0x1308, &result);
		if (ret)
			break;
		ret = iio_read_channel_processed(fg->usb_voltage, &uv);
		if (ret < 0)
			break;
		if (!fg->qc_probe_min_uv || uv < fg->qc_probe_min_uv)
			fg->qc_probe_min_uv = uv;
		fg->qc_probe_max_uv = max(fg->qc_probe_max_uv, uv);
		if (uv < 4750000 || uv > 5500000) {
			fg->qc_probe_abort_uv = uv;
			dev_warn(fg->dev, "QC identification VBUS=%duV outside 5V window\n", uv);
			ret = -ERANGE;
			break;
		}
		if (!(status & BIT(0)))
			busy = true;
		if (status != last_status || result != last_result) {
			dev_info(fg->dev, "QC identify step=%d status=%#x result=%#x uv=%d\n",
				 i, status, result, uv);
			last_status = status;
			last_result = result;
		}
		/* A provisional QC2 result can become authenticated QC3 a few
		 * hundred ms later (0400 trace:43/28 ->47/48). Keep the5V clamp
		 * while classification settles, instead of forcing9V too early.
		 * Pure QC2 still completes without requiring QC3 authentication.
		 */
		if (busy && (status & BIT(0)) && (status & BIT(1))) {
			if ((result & BIT(6)) && (status & BIT(2)))
				qc3_samples++;
			else
				qc3_samples = 0;
			if ((result & BIT(5)) && !(result & BIT(6)) &&
			    (status & (BIT(6) | BIT(2))))
				qc2_samples++;
			else
				qc2_samples = 0;
		} else {
			qc2_samples = 0;
			qc3_samples = 0;
		}
		if (qc3_samples >= 3 || qc2_samples >= 11) {
			ret = 0;
			break;
		}
		ret = -ETIMEDOUT;
		msleep(100);
	}
	fg->qc_probe_status = status;
	fg->qc_probe_result = result;
	if (!ret && trial_9v) {
		if (!(result & BIT(5)) || (result & BIT(6)))
			ret = -EOPNOTSUPP;
		else
			ret = pipa_qc_trial_9v(fg, seq);
	}
cleanup:
	if (changed) {
		/* Reduce ICL before asking the same adapter to return to5V. */
		rc = pipa_qc_update(fg, 0x1370, 0xff, saved[4]);
		if (rc)
			restore_error = rc;
		if (seq == atomic_read(&fg->attach_seq)) {
			rc = regmap_write(fg->regmap, 0x1343, BIT(3));
			if (rc && !restore_error)
				restore_error = rc;
			/* Keep the 5V clamp until the live ADC confirms recovery. */
			for (i = 0; i < 20; i++) {
				rc = iio_read_channel_processed(fg->usb_voltage, &uv);
				if (rc < 0 || (uv >= 4750000 && uv <= 5500000))
					break;
				msleep(50);
			}
			if (rc < 0 || i == 20)
				restore_error = rc < 0 ? rc : -ERANGE;
		}
		for (i = ARRAY_SIZE(regs) - 1; i >= 0; i--) {
			if (restore_error && (i == 0 || i == 3))
				continue; /* retain voltage allowance/9V FSW on failure */
			rc = regmap_update_bits(fg->regmap, regs[i], masks[i], saved[i]);
			if (!rc) {
				rc = regmap_read(fg->regmap, regs[i], &value);
				if (!rc && (value & masks[i]) != (saved[i] & masks[i]))
					rc = -EIO;
			}
			if (rc && !restore_error)
				restore_error = rc;
		}
		if (!restore_error && seq == atomic_read(&fg->attach_seq)) {
			rc = regmap_write(fg->regmap, 0x1341, BIT(0));
			if (rc)
				restore_error = rc;
		}
		if (restore_error) {
			rc = regmap_update_bits(fg->regmap, 0x1340, BIT(0), BIT(0));
			dev_err(fg->dev, "QC probe restore=%d input suspend=%d\n", restore_error, rc);
			ret = restore_error;
		}
	}
	if (owned) {
		rc = phy_set_mode_ext(fg->usb_phy, PHY_MODE_USB_DEVICE, PIPA_USB_APSD_END);
		if (rc)
			ret = rc;
	}
	if (powered)
		phy_power_off(fg->usb_phy);
	if (initialized)
		phy_exit(fg->usb_phy);
out:
	fg->qc_probe_error = ret;
	dev_info(fg->dev, "QC probe status=%#x result=%#x error=%d VBUS=%d..%d abort=%duV\n",
		 status, result, ret, fg->qc_probe_min_uv,
		 fg->qc_probe_max_uv, fg->qc_probe_abort_uv);
	pm_relax(fg->dev);
	mutex_unlock(&fg->apsd_lock);
	return ret;
}

static ssize_t qc_probe_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&fg->apsd_lock);
	len = sysfs_emit(buf, "error=%d status=%#x result=%#x min_uv=%d max_uv=%d abort_uv=%d trial_min_uv=%d trial_max_uv=%d trial_last_uv=%d\n",
			 fg->qc_probe_error, fg->qc_probe_status, fg->qc_probe_result,
			 fg->qc_probe_min_uv, fg->qc_probe_max_uv, fg->qc_probe_abort_uv,
			 fg->qc_trial_min_uv, fg->qc_trial_max_uv, fg->qc_trial_last_uv);
	mutex_unlock(&fg->apsd_lock);
	return len;
}

static ssize_t qc_probe_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret || !enabled)
		return -EINVAL;
	ret = pipa_qc_probe(dev_get_drvdata(dev), false);
	return ret ? ret : count;
}
static struct device_attribute dev_attr_qc_probe = __ATTR(qc_probe, 0600, qc_probe_show, qc_probe_store);

static ssize_t trial_qc2_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret || !enabled)
		return -EINVAL;
	ret = pipa_qc_probe(dev_get_drvdata(dev), true);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(trial_qc2);

static const unsigned int pipa_icl_regs[] = { 0x1370, 0x1366, 0x1342, 0x1365 };
static const unsigned int pipa_icl_masks[] = { 0xff, BIT(0), BIT(0), BIT(4) };

/* apsd_lock held. Lower ICL first and verify all saved fields. */
static int pipa_policy_restore(struct pipa_fg *fg)
{
	unsigned int value;
	int i, ret, error = 0;

	if (!fg->policy_active)
		return 0;
	if (fg->tcpm_owned)
		regmap_write(fg->regmap, 0x1061, 40);
	for (i = 0; i < ARRAY_SIZE(pipa_icl_regs); i++) {
		ret = regmap_update_bits(fg->regmap, pipa_icl_regs[i],
					pipa_icl_masks[i], fg->policy_saved[i]);
		if (!ret) {
			ret = regmap_read(fg->regmap, pipa_icl_regs[i], &value);
			if (!ret && (value & pipa_icl_masks[i]) !=
			    (fg->policy_saved[i] & pipa_icl_masks[i]))
				ret = -EIO;
		}
		if (ret && !error)
			error = ret;
	}
	if (error) {
		ret = regmap_update_bits(fg->regmap, 0x1340, BIT(0), BIT(0));
		dev_err(fg->dev, "Auto %s restore error=%d fallback suspend=%d\n",
			fg->tcpm_owned ? "PD" : "DCP", error, ret);
		fg->policy_blocked = true;
	} else {
		fg->policy_active = false;
		dev_info(fg->dev, "Auto %s restored saved input limits\n",
			 fg->tcpm_owned ? "PD" : "DCP");
	}
	return error;
}

/*
 * Stock 4.19 pipa JEITA float-voltage ranges (M82_sunwoda_8840mah):
 *   <= 15.0C       -> 4.44 V (0x1070 = 84)
 *   15.1 .. 48.0C  -> 4.46 V (0x1070 = 86)
 *   >  48.0C       -> 4.10 V (0x1070 = 50)
 * Bootloader defaults 0x1070 to 88 (4.48 V); clamp to stock JEITA FV.
 */
static void pipa_apply_jeita_fv(struct pipa_fg *fg)
{
	int main_temp, slave_temp, min_temp, max_temp, ret;
	unsigned int target_fv, cur_fv;

	ret = iio_read_channel_processed(fg->batt_therm, &main_temp);
	if (ret < 0)
		return;
	ret = iio_read_channel_processed(fg->slave_therm, &slave_temp);
	if (ret < 0)
		return;
	min_temp = min(main_temp, slave_temp);
	max_temp = max(main_temp, slave_temp);

	if (max_temp > 48000)
		target_fv = 50; /* 4.10 V */
	else if (min_temp <= 15000)
		target_fv = 84; /* 4.44 V */
	else
		target_fv = 86; /* 4.46 V */

	ret = regmap_read(fg->regmap, 0x1070, &cur_fv);
	if (ret || cur_fv == target_fv)
		return;
	ret = regmap_write(fg->regmap, 0x1070, target_fv);
	if (!ret)
		dev_info(fg->dev, "JEITA FV updated: %u -> %u mV (temp=%d/%dmC)\n",
			 3600 + cur_fv * 10, 3600 + target_fv * 10,
			 main_temp, slave_temp);
}

/*
 * Apply stock 4.19 PM8150B charger defaults once at probe:
 *  - ITERM = -400 mA (0x106c BIT(0)=1 sample-count mode, 0x1067/0x1068 big-endian)
 *  - Auto-recharge SoC = 99% (0x107d = DIV_ROUND_CLOSEST(99*255, 100) + 1 = 253)
 */
static void pipa_apply_stock_charger_defaults(struct pipa_fg *fg)
{
	s16 raw_iterm = (s16)((-400 * 32767) / 10000); /* -1310 = 0xfae2 */
	int ret;

	ret = regmap_update_bits(fg->regmap, 0x106c, BIT(0), BIT(0));
	if (!ret)
		ret = regmap_write(fg->regmap, 0x1067, (raw_iterm >> 8) & 0xff);
	if (!ret)
		ret = regmap_write(fg->regmap, 0x1068, raw_iterm & 0xff);
	if (ret)
		dev_warn(fg->dev, "Failed to apply stock ITERM (-400mA): %d\n", ret);

	ret = regmap_write(fg->regmap, 0x107d, 253);
	if (ret)
		dev_warn(fg->dev, "Failed to apply stock auto-recharge SoC (99%%): %d\n", ret);
}

static int pipa_read_thermal_temps(struct pipa_fg *fg, int *min_batt,
				   int *max_batt, int *conn_mc, int *chg_mc)
{
	int main_temp, slave_temp, ret;

	ret = iio_read_channel_processed(fg->batt_therm, &main_temp);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->slave_therm, &slave_temp);
	if (ret < 0)
		return ret;
	*min_batt = min(main_temp, slave_temp);
	*max_batt = max(main_temp, slave_temp);
	if (conn_mc && iio_read_channel_processed(fg->conn_therm, conn_mc) < 0)
		*conn_mc = 0;
	if (chg_mc && iio_read_channel_processed(fg->chg_temp, chg_mc) < 0)
		*chg_mc = 0;
	return 0;
}

static unsigned int pipa_policy_target(struct pipa_fg *fg, unsigned int *fcc_out)
{
	int contract_uv = 5000000, min_temp = 0, max_temp = 0, conn_temp = 0, chg_temp = 0;
	bool is_pd = fg->tcpm_owned && !pipa_pd_contract_check(&contract_uv);
	unsigned int target, fcc;

	if (fg->ramp_count < 5)
		target = 15;
	else if (!fg->tcpm_owned && fg->dcp_limit_ma != 1500)
		target = 20;
	else if (fg->ramp_count < 10)
		target = is_pd ? 30 : 25;
	else if (fg->ramp_count < 15)
		target = is_pd ? 45 : 30;
	else if (fg->ramp_count < 20)
		target = is_pd ? 55 : 36;
	else
		target = is_pd ? 60 : 36;

	if (fg->tcpm_owned && !is_pd) {
		int typec_ua = pipa_tcpm_typec_max_ua();

		if (typec_ua >= 1500000)
			target = min(target, (unsigned int)(typec_ua / 50000));
	}

	fcc = target >= 60 ? 100 : (target >= 50 ? 90 : (target >= 40 ? 80 : (target >= 30 ? 60 : 40)));

	/*
	 * Stock 4.19 pipa JEITA cold ranges (M82_sunwoda_8840mah) and stepped
	 * high-temperature thermal throttling:
	 *   0.1..5.0C  -> FCC 1736mA (cap ICL 1000mA, FCC 1700mA)
	 *   5.1..10.0C -> FCC 4340mA (cap ICL 2500mA, FCC 4300mA)
	 *  10.1..39.0C -> full rate
	 *  39.1..42.0C -> cap ICL 2000mA, FCC 4000mA
	 *  42.1..45.0C -> cap ICL 1500mA, FCC 3000mA
	 *  45.1..48.0C -> cap ICL 1000mA, FCC 2000mA
	 */
	if (pipa_read_thermal_temps(fg, &min_temp, &max_temp, &conn_temp, &chg_temp) < 0 ||
	    min_temp <= 5000) {
		target = min(target, 20U);
		fcc = min(fcc, 34U);
	} else if (min_temp <= 10000) {
		target = min(target, 50U);
		fcc = min(fcc, 86U);
	}

	if (max_temp > 45000) {
		target = min(target, 20U);
		fcc = min(fcc, 40U);
	} else if (max_temp > 42000) {
		target = min(target, 30U);
		fcc = min(fcc, 60U);
	} else if (max_temp > 39000) {
		target = min(target, 40U);
		fcc = min(fcc, 80U);
	}

	if (chg_temp > 65000 || conn_temp > 45000) {
		target = min(target, 30U);
		fcc = min(fcc, 60U);
	} else if (chg_temp > 58000 || conn_temp > 42000) {
		target = min(target, 40U);
		fcc = min(fcc, 80U);
	}

	if (fcc_out)
		*fcc_out = fcc;
	return target;
}

static void pipa_policy_work(struct work_struct *work)
{
	struct pipa_fg *fg = container_of(to_delayed_work(work), struct pipa_fg, policy_work);
	unsigned int present, type, seq, icl_setting, old_target, target, fcc, old_fcc;
	bool detect = false;
	int i, ret;

	if (READ_ONCE(fg->policy_stopped))
		return;
	mutex_lock(&fg->apsd_lock);
	seq = atomic_read(&fg->attach_seq);
	if (fg->retry_seq != seq) {
		fg->retry_seq = seq;
		fg->retries = 0;
		fg->transient_errors = 0;
		fg->fault_recoveries = 0;
		fg->cooldown_polls = 0;
		fg->non_eligible_polls = 0;
		WRITE_ONCE(fg->policy_idle_usb, false);
		/* A failed restore must be retried before clearing the latch. */
		if (!fg->policy_active)
			fg->policy_blocked = false;
	}
	if (!(fg->tcpm_owned ? fg->auto_pd_enabled : fg->auto_enabled) ||
	    fg->policy_stopped) {
		pipa_policy_restore(fg);
		__pm_relax(fg->policy_ws);
		goto unlock;
	}
	ret = regmap_read(fg->regmap, 0x1310, &present);
	if (ret || !(present & BIT(4))) {
		pipa_policy_restore(fg);
		fg->non_eligible_polls = 0;
		WRITE_ONCE(fg->policy_idle_usb, false);
		__pm_relax(fg->policy_ws);
		goto unlock;
	}
	if (fg->policy_active && fg->policy_seq != seq) {
		pipa_policy_restore(fg);
		goto unlock;
	}
	ret = regmap_read(fg->regmap, 0x1308, &type);
	if (ret) {
		pipa_policy_restore(fg);
		goto unlock;
	}
	if (!fg->tcpm_owned && !fg->policy_active && !fg->policy_blocked &&
	    (type & GENMASK(6, 0)) == BIT(4) && fg->retries < 3) {
		fg->retries++;
		detect = true;
		goto unlock;
	}
	ret = pipa_icl_trial_check_mode(fg, fg->tcpm_owned);
	if (ret) {
		if (fg->policy_active) {
			if ((ret == -ETIMEDOUT || ret == -EAGAIN) &&
			    ++fg->transient_errors < 3) {
				dev_dbg(fg->dev, "Auto %s transient check err=%d (%u/3)\n",
					fg->tcpm_owned ? "PD" : "DCP", ret,
					fg->transient_errors);
				goto unlock;
			}
			pipa_policy_restore(fg);
			fg->transient_errors = 0;
			if (++fg->fault_recoveries > 10) {
				fg->policy_blocked = true;
				dev_warn(fg->dev, "Auto %s stopped for this attachment: %d\n",
					 fg->tcpm_owned ? "PD" : "DCP", ret);
			} else {
				fg->cooldown_polls = 3;
				dev_warn(fg->dev, "Auto %s paused (%d), will recover (%u/10)\n",
					 fg->tcpm_owned ? "PD" : "DCP", ret,
					 fg->fault_recoveries);
			}
		} else if (++fg->non_eligible_polls >= 2) {
			/* Non-eligible attachment (e.g. PC SDP 500mA): stop holding
			 * a wakeup source across suspend/resume until replugged.
			 */
			WRITE_ONCE(fg->policy_idle_usb, true);
			__pm_relax(fg->policy_ws);
		}
		goto unlock;
	}
	fg->transient_errors = 0;
	fg->non_eligible_polls = 0;
	WRITE_ONCE(fg->policy_idle_usb, false);
	if (fg->policy_blocked) {
		__pm_relax(fg->policy_ws);
		goto unlock;
	}
	if (!fg->policy_active && fg->cooldown_polls > 0) {
		fg->cooldown_polls--;
		goto unlock;
	}
	if (!fg->policy_active) {
		for (i = 0; i < ARRAY_SIZE(pipa_icl_regs); i++) {
			ret = regmap_read(fg->regmap, pipa_icl_regs[i], &fg->policy_saved[i]);
			if (ret)
				goto unlock;
		}
		/* Only take ownership of the baseline actually hardware-tested. */
		if (fg->policy_saved[0] != 10)
			goto unlock;
		fg->policy_active = true;
		fg->policy_seq = seq;
		fg->ramp_count = 0;
		target = pipa_policy_target(fg, &fcc);
		fg->policy_icl = target;
		fg->policy_fcc = fcc;
		ret = regmap_write(fg->regmap, 0x1370, target);
		if (!ret && fg->tcpm_owned)
			ret = regmap_write(fg->regmap, 0x1061, fcc);
		if (!ret)
			ret = regmap_update_bits(fg->regmap, 0x1366, BIT(0), BIT(0));
		if (!ret)
			ret = regmap_update_bits(fg->regmap, 0x1342, BIT(0), 0);
		if (!ret)
			ret = regmap_update_bits(fg->regmap, 0x1365, BIT(4), BIT(4));
		if (!ret && seq != atomic_read(&fg->attach_seq))
			ret = -ENODEV;
		if (ret) {
			pipa_policy_restore(fg);
			fg->policy_blocked = true;
		} else {
			dev_info(fg->dev, "Auto %s %umA ramp started\n",
				 fg->tcpm_owned ? "PD" : "DCP", target * 50);
		}
	} else {
		/* Detect another owner changing the configuration before updating. */
		ret = regmap_read(fg->regmap, 0x1370, &icl_setting);
		if (ret || icl_setting != fg->policy_icl) {
			pipa_policy_restore(fg);
			fg->policy_blocked = true;
			__pm_relax(fg->policy_ws);
			goto unlock;
		}
		old_target = fg->policy_icl;
		old_fcc = fg->policy_fcc;
		if (fg->ramp_count < 20)
			fg->ramp_count++;
		target = pipa_policy_target(fg, &fcc);
		ret = 0;
		if (target != old_target || (fg->tcpm_owned && fcc != old_fcc)) {
			if (target != old_target)
				ret = regmap_write(fg->regmap, 0x1370, target);
			if (!ret && fg->tcpm_owned && fcc != old_fcc)
				ret = regmap_write(fg->regmap, 0x1061, fcc);
		}
		if (ret || seq != atomic_read(&fg->attach_seq)) {
			pipa_policy_restore(fg);
			fg->policy_blocked = true;
		} else if (target != old_target || (fg->tcpm_owned && fcc != old_fcc)) {
			fg->policy_icl = target;
			fg->policy_fcc = fcc;
			dev_info(fg->dev, "Auto %s limit=%umA fcc=%umA applied\n",
				 fg->tcpm_owned ? "PD" : "DCP", target * 50, fcc * 50);
		}
	}
	/* Verify final register state matches what we programmed. */
	if (fg->policy_active) {
		ret = regmap_read(fg->regmap, 0x1370, &icl_setting);
		if (ret || icl_setting != fg->policy_icl) {
			pipa_policy_restore(fg);
			fg->policy_blocked = true;
			__pm_relax(fg->policy_ws);
		} else if (fg->ramp_count < 20) {
			__pm_wakeup_event(fg->policy_ws, 2000);
		} else {
			__pm_relax(fg->policy_ws);
		}
	}
unlock:
	mutex_unlock(&fg->apsd_lock);
	if (detect) {
		ret = pipa_rerun_apsd(fg);
		dev_info(fg->dev, "Auto FLOAT recheck attempt=%u result=%d\n", fg->retries, ret);
	}
	if (!READ_ONCE(fg->policy_stopped))
		schedule_delayed_work(&fg->policy_work,
			msecs_to_jiffies(READ_ONCE(fg->policy_active) ? 1000 : 5000));
}

static ssize_t auto_dcp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&fg->apsd_lock);
	len = sysfs_emit(buf, "enabled=%d active=%d blocked=%d attempts=%u\n",
		fg->auto_enabled, !fg->tcpm_owned && fg->policy_active,
		!fg->tcpm_owned && fg->policy_blocked, fg->retries);
	mutex_unlock(&fg->apsd_lock);
	return len;
}

static ssize_t auto_dcp_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret)
		return ret;
	if (enabled && fg->tcpm_owned)
		return -EBUSY;
	mutex_lock(&fg->apsd_lock);
	fg->auto_enabled = enabled;
	fg->non_eligible_polls = 0;
	WRITE_ONCE(fg->policy_idle_usb, false);
	if (!enabled && !fg->tcpm_owned)
		ret = pipa_policy_restore(fg);
	mutex_unlock(&fg->apsd_lock);
	if (!READ_ONCE(fg->policy_stopped))
		mod_delayed_work(system_wq, &fg->policy_work, 0);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(auto_dcp);

static ssize_t auto_pd_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&fg->apsd_lock);
	len = sysfs_emit(buf, "enabled=%d active=%d blocked=%d limit_ma=%u\n",
		fg->auto_pd_enabled, fg->tcpm_owned && fg->policy_active,
		fg->tcpm_owned && fg->policy_blocked,
		fg->tcpm_owned && fg->policy_active ? fg->policy_icl * 50 : 500);
	mutex_unlock(&fg->apsd_lock);
	return len;
}

static ssize_t auto_pd_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret)
		return ret;
	if (!fg->tcpm_owned)
		return -EOPNOTSUPP;
	mutex_lock(&fg->apsd_lock);
	if (fg->policy_stopped) {
		ret = -EBUSY;
	} else {
		fg->auto_pd_enabled = enabled;
		fg->non_eligible_polls = 0;
		WRITE_ONCE(fg->policy_idle_usb, false);
		if (!enabled)
			ret = pipa_policy_restore(fg);
		if (!fg->policy_active)
			fg->policy_blocked = false;
	}
	mutex_unlock(&fg->apsd_lock);
	if (!ret)
		mod_delayed_work(system_wq, &fg->policy_work, 0);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(auto_pd);

/* Explicit laboratory ceiling. Change only after disabling automatic control.
 * Zero-initialized default remains the hardware-validated 1A policy.
 */
static ssize_t auto_dcp_limit_ma_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(fg->dcp_limit_ma) ?: 1000);
}

static ssize_t auto_dcp_limit_ma_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	unsigned int limit;
	int ret = kstrtouint(buf, 0, &limit);

	if (ret || (limit != 1000 && limit != 1500))
		return -EINVAL;
	mutex_lock(&fg->apsd_lock);
	if (fg->auto_enabled || fg->policy_active || fg->policy_stopped)
		ret = -EBUSY;
	else
		fg->dcp_limit_ma = limit;
	mutex_unlock(&fg->apsd_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(auto_dcp_limit_ma);

/* ADC5 temperature channels report milli-Celsius. Do not fabricate values
 * when a conversion fails; these diagnostics precede any QC policy.
 */
static ssize_t charge_temperatures_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	int main, slave, conn, chg, ret;

	ret = iio_read_channel_processed(fg->batt_therm, &main);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->slave_therm, &slave);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->conn_therm, &conn);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_processed(fg->chg_temp, &chg);
	if (ret < 0)
		return ret;
	return sysfs_emit(buf, "battery=%d slave=%d connector=%d charger=%d mC\n",
			  main, slave, conn, chg);
}
static DEVICE_ATTR_RO(charge_temperatures);

static struct attribute *pipa_fg_attrs[] = {
	&dev_attr_trial_qc2.attr,
	&dev_attr_qc_probe.attr,
	&dev_attr_charge_temperatures.attr,
	&dev_attr_auto_dcp_limit_ma.attr,
	&dev_attr_auto_dcp.attr,
	&dev_attr_auto_pd.attr,
	&dev_attr_trial_pd_fcc2500.attr,
	&dev_attr_rerun_apsd.attr,
	&dev_attr_trial_dcp_icl.attr,
	&dev_attr_trial_pd_icl.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pipa_fg);

static int pipa_tcpm_report(enum power_supply_property prop,
			    union power_supply_propval *val)
{
	struct power_supply *psy;
	union power_supply_propval online;
	int ret;

	psy = power_supply_get_by_name("tcpm-source-psy-c440000.spmi:pmic@2:typec@1500");
	if (!psy) {
		/* A DT-enabled port need not have registered TCPM yet. */
		if (prop == POWER_SUPPLY_PROP_USB_TYPE) {
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			return 0;
		}
		return -ENODATA;
	}
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &online);
	if (!ret && online.intval != 1) {
		val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		ret = prop == POWER_SUPPLY_PROP_USB_TYPE ? 0 : -ENODATA;
	} else if (!ret) {
		ret = power_supply_get_property(psy, prop, val);
	}
	power_supply_put(psy);
	return ret;
}

/* Downstream ABI used by batterysecret; derive from the live protocol owner. */
static ssize_t real_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct pipa_fg *fg = power_supply_get_drvdata(psy);
	unsigned int value;
	const char *name = "Unknown";
	int ret;

	if (fg->tcpm_owned) {
		union power_supply_propval type;

		ret = pipa_tcpm_report(POWER_SUPPLY_PROP_USB_TYPE, &type);
		if (ret)
			return ret;
		if (type.intval == POWER_SUPPLY_USB_TYPE_PD ||
		    type.intval == POWER_SUPPLY_USB_TYPE_PD_PPS ||
		    type.intval == POWER_SUPPLY_USB_TYPE_PD_SPR_AVS ||
		    type.intval == POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS)
			name = "USB_PD";
		else if (type.intval == POWER_SUPPLY_USB_TYPE_C)
			name = "USB_C";
		goto out;
	}

	ret = regmap_read(fg->regmap, 0x1310, &value);
	if (ret)
		return ret;
	if (!(value & BIT(4)))
		goto out;
	ret = regmap_read(fg->regmap, 0x1307, &value);
	if (ret)
		return ret;
	if (!(value & BIT(0)))
		goto out;
	ret = regmap_read(fg->regmap, 0x1308, &value);
	if (ret)
		return ret;
	if (value & BIT(6))
		name = "USB_HVDCP_3";
	else if (value & BIT(5))
		name = "USB_HVDCP";
	else if (value & BIT(4))
		name = "USB_FLOAT";
	else if (value & BIT(3))
		name = "USB_DCP";
	else if (value & BIT(2))
		name = "USB_CDP";
	else if (value & BIT(1))
		name = "USB_DCP"; /* Other charging port, as in E404 apsd_result. */
	else if (value & BIT(0))
		name = "USB";
out:
	return sysfs_emit(buf, "%s\n", name);
}
static DEVICE_ATTR_RO(real_type);
static struct attribute *pipa_usb_compat_attrs[] = {
	&dev_attr_real_type.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pipa_usb_compat);

/* SMB5 read-only status, from E404 smb5-reg.h / smb5-lib.c. */
static int pipa_usb_get_property(struct power_supply *psy,
			       enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct pipa_fg *fg = power_supply_get_drvdata(psy);
	unsigned int value;
	union power_supply_propval usb_type;
	int ret;

	if (fg->tcpm_owned && (prop == POWER_SUPPLY_PROP_USB_TYPE ||
			       prop == POWER_SUPPLY_PROP_VOLTAGE_MAX))
		return pipa_tcpm_report(prop, val);

	switch (prop) {
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* E404 PM8150B:0.2V/A in buck mode. Do not use this
		 * scaling for a source/boost role, whose gain is different.
		 */
		ret = regmap_read(fg->regmap, 0x150b, &value);
		if (ret)
			return ret;
		if (value & BIT(6))
			return -ENODATA;
		ret = regmap_read(fg->regmap, 0x1310, &value);
		if (ret)
			return ret;
		if (!(value & BIT(4))) {
			val->intval = 0;
			return 0;
		}
		ret = iio_read_channel_processed(fg->usb_current, &val->intval);
		if (ret < 0)
			return ret;
		val->intval = DIV_ROUND_CLOSEST(val->intval * 100, 20);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		/* ADC5 processed voltage is in microvolts, as in E404 SMB5. */
		ret = iio_read_channel_processed(fg->usb_voltage, &val->intval);
		return ret < 0 ? ret : 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		ret = pipa_usb_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE,
					  &usb_type);
		if (ret)
			return ret;
		/* BC1.2 nominal 5V; never infer a QC/PD voltage from DCP alone.
		 * For DCP additionally require an exact non-QC result and a
		 * live 5V input. Higher-voltage contracts need their own owner.
		 */
		if (usb_type.intval == POWER_SUPPLY_USB_TYPE_DCP) {
			ret = regmap_read(fg->regmap, 0x1308, &value);
			if (ret)
				return ret;
			if ((value & GENMASK(6, 0)) != BIT(3))
				return -ENODATA;
			ret = iio_read_channel_processed(fg->usb_voltage, &val->intval);
			if (ret < 0)
				return ret;
			if (val->intval < 4750000 || val->intval > 5500000)
				return -ENODATA;
			val->intval = 5000000;
			return 0;
		}
		if (usb_type.intval != POWER_SUPPLY_USB_TYPE_SDP &&
		    usb_type.intval != POWER_SUPPLY_USB_TYPE_CDP)
			return -ENODATA;
		val->intval = 5000000;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		/* SMB5 ICL_MAX_STATUS: input ceiling, not measured battery current. */
		ret = regmap_read(fg->regmap, 0x1106, &value);
		if (!ret)
			val->intval = value * 50000;
		return ret;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		/* Configured SMB5 input limit, distinct from actual ADC current. */
		ret = regmap_read(fg->regmap, 0x1370, &value);
		if (!ret)
			val->intval = value * 50000;
		return ret;
	case POWER_SUPPLY_PROP_PRESENT:
		ret = regmap_read(fg->regmap, 0x1310, &value);
		if (!ret)
			val->intval = !!(value & BIT(4));
		return ret;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(fg->regmap, 0x110b, &value);
		if (!ret)
			val->intval = (value & BIT(4)) && (value & BIT(0));
		return ret;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		ret = regmap_read(fg->regmap, 0x1310, &value);
		if (ret || !(value & BIT(4)))
			return ret;
		ret = regmap_read(fg->regmap, 0x1307, &value);
		if (ret || !(value & BIT(0)))
			return ret;
		ret = regmap_read(fg->regmap, 0x1308, &value);
		if (ret)
			return ret;
		if (value & BIT(3))
			val->intval = POWER_SUPPLY_USB_TYPE_DCP;
		else if (value & BIT(2))
			val->intval = POWER_SUPPLY_USB_TYPE_CDP;
		else if (value & BIT(0))
			val->intval = POWER_SUPPLY_USB_TYPE_SDP;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property pipa_usb_properties[] = {
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static const struct power_supply_desc pipa_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_C) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_SPR_AVS) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS),
	.properties = pipa_usb_properties,
	.num_properties = ARRAY_SIZE(pipa_usb_properties),
	.get_property = pipa_usb_get_property,
};

/* Read live/shadow pairs; never publish a torn sample as battery data. */
static int pipa_fg_sample(struct pipa_fg *fg, u32 reg, u32 copy,
			 unsigned int len, u8 *value)
{
	u8 shadow[2];
	int ret, i;

	for (i = 0; i < 5; i++) {
		ret = regmap_bulk_read(fg->regmap, fg->base + reg, value, len);
		if (ret)
			return ret;
		ret = regmap_bulk_read(fg->regmap, fg->base + copy, shadow, len);
		if (ret)
			return ret;
		if (!memcmp(value, shadow, len))
			return 0;
	}
	return -EAGAIN;
}

static int pipa_fg_get_property(struct power_supply *psy,
			       enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct pipa_fg *fg = power_supply_get_drvdata(psy);
	unsigned int status;
	u8 sample[2];
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		ret = regmap_read(fg->regmap, 0x1061, &status);
		if (!ret)
			val->intval = status * 50000;
		return ret;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		ret = regmap_read(fg->regmap, 0x1070, &status);
		if (!ret)
			val->intval = 3600000 + status * 10000;
		return ret;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = regmap_read(fg->regmap, 0x1006, &status);
		if (ret)
			return ret;
		switch (status & GENMASK(2, 0)) {
		case 1:
		case 2:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case 3:
		case 4:
			/* ACK has no taper enum; CC/CV are active main charging.
			 * This phase does not advertise a QC/PD input contract.
			 */
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
			break;
		default:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		}
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		/* Live SMB5 safety flags; not a battery capacity/age percentage. */
		ret = regmap_read(fg->regmap, 0x1007, &status);
		if (ret)
			return ret;
		if (status & BIT(1)) {
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
			return 0;
		}
		ret = regmap_read(fg->regmap, 0x100d, &status);
		if (ret)
			return ret;
		if (status & (BIT(2) | BIT(0)))
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (status & (BIT(3) | BIT(1)))
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (status & BIT(4))
			val->intval = POWER_SUPPLY_HEALTH_COOL;
		else if (status & BIT(5))
			val->intval = POWER_SUPPLY_HEALTH_WARM;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_TEMP: {
		int main_temp, slave_temp;

		ret = iio_read_channel_processed(fg->batt_therm, &main_temp);
		if (ret < 0)
			return ret;
		ret = iio_read_channel_processed(fg->slave_therm, &slave_temp);
		if (ret < 0)
			return ret;
		/* Downstream pipa reports the hotter of the two battery sensors. */
		val->intval = max(main_temp, slave_temp) / 100;
		return 0;
	}
	case POWER_SUPPLY_PROP_PRESENT:
		ret = regmap_read(fg->regmap, fg->base + 0x107, &status);
		if (ret)
			return ret;
		val->intval = !(status & BIT(2));
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(fg->regmap, 0x110b, &status);
		if (ret)
			return ret;
		if (!(status & BIT(4)) || !(status & BIT(0))) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
		ret = regmap_read(fg->regmap, 0x1006, &status);
		if (ret)
			return ret;
		switch (status & GENMASK(2, 0)) {
		case 1: /* trickle */
		case 2: /* pre-charge */
		case 3: /* full-on */
		case 4: /* taper */
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 5: /* terminated */
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		default: /* inhibit / pause / disable */
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = pipa_fg_sample(fg, 0x09, 0x0a, 1, sample);
		if (ret)
			return ret;
		val->intval = DIV_ROUND_CLOSEST(sample[0] * 100, 255);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = pipa_fg_sample(fg, 0x1a0, 0x1a6, 2, sample);
		if (ret)
			return ret;
		val->intval = div_u64((u64)get_unaligned_le16(sample) * 122070, 1000);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = pipa_fg_sample(fg, 0x1a2, 0x1a8, 2, sample);
		if (ret)
			return ret;
		/* Gauge polarity is positive for discharge. Android's battery
		 * current ABI requires positive net charge, negative net discharge.
		 */
		val->intval = -div_s64((s64)(s16)get_unaligned_le16(sample) * 488281, 1000);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = 8840000;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		ret = pipa_fg_sample(fg, 0x09, 0x0a, 1, sample);
		if (ret)
			return ret;
		val->intval = div_u64((u64)sample[0] * 8840000, 255);
		return 0;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = 0;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property pipa_fg_properties[] = {
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

/* User controls may reduce the firmware FCC and restore it up to the probe
 * ceiling, never raise it for fast charging. Hardware JEITA remains intact.
 */
static int pipa_user_charge_guard(struct pipa_fg *fg)
{
	struct iio_channel *channels[] = { fg->batt_therm, fg->slave_therm,
					 fg->conn_therm, fg->chg_temp };
	static const int low[] = { 15000, 15000, 0, 0 };
	static const int high[] = { 40000, 40000, 45000, 70000 };
	unsigned int value;
	int i, temp, ret;

	ret = regmap_read(fg->regmap, 0x1007, &value);
	if (ret || (value & BIT(1)))
		return ret ?: -ERANGE;
	ret = regmap_read(fg->regmap, 0x100d, &value);
	if (ret || (value & GENMASK(5, 0)))
		return ret ?: -ERANGE;
	for (i = 0; i < ARRAY_SIZE(channels); i++) {
		ret = iio_read_channel_processed(channels[i], &temp);
		if (ret < 0)
			return ret;
		if (temp < low[i] || temp > high[i])
			return -ERANGE;
	}
	return 0;
}

/* apsd_lock held; verify hardware, with best-effort rollback on error. */
static int pipa_user_write(struct pipa_fg *fg, unsigned int reg,
			   unsigned int mask, unsigned int value)
{
	unsigned int old, verify;
	int ret, rc;

	ret = regmap_read(fg->regmap, reg, &old);
	if (ret)
		return ret;
	ret = regmap_update_bits(fg->regmap, reg, mask, value);
	if (!ret) {
		ret = regmap_read(fg->regmap, reg, &verify);
		if (!ret && (verify & mask) != (value & mask))
			ret = -EIO;
	}
	if (ret) {
		rc = regmap_update_bits(fg->regmap, reg, mask, old);
		if (rc)
			dev_err(fg->dev, "User charge control rollback failed: %d\n", rc);
	}
	return ret;
}

static int pipa_fg_set_property(struct power_supply *psy,
				enum power_supply_property prop,
				const union power_supply_propval *val)
{
	struct pipa_fg *fg = power_supply_get_drvdata(psy);
	unsigned int old;
	int ret;

	if (prop != POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX)
		return -EINVAL;
	if (val->intval < 50000 || val->intval > fg->user_fcc_ceiling_ua ||
	    val->intval % 50000)
		return -ERANGE;
	mutex_lock(&fg->apsd_lock);
	if (fg->policy_stopped) {
		ret = -EBUSY;
		goto out;
	}
	ret = regmap_read(fg->regmap, 0x1061, &old);
	if (!ret && val->intval > old * 50000)
		ret = pipa_user_charge_guard(fg);
	if (!ret)
		ret = pipa_user_write(fg, 0x1061, 0xff, val->intval / 50000);
out:
	mutex_unlock(&fg->apsd_lock);
	if (!ret)
		power_supply_changed(psy);
	return ret;
}

static int pipa_fg_property_is_writeable(struct power_supply *psy,
					 enum power_supply_property prop)
{
	return prop == POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX;
}

static ssize_t charging_enabled_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = power_supply_get_drvdata(dev_get_drvdata(dev));
	unsigned int value;
	int ret = regmap_read(fg->regmap, 0x1042, &value);

	return ret ? ret : sysfs_emit(buf, "%u\n", !!(value & BIT(0)));
}

static ssize_t charging_enabled_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct pipa_fg *fg = power_supply_get_drvdata(dev_get_drvdata(dev));
	unsigned int old;
	bool enable;
	int ret = kstrtobool(buf, &enable);

	if (ret)
		return ret;
	mutex_lock(&fg->apsd_lock);
	if (fg->policy_stopped) {
		ret = -EBUSY;
		goto out;
	}
	ret = regmap_read(fg->regmap, 0x1042, &old);
	if (ret)
		goto out;
	if (enable) {
		if (old & BIT(0))
			goto out;
		/* Only undo a pause made through this interface. */
		if (!fg->user_paused) {
			ret = -EPERM;
			goto out;
		}
		ret = pipa_user_charge_guard(fg);
		if (ret)
			goto out;
	}
	ret = pipa_user_write(fg, 0x1042, BIT(0), enable ? BIT(0) : 0);
	if (!ret) {
		if (enable)
			fg->user_paused = false;
		else if (old & BIT(0))
			fg->user_paused = true;
	}
out:
	mutex_unlock(&fg->apsd_lock);
	if (!ret)
		power_supply_changed(fg->psy);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(charging_enabled);
static struct device_attribute dev_attr_battery_charging_enabled =
	__ATTR(battery_charging_enabled, 0644, charging_enabled_show, charging_enabled_store);

static struct attribute *pipa_battery_compat_attrs[] = {
	&dev_attr_charging_enabled.attr,
	&dev_attr_battery_charging_enabled.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pipa_battery_compat);

static const struct power_supply_desc pipa_fg_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pipa_fg_properties,
	.num_properties = ARRAY_SIZE(pipa_fg_properties),
	.get_property = pipa_fg_get_property,
	.set_property = pipa_fg_set_property,
	.property_is_writeable = pipa_fg_property_is_writeable,
};

/*
 * Explicit, synchronous NU1665 power/read/off diagnostic. No TX command.
 * Preserve DCIN bits, serialize with existing USB charging controls, and
 * release power on every path. Caller holds a power_supply reference.
 */
int pipa_pen_run_test(struct power_supply *psy, struct gpio_desc *tx,
		     struct gpio_desc *boost, struct regmap *chip,
		     unsigned int *version, unsigned int *crc,
		     int (*run)(void *data), void *data)
{
	struct pipa_fg *fg;
	unsigned int saved_cmd, saved_pull, verify;
	int ret, cleanup = 0, rc;

	if (psy->desc != &pipa_fg_desc)
		return -ENODEV;
	fg = power_supply_get_drvdata(psy);
	if (!mutex_trylock(&fg->pen_lock))
		return -EBUSY;
	if (!mutex_trylock(&fg->apsd_lock)) {
		mutex_unlock(&fg->pen_lock);
		return -EBUSY;
	}
	ret = regmap_read(fg->regmap, 0x1440, &saved_cmd);
	if (ret)
		goto unlock;
	ret = regmap_read(fg->regmap, 0x1445, &saved_pull);
	if (ret)
		goto unlock;
	pm_stay_awake(fg->dev);
	gpiod_set_value_cansleep(tx, 1);
	msleep(100);
	gpiod_set_value_cansleep(boost, 1);
	/* Match the original SMB5 SW_DISABLE_DC_EN transition. */
	ret = regmap_update_bits(fg->regmap, 0x1440, BIT(0), BIT(0));
	if (ret)
		goto restore;
	ret = regmap_update_bits(fg->regmap, 0x1440, BIT(1) | BIT(2), BIT(1));
	if (ret)
		goto restore;
	ret = regmap_update_bits(fg->regmap, 0x1445, BIT(0) | BIT(1),
				 BIT(0) | BIT(1));
	if (ret)
		goto restore;
	usleep_range(10000, 12000);
	ret = regmap_update_bits(fg->regmap, 0x1440, BIT(0), saved_cmd & BIT(0));
	if (ret)
		goto restore;
	msleep(100);
	ret = regmap_read(chip, 0x002c, version);
	if (ret)
		goto restore;
	/* Original fw_crc_chk: mode 2 checks CRC; mode 1 would enable TX. */
	ret = regmap_write(chip, 0x0063, 0x02);
	if (ret)
		goto restore;
	msleep(100);
	ret = regmap_read(chip, 0x0028, crc);
	if (ret)
		goto restore;
	ret = regmap_read(chip, 0x002c, version);
	if (!ret && *crc != 0x66)
		ret = -EBADMSG;
	if (!ret && run) {
		if (*version != 0x11)
			ret = -EPROTO;
		else {
			/* USB controls do not touch DCIN; do not block them for a session. */
			mutex_unlock(&fg->apsd_lock);
			ret = run(data);
			mutex_lock(&fg->apsd_lock);
		}
	}
restore:
	/* Attempt every restore step even if another transfer failed. */
	rc = regmap_update_bits(fg->regmap, 0x1440, BIT(0), BIT(0));
	if (rc && !cleanup)
		cleanup = rc;
	rc = regmap_update_bits(fg->regmap, 0x1440, BIT(1) | BIT(2), saved_cmd);
	if (rc && !cleanup)
		cleanup = rc;
	rc = regmap_update_bits(fg->regmap, 0x1445, BIT(0) | BIT(1), saved_pull);
	if (rc && !cleanup)
		cleanup = rc;
	usleep_range(10000, 12000);
	rc = regmap_update_bits(fg->regmap, 0x1440, BIT(0), saved_cmd);
	if (rc && !cleanup)
		cleanup = rc;
	gpiod_set_value_cansleep(boost, 0);
	msleep(100);
	gpiod_set_value_cansleep(tx, 0);
	rc = regmap_read(fg->regmap, 0x1440, &verify);
	if (rc || ((verify ^ saved_cmd) & GENMASK(2, 0)))
		cleanup = rc ? rc : -EIO;
	rc = regmap_read(fg->regmap, 0x1445, &verify);
	if (rc || ((verify ^ saved_pull) & GENMASK(1, 0)))
		cleanup = rc ? rc : -EIO;
	pm_relax(fg->dev);
	if (cleanup) {
		dev_err(fg->dev, "pen diagnostic DCIN restore failed: %d\n", cleanup);
		ret = cleanup;
	}
unlock:
	mutex_unlock(&fg->apsd_lock);
	mutex_unlock(&fg->pen_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(pipa_pen_run_test);

int pipa_pen_read_version(struct power_supply *psy, struct gpio_desc *tx,
			  struct gpio_desc *boost, struct regmap *chip,
			  unsigned int *version, unsigned int *crc)
{
	return pipa_pen_run_test(psy, tx, boost, chip, version, crc, NULL, NULL);
}
EXPORT_SYMBOL_GPL(pipa_pen_read_version);

/* Donor MiCharge reads wireless_master/reverse_pen_soc. */
static ssize_t reverse_pen_soc_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(fg->pen_soc));
}
static DEVICE_ATTR_RO(reverse_pen_soc);

static ssize_t reverse_pen_chg_state_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(fg->pen_state));
}
static DEVICE_ATTR_RO(reverse_pen_chg_state);

static ssize_t pen_mac_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%llx\n", READ_ONCE(fg->pen_mac));
}
static DEVICE_ATTR_RO(pen_mac);

static struct attribute *pipa_pen_report_attrs[] = {
	&dev_attr_reverse_pen_soc.attr,
	&dev_attr_reverse_pen_chg_state.attr,
	&dev_attr_pen_mac.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pipa_pen_report);

int pipa_pen_publish(struct power_supply *psy, int soc, int state, const u8 *mac)
{
	char soc_event[48], state_event[48], mac_event[48];
	char *env[4];
	struct pipa_fg *fg;
	u64 address = 0;
	int i;

	if (psy->desc != &pipa_fg_desc || (state != 2 && state != 4))
		return -EINVAL;
	fg = power_supply_get_drvdata(psy);
	if (state == 4 && (soc < 0 || soc > 100 || !mac))
		return -EINVAL;
	if (mac)
		for (i = 0; i < 6; i++)
			address |= (u64)mac[i] << (8 * i);
	if (state == 4 && !address)
		return -ENODATA;
	/* Match downstream UI mapping; preserve last good SOC when stopping. */
	if (soc >= 0 && soc <= 100)
		WRITE_ONCE(fg->pen_soc, min(soc + 1, 100));
	WRITE_ONCE(fg->pen_mac, address);
	WRITE_ONCE(fg->pen_state, state);
	env[0] = soc_event;
	env[1] = state_event;
	env[2] = mac_event;
	env[3] = NULL;
	scnprintf(soc_event, sizeof(soc_event), "POWER_SUPPLY_REVERSE_PEN_SOC=%u",
		  READ_ONCE(fg->pen_soc));
	scnprintf(state_event, sizeof(state_event), "POWER_SUPPLY_REVERSE_PEN_CHG_STATE=%d", state);
	scnprintf(mac_event, sizeof(mac_event), "POWER_SUPPLY_PEN_MAC=%llx", address);
	return kobject_uevent_env(&fg->xm_wireless->kobj, KOBJ_CHANGE, env);
}
EXPORT_SYMBOL_GPL(pipa_pen_publish);

/* Xiaomi's ordinary quick-charge enum is 0=normal, 1=fast, as in
 * pipa's downstream smblib_get_quick_charge_type(). Do not advertise
 * authenticated/Turbo charging without a working authentication backend.
 * This is reporting only: no input limit, PDO or charger register writes.
 */
static int pipa_quick_charge_type(struct pipa_fg *fg)
{
	union power_supply_propval val;
	int ret;

	ret = pipa_usb_get_property(fg->usb, POWER_SUPPLY_PROP_PRESENT, &val);
	if (ret)
		return ret;
	if (!val.intval)
		return 0;
	ret = pipa_usb_get_property(fg->usb, POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret)
		return ret;
	if (!val.intval)
		return 0;
	ret = pipa_fg_get_property(fg->psy, POWER_SUPPLY_PROP_HEALTH, &val);
	if (ret)
		return ret;
	if (val.intval != POWER_SUPPLY_HEALTH_GOOD &&
	    val.intval != POWER_SUPPLY_HEALTH_COOL &&
	    val.intval != POWER_SUPPLY_HEALTH_WARM)
		return 0;
	/* Only the live protocol owner can identify PD. A high ADC voltage,
	 * CHARGE_TYPE_FAST (CC/CV), DCP detection or user ICL is insufficient.
	 */
	ret = pipa_usb_get_property(fg->usb, POWER_SUPPLY_PROP_USB_TYPE, &val);
	if (ret)
		return ret;
	return val.intval == POWER_SUPPLY_USB_TYPE_PD;
}

static ssize_t quick_charge_type_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	int type = pipa_quick_charge_type(dev_get_drvdata(dev));

	return type < 0 ? type : sysfs_emit(buf, "%d\n", type);
}
static DEVICE_ATTR_RO(quick_charge_type);

/* MiuiBatteryServiceImpl listens for this exact environment key, not just
 * generic battery updates. Use the same live value as the read-only getter.
 * Retry a failed send, and emit only changes from the existing freezable poll
 * so this compatibility path creates no timer or wakeup source of its own.
 */
static void pipa_quick_charge_notify(struct pipa_fg *fg)
{
	char event[48];
	char *env[] = { event, NULL };
	int type = pipa_quick_charge_type(fg);
	int ret;

	if (type < 0 || type == fg->last_quick_charge_type)
		return;
	scnprintf(event, sizeof(event), "POWER_SUPPLY_QUICK_CHARGE_TYPE=%d", type);
	ret = kobject_uevent_env(&fg->usb->dev.kobj, KOBJ_CHANGE, env);
	if (!ret)
		fg->last_quick_charge_type = type;
}

static struct attribute *pipa_charger_common_attrs[] = {
	&dev_attr_quick_charge_type.attr,
	NULL,
};

static const struct attribute_group pipa_charger_common_group = {
	.name = "charger_common",
	.attrs = pipa_charger_common_attrs,
};

static const struct attribute_group *pipa_xm_charger_groups[] = {
	&pipa_charger_common_group,
	NULL,
};

static void pipa_xm_power_destroy(void *data)
{
	struct pipa_fg *fg = data;

	device_unregister(fg->xm_wireless);
	device_unregister(fg->xm_charger);
	class_destroy(fg->xm_power_class);
}

static int pipa_xm_power_register(struct pipa_fg *fg)
{
	fg->xm_power_class = class_create("xm_power");
	if (IS_ERR(fg->xm_power_class))
		return PTR_ERR(fg->xm_power_class);
	fg->xm_charger = device_create_with_groups(fg->xm_power_class, fg->dev,
						  0, fg, pipa_xm_charger_groups,
						  "charger");
	if (IS_ERR(fg->xm_charger)) {
		int ret = PTR_ERR(fg->xm_charger);

		class_destroy(fg->xm_power_class);
		return ret;
	}
	fg->pen_soc = 255;
	fg->pen_state = 2;
	fg->xm_wireless = device_create_with_groups(fg->xm_power_class, fg->dev,
						   0, fg, pipa_pen_report_groups,
						   "wireless_master");
	if (IS_ERR(fg->xm_wireless)) {
		int ret = PTR_ERR(fg->xm_wireless);

		device_unregister(fg->xm_charger);
		class_destroy(fg->xm_power_class);
		return ret;
	}
	return devm_add_action_or_reset(fg->dev, pipa_xm_power_destroy, fg);
}

static void pipa_fg_poll(struct work_struct *work)
{
	struct pipa_fg *fg = container_of(to_delayed_work(work), struct pipa_fg, work);

	pipa_apply_jeita_fv(fg);
	pipa_quick_charge_notify(fg);
	power_supply_changed(fg->psy);
	power_supply_changed(fg->usb);
	/* Do not emit battery uevents while userspace is frozen for suspend. */
	queue_delayed_work(system_freezable_wq, &fg->work,
			   msecs_to_jiffies(5000));
}

static void pipa_fg_stop(void *data)
{
	struct pipa_fg *fg = data;

	WRITE_ONCE(fg->policy_stopped, true);
	cancel_delayed_work_sync(&fg->policy_work);
	cancel_delayed_work_sync(&fg->work);
	mutex_lock(&fg->apsd_lock);
	pipa_policy_restore(fg);
	mutex_unlock(&fg->apsd_lock);
	wakeup_source_unregister(fg->policy_ws);
	fg->policy_ws = NULL;
}

/* Observe real attach/detach events before enabling an automatic ICL policy.
 * Do not issue PHY or charger writes from an interrupt handler.
 */
static irqreturn_t pipa_usb_plugin_irq(int irq, void *data)
{
	struct pipa_fg *fg = data;
	unsigned int present;
	int ret;

	/* Invalidate any in-flight decision even on a quick detach/reattach. */
	atomic_inc(&fg->attach_seq);
	mutex_lock(&fg->apsd_lock);
	pipa_policy_restore(fg);
	fg->retries = 0;
	fg->non_eligible_polls = 0;
	WRITE_ONCE(fg->policy_idle_usb, false);
	if (!fg->policy_active)
		fg->policy_blocked = false;
	ret = regmap_read(fg->regmap, 0x1310, &present);
	mutex_unlock(&fg->apsd_lock);

	if (!ret) {
		dev_info(fg->psy->dev.parent, "USB plugin IRQ present=%d status=%#x\n",
			 !!(present & BIT(4)), present);
		/* Keep the device awake long enough for resume + ramp-up when
		 * charging starts while suspended; relax immediately on unplug.
		 */
		if (present & BIT(4))
			__pm_wakeup_event(fg->policy_ws, 15000);
		else
			__pm_relax(fg->policy_ws);
	}
	power_supply_changed(fg->psy);
	power_supply_changed(fg->usb);
	if (!READ_ONCE(fg->policy_stopped))
		mod_delayed_work(system_wq, &fg->policy_work, msecs_to_jiffies(500));
	return IRQ_HANDLED;
}

static int pipa_fg_suspend(struct device *dev)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);

	/* Keep an active PD/DCP input current limit across s2idle suspend so
	 * charging does not fall back to 500mA when the screen/lid is closed.
	 * Physical unplug is still handled by pipa_usb_plugin_irq().
	 */
	WRITE_ONCE(fg->policy_stopped, true);
	cancel_delayed_work_sync(&fg->policy_work);
	return 0;
}

static int pipa_fg_resume(struct device *dev)
{
	struct pipa_fg *fg = dev_get_drvdata(dev);
	unsigned int present = 0;
	bool auto_policy = fg->tcpm_owned ? READ_ONCE(fg->auto_pd_enabled)
					  : READ_ONCE(fg->auto_enabled);

	WRITE_ONCE(fg->policy_stopped, false);
	if (auto_policy && !regmap_read(fg->regmap, 0x1310, &present) &&
	    (present & BIT(4)) && !READ_ONCE(fg->policy_active) &&
	    !READ_ONCE(fg->policy_blocked) && !READ_ONCE(fg->policy_idle_usb))
		__pm_wakeup_event(fg->policy_ws, 3000);
	mod_delayed_work(system_wq, &fg->policy_work, msecs_to_jiffies(500));
	return 0;
}
static DEFINE_SIMPLE_DEV_PM_OPS(pipa_fg_pm_ops, pipa_fg_suspend, pipa_fg_resume);

static void pipa_fg_shutdown(struct platform_device *pdev)
{
	pipa_fg_stop(platform_get_drvdata(pdev));
}

static int pipa_fg_probe(struct platform_device *pdev)
{
	struct power_supply_config config = {};
	struct device_node *typec;
	struct pipa_fg *fg;
	unsigned int type, subtype;
	int ret, irq;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return -ENODEV;
	fg = devm_kzalloc(&pdev->dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;
	fg->dev = &pdev->dev;
	fg->last_quick_charge_type = -1;
	/* An enabled TCPM port owns CC/PD. Do not run the legacy APSD/QC
	 * experiments or automatic DCP policy concurrently, even if the
	 * Type-C driver is deferred or fails to probe.
	 */
	typec = of_find_compatible_node(NULL, NULL, "qcom,pm8150b-typec");
	fg->tcpm_owned = typec && of_device_is_available(typec);
	of_node_put(typec);
	fg->auto_enabled = !fg->tcpm_owned;
	fg->auto_pd_enabled = fg->tcpm_owned;
	if (fg->tcpm_owned)
		dev_info(fg->dev, "TCPM owns port; legacy DCP/QC policy disabled\n");
	atomic_set(&fg->attach_seq, 0);
	fg->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!fg->regmap)
		return -EPROBE_DEFER;
	mutex_init(&fg->apsd_lock);
	mutex_init(&fg->pen_lock);
	ret = devm_device_init_wakeup(&pdev->dev);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, fg);
	fg->usb_phy = devm_phy_get(&pdev->dev, "usb-detect");
	if (IS_ERR(fg->usb_phy))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->usb_phy),
				     "USB detection PHY unavailable\n");
	ret = of_property_read_u32(pdev->dev.of_node, "reg", &fg->base);
	if (ret)
		return ret;
	ret = regmap_read(fg->regmap, fg->base + 4, &type);
	if (ret)
		return ret;
	ret = regmap_read(fg->regmap, fg->base + 5, &subtype);
	if (ret)
		return ret;
	if (type != 0x0d || subtype != 0x10)
		return dev_err_probe(&pdev->dev, -ENODEV, "Unexpected FG peripheral %x/%x\n",
				     type, subtype);
	config.drv_data = fg;
	ret = regmap_read(fg->regmap, 0x1004, &type);
	if (ret)
		return ret;
	ret = regmap_read(fg->regmap, 0x1005, &subtype);
	if (ret)
		return ret;
	if (type != 0x02 || subtype != 0x80)
		return dev_err_probe(&pdev->dev, -ENODEV,
				    "Unexpected charger peripheral %x/%x\n", type, subtype);
	fg->batt_therm = devm_iio_channel_get(&pdev->dev, "batt-therm");
	if (IS_ERR(fg->batt_therm))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->batt_therm),
				     "Battery thermistor unavailable\n");
	fg->slave_therm = devm_iio_channel_get(&pdev->dev, "batt-slave-therm");
	if (IS_ERR(fg->slave_therm))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->slave_therm),
				     "Slave battery thermistor unavailable\n");
	fg->usb_voltage = devm_iio_channel_get(&pdev->dev, "usb-voltage");
	if (IS_ERR(fg->usb_voltage))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->usb_voltage),
				     "USB voltage ADC unavailable\n");
	fg->usb_current = devm_iio_channel_get(&pdev->dev, "usb-current");
	if (IS_ERR(fg->usb_current))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->usb_current),
				     "USB current ADC unavailable\n");
	fg->conn_therm = devm_iio_channel_get(&pdev->dev, "conn-therm");
	if (IS_ERR(fg->conn_therm))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->conn_therm),
				     "Connector thermistor unavailable\n");
	fg->chg_temp = devm_iio_channel_get(&pdev->dev, "chg-temp");
	if (IS_ERR(fg->chg_temp))
		return dev_err_probe(&pdev->dev, PTR_ERR(fg->chg_temp),
				     "Charger temperature ADC unavailable\n");
	config.fwnode = dev_fwnode(&pdev->dev);
	ret = regmap_read(fg->regmap, 0x1061, &type);
	if (ret)
		return ret;
	fg->user_fcc_ceiling_ua = min(type * 50000, 2000000U);
	config.attr_grp = pipa_battery_compat_groups;
	fg->psy = devm_power_supply_register(&pdev->dev, &pipa_fg_desc, &config);
	if (IS_ERR(fg->psy))
		return PTR_ERR(fg->psy);
	config.attr_grp = pipa_usb_compat_groups;
	fg->usb = devm_power_supply_register(&pdev->dev, &pipa_usb_desc, &config);
	if (IS_ERR(fg->usb))
		return PTR_ERR(fg->usb);
	ret = pipa_xm_power_register(fg);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Xiaomi charging reporting unavailable\n");
	INIT_DEFERRABLE_WORK(&fg->work, pipa_fg_poll);
	INIT_DELAYED_WORK(&fg->policy_work, pipa_policy_work);
	fg->policy_ws = wakeup_source_register(&pdev->dev, "pipa-fg-policy");
	if (!fg->policy_ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(&pdev->dev, pipa_fg_stop, fg);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "usb-plugin");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(&pdev->dev, irq, NULL, pipa_usb_plugin_irq,
					IRQF_ONESHOT, "pipa-usb-plugin", fg);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "USB plugin IRQ unavailable\n");
	device_init_wakeup(&pdev->dev, true);
	enable_irq_wake(irq);
	pipa_apply_stock_charger_defaults(fg);
	pipa_apply_jeita_fv(fg);
	queue_delayed_work(system_freezable_wq, &fg->work,
			   msecs_to_jiffies(5000));
	schedule_delayed_work(&fg->policy_work, msecs_to_jiffies(10000));
	dev_info(&pdev->dev, "Fuel gauge and conservative auto DCP policy registered\n");
	return 0;
}

static const struct of_device_id pipa_fg_match[] = {
	{ .compatible = "xiaomi,pipa-pm8150b-fg-monitor" },
	{}
};
MODULE_DEVICE_TABLE(of, pipa_fg_match);

static struct platform_driver pipa_fg_driver = {
	.probe = pipa_fg_probe,
	.shutdown = pipa_fg_shutdown,
	.driver = {
		.name = "pipa-fg-monitor",
		.dev_groups = pipa_fg_groups,
		.pm = pm_sleep_ptr(&pipa_fg_pm_ops),
		.of_match_table = pipa_fg_match,
	},
};
module_platform_driver(pipa_fg_driver);

MODULE_DESCRIPTION("Pipa PM8150B firmware gauge and bounded charging controls");
MODULE_LICENSE("GPL");
