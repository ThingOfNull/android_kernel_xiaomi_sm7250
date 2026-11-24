// SPDX-License-Identifier: GPL-2.0
/*
 * vangogh-cam-census.c - one-shot camera bus census for the
 * Xiaomi Mi 10 Lite Zoom (SM7250 "vangogh").
 *
 * Debug-only driver (develop/009/ADR-011).  It powers every camera rail,
 * enables every camera MCLK, releases every sensor reset, then probes every
 * 7-bit address (0x08..0x77) on both CCI controllers' masters and reads a few
 * well-known chip-ID registers.  Purpose: separate a shared-path failure
 * (camcc MCLK output, CCI timing, PMIC rails) from a module-local one
 * (module type, external LDO) without a soldering iron.
 *
 * The supply/MCLK/reset mapping is copied from the live 4.19 FDT
 * (qcom,cam-sensor@0..5 in vangogh-sm7250-camera-sensor-mtp.dtsi).
 *
 * DT:
 *
 *	cam-census {
 *		compatible = "vangogh,cam-census";
 *		rail-names = "vio", "vana", ..., "vcustom2"; // = enable order
 *		vio-supply = <&vreg_l6p_1p8>;
 *		...
 *		clocks = <&camcc CAMCC_MCLK0_CLK>, ...;
 *		clock-names = "mclk0", ...;
 *		reset-gpios = <&tlmm 29 GPIO_ACTIVE_LOW>, ...;
 *		hold-ms = <20000>;
 *	};
 *
 * Module parameter hold_ms (default 20000) overrides hold-ms.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>

#define CENSUS_MAX_RAILS	16
#define CENSUS_MAX_CLKS		8
#define CENSUS_MAX_RESETS	8
#define CENSUS_DEFAULT_HOLD_MS	20000
#define CENSUS_MCLK_HZ		19200000
#define CENSUS_RAIL_GAP_MS	1
#define CENSUS_RESET_ASSERT_MS	10
#define CENSUS_RESET_SETTLE_MS	20
#define CENSUS_SCAN_FIRST	0x08
#define CENSUS_SCAN_LAST	0x77

/* CAMCC (sm7250.dtsi clock-controller@ad00000).  Offsets from
 * drivers/clk/qcom/camcc-sm7250.c: camcc_mclkN_clk_src.cmd_rcgr points at
 * CMD_RCGR (CFG = +0x4, M = +0x8, N = +0xc, D = +0x10) and
 * camcc_mclkN_clk.halt_reg at CBCR (bit31 CLK_OFF, bit0 CLK_ENABLE). */
#define CENSUS_CAMCC_COMPAT	"qcom,sm7250-camcc"
#define CENSUS_CAMCC_MCLK0_CMD	0x5004
#define CENSUS_CAMCC_MCLK0_CBCR	0x501c
#define CENSUS_CAMCC_MCLK_STRIDE 0x20
#define CENSUS_CAMCC_NMCLK	5

/* TLMM: gpio n registers at base + tile + n*0x1000, GPIO_IN_OUT at +0x4
 * (bit0 IN).  lito TLMM is 4-tile (NORTH 0 / SOUTH 0x100000 / WEST 0x500000
 * / EAST 0x900000); pinctrl-sm7250.c assigns gpio13..16 and gpio30 to EAST,
 * so reading tile 0 just returns zeros. */
#define CENSUS_TLMM_PHYS	0x0f000000
#define CENSUS_TLMM_SPAN	0x01000000
#define CENSUS_TLMM_EAST	0x900000
#define CENSUS_TLMM_IO_OFF(pin)	(CENSUS_TLMM_EAST + 0x4 + 0x1000 * (pin))
#define CENSUS_TLMM_SAMPLES	100000

static int hold_ms = CENSUS_DEFAULT_HOLD_MS;
module_param(hold_ms, int, 0644);
MODULE_PARM_DESC(hold_ms, "Milliseconds to keep all rails/MCLKs on after the scan");

/* 0 = leave camcc_titan_top_gdsc alone (baseline census), 1 = runtime-resume
 * the census device so its DT power-domain (TITAN_TOP_GDSC) is powered. */
