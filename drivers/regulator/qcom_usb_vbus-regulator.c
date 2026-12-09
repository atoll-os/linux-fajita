// SPDX-License-Identifier: GPL-2.0-only
//
// Qualcomm PMIC VBUS output regulator driver
//
// Copyright (c) 2020, The Linux Foundation. All rights reserved.

#include <linux/module.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/regmap.h>

#define CMD_OTG				0x40
#define OTG_EN				BIT(0)
#define OTG_CURRENT_LIMIT_CFG		0x52
#define OTG_CURRENT_LIMIT_MASK		GENMASK(2, 0)
#define OTG_CFG				0x53
#define OTG_EN_SRC_CFG			BIT(1)
#define OTG_ENG_OTG_CFG			0xc0
#define ENG_BUCKBOOST_HALT1_8_MODE	BIT(0)

/* PMI8998: the USBIN peripheral sits 0x200 above the OTG peripheral */
#define PMI8998_USBIN_CMD_IL		0x240
#define PMI8998_USBIN_SUSPEND		BIT(0)
#define PMI8998_USBIN_INT_RT_STS	0x210
#define PMI8998_USBIN_PLUGIN_RT_STS	BIT(4)

#define PM4125_VBOOST_EN		0x50
#define PM4125_VBOOST_SEL		0x52
#define PM4125_VBOOST_CFG_MASK		GENMASK(1, 0)
#define PM4125_VBOOST_CFG		0x56
#define PM4125_VBOOST_EN_SRC_CFG	BIT(0)

struct qcom_usb_vbus_reg_data {
	u16 cmd_otg;
	u16 otg_cfg;
	u8  otg_en_src_cfg;
	u16 csel_reg;
	u8 csel_mask;
	const unsigned int *curr_table;
	unsigned int n_current_limits;
	u16 vsel_reg;
	u8 vsel_mask;
	const unsigned int *volt_table;
	unsigned int n_voltages;
	const struct regulator_ops *ops;
};

struct qcom_usb_vbus {
	struct regmap *regmap;
	u32 base;
	bool usbin_suspend;	/* PMI8998: USBIN is suspended while boosting */
};

static void qcom_usb_vbus_force_off(struct qcom_usb_vbus *vbus)
{
	regmap_update_bits(vbus->regmap, vbus->base + CMD_OTG, OTG_EN, 0);
	if (vbus->usbin_suspend)
		regmap_update_bits(vbus->regmap,
				   vbus->base + PMI8998_USBIN_CMD_IL,
				   PMI8998_USBIN_SUSPEND, 0);
}

/*
 * PMI8998 (SMB2) enable/disable as done by the downstream smb-lib.c
 * smblib_vbus_regulator_enable(): halt the buck-boost 1-in-8 mode while
 * boosting and suspend USBIN so the charger does not try to draw from its
 * own boost output.
 */
static int pmi8998_vbus_enable(struct regulator_dev *rdev)
{
	struct qcom_usb_vbus *vbus = rdev_get_drvdata(rdev);
	unsigned int stat;
	int ret;

	/*
	 * Never fight another source: if VBUS is already up (PC, charger,
	 * power bank) do not switch the boost on.
	 */
	ret = regmap_read(vbus->regmap, vbus->base + PMI8998_USBIN_INT_RT_STS,
			  &stat);
	if (ret)
		return ret;
	if (stat & PMI8998_USBIN_PLUGIN_RT_STS) {
		dev_warn(&rdev->dev, "VBUS already present, not sourcing\n");
		return -EBUSY;
	}

	ret = regmap_update_bits(vbus->regmap, vbus->base + OTG_ENG_OTG_CFG,
				 ENG_BUCKBOOST_HALT1_8_MODE,
				 ENG_BUCKBOOST_HALT1_8_MODE);
	if (ret)
		return ret;

	ret = regmap_update_bits(vbus->regmap, vbus->base + PMI8998_USBIN_CMD_IL,
				 PMI8998_USBIN_SUSPEND, PMI8998_USBIN_SUSPEND);
	if (ret)
		return ret;

	ret = regulator_enable_regmap(rdev);
	if (ret)
		regmap_update_bits(vbus->regmap,
				   vbus->base + PMI8998_USBIN_CMD_IL,
				   PMI8998_USBIN_SUSPEND, 0);
	return ret;
}

