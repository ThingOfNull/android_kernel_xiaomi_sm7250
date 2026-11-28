// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2024 Linaro Limited
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>

#include <asm/byteorder.h>

#define DEFAULT_VOLTAGE_STEPPER_RATE	38400

#define LDO_STEPPER_CTL_REG		0x3b
#define STEP_RATE_MASK			GENMASK(1, 0)

#define LDO_VSET_LB_REG			0x40

#define LDO_STATUS1_REG			0x08
#define VREG_READY_BIT			BIT(7)

/* MISC peripheral lives on the primary (SID 0x8) regmap. */
#define MISC_CHIP_ENABLE_REG		0x950
#define CHIP_ENABLE_BIT			BIT(0)
#define MODE_STATE_MASK			GENMASK(1, 0)
#define MODE_STATE_NPM			3

#define LDO_MODE_CTL1_REG		0x45
#define MODE_PRIMARY_MASK		GENMASK(2, 0)
#define LDO_MODE_NPM			7
#define LDO_MODE_LPM			4

#define LDO_ENABLE_REG			0x46
#define ENABLE_BIT			BIT(7)

struct pm8008_regulator {
	struct regmap		*regmap;
	struct regmap		*primary;
	struct regulator_desc	desc;
	unsigned int		base;
};

struct pm8008_regulator_data {
	const char			*name;
	const char			*supply_name;
	unsigned int			base;
	int				min_dropout_uV;
	const struct linear_range	*voltage_range;
};

static const struct linear_range nldo_ranges[] = {
	REGULATOR_LINEAR_RANGE(528000, 0, 122, 8000),
};

static const struct linear_range pldo_ranges[] = {
	REGULATOR_LINEAR_RANGE(1504000, 0, 237, 8000),
};

static const struct pm8008_regulator_data pm8008_reg_data[] = {
	{ "ldo1", "vdd-l1-l2", 0x4000, 225000, nldo_ranges, },
	{ "ldo2", "vdd-l1-l2", 0x4100, 225000, nldo_ranges, },
	{ "ldo3", "vdd-l3-l4", 0x4200, 300000, pldo_ranges, },
	{ "ldo4", "vdd-l3-l4", 0x4300, 300000, pldo_ranges, },
	{ "ldo5", "vdd-l5",    0x4400, 200000, pldo_ranges, },
	{ "ldo6", "vdd-l6",    0x4500, 200000, pldo_ranges, },
	{ "ldo7", "vdd-l7",    0x4600, 200000, pldo_ranges, },
};

static int pm8008_regulator_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct pm8008_regulator *preg = rdev_get_drvdata(rdev);
	unsigned int mV;
	__le16 val;
	int ret;

	ret = regulator_list_voltage_linear_range(rdev, sel);
	if (ret < 0)
		return ret;

	mV = DIV_ROUND_UP(ret, 1000);

	val = cpu_to_le16(mV);

	ret = regmap_bulk_write(preg->regmap, preg->base + LDO_VSET_LB_REG,
			&val, sizeof(val));
	if (ret < 0)
		return ret;

	return 0;
}

static int pm8008_regulator_get_voltage_sel(struct regulator_dev *rdev)
{
	struct pm8008_regulator *preg = rdev_get_drvdata(rdev);
	unsigned int uV;
	__le16 val;
	int ret;

	ret = regmap_bulk_read(preg->regmap, preg->base + LDO_VSET_LB_REG,
			&val, sizeof(val));
	if (ret < 0)
		return ret;

	uV = le16_to_cpu(val) * 1000;

	return regulator_map_voltage_linear_range(rdev, uV, INT_MAX);
}