static bool gdsc_on;
module_param(gdsc_on, bool, 0644);
MODULE_PARM_DESC(gdsc_on, "Power on the camcc titan top GDSC before enabling MCLKs");

struct census_rail {
	const char *name;
	struct regulator *r;
};

struct census {
	struct device *dev;
	struct census_rail rails[CENSUS_MAX_RAILS];
	int nrails;
	struct clk_bulk_data clks[CENSUS_MAX_CLKS];
	int nclks;
	struct gpio_desc *resets[CENSUS_MAX_RESETS];
	int nresets;
	int hold_ms;
	int adapters;
	void __iomem *camcc;
	void __iomem *tlmm;
};

static void census_map_regs(struct census *c)
{
	struct device_node *np;

	np = of_find_compatible_node(NULL, NULL, CENSUS_CAMCC_COMPAT);
	if (np) {
		c->camcc = of_iomap(np, 0);
		of_node_put(np);
	}
	if (!c->camcc)
		dev_warn(c->dev, "CENSUS camcc ioremap failed\n");

	c->tlmm = ioremap(CENSUS_TLMM_PHYS, CENSUS_TLMM_SPAN);
	if (!c->tlmm)
		dev_warn(c->dev, "CENSUS tlmm ioremap failed\n");
}

static void census_unmap_regs(struct census *c)
{
	if (c->camcc)
		iounmap(c->camcc);
	if (c->tlmm)
		iounmap(c->tlmm);
	c->camcc = NULL;
	c->tlmm = NULL;
}

/* Raw CAMCC state: prove the MCLK branches are enabled and their RCGs are
 * running, which is the only software-visible evidence of MCLK activity. */
static void census_dump_camcc(struct census *c)
{
	int i;

	if (!c->camcc)
		return;

	for (i = 0; i < CENSUS_CAMCC_NMCLK; i++) {
		unsigned int cmd = CENSUS_CAMCC_MCLK0_CMD + i * CENSUS_CAMCC_MCLK_STRIDE;
		unsigned int cbcr_off = CENSUS_CAMCC_MCLK0_CBCR + i * CENSUS_CAMCC_MCLK_STRIDE;
		u32 cmd_v = readl(c->camcc + cmd);
		u32 cfg = readl(c->camcc + cmd + 0x4);
		u32 m = readl(c->camcc + cmd + 0x8);
		u32 n = readl(c->camcc + cmd + 0xc);
		u32 d = readl(c->camcc + cmd + 0x10);
		u32 cbcr = readl(c->camcc + cbcr_off);

		dev_info(c->dev,
			 "CENSUS camcc mclk%d cmd@0x%04x=0x%08x UPDATE=%d ROOT_OFF=%d\n",
			 i, cmd, cmd_v, !!(cmd_v & BIT(0)), !!(cmd_v & BIT(31)));
		dev_info(c->dev,
			 "CENSUS camcc mclk%d cfg@0x%04x=0x%08x SRC_SEL=0x%x SRC_DIV=%u MODE=%u\n",
			 i, cmd + 0x4, cfg, (cfg >> 8) & 0x7, cfg & 0xff,
			 (cfg >> 12) & 0x3);
		dev_info(c->dev,
			 "CENSUS camcc mclk%d mnd m@0x%04x=0x%08x n@0x%04x=0x%08x d@0x%04x=0x%08x\n",
			 i, cmd + 0x8, m, cmd + 0xc, n, cmd + 0x10, d);
		dev_info(c->dev,
			 "CENSUS camcc mclk%d cbcr@0x%04x=0x%08x CLK_OFF=%d CLK_ENABLE=%d\n",
			 i, cbcr_off, cbcr, !!(cbcr & BIT(31)), !!(cbcr & BIT(0)));
	}
}

/* Sample GPIO_IN_OUT on the MCLK pads (13..16) and on gpio30 (OV8856 reset
 * high) to see whether anything is actually toggling at the pad. */
