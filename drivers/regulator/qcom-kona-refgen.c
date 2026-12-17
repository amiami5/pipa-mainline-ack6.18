// SPDX-License-Identifier: GPL-2.0-only
/* Kona register layout from Qualcomm's 2019 refgen regulator driver. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

static const struct regulator_ops kona_refgen_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct regulator_desc kona_refgen_desc = {
	.name = "refgen",
	.owner = THIS_MODULE,
	.type = REGULATOR_VOLTAGE,
	.ops = &kona_refgen_ops,
	.enable_reg = 0x80,
	.enable_mask = BIT(0),
};

static const struct regmap_config kona_refgen_regmap = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = 0x80,
};

static int kona_refgen_probe(struct platform_device *pdev)
{
	struct regulator_config config = {};
	struct regulator_dev *rdev;
	void __iomem *base;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);
	config.regmap = devm_regmap_init_mmio(&pdev->dev, base,
		&kona_refgen_regmap);
	if (IS_ERR(config.regmap))
		return PTR_ERR(config.regmap);
	config.dev = &pdev->dev;
	config.of_node = pdev->dev.of_node;
	config.init_data = of_get_regulator_init_data(config.dev,
		config.of_node, &kona_refgen_desc);
	if (!config.init_data)
		return -ENOMEM;
	rdev = devm_regulator_register(config.dev, &kona_refgen_desc, &config);
	return PTR_ERR_OR_ZERO(rdev);
}

static const struct of_device_id kona_refgen_match[] = {
	{ .compatible = "qcom,refgen-kona-regulator" },
	{}
};
MODULE_DEVICE_TABLE(of, kona_refgen_match);

static struct platform_driver kona_refgen_driver = {
	.probe = kona_refgen_probe,
	.driver = {
		.name = "qcom-kona-refgen",
		.of_match_table = kona_refgen_match,
	},
};
module_platform_driver(kona_refgen_driver);
MODULE_DESCRIPTION("Qualcomm Kona reference generator regulator");
MODULE_LICENSE("GPL");