static int pm8008_regulator_set_mode(struct regulator_dev *rdev, unsigned int mode)
{
	struct pm8008_regulator *preg = rdev_get_drvdata(rdev);
	unsigned int val;

	switch (mode) {
	case REGULATOR_MODE_NORMAL:
		val = LDO_MODE_NPM;
		break;
	case REGULATOR_MODE_IDLE:
		val = LDO_MODE_LPM;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(preg->regmap, preg->base + LDO_MODE_CTL1_REG,
				  MODE_PRIMARY_MASK, val);
}

static unsigned int pm8008_regulator_get_mode(struct regulator_dev *rdev)
{
	struct pm8008_regulator *preg = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(preg->regmap, preg->base + LDO_STATUS1_REG, &val);
	if (ret < 0)
		return REGULATOR_MODE_INVALID;

	return (val & MODE_STATE_MASK) == MODE_STATE_NPM ?
		REGULATOR_MODE_NORMAL : REGULATOR_MODE_IDLE;
}

/* DT regulator-initial-mode / allowed-modes use the REGULATOR_MODE_* values. */
static unsigned int pm8008_regulator_of_map_mode(unsigned int mode)
{
	switch (mode) {
	case REGULATOR_MODE_NORMAL:
	case REGULATOR_MODE_IDLE:
		return mode;
	default:
		return REGULATOR_MODE_INVALID;
	}
}

/*
 * The vendor driver keeps MISC CHIP_ENABLE set while any LDO is in use
 * (its "pm8008_en" supply) and waits for VREG_READY after enabling an LDO.
 * Without CHIP_ENABLE the LDO enable bit is accepted but the output may
 * stay off.  Mirror both.
 */
static int pm8008_regulator_enable(struct regulator_dev *rdev)
{
	struct pm8008_regulator *preg = rdev_get_drvdata(rdev);
	unsigned int chip = 0, sts = 0;
	int ret, i;

	if (preg->primary) {
		ret = regmap_update_bits(preg->primary, MISC_CHIP_ENABLE_REG,
					 CHIP_ENABLE_BIT, CHIP_ENABLE_BIT);
		if (ret < 0)
			return ret;
		regmap_read(preg->primary, MISC_CHIP_ENABLE_REG, &chip);
	}

	ret = regulator_enable_regmap(rdev);
	if (ret < 0)
		return ret;

	for (i = 0; i < 10; i++) {
		usleep_range(1000, 1100);
		ret = regmap_read(preg->regmap, preg->base + LDO_STATUS1_REG, &sts);
		if (ret < 0)
			return ret;
		if (sts & VREG_READY_BIT)
			break;
	}
	dev_info(rdev_get_dev(rdev), "%s enabled: chip_en=0x%02x status1=0x%02x%s\n",
		 rdev_get_name(rdev), chip, sts,
		 (sts & VREG_READY_BIT) ? "" : " (VREG_READY not set)");
	return 0;
}

static const struct regulator_ops pm8008_regulator_ops = {
	.list_voltage		= regulator_list_voltage_linear,
	.set_voltage_sel	= pm8008_regulator_set_voltage_sel,
	.get_voltage_sel	= pm8008_regulator_get_voltage_sel,
	.enable			= pm8008_regulator_enable,
	.disable		= regulator_disable_regmap,
	.is_enabled		= regulator_is_enabled_regmap,
	.set_mode		= pm8008_regulator_set_mode,
	.get_mode		= pm8008_regulator_get_mode,
};

/*
 * Read-only PM8008 LDO dump for the camera NACK triage (rear-diag image).
 * The sensor drivers call it just before powering off, after their chip-id
 * read failed.  It only reads the secondary (LDO) and primary (MISC) regmaps
 * and never changes state.  Register offsets and bit meanings are the ones
 * this driver itself uses above: LDO_ENABLE_REG bit 7,
 * LDO_MODE_CTL1_REG [2:0], LDO_VSET_LB_REG (little-endian mV),
 * LDO_STATUS1_REG, and MISC_CHIP_ENABLE_REG on the primary regmap.  Every
 * LDO is dumped, so the known-good ones (e.g. ldo5 feeding the working
 * front sensor) are a built-in control.
 */
static struct regulator_dev *pm8008_dbg_rdevs[ARRAY_SIZE(pm8008_reg_data)];

void pm8008_regulator_dump(struct device *dev, const char *tag);
void pm8008_regulator_dump(struct device *dev, const char *tag)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pm8008_dbg_rdevs); i++) {
		struct regulator_dev *rdev = pm8008_dbg_rdevs[i];
		struct pm8008_regulator *preg;
		__le16 vset = 0;
		unsigned int en = 0, mode = 0, sts = 0, chip = 0;
		int e1, e2, e3, e4;

		if (!rdev)
			continue;

		preg = rdev_get_drvdata(rdev);
		e1 = regmap_read(preg->regmap, preg->base + LDO_ENABLE_REG, &en);
		e2 = regmap_read(preg->regmap, preg->base + LDO_MODE_CTL1_REG, &mode);
		e3 = regmap_read(preg->regmap, preg->base + LDO_STATUS1_REG, &sts);
		e4 = regmap_bulk_read(preg->regmap, preg->base + LDO_VSET_LB_REG,
				      &vset, sizeof(vset));
		if (preg->primary)
			regmap_read(preg->primary, MISC_CHIP_ENABLE_REG, &chip);

		dev_info(dev, "DIAG %s %s@0x%04x: en=%d mode=%d vset=%umV status1=0x%02x chip_en=0x%02x (err %d/%d/%d/%d)\n",
			 tag, rdev_get_name(rdev), preg->base,
			 !!(en & ENABLE_BIT),
			 (unsigned int)(mode & MODE_PRIMARY_MASK),
			 (unsigned int)le16_to_cpu(vset), sts, chip,
			 e1, e2, e3, e4);
	}
}
EXPORT_SYMBOL_GPL(pm8008_regulator_dump);