static void census_sample_tlmm(struct census *c, const char *when)
{
	static const unsigned int pins[] = { 13, 14, 15, 16, 30 };
	unsigned int p;
	int i;

	if (!c->tlmm)
		return;

	for (p = 0; p < ARRAY_SIZE(pins); p++) {
		unsigned int off = CENSUS_TLMM_IO_OFF(pins[p]);
		void __iomem *reg = c->tlmm + off;
		u32 ones = 0, v = 0;

		for (i = 0; i < CENSUS_TLMM_SAMPLES; i++) {
			v = readl(reg);
			ones += v & BIT(0);
		}
		dev_info(c->dev,
			 "CENSUS tlmm[%s] gpio%u io@0x%05x ones=%u/%u last=0x%08x\n",
			 when, pins[p], off, ones, CENSUS_TLMM_SAMPLES, v);
	}
}

/* Same 16-bit register address, several vendors' chip-ID conventions. */
static const struct {
	u16 reg;
	u8 len;
	const char *label;
} census_id_probes[] = {
	{ 0x300a, 3, "OV300a" },	/* OV48B2Q / OV08A10 / OV16A1Q */
	{ 0x300b, 2, "OV300b" },	/* OV8856 (0x8856) */
	{ 0x0000, 2, "REG0000" },
	{ 0x0016, 2, "IMX0016" },
	{ 0x0f16, 2, "HYNIX0f16" },
	{ 0x00f0, 2, "GC00f0" },	/* GC02M1 (0x02e0) */
};

static int census_xfer(struct i2c_adapter *adap, u16 addr, u16 reg,
		       u8 *buf, int len)
{
	u8 rb[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = sizeof(rb), .buf = rb },
		{ .addr = addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(adap, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	return 0;
}

static void census_identify(struct census *c, struct i2c_adapter *adap,
			    const char *tag, u16 addr)
{
	u32 ov300a = 0, ov300b = 0, gc00f0 = 0, imx0016 = 0, hynix = 0;
	bool have_ov300a = false, have_ov300b = false, have_gc = false;
	bool have_imx = false, have_hynix = false;
	char ids[160];
	int i, o = 0, ret;

	for (i = 0; i < ARRAY_SIZE(census_id_probes); i++) {
		u8 buf[3] = { 0 };
		u16 reg = census_id_probes[i].reg;
		u8 len = census_id_probes[i].len;
		u32 val = 0;
		int b;

		ret = census_xfer(adap, addr, reg, buf, len);
		if (ret)
			continue;
		for (b = 0; b < len; b++)
			val = (val << 8) | buf[b];
		o += scnprintf(ids + o, sizeof(ids) - o, " %s=0x%0*x",
			       census_id_probes[i].label, len * 2, val);
		switch (reg) {
		case 0x300a:
			ov300a = val;
			have_ov300a = (len == 3);
			break;
		case 0x300b:
			ov300b = val;
			have_ov300b = true;
			break;
		case 0x00f0:
			gc00f0 = val;
			have_gc = true;
			break;
		case 0x0016:
			imx0016 = val;
			have_imx = true;
			break;
		case 0x0f16:
			hynix = val;
			have_hynix = true;
			break;
		default:
			break;
		}
		if (o >= sizeof(ids) - 32)
			break;
	}

	dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x ids:%s\n",
		 adap->name, tag, addr, o ? ids : " (no id register read)");

	if (have_ov300a) {
		const char *guessed = NULL;

		if (ov300a == 0x564842)
			guessed = "OV48B2Q (48MP wide)";
		else if (ov300a == 0x560841 || ov300a == 0x530841)
			guessed = "OV08A10 (5x tele)";
		else if (ov300a == 0x561641)
			guessed = "OV16A1Q (front)";
		if (guessed)
			dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x MATCH %s\n",
				 adap->name, tag, addr, guessed);
	}
	if (have_ov300b && (ov300b == 0x8856 || ov300b == 0x880a))
		dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x MATCH OV8856 (8MP ultrawide)\n",
			 adap->name, tag, addr);
	if (have_gc && gc00f0 == 0x02e0)
		dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x MATCH GC02M1 (2MP macro)\n",
			 adap->name, tag, addr);
	if (have_imx)
		dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x imx-style id 0x%04x\n",
			 adap->name, tag, addr, imx0016);
	if (have_hynix)
		dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x hynix-style id 0x%04x\n",
			 adap->name, tag, addr, hynix);
	if (addr >= 0x50 && addr <= 0x57)
		dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x NOTE eeprom range\n",
			 adap->name, tag, addr);
}

