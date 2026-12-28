// SPDX-License-Identifier: GPL-2.0
/*
 * Parade PS5169 USB 3.2 / DisplayPort Type-C Linear Redriver & Mux driver
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

#include <drm/bridge/aux-bridge.h>

#define PS5169_REG_CONFIG_MODE		0x40
#define PS5169_REG_AUX_ENABLE		0xa0
#define PS5169_REG_HPD_PLUG		0xa1
#define PS5169_REG_CHIP_ID_L		0xac
#define PS5169_REG_CHIP_ID_H		0xad
#define PS5169_REG_REVISION_L		0xae
#define PS5169_REG_REVISION_H		0xaf

#define PS5169_CHIP_ID_L		0x87
#define PS5169_CHIP_ID_H		0x69

#define PS5169_MODE_SAFE		0x80
#define PS5169_MODE_USB_NORMAL		0xc0
#define PS5169_MODE_USB_REVERSE		0xd0
#define PS5169_MODE_DP_NORMAL		0xa0
#define PS5169_MODE_DP_REVERSE		0xb0
#define PS5169_MODE_USB_DP_NORMAL	0xe0
#define PS5169_MODE_USB_DP_REVERSE	0xf0

struct ps5169 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
	struct regulator *vdd33_supply;
	struct regulator *vdd18_supply;
	bool present;
	bool powered;

	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;
	struct typec_switch *typec_switch;
	struct typec_mux *typec_mux;

	struct mutex lock;
	enum typec_orientation orientation;
	unsigned long mode;
	unsigned int svid;
};

struct ps5169_reg_val {
	u8 reg;
	u8 val;
};

static const struct ps5169_reg_val ps5169_init_seq[] = {
	{ 0x40, PS5169_MODE_SAFE },
	{ 0x04, 0x44 },
	{ 0xa0, 0x02 },
	{ 0x51, 0x87 },
	{ 0x50, 0x20 },
	{ 0x54, 0x11 },
	{ 0x5d, 0x66 },
	{ 0x52, 0x50 },
	{ 0x55, 0x00 },
	{ 0x56, 0x00 },
	{ 0x57, 0x00 },
	{ 0x58, 0x00 },
	{ 0x59, 0x00 },
	{ 0x5a, 0x00 },
	{ 0x5b, 0x00 },
	{ 0x5e, 0x06 },
	{ 0x5f, 0x00 },
	{ 0x60, 0x00 },
	{ 0x61, 0x03 },
	{ 0x65, 0x40 },
	{ 0x66, 0x00 },
	{ 0x67, 0x03 },
	{ 0x75, 0x0c },
	{ 0x77, 0x00 },
	{ 0x78, 0x7c },
};

static const struct regmap_config ps5169_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static int ps5169_init_regs(struct ps5169 *ps)
{
	int i, ret;

	ret = regmap_write(ps->regmap, 0x9d, 0x80);
	if (ret)
		return ret;
	msleep(10);
	ret = regmap_write(ps->regmap, 0x9d, 0x00);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(ps5169_init_seq); i++) {
		ret = regmap_write(ps->regmap,
				   ps5169_init_seq[i].reg,
				   ps5169_init_seq[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

static int ps5169_power_on(struct ps5169 *ps, bool reinit)
{
	int ret;

	if (ps->powered)
		return 0;

	if (ps->vdd33_supply) {
		ret = regulator_enable(ps->vdd33_supply);
		if (ret)
			return ret;
	}

	if (ps->vdd18_supply) {
		ret = regulator_enable(ps->vdd18_supply);
		if (ret) {
			if (ps->vdd33_supply)
				regulator_disable(ps->vdd33_supply);
			return ret;
		}
	}

	if (ps->enable_gpio) {
		gpiod_set_value_cansleep(ps->enable_gpio, 1);
		msleep(50);
	}

	ps->powered = true;

	if (reinit) {
		ret = ps5169_init_regs(ps);
		if (ret) {
			dev_warn(ps->dev, "PS5169 re-init failed (%d)\n", ret);
			return ret;
		}
	}

	return 0;
}

static void ps5169_power_off(struct ps5169 *ps)
{
	if (!ps->powered)
		return;

	if (ps->enable_gpio)
		gpiod_set_value_cansleep(ps->enable_gpio, 0);
	if (ps->vdd18_supply)
		regulator_disable(ps->vdd18_supply);
	if (ps->vdd33_supply)
		regulator_disable(ps->vdd33_supply);

	ps->powered = false;
}

static int ps5169_init_chip(struct ps5169 *ps)
{
	unsigned int id_l = 0, id_h = 0, rev_l = 0, rev_h = 0;
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = regmap_read(ps->regmap, PS5169_REG_CHIP_ID_L, &id_l);
		if (!ret)
			ret = regmap_read(ps->regmap, PS5169_REG_CHIP_ID_H, &id_h);
		if (!ret && id_h == PS5169_CHIP_ID_H && id_l == PS5169_CHIP_ID_L)
			break;
		msleep(20);
	}
	if (ret)
		return dev_err_probe(ps->dev, ret, "failed to read PS5169 chip ID\n");

	if (id_h != PS5169_CHIP_ID_H || id_l != PS5169_CHIP_ID_L)
		return dev_err_probe(ps->dev, -ENODEV,
				     "unexpected PS5169 chip ID: 0x%02x%02x\n",
				     id_h, id_l);

	regmap_read(ps->regmap, PS5169_REG_REVISION_L, &rev_l);
	regmap_read(ps->regmap, PS5169_REG_REVISION_H, &rev_h);
	dev_info(ps->dev, "PS5169 detected (id=0x%02x%02x rev=0x%02x%02x)\n",
		 id_h, id_l, rev_h, rev_l);

	return ps5169_init_regs(ps);
}

static int ps5169_apply_state(struct ps5169 *ps)
{
	bool reverse = (ps->orientation == TYPEC_ORIENTATION_REVERSE);
	u8 cfg = PS5169_MODE_SAFE;
	u8 aux = 0x02;
	u8 hpd = 0x00;
	int ret;

	if (!ps->present)
		return 0;

	if (ps->orientation == TYPEC_ORIENTATION_NONE ||
	    ps->mode == TYPEC_STATE_SAFE) {
		ps5169_power_off(ps);
		dev_dbg(ps->dev, "orientation=%d mode=%lu -> powered off\n",
			ps->orientation, ps->mode);
		return 0;
	}

	ret = ps5169_power_on(ps, true);
	if (ret)
		return ret;

	if (ps->mode == TYPEC_STATE_USB) {
		cfg = reverse ? PS5169_MODE_USB_REVERSE : PS5169_MODE_USB_NORMAL;
	} else if (ps->svid == USB_TYPEC_DP_SID) {
		switch (ps->mode) {
		case TYPEC_DP_STATE_C:
		case TYPEC_DP_STATE_E:
			cfg = reverse ? PS5169_MODE_DP_REVERSE : PS5169_MODE_DP_NORMAL;
			aux = 0x00;
			hpd = 0x04;
			break;
		case TYPEC_DP_STATE_D:
		case TYPEC_DP_STATE_F:
			cfg = reverse ? PS5169_MODE_USB_DP_REVERSE : PS5169_MODE_USB_DP_NORMAL;
			aux = 0x00;
			hpd = 0x04;
			break;
		default:
			cfg = reverse ? PS5169_MODE_USB_REVERSE : PS5169_MODE_USB_NORMAL;
			break;
		}
	} else {
		cfg = reverse ? PS5169_MODE_USB_REVERSE : PS5169_MODE_USB_NORMAL;
	}

	ret = regmap_write(ps->regmap, PS5169_REG_CONFIG_MODE, cfg);
	if (ret)
		return ret;
	ret = regmap_write(ps->regmap, PS5169_REG_AUX_ENABLE, aux);
	if (ret)
		return ret;
	ret = regmap_write(ps->regmap, PS5169_REG_HPD_PLUG, hpd);
	if (ret)
		return ret;

	dev_dbg(ps->dev, "orientation=%d mode=%lu svid=0x%04x -> cfg=0x%02x\n",
		ps->orientation, ps->mode, ps->svid, cfg);

	return 0;
}

static int ps5169_sw_set(struct typec_switch_dev *sw,
			 enum typec_orientation orientation)
{
	struct ps5169 *ps = typec_switch_get_drvdata(sw);
	int ret;

	ret = typec_switch_set(ps->typec_switch, orientation);
	if (ret)
		return ret;

	mutex_lock(&ps->lock);
	if (ps->orientation != orientation) {
		ps->orientation = orientation;
		ret = ps5169_apply_state(ps);
	}
	mutex_unlock(&ps->lock);

	return ret;
}

static int ps5169_mux_set(struct typec_mux_dev *mux,
			  struct typec_mux_state *state)
{
	struct ps5169 *ps = typec_mux_get_drvdata(mux);
	unsigned int svid = state->alt ? state->alt->svid : 0;
	int ret = 0;

	mutex_lock(&ps->lock);
	if (ps->mode != state->mode || ps->svid != svid) {
		ps->mode = state->mode;
		ps->svid = svid;
		ret = ps5169_apply_state(ps);
	}
	mutex_unlock(&ps->lock);

	if (ret)
		return ret;

	return typec_mux_set(ps->typec_mux, state);
}

static int ps5169_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct typec_switch_desc sw_desc = {};
	struct typec_mux_desc mux_desc = {};
	struct ps5169 *ps;
	int ret;

	ps = devm_kzalloc(dev, sizeof(*ps), GFP_KERNEL);
	if (!ps)
		return -ENOMEM;

	ps->dev = dev;
	ps->mode = TYPEC_STATE_SAFE;
	ps->orientation = TYPEC_ORIENTATION_NONE;
	mutex_init(&ps->lock);
	i2c_set_clientdata(client, ps);

	ps->regmap = devm_regmap_init_i2c(client, &ps5169_regmap_config);
	if (IS_ERR(ps->regmap))
		return dev_err_probe(dev, PTR_ERR(ps->regmap),
				     "failed to init regmap\n");

	ps->vdd33_supply = devm_regulator_get_optional(dev, "vdd33");
	if (IS_ERR(ps->vdd33_supply))
		return dev_err_probe(dev, PTR_ERR(ps->vdd33_supply),
				     "failed to get vdd33 supply\n");

	ps->vdd18_supply = devm_regulator_get_optional(dev, "vdd18");
	if (IS_ERR(ps->vdd18_supply))
		return dev_err_probe(dev, PTR_ERR(ps->vdd18_supply),
				     "failed to get vdd18 supply\n");

	ps->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ps->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ps->enable_gpio),
				     "failed to get enable gpio\n");

	ret = ps5169_power_on(ps, false);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on PS5169\n");

	ps->typec_switch = fwnode_typec_switch_get(dev->fwnode);
	if (IS_ERR(ps->typec_switch)) {
		ret = dev_err_probe(dev, PTR_ERR(ps->typec_switch),
				    "failed to acquire orientation-switch\n");
		goto err_disable_regs;
	}

	ps->typec_mux = fwnode_typec_mux_get(dev->fwnode);
	if (IS_ERR(ps->typec_mux)) {
		ret = dev_err_probe(dev, PTR_ERR(ps->typec_mux),
				    "failed to acquire mode-switch\n");
		goto err_switch_put;
	}

	ret = ps5169_init_chip(ps);
	if (ret) {
		dev_warn(dev, "PS5169 init failed (%d); continuing in pass-through mode\n", ret);
		ps->present = false;
	} else {
		ps->present = true;
	}

	ret = drm_aux_bridge_register(dev);
	if (ret)
		goto err_mux_put;

	sw_desc.drvdata = ps;
	sw_desc.fwnode = dev->fwnode;
	sw_desc.set = ps5169_sw_set;
	ps->sw = typec_switch_register(dev, &sw_desc);
	if (IS_ERR(ps->sw)) {
		ret = dev_err_probe(dev, PTR_ERR(ps->sw),
				    "failed to register typec switch\n");
		goto err_mux_put;
	}

	mux_desc.drvdata = ps;
	mux_desc.fwnode = dev->fwnode;
	mux_desc.set = ps5169_mux_set;
	ps->mux = typec_mux_register(dev, &mux_desc);
	if (IS_ERR(ps->mux)) {
		ret = dev_err_probe(dev, PTR_ERR(ps->mux),
				    "failed to register typec mux\n");
		goto err_switch_unregister;
	}

	/* Power down when idle until a Type-C orientation/mode is active */
	mutex_lock(&ps->lock);
	if (ps->orientation == TYPEC_ORIENTATION_NONE ||
	    ps->mode == TYPEC_STATE_SAFE)
		ps5169_power_off(ps);
	mutex_unlock(&ps->lock);

	return 0;

