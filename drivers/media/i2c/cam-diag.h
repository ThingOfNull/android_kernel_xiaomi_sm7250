/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Read-only camera power-tree diagnostics shared by the vangogh sensor
 * drivers (rear-diag image, ADR-193).
 *
 * Strictly read-only: TLMM pads are only sampled through ioremap(), an
 * alternate I2C address is only read, and the PM8008 dump is the read-only
 * pm8008_regulator_dump() exported by qcom-pm8008-regulator.c.  Nothing here
 * writes a register, a GPIO or a regulator.
 *
 * TLMM layout: drivers/pinctrl/qcom/pinctrl-sm7250.c:29-32 (four tiles:
 * NORTH 0x0, SOUTH 0x00100000, WEST 0x00500000, EAST 0x00900000); per-pin
 * tile assignment at pinctrl-sm7250.c:1156-1177,1274,1277; register layout
 * from the PINGROUP() macro there (ctl at tile+0x1000*id, io at ctl+0x4,
 * mux bit 2 with 4 bits, output-enable bit 9, input bit 0).
 */
#ifndef __CAM_DIAG_H
#define __CAM_DIAG_H

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>

#define CAM_DIAG_TLMM_PHYS	0x0f000000
#define CAM_DIAG_TLMM_SPAN	0x01000000
#define CAM_DIAG_TLMM_SAMPLES	100000

#define CAM_DIAG_NORTH		0x00000000
#define CAM_DIAG_SOUTH		0x00100000
#define CAM_DIAG_WEST		0x00500000
#define CAM_DIAG_EAST		0x00900000

/* Implemented and exported by drivers/regulator/qcom-pm8008-regulator.c.
 * Dumps every PM8008 LDO (enable, mode, VSET, STATUS1) plus MISC CHIP_ENABLE
 * through the regulator driver's own regmap.  Needs qcom-pm8008-regulator
 * loaded first, which is the vgmodem order. */
void pm8008_regulator_dump(struct device *dev, const char *tag);

static inline void cam_diag_pm8008(struct device *dev, const char *tag)
{
	pm8008_regulator_dump(dev, tag);
}

/* Sample one TLMM pin: control register (mux/oe) plus the IN bit over
 * 100000 reads so a 19.2 MHz MCLK shows up as ~50% ones.  The IN bit is only
 * meaningful when the pin is muxed away from a plain GPIO, so the raw mux
 * field and level are both printed. */
static inline void cam_diag_tlmm(struct device *dev, const char *tag,
				 unsigned int pin, unsigned int tile)
{
	void __iomem *base, *ctl, *io;
	u32 ones = 0, v = 0, c;
	int i;

	base = ioremap(CAM_DIAG_TLMM_PHYS, CAM_DIAG_TLMM_SPAN);
	if (!base) {
		dev_warn(dev, "DIAG %s: ioremap failed\n", tag);
		return;
	}

	ctl = base + tile + 0x1000 * pin;
	io = ctl + 0x4;
	c = readl(ctl);
	for (i = 0; i < CAM_DIAG_TLMM_SAMPLES; i++) {
		v = readl(io);
		ones += v & BIT(0);
	}
	dev_info(dev, "DIAG %s gpio%u: ctl=0x%08x mux=%u oe=%u in_ones=%u/%u last=0x%08x\n",
		 tag, pin, c, (c >> 2) & 0xf, (c >> 9) & 1,
		 ones, CAM_DIAG_TLMM_SAMPLES, v);
	iounmap(base);
}

/* Single register read at an arbitrary 7-bit address on the client's CCI
 * adapter (read-only, no register write).  reg is sent MSB first. */
static inline int cam_diag_i2c_read(struct i2c_client *client, u16 addr,
				    u32 reg, unsigned int reg_bytes,
				    u8 *val, unsigned int val_bytes)
{
	struct i2c_msg msg[2];
	u8 buf[4];
	int i, ret;

	if (!reg_bytes || reg_bytes > 3 || !val_bytes || val_bytes > 4)
		return -EINVAL;

	for (i = 0; i < reg_bytes; i++)
		buf[i] = (reg >> (8 * (reg_bytes - 1 - i))) & 0xff;

	msg[0].addr = addr;
	msg[0].flags = client->flags;
	msg[0].buf = buf;
	msg[0].len = reg_bytes;
	msg[1].addr = addr;
	msg[1].flags = client->flags | I2C_M_RD;
	msg[1].buf = val;
	msg[1].len = val_bytes;

	ret = i2c_transfer(client->adapter, msg, 2);
	if (ret == 2)
		return 0;
	return ret < 0 ? ret : -EIO;
}

/* Probe the given alternate 7-bit addresses with a read-only chip-id read.
 * The bound address is skipped (it has already failed). */
static inline void cam_diag_alt_addrs(struct device *dev,
				      struct i2c_client *client,
				      const char *tag, const u16 *addrs,
				      unsigned int n, u32 reg,
				      unsigned int reg_bytes,
				      unsigned int val_bytes)
{
	u8 val[4];
	int i, ret;

	for (i = 0; i < n; i++) {
		if (addrs[i] == client->addr)
			continue;
		memset(val, 0, sizeof(val));
		ret = cam_diag_i2c_read(client, addrs[i], reg, reg_bytes,
					val, val_bytes);
		if (ret)
			dev_info(dev, "DIAG %s alt 0x%02x reg 0x%x: %d (nack/timeout)\n",
				 tag, addrs[i], reg, ret);
		else
			dev_info(dev, "DIAG %s alt 0x%02x reg 0x%x: ACK id=%*ph\n",
				 tag, addrs[i], reg, val_bytes, val);
	}
}

#endif /* __CAM_DIAG_H */