static void census_scan_adap(struct census *c, struct i2c_adapter *adap)
{
	const char *cci_name = "?";
	u32 master = 0, freq = 0;
	char tag[48];
	int addr, acked = 0, nacked = 0, other = 0;

	if (adap->dev.parent && adap->dev.parent->of_node)
		cci_name = adap->dev.parent->of_node->full_name;
	if (adap->dev.of_node) {
		of_property_read_u32(adap->dev.of_node, "reg", &master);
		of_property_read_u32(adap->dev.of_node, "clock-frequency", &freq);
	}
	scnprintf(tag, sizeof(tag), "cci=%s m=%u", cci_name, master);

	dev_info(c->dev, "CENSUS adapter=%s %s BEGIN freq=%u Hz scan=0x%02x..0x%02x\n",
		 adap->name, tag, freq, CENSUS_SCAN_FIRST, CENSUS_SCAN_LAST);

	for (addr = CENSUS_SCAN_FIRST; addr <= CENSUS_SCAN_LAST; addr++) {
		u8 val = 0;
		int ret;

		/* Presence probe: 2-byte register address, read 1 byte. */
		ret = census_xfer(adap, addr, 0x0000, &val, 1);
		if (ret == 0) {
			acked++;
			dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x ACK id=0x%02x\n",
				 adap->name, tag, addr, val);
			census_identify(c, adap, tag, addr);
		} else if (ret == -ENXIO || ret == -ENODEV) {
			nacked++;
		} else {
			other++;
			dev_info(c->dev, "CENSUS adapter=%s %s addr=0x%02x ERR %d\n",
				 adap->name, tag, addr, ret);
		}
	}

	dev_info(c->dev, "CENSUS adapter=%s %s DONE scanned=%d acked=%d nack=%d err=%d\n",
		 adap->name, tag, CENSUS_SCAN_LAST - CENSUS_SCAN_FIRST + 1,
		 acked, nacked, other);
	c->adapters++;
}

static int census_adapter_iter(struct device *dev, void *data)
{
	struct census *c = data;
	struct i2c_adapter *adap = i2c_verify_adapter(dev);

	if (!adap)
		return 0;
	if (strcmp(adap->name, "Qualcomm-CCI"))
		return 0;
	if (!adap->dev.parent || !adap->dev.parent->of_node)
		return 0;
	if (!of_device_is_compatible(adap->dev.parent->of_node,
				     "qcom,msm8996-cci"))
		return 0;
	if (!try_module_get(adap->owner))
		return 0;

	census_scan_adap(c, adap);
	module_put(adap->owner);

	return 0;
}

static void census_dump_state(struct census *c, const char *when)
{
	int i;

	for (i = 0; i < c->nrails; i++) {
		struct regulator *r = c->rails[i].r;
		int en, uv;

		if (!r)
			continue;
		en = regulator_is_enabled(r);
		uv = regulator_get_voltage(r);
		dev_info(c->dev, "CENSUS hold[%s] rail=%s enabled=%d uV=%d\n",
			 when, c->rails[i].name, en, uv);
	}
	for (i = 0; i < c->nclks; i++) {
		if (!c->clks[i].clk)
			continue;
		dev_info(c->dev, "CENSUS hold[%s] clk=%s rate=%lu Hz\n",
			 when, c->clks[i].id ?: "?",
			 clk_get_rate(c->clks[i].clk));
	}
	for (i = 0; i < c->nresets; i++)
		dev_info(c->dev, "CENSUS hold[%s] reset[%d]=%d\n", when, i,
			 c->resets[i] ? gpiod_get_value_cansleep(c->resets[i]) : -1);
}