static int pmi8998_vbus_disable(struct regulator_dev *rdev)
{
	struct qcom_usb_vbus *vbus = rdev_get_drvdata(rdev);
	int ret;

	ret = regulator_disable_regmap(rdev);
	if (ret)
		return ret;

	regmap_update_bits(vbus->regmap, vbus->base + OTG_ENG_OTG_CFG,
			   ENG_BUCKBOOST_HALT1_8_MODE, 0);

	return regmap_update_bits(vbus->regmap,
				  vbus->base + PMI8998_USBIN_CMD_IL,
				  PMI8998_USBIN_SUSPEND, 0);
}

static const struct regulator_ops pmi8998_usb_vbus_reg_ops = {
	.enable = pmi8998_vbus_enable,
	.disable = pmi8998_vbus_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.get_current_limit = regulator_get_current_limit_regmap,
	.set_current_limit = regulator_set_current_limit_regmap,
};

static const unsigned int pm8150b_curr_table[] = {
	500000, 1000000, 1500000, 2000000, 2500000, 3000000,
};

static const unsigned int pm4125_vboost_table[] = {
	4250000, 4500000, 4750000, 5000000,
};

static const struct regulator_ops qcom_usb_vbus_reg_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.get_current_limit = regulator_get_current_limit_regmap,
	.set_current_limit = regulator_set_current_limit_regmap,
};

static const struct qcom_usb_vbus_reg_data pm8150b_data = {
	.cmd_otg = CMD_OTG,
	.otg_cfg = OTG_CFG,
	.otg_en_src_cfg = OTG_EN_SRC_CFG,
	.csel_reg = OTG_CURRENT_LIMIT_CFG,
	.csel_mask = OTG_CURRENT_LIMIT_MASK,
	.curr_table = pm8150b_curr_table,
	.n_current_limits = ARRAY_SIZE(pm8150b_curr_table),
	.ops = &qcom_usb_vbus_reg_ops,
};

static const unsigned int pmi8998_curr_table[] = {
	250000, 500000, 750000, 1000000, 1250000, 1500000, 1750000, 2000000,
};

static const struct qcom_usb_vbus_reg_data pmi8998_data = {
	.cmd_otg = CMD_OTG,
	.otg_cfg = OTG_CFG,
	.otg_en_src_cfg = OTG_EN_SRC_CFG,
	.csel_reg = OTG_CURRENT_LIMIT_CFG,
	.csel_mask = OTG_CURRENT_LIMIT_MASK,
	.curr_table = pmi8998_curr_table,
	.n_current_limits = ARRAY_SIZE(pmi8998_curr_table),
	.ops = &pmi8998_usb_vbus_reg_ops,
};

static const struct regulator_ops qcom_usb_vbus_pm4125_reg_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.list_voltage = regulator_list_voltage_table,
};

static const struct qcom_usb_vbus_reg_data pm4125_data = {
	.cmd_otg = PM4125_VBOOST_EN,
	.otg_cfg = PM4125_VBOOST_CFG,
	.otg_en_src_cfg = PM4125_VBOOST_EN_SRC_CFG,
	.vsel_reg = PM4125_VBOOST_SEL,
	.vsel_mask = PM4125_VBOOST_CFG_MASK,
	.volt_table = pm4125_vboost_table,
	.n_voltages = ARRAY_SIZE(pm4125_vboost_table),
	.ops = &qcom_usb_vbus_pm4125_reg_ops,
};