static int pm8008_regulator_probe(struct platform_device *pdev)
{
	const struct pm8008_regulator_data *data;
	struct regulator_config config = {};
	struct device *dev = &pdev->dev;
	struct pm8008_regulator *preg;
	struct regulator_desc *desc;
	struct regulator_dev *rdev;
	struct regmap *regmap;
	unsigned int val;
	int ret, i;

	regmap = dev_get_regmap(dev->parent, "secondary");
	if (!regmap)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(pm8008_reg_data); i++) {
		data = &pm8008_reg_data[i];

		preg = devm_kzalloc(dev, sizeof(*preg), GFP_KERNEL);
		if (!preg)
			return -ENOMEM;

		preg->regmap = regmap;
		preg->primary = dev_get_regmap(dev->parent, "primary");
		preg->base = data->base;

		desc = &preg->desc;

		desc->name = data->name;
		desc->supply_name = data->supply_name;
		desc->of_match = data->name;
		desc->regulators_node = of_match_ptr("regulators");
		desc->ops = &pm8008_regulator_ops;
		desc->of_map_mode = pm8008_regulator_of_map_mode;
		desc->type = REGULATOR_VOLTAGE;
		desc->owner = THIS_MODULE;

		desc->linear_ranges = data->voltage_range;
		desc->n_linear_ranges = 1;
		desc->uV_step = desc->linear_ranges[0].step;
		desc->min_uV = desc->linear_ranges[0].min;
		desc->n_voltages = linear_range_values_in_range(&desc->linear_ranges[0]);

		ret = regmap_read(regmap, preg->base + LDO_STEPPER_CTL_REG, &val);
		if (ret < 0) {
			dev_err(dev, "failed to read step rate: %d\n", ret);
			return ret;
		}
		val &= STEP_RATE_MASK;
		desc->ramp_delay = DEFAULT_VOLTAGE_STEPPER_RATE >> val;

		desc->min_dropout_uV = data->min_dropout_uV;

		desc->enable_reg = preg->base + LDO_ENABLE_REG;
		desc->enable_mask = ENABLE_BIT;

		config.dev = dev->parent;
		config.driver_data = preg;
		config.regmap = regmap;

		rdev = devm_regulator_register(dev, desc, &config);
		if (IS_ERR(rdev)) {
			ret = PTR_ERR(rdev);
			dev_err(dev, "failed to register regulator %s: %d\n",
					desc->name, ret);
			return ret;
		}

		pm8008_dbg_rdevs[i] = rdev;
	}

	return 0;
}

static const struct platform_device_id pm8008_regulator_id_table[] = {
	{ .name = "pm8008-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(platform, pm8008_regulator_id_table);

static struct platform_driver pm8008_regulator_driver = {
	.driver	= {
		.name = "qcom-pm8008-regulator",
	},
	.probe = pm8008_regulator_probe,
	.id_table = pm8008_regulator_id_table,
};
module_platform_driver(pm8008_regulator_driver);

MODULE_DESCRIPTION("Qualcomm PM8008 PMIC regulator driver");
MODULE_LICENSE("GPL");