static int census_get_rails(struct census *c)
{
	struct device *dev = c->dev;
	int n, i;

	n = of_property_count_strings(dev->of_node, "rail-names");
	if (n <= 0) {
		dev_err(dev, "no rail-names property\n");
		return -EINVAL;
	}
	if (n > CENSUS_MAX_RAILS)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		const char *name;
		int ret;

		ret = of_property_read_string_index(dev->of_node, "rail-names", i,
						      &name);
		if (ret)
			return ret;
		c->rails[i].name = name;
		c->rails[i].r = devm_regulator_get_optional(dev, name);
		if (IS_ERR(c->rails[i].r)) {
			ret = PTR_ERR(c->rails[i].r);
			c->rails[i].r = NULL;
			dev_warn(dev, "rail %s unavailable (%d), skipped\n",
				 name, ret);
		} else if (!c->rails[i].r) {
			dev_warn(dev, "rail %s unresolved, skipped\n", name);
		}
	}
	c->nrails = n;

	return 0;
}

static int census_get_clks(struct census *c)
{
	struct device *dev = c->dev;
	int n, i, ret;

	n = of_property_count_strings(dev->of_node, "clock-names");
	if (n <= 0) {
		dev_err(dev, "no clock-names property\n");
		return -EINVAL;
	}
	if (n > CENSUS_MAX_CLKS)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		ret = of_property_read_string_index(dev->of_node, "clock-names", i,
						      &c->clks[i].id);
		if (ret)
			return ret;
	}
	ret = devm_clk_bulk_get(dev, n, c->clks);
	if (ret) {
		dev_err(dev, "clk_bulk_get failed: %d\n", ret);
		return ret;
	}
	c->nclks = n;

	return 0;
}

static int census_get_resets(struct census *c)
{
	struct device *dev = c->dev;
	int n, i;

	n = gpiod_count(dev, "reset");
	dev_info(dev, "CENSUS gpiod_count(reset)=%d\n", n);
	if (n <= 0)
		return 0;

	c->nresets = min(n, CENSUS_MAX_RESETS);
	for (i = 0; i < c->nresets; i++) {
		struct gpio_desc *d;

		d = devm_gpiod_get_index(dev, "reset", i, GPIOD_OUT_HIGH);
		if (IS_ERR(d)) {
			dev_warn(dev, "reset[%d] unavailable: %ld\n", i,
				 PTR_ERR(d));
			d = NULL;
		}
		c->resets[i] = d;
	}

	return 0;
}