static int qcom_usb_vbus_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct qcom_usb_vbus_reg_data *data;
	struct regulator_dev *rdev;
	struct regulator_desc *rdesc;
	struct regmap *regmap;
	struct regulator_config config = { };
	struct regulator_init_data *init_data;
	struct qcom_usb_vbus *vbus;
	unsigned int val;
	int ret;
	u32 base;

	ret = of_property_read_u32(dev->of_node, "reg", &base);
	if (ret < 0) {
		dev_err(dev, "no base address found\n");
		return ret;
	}

	data = of_device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	regmap = dev_get_regmap(dev->parent, NULL);
	if (!regmap) {
		dev_err(dev, "Failed to get regmap\n");
		return -ENOENT;
	}

	vbus = devm_kzalloc(dev, sizeof(*vbus), GFP_KERNEL);
	if (!vbus)
		return -ENOMEM;
	vbus->regmap = regmap;
	vbus->base = base;
	vbus->usbin_suspend = data == &pmi8998_data;
	platform_set_drvdata(pdev, vbus);

	/* Never start with the port sourcing 5 V (e.g. left on over a warm reboot) */
	ret = regmap_read(regmap, base + data->cmd_otg, &val);
	if (!ret && (val & OTG_EN)) {
		dev_warn(dev, "VBUS output was left on, switching it off\n");
		qcom_usb_vbus_force_off(vbus);
	}

	rdesc = devm_kzalloc_obj(dev, *rdesc);
	if (!rdesc)
		return -ENOMEM;

	rdesc->name = "usb_vbus";
	rdesc->ops = data->ops;
	rdesc->owner = THIS_MODULE;
	rdesc->type = REGULATOR_VOLTAGE;
	rdesc->enable_reg = base + data->cmd_otg;
	rdesc->enable_mask = OTG_EN;

	if (data->curr_table) {
		rdesc->curr_table = data->curr_table;
		rdesc->n_current_limits = data->n_current_limits;
		rdesc->csel_reg = base + data->csel_reg;
		rdesc->csel_mask = data->csel_mask;
	}

	if (data->volt_table) {
		rdesc->volt_table = data->volt_table;
		rdesc->n_voltages = data->n_voltages;
		rdesc->vsel_reg = base + data->vsel_reg;
		rdesc->vsel_mask = data->vsel_mask;
	}

	init_data = of_get_regulator_init_data(dev, dev->of_node, rdesc);
	if (!init_data)
		return -ENOMEM;

	config.dev = dev;
	config.init_data = init_data;
	config.of_node = dev->of_node;
	config.regmap = regmap;
	config.driver_data = vbus;

	rdev = devm_regulator_register(dev, rdesc, &config);
	if (IS_ERR(rdev)) {
		ret = PTR_ERR(rdev);
		dev_err(dev, "not able to register vbus reg %d\n", ret);
		return ret;
	}

	/* Disable HW logic for VBUS enable */
	regmap_update_bits(regmap, base + data->otg_cfg, data->otg_en_src_cfg, 0);

	return 0;
}

/* The PMIC keeps the boost on over a warm reboot: switch it off on shutdown */
static void qcom_usb_vbus_regulator_shutdown(struct platform_device *pdev)
{
	struct qcom_usb_vbus *vbus = platform_get_drvdata(pdev);

	if (vbus)
		qcom_usb_vbus_force_off(vbus);
}

static const struct of_device_id qcom_usb_vbus_regulator_match[] = {
	{ .compatible = "qcom,pm8150b-vbus-reg", .data = &pm8150b_data },
	{ .compatible = "qcom,pm4125-vbus-reg",  .data = &pm4125_data },
	{ .compatible = "qcom,pmi8998-vbus-reg", .data = &pmi8998_data },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_usb_vbus_regulator_match);

static struct platform_driver qcom_usb_vbus_regulator_driver = {
	.driver		= {
		.name	= "qcom-usb-vbus-regulator",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.of_match_table = qcom_usb_vbus_regulator_match,
	},
	.probe		= qcom_usb_vbus_regulator_probe,
	.shutdown	= qcom_usb_vbus_regulator_shutdown,
};
module_platform_driver(qcom_usb_vbus_regulator_driver);

MODULE_DESCRIPTION("Qualcomm USB vbus regulator driver");
MODULE_LICENSE("GPL");