err_switch_unregister:
	typec_switch_unregister(ps->sw);
err_mux_put:
	typec_mux_put(ps->typec_mux);
err_switch_put:
	typec_switch_put(ps->typec_switch);
err_disable_regs:
	ps5169_power_off(ps);

	return ret;
}

static void ps5169_remove(struct i2c_client *client)
{
	struct ps5169 *ps = i2c_get_clientdata(client);

	typec_mux_unregister(ps->mux);
	typec_switch_unregister(ps->sw);
	typec_mux_put(ps->typec_mux);
	typec_switch_put(ps->typec_switch);
	mutex_lock(&ps->lock);
	ps5169_power_off(ps);
	mutex_unlock(&ps->lock);
}

static const struct i2c_device_id ps5169_id[] = {
	{ "ps5169" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ps5169_id);

static const struct of_device_id ps5169_of_match[] = {
	{ .compatible = "parade,ps5169" },
	{ }
};
MODULE_DEVICE_TABLE(of, ps5169_of_match);

static struct i2c_driver ps5169_driver = {
	.driver = {
		.name = "ps5169",
		.of_match_table = ps5169_of_match,
	},
	.probe = ps5169_probe,
	.remove = ps5169_remove,
	.id_table = ps5169_id,
};

module_i2c_driver(ps5169_driver);

MODULE_DESCRIPTION("Parade PS5169 USB Type-C Redriver & Mux driver");
MODULE_LICENSE("GPL");