static int census_run(struct census *c)
{
	struct device *dev = c->dev;
	int i, ret;

	/* 1. Rails, in the DT-declared vio -> vana -> vdig -> custom order. */
	for (i = 0; i < c->nrails; i++) {
		struct regulator *r = c->rails[i].r;

		if (!r)
			continue;
		ret = regulator_enable(r);
		dev_info(dev, "CENSUS rail %s enable rc=%d uV=%d\n",
			 c->rails[i].name, ret, regulator_get_voltage(r));
		if (ret)
			goto err_rails;
		msleep(CENSUS_RAIL_GAP_MS);
	}

	/* 2. MCLKs at 19.2 MHz. */
	for (i = 0; i < c->nclks; i++) {
		ret = clk_set_rate(c->clks[i].clk, CENSUS_MCLK_HZ);
		dev_info(dev, "CENSUS clk %s set_rate(19.2M) rc=%d\n",
			 c->clks[i].id ?: "?", ret);
	}
	for (i = 0; i < c->nclks; i++) {
		ret = clk_prepare_enable(c->clks[i].clk);
		dev_info(dev, "CENSUS clk %s prepare_enable rc=%d\n",
			 c->clks[i].id ?: "?", ret);
		if (ret) {
			while (--i >= 0)
				clk_disable_unprepare(c->clks[i].clk);
			goto err_clks;
		}
	}
	for (i = 0; i < c->nclks; i++)
		dev_info(dev, "CENSUS clk %s enabled rate=%lu Hz\n",
			 c->clks[i].id ?: "?", clk_get_rate(c->clks[i].clk));

	census_dump_camcc(c);
	census_sample_tlmm(c, "prereset");

	/* 3. Reset: assert, hold, release, settle. */
	if (c->nresets) {
		for (i = 0; i < c->nresets; i++)
			if (c->resets[i])
				gpiod_set_value_cansleep(c->resets[i], 1);
		dev_info(dev, "CENSUS reset asserted (%d lines)\n", c->nresets);
		msleep(CENSUS_RESET_ASSERT_MS);
		for (i = 0; i < c->nresets; i++)
			if (c->resets[i])
				gpiod_set_value_cansleep(c->resets[i], 0);
		dev_info(dev, "CENSUS reset released\n");
	} else {
		dev_warn(dev, "no reset-gpios, sensors may stay in reset\n");
	}
	msleep(CENSUS_RESET_SETTLE_MS);
	census_sample_tlmm(c, "postreset");

	/* 4. Census both CCI controllers, every master. */
	i2c_for_each_dev(c, census_adapter_iter);
	dev_info(dev, "CENSUS total cci adapters scanned=%d\n", c->adapters);

	/* 5. Hold power, sampling rail/MCLK state, then shut everything off. */
	c->hold_ms = hold_ms;
	if (of_property_read_u32(dev->of_node, "hold-ms", &c->hold_ms))
		c->hold_ms = hold_ms;
	dev_info(dev, "CENSUS holding power for %d ms\n", c->hold_ms);
	census_dump_state(c, "begin");
	if (c->hold_ms > 4000)
		msleep(c->hold_ms / 2);
	if (c->hold_ms > 2000)
		msleep(c->hold_ms / 2);
	census_dump_state(c, "end");

	for (i = 0; i < c->nresets; i++)
		if (c->resets[i])
			gpiod_set_value_cansleep(c->resets[i], 1);
	clk_bulk_disable_unprepare(c->nclks, c->clks);
	for (i = c->nrails - 1; i >= 0; i--)
		if (c->rails[i].r)
			regulator_disable(c->rails[i].r);
	dev_info(dev, "CENSUS power off, census complete\n");

	return 0;

err_clks:
	for (i = c->nrails - 1; i >= 0; i--)
		if (c->rails[i].r)
			regulator_disable(c->rails[i].r);
err_rails:
	return ret;
}

static int census_probe(struct platform_device *pdev)
{
	struct census *c;
	int ret;

	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = &pdev->dev;

	ret = census_get_rails(c);
	if (ret)
		return ret;
	ret = census_get_clks(c);
	if (ret)
		return ret;

	ret = census_get_resets(c);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, c);
	census_map_regs(c);

	/* camcc_titan_top_gdsc gates the CAMCC clock tree; nothing powers it
	 * unless a consumer runtime-resumes (the 4.19 DT wires cam_clk to it
	 * for every sensor).  Opt-in so the baseline census keeps it off. */
	if (gdsc_on) {
		pm_runtime_enable(&pdev->dev);
		ret = pm_runtime_get_sync(&pdev->dev);
		dev_info(&pdev->dev, "CENSUS titan gdsc runtime_get rc=%d\n", ret);
	}

	dev_info(&pdev->dev, "CENSUS start: %d rails, %d clocks, %d resets\n",
		 c->nrails, c->nclks, c->nresets);

	return census_run(c);
}

static void census_remove(struct platform_device *pdev)
{
	struct census *c = platform_get_drvdata(pdev);

	if (c)
		census_unmap_regs(c);
	if (gdsc_on) {
		pm_runtime_put_sync(&pdev->dev);
		pm_runtime_disable(&pdev->dev);
	}
}

static const struct of_device_id census_of_match[] = {
	{ .compatible = "vangogh,cam-census" },
	{ }
};
MODULE_DEVICE_TABLE(of, census_of_match);

static struct platform_driver census_driver = {
	.probe = census_probe,
	.remove = census_remove,
	.driver = {
		.name = "vangogh-cam-census",
		.of_match_table = census_of_match,
	},
};
module_platform_driver(census_driver);

MODULE_DESCRIPTION("Vangogh one-shot camera CCI/I2C bus census (debug)");
MODULE_LICENSE("GPL");
