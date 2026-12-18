// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

static bool pipa_diag_bootloader;
module_param(pipa_diag_bootloader, bool, 0400);
MODULE_PARM_DESC(pipa_diag_bootloader,
	"Prepare bootloader reason at 55 seconds for pipa's diagnostic panic");

#define PON_SOFT_RB_SPARE		0x8f

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct qcom_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	long reason_shift;
	struct delayed_work diagnostic_work;
	void __iomem *restart_reason;
	void __iomem *diagnostic_restart_reason;
};

static int qcom_pon_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct qcom_pon *pon = container_of
			(reboot, struct qcom_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 pon->baseaddr + PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	if (pon->restart_reason) {
		u32 imem_reason = 0x77665501;

		if (magic == 0x2)
			imem_reason = 0x77665500;
		else if (magic == 0x1)
			imem_reason = 0x77665502;
		writel(imem_reason, pon->restart_reason);
	}

	return ret;
}

static void pipa_prepare_diagnostic_bootloader(struct work_struct *work)
{
	struct qcom_pon *pon = container_of(to_delayed_work(work),
					    struct qcom_pon, diagnostic_work);
	u32 magic;
	int ret;

	ret = of_property_read_u32(pon->dev->of_node, "mode-bootloader", &magic);
	if (!ret)
		ret = qcom_pon_reboot_mode_write(&pon->reboot_mode, magic);
	if (pon->diagnostic_restart_reason) {
		writel(0x77665500, pon->diagnostic_restart_reason);
		dev_warn(pon->dev, "pipa diagnostic IMEM reason=%#x\n",
			 readl(pon->diagnostic_restart_reason));
	}
	dev_warn(pon->dev, "pipa diagnostic bootloader reason ret=%d\n", ret);
}

static void pipa_cancel_diagnostic_bootloader(void *data)
{
	struct qcom_pon *pon = data;

	cancel_delayed_work_sync(&pon->diagnostic_work);
}

static int qcom_pon_probe(struct platform_device *pdev)
{
	struct qcom_pon *pon;
	long reason_shift;
	int error;

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	pon->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!pon->regmap) {
		dev_err(&pdev->dev, "failed to locate regmap\n");
		return -ENODEV;
	}

	error = of_property_read_u32(pdev->dev.of_node, "reg",
				     &pon->baseaddr);
	if (error)
		return error;

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = qcom_pon_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	platform_set_drvdata(pdev, pon);
	if (reason_shift != NO_REASON_SHIFT) {
		struct device_node *reason;

		reason = of_find_compatible_node(NULL, NULL,
					       "qcom,msm-imem-restart_reason");
		if (reason) {
			struct resource res;

			if (!of_address_to_resource(reason, 0, &res))
				pon->restart_reason =
					devm_ioremap(&pdev->dev, res.start,
						     resource_size(&res));
			of_node_put(reason);
		}
	}
	if (pipa_diag_bootloader && reason_shift != NO_REASON_SHIFT &&
	    of_machine_is_compatible("xiaomi,pipa") &&
	    of_find_property(pdev->dev.of_node, "mode-bootloader", NULL)) {
		pon->diagnostic_restart_reason = pon->restart_reason;
		INIT_DELAYED_WORK(&pon->diagnostic_work,
				  pipa_prepare_diagnostic_bootloader);
		error = devm_add_action_or_reset(&pdev->dev,
				pipa_cancel_diagnostic_bootloader, pon);
		if (error)
			return error;
		schedule_delayed_work(&pon->diagnostic_work, 55 * HZ);
	}

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id qcom_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_pon_id_table);

static struct platform_driver qcom_pon_driver = {
	.probe = qcom_pon_probe,
	.driver = {
		.name = "qcom-pon",
		.of_match_table = qcom_pon_id_table,
	},
};
module_platform_driver(qcom_pon_driver);

MODULE_DESCRIPTION("Qualcomm Power On driver");
MODULE_LICENSE("GPL v2");
