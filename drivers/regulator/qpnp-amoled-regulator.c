// SPDX-License-Identifier: GPL-2.0-only
/*
 * QPNP AMOLED (AB/IBB) regulator driver, ported from the vendor
 * qpnp-amoled-regulator driver for the SM7250 mainline bring-up.
 *
 * On vangogh the DSI panel's lab/ibb supplies are PM8150L AB/IBB rails that
 * are declared "qcom,swire-control": voltage and enable sequencing is done in
 * hardware, so the ops here only track consumer state.  Registering them is
 * enough for the panel driver to resolve and enable its supplies.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define QPNP_AMOLED_REGULATOR_DRIVER_NAME	"qcom,qpnp-amoled-regulator"

/* Peripheral type register offset inside each regulator block. */
#define PERIPH_TYPE				0x04
#define IBB_PERIPH_TYPE				0x20
#define AB_PERIPH_TYPE				0x24

struct amoled_regulator {
	struct regulator_desc	rdesc;
	struct device_node	*node;
	bool			enabled;
};

struct qpnp_amoled {
	struct device		*dev;
	struct regmap		*regmap;
	struct amoled_regulator	ab;
	struct amoled_regulator	ibb;
};

static int qpnp_amoled_enable(struct regulator_dev *rdev)
{
	struct amoled_regulator *vreg = rdev_get_drvdata(rdev);

	vreg->enabled = true;
	return 0;
}

static int qpnp_amoled_disable(struct regulator_dev *rdev)
{
	struct amoled_regulator *vreg = rdev_get_drvdata(rdev);

	vreg->enabled = false;
	return 0;
}

static int qpnp_amoled_is_enabled(struct regulator_dev *rdev)
{
	struct amoled_regulator *vreg = rdev_get_drvdata(rdev);

	return vreg->enabled;
}

static const struct regulator_ops qpnp_amoled_ops = {
	.enable		= qpnp_amoled_enable,
	.disable	= qpnp_amoled_disable,
	.is_enabled	= qpnp_amoled_is_enabled,
};

static int qpnp_amoled_register(struct qpnp_amoled *chip,
				struct amoled_regulator *vreg)
{
	struct regulator_config cfg = {};
	struct regulator_init_data *init_data;
	struct regulator_dev *rdev;

	init_data = of_get_regulator_init_data(chip->dev, vreg->node,
					       &vreg->rdesc);
	if (!init_data)
		return -ENOMEM;

	if (!init_data->constraints.name) {
		dev_err(chip->dev, "%pOF: regulator name missing\n",
			vreg->node);
		return -EINVAL;
	}

	vreg->rdesc.owner = THIS_MODULE;
	vreg->rdesc.type = REGULATOR_VOLTAGE;
	vreg->rdesc.name = init_data->constraints.name;
	vreg->rdesc.fixed_uV = init_data->constraints.min_uV;
	vreg->rdesc.n_voltages = 1;
	vreg->rdesc.ops = &qpnp_amoled_ops;

	cfg.dev = chip->dev;
	cfg.init_data = init_data;
	cfg.driver_data = vreg;
	cfg.of_node = vreg->node;

	rdev = devm_regulator_register(chip->dev, &vreg->rdesc, &cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(chip->dev, PTR_ERR(rdev),
				     "Failed to register %s regulator\n",
				     vreg->rdesc.name);

	return 0;
}

static int qpnp_amoled_parse_dt(struct qpnp_amoled *chip)
{
	struct device_node *child, *node = chip->dev->of_node;
	const __be32 *prop_addr;
	u32 base;
	u8 val;
	int rc;

	for_each_available_child_of_node(node, child) {
		prop_addr = of_get_address(child, 0, NULL, NULL);
		if (!prop_addr) {
			dev_err(chip->dev, "%pOF: couldn't get reg address\n",
				child);
			of_node_put(child);
			return -EINVAL;
		}

		base = be32_to_cpu(*prop_addr);
		rc = regmap_bulk_read(chip->regmap, base + PERIPH_TYPE, &val, 1);

		/*
		 * The mainline SPMI pmic-arb v5 APID table does not cover the
		 * AMOLED peripherals, so the type read fails with -ENODEV on
		 * sm7250.  The rails are swire-controlled and never touched by
		 * this driver, so fall back to the vendor DT node names.
		 */
		if (rc < 0) {
			dev_dbg(chip->dev,
				"%pOF: PERIPH_TYPE read failed (%d), matching by name\n",
				child, rc);
			if (of_node_name_prefix(child, "ibb"))
				chip->ibb.node = child;
			else if (of_node_name_prefix(child, "ab"))
				chip->ab.node = child;
			else
				dev_warn(chip->dev, "%pOF: unknown AMOLED rail\n",
					 child);
			continue;
		}

		switch (val) {
		case AB_PERIPH_TYPE:
			chip->ab.node = child;
			break;
		case IBB_PERIPH_TYPE:
			chip->ibb.node = child;
			break;
		default:
			dev_err(chip->dev, "%pOF: unknown peripheral type 0x%x\n",
				child, val);
			of_node_put(child);
			return -EINVAL;
		}
	}

	return 0;
}

static int qpnp_amoled_probe(struct platform_device *pdev)
{
	struct qpnp_amoled *chip;
	int rc;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	platform_set_drvdata(pdev, chip);

	/* The SPMI PMIC device (parent) owns the register map. */
	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "Failed to get the regmap handle\n");

	rc = qpnp_amoled_parse_dt(chip);
	if (rc < 0)
		return rc;

	if (!chip->ab.node || !chip->ibb.node)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "AB/IBB regulators missing from DT\n");

	rc = qpnp_amoled_register(chip, &chip->ab);
	if (rc < 0)
		return rc;

	return qpnp_amoled_register(chip, &chip->ibb);
}

static const struct of_device_id qpnp_amoled_match_table[] = {
	{ .compatible = QPNP_AMOLED_REGULATOR_DRIVER_NAME, },
	{ }
};
MODULE_DEVICE_TABLE(of, qpnp_amoled_match_table);

static struct platform_driver qpnp_amoled_regulator_driver = {
	.driver	= {
		.name = QPNP_AMOLED_REGULATOR_DRIVER_NAME,
		.of_match_table = qpnp_amoled_match_table,
	},
	.probe = qpnp_amoled_probe,
};
module_platform_driver(qpnp_amoled_regulator_driver);

MODULE_DESCRIPTION("QPNP AMOLED regulator driver");
MODULE_LICENSE("GPL");
