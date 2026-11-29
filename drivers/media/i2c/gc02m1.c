// SPDX-License-Identifier: GPL-2.0
/*
 * gc02m1 camera driver (2 MP macro, GalaxyCore GC02M1)
 *
 * Copyright (C) 2020 Rockchip Electronics Co., Ltd.
 *
 * Based on the Rockchip develop-5.10 drivers/media/i2c/gc02m0.c (GPL-2.0),
 * which already carries a "galaxycore,gc02m1" compatible.  Rewritten for the
 * mainline v4l2-subdev DeviceTree model (regulators/clock/gpiod, no Rockchip
 * module ioctl) used by the Qualcomm CAMSS pipeline.
 *
 * Ported for SM7250 "vangogh" (Xiaomi Mi 10 Lite Zoom rear macro):
 *   - 19.2 MHz MCLK (CAMCC MCLK4), reset on tlmm gpio23
 *   - single CSI-2 D-PHY lane (reference configuration)
 *   - supplies: DOVDD (gpio122 VIO) / AVDD 2.8 V (PM8008 L3P) /
 *     DVDD 1.8 V (PM8008 L6P) / VDD2 3.1 V (PM8008 L9C)
 *   - chip id 0xf0/0xf1 read as 0x02e0 (vendor module bin + diag4 hw)
 *
 * NOTE: the global register table is the vendor camx sequence from the
 * monet_ofilm_gc02m1_macro_ii module binary, which is tuned for the
 * 19.2 MHz XVCLK this board supplies (PLL multiplier 0xf8 = 0x46 instead of
 * the Rockchip 24 MHz value 0x38).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#include "cam-diag.h"

#define GC02M1_MIPI_LINK_FREQ		328000000
/* Real sensor pixel rate for hts=2192, vts=1271 at 30.15 fps (verified on hw). */
#define GC02M1_PIXEL_RATE		84000000LL
#define GC02M1_XVCLK_FREQ		19200000

/* 0x02e0, not the Rockchip gc02m0 reference value 0x02e1: the Xiaomi
 * vendor module bin (com.qti.sensormodule.monet_ofilm_gc02m1_macro_ii.bin,
 * 0xf0/0x02e0 at offset 0xeaa0) and diag4 (raw 0xf0/0xf1 = 0x02/0xe0 on
 * cci0/master0 at 7-bit 0x10) both read 0x02e0 for this part. */
#define GC02M1_CHIP_ID			0x02e0
#define GC02M1_REG_CHIP_ID_H		0xf0
#define GC02M1_REG_CHIP_ID_L		0xf1
#define GC02M1_SENSOR_ID(_msb, _lsb)	((_msb) << 8 | (_lsb))

#define GC02M1_PAGE_SELECT		0xfe
#define GC02M1_MODE_SELECT		0x3e
#define GC02M1_MODE_SW_STANDBY		0x00
#define GC02M1_MODE_STREAMING		0x90

#define GC02M1_REG_EXPOSURE_H		0x03
#define GC02M1_REG_EXPOSURE_L		0x04
#define GC02M1_EXPOSURE_MIN		4
#define GC02M1_EXPOSURE_STEP		1
#define GC02M1_VTS_MAX			0x3fff

#define GC02M1_ANALOG_GAIN_REG		0xb6
#define GC02M1_PREGAIN_H_REG		0xb1
#define GC02M1_PREGAIN_L_REG		0xb2
#define GC02M1_GAIN_MIN			0x400
#define GC02M1_GAIN_MAX			0x3000
#define GC02M1_GAIN_STEP		1
#define GC02M1_GAIN_DEFAULT		0x400

#define GC02M1_REG_VTS_H		0x41
#define GC02M1_REG_VTS_L		0x42
#define GC02M1_LANES			1
#define GC02M1_BITS_PER_SAMPLE		10

#define GC02M1_NAME			"gc02m1"
#define REG_NULL			0xff

/*
 * 4.19 qcom,cam-sensor@3 regulator order:
 * cam_vio, cam_vana, cam_vdig, cam_v_custom1.
 */
static const char * const gc02m1_supply_names[] = {
	"dovdd",	/* cam_vio: macro VIO via gpio122 LDO, 1.8 V */
	"avdd",		/* cam_vana: PM8008 L3P, 2.8 V */
	"dvdd",		/* cam_vdig: PM8008 L6P, 1.8 V */
	"vdd2",		/* cam_v_custom1: PM8008 L9C, 3.1 V */
};

#define GC02M1_NUM_SUPPLIES ARRAY_SIZE(gc02m1_supply_names)

#define to_gc02m1(sd) container_of(sd, struct gc02m1, subdev)

struct regval {
	u8 addr;
	u8 val;
};

struct gc02m1_mode {
	u32 bus_fmt;
	u32 width;
	u32 height;
	struct v4l2_fract max_fps;
	u32 hts_def;
	u32 vts_def;
	u32 exp_def;
	const struct regval *reg_list;
};

struct gc02m1 {
	struct i2c_client	*client;
	struct clk		*xvclk;
	struct gpio_desc	*reset_gpio;
	struct regulator_bulk_data supplies[GC02M1_NUM_SUPPLIES];

	struct v4l2_subdev	subdev;
	struct media_pad	pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl	*exposure;
	struct v4l2_ctrl	*anal_gain;
	struct v4l2_ctrl	*hblank;
	struct v4l2_ctrl	*vblank;
	struct v4l2_ctrl	*pixel_rate;
	struct v4l2_ctrl	*link_freq;

	/* Protects streaming, cur_mode and control application. */
	struct mutex		mutex;
	bool			streaming;
	const struct gc02m1_mode *cur_mode;
	u32			cur_vts;
};

/*
 * Power-on init sequence, 1600x1200 RAW10, 19.2 MHz MCLK, 1 D-PHY lane.
 * Source: vendor camx module binary
 * com.qti.sensormodule.monet_ofilm_gc02m1_macro_ii.bin
 * (regSetting @0x1c38, 199 writes), decoded 2026-11-28. Page selects are
 * part of the sequence; the trailing 0xff is the driver's list terminator.
 */
static const struct regval gc02m1_global_regs[] = {
	{0xfc, 0x01},	/* page 0 */
	{0xf4, 0x41},	/* page 0 */
	{0xf5, 0xc0},	/* page 0 */
	{0xf6, 0x44},	/* page 0 */
	{0xf8, 0x46},	/* page 0 */
	{0xf9, 0x82},	/* page 0 */
	{0xfa, 0x00},	/* page 0 */
	{0xfd, 0x80},	/* page 0 */
	{0xfc, 0x81},	/* page 0 */
	{0xfe, 0x03},	/* page 3 */
	{0x01, 0x0b},	/* page 3 */
	{0xf7, 0x01},	/* page 3 */
	{0xfc, 0x80},	/* page 3 */
	{0xfc, 0x80},	/* page 3 */
	{0xfc, 0x80},	/* page 3 */
	{0xfc, 0x8e},	/* page 3 */
	{0xfe, 0x00},	/* page 0 */
	{0x87, 0x09},	/* page 0 */
	{0xee, 0x72},	/* page 0 */
	{0xfe, 0x01},	/* page 1 */
	{0x8c, 0x90},	/* page 1 */
	{0xfe, 0x00},	/* page 0 */
	{0x90, 0x00},	/* page 0 */
	{0x03, 0x04},	/* page 0 */
	{0x04, 0x7d},	/* page 0 */
	{0x41, 0x04},	/* page 0 */
	{0x42, 0xf7},	/* page 0 */
	{0x05, 0x04},	/* page 0 */
	{0x06, 0x48},	/* page 0 */
	{0x07, 0x00},	/* page 0 */
	{0x08, 0x18},	/* page 0 */
	{0x9d, 0x18},	/* page 0 */
	{0x09, 0x00},	/* page 0 */
	{0x0a, 0x02},	/* page 0 */
	{0x0d, 0x04},	/* page 0 */
	{0x0e, 0xbc},	/* page 0 */
	{0x17, 0x80},	/* page 0 */
	{0x19, 0x04},	/* page 0 */
	{0x24, 0x00},	/* page 0 */
	{0x56, 0x20},	/* page 0 */
	{0x5b, 0x00},	/* page 0 */
	{0x5e, 0x01},	/* page 0 */
	{0x21, 0x3c},	/* page 0 */
	{0x44, 0x20},	/* page 0 */
	{0xcc, 0x01},	/* page 0 */
	{0x1a, 0x04},	/* page 0 */
	{0x1f, 0x11},	/* page 0 */
	{0x27, 0x30},	/* page 0 */
	{0x2b, 0x00},	/* page 0 */
	{0x33, 0x00},	/* page 0 */
	{0x53, 0x90},	/* page 0 */
	{0xe6, 0x50},	/* page 0 */
	{0x39, 0x07},	/* page 0 */
	{0x43, 0x04},	/* page 0 */
	{0x46, 0x2a},	/* page 0 */
	{0x7c, 0xa0},	/* page 0 */
	{0xd0, 0xbe},	/* page 0 */
	{0xd1, 0x60},	/* page 0 */
	{0xd2, 0x40},	/* page 0 */
	{0xd3, 0xf3},	/* page 0 */
	{0xde, 0x1d},	/* page 0 */
	{0xcd, 0x05},	/* page 0 */
	{0xce, 0x6f},	/* page 0 */
	{0xfc, 0x88},	/* page 0 */
	{0xfe, 0x10},	/* page 16 */
	{0xfe, 0x00},	/* page 0 */
	{0xfc, 0x8e},	/* page 0 */
	{0xfe, 0x00},	/* page 0 */
	{0xfe, 0x00},	/* page 0 */
	{0xfe, 0x00},	/* page 0 */
	{0xfe, 0x00},	/* page 0 */
	{0xfc, 0x88},	/* page 0 */
	{0xfe, 0x10},	/* page 16 */
	{0xfe, 0x00},	/* page 0 */
	{0xfc, 0x8e},	/* page 0 */
	{0xfe, 0x04},	/* page 4 */
	{0xe0, 0x01},	/* page 4 */
	{0xfe, 0x00},	/* page 0 */
	{0xfe, 0x01},	/* page 1 */
	{0x53, 0x44},	/* page 1 */
	{0x87, 0x51},	/* page 1 */
	{0x89, 0x03},	/* page 1 */
	{0xfe, 0x00},	/* page 0 */
	{0xb0, 0x74},	/* page 0 */
	{0xb1, 0x04},	/* page 0 */
	{0xb2, 0x00},	/* page 0 */
	{0xb6, 0x00},	/* page 0 */
	{0xfe, 0x04},	/* page 4 */
	{0xd8, 0x00},	/* page 4 */
	{0xc0, 0x40},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x60},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0xc0},	/* page 4 */
	{0xc0, 0x2a},	/* page 4 */
	{0xc0, 0x80},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x40},	/* page 4 */
	{0xc0, 0xa0},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x90},	/* page 4 */
	{0xc0, 0x19},	/* page 4 */
	{0xc0, 0xc0},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0xd0},	/* page 4 */
	{0xc0, 0x2f},	/* page 4 */
	{0xc0, 0xe0},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x90},	/* page 4 */
	{0xc0, 0x39},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0x20},	/* page 4 */
	{0xc0, 0x04},	/* page 4 */
	{0xc0, 0x20},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0xe0},	/* page 4 */
	{0xc0, 0x0f},	/* page 4 */
	{0xc0, 0x40},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0xe0},	/* page 4 */
	{0xc0, 0x1a},	/* page 4 */
	{0xc0, 0x60},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0x20},	/* page 4 */
	{0xc0, 0x25},	/* page 4 */
	{0xc0, 0x80},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0xa0},	/* page 4 */
	{0xc0, 0x2c},	/* page 4 */
	{0xc0, 0xa0},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0xe0},	/* page 4 */
	{0xc0, 0x32},	/* page 4 */
	{0xc0, 0xc0},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0x20},	/* page 4 */
	{0xc0, 0x38},	/* page 4 */
	{0xc0, 0xe0},	/* page 4 */
	{0xc0, 0x01},	/* page 4 */
	{0xc0, 0x60},	/* page 4 */
	{0xc0, 0x3c},	/* page 4 */
	{0xc0, 0x00},	/* page 4 */
	{0xc0, 0x02},	/* page 4 */
	{0xc0, 0xa0},	/* page 4 */
	{0xc0, 0x40},	/* page 4 */
	{0xc0, 0x80},	/* page 4 */
	{0xc0, 0x02},	/* page 4 */
	{0xc0, 0x18},	/* page 4 */
	{0xc0, 0x5c},	/* page 4 */
	{0xfe, 0x00},	/* page 0 */
	{0x9f, 0x10},	/* page 0 */
	{0xfe, 0x00},	/* page 0 */
	{0x26, 0x20},	/* page 0 */
	{0xfe, 0x01},	/* page 1 */
	{0x40, 0x22},	/* page 1 */
	{0x46, 0x7f},	/* page 1 */
	{0x49, 0x0f},	/* page 1 */
	{0x4a, 0xf0},	/* page 1 */
	{0xfe, 0x04},	/* page 4 */
	{0x14, 0x80},	/* page 4 */
	{0x15, 0x80},	/* page 4 */
	{0x16, 0x80},	/* page 4 */
	{0x17, 0x80},	/* page 4 */
	{0xfe, 0x01},	/* page 1 */
	{0x41, 0x20},	/* page 1 */
	{0x4c, 0x00},	/* page 1 */
	{0x4d, 0x0c},	/* page 1 */
	{0x44, 0x08},	/* page 1 */
	{0x48, 0x03},	/* page 1 */
	{0xfe, 0x01},	/* page 1 */
	{0x90, 0x01},	/* page 1 */
	{0x91, 0x00},	/* page 1 */
	{0x92, 0x06},	/* page 1 */
	{0x93, 0x00},	/* page 1 */
	{0x94, 0x06},	/* page 1 */
	{0x95, 0x04},	/* page 1 */
	{0x96, 0xb0},	/* page 1 */
	{0x97, 0x06},	/* page 1 */
	{0x98, 0x40},	/* page 1 */
	{0xfe, 0x03},	/* page 3 */
	{0x01, 0x23},	/* page 3 */
	{0x03, 0xce},	/* page 3 */
	{0x04, 0x48},	/* page 3 */
	{0x15, 0x00},	/* page 3 */
	{0x21, 0x10},	/* page 3 */
	{0x22, 0x05},	/* page 3 */
	{0x23, 0x20},	/* page 3 */
	{0x25, 0x20},	/* page 3 */
	{0x26, 0x08},	/* page 3 */
	{0x29, 0x06},	/* page 3 */
	{0x2a, 0x0a},	/* page 3 */
	{0x2b, 0x08},	/* page 3 */
	{0xfe, 0x01},	/* page 1 */
	{0x8c, 0x10},	/* page 1 */
	{0xfe, 0x00},	/* page 0 */
	{0xff, 0x00},
};

static const u32 gc02m1_agc_params[16][2] = {
	{1024, 0},
	{1536, 1},
	{2035, 2},
	{2519, 3},
	{3165, 4},
	{3626, 5},
	{4147, 6},
	{4593, 7},
	{5095, 8},
	{5697, 9},
	{6270, 10},
	{6714, 11},
	{7210, 12},
	{7686, 13},
	{8214, 14},
	{10337, 15},
};

static const struct gc02m1_mode supported_modes[] = {
	{
		.width = 1600,
		.height = 1200,
		.max_fps = {
			.numerator = 10000,
			.denominator = 300000,
		},
		.bus_fmt = MEDIA_BUS_FMT_SRGGB10_1X10,
		.exp_def = 0x0480,
		.hts_def = 0x0448 * 2,
		.vts_def = 0x04f7,
		.reg_list = gc02m1_global_regs,
	},
};

static const s64 link_freq_menu_items[] = {
	GC02M1_MIPI_LINK_FREQ
};

static int gc02m1_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	struct i2c_msg msg;
	u8 buf[2];
	int ret;

	buf[0] = reg & 0xff;
	buf[1] = val;

	msg.addr = client->addr;
	msg.flags = client->flags;
	msg.buf = buf;
	msg.len = sizeof(buf);

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret == 1)
		return 0;
	if (ret >= 0)
		ret = -EIO;

	dev_err(&client->dev, "gc02m1 write reg(0x%x val:0x%x) failed\n",
		reg, val);
	return ret;
}

static int gc02m1_read_reg(struct i2c_client *client, u8 reg, u8 *val)
{
	struct i2c_msg msg[2];
	u8 buf[1];
	int ret;

	buf[0] = reg & 0xff;

	msg[0].addr = client->addr;
	msg[0].flags = client->flags;
	msg[0].buf = buf;
	msg[0].len = sizeof(buf);

	msg[1].addr = client->addr;
	msg[1].flags = client->flags | I2C_M_RD;
	msg[1].buf = buf;
	msg[1].len = 1;

	ret = i2c_transfer(client->adapter, msg, 2);
	if (ret == 2) {
		*val = buf[0];
		return 0;
	}

	if (ret >= 0)
		ret = -EIO;
	dev_err(&client->dev, "gc02m1 read reg:0x%x failed\n", reg);

	return ret;
}

static int gc02m1_write_array(struct i2c_client *client,
			      const struct regval *regs)
{
	u32 i;
	int ret = 0;

	for (i = 0; ret == 0 && regs[i].addr != REG_NULL; i++)
		ret = gc02m1_write_reg(client, regs[i].addr, regs[i].val);
	return ret;
}

/*
 * Read-only power-tree dump taken when the chip-id read fails, before the
 * rails are powered off.  Nothing here writes a register, GPIO or regulator.
 * Alternate addresses: 0x37 is the bound macro address from the vendor 4.19
 * DTS; 0x3c and 0x21 are the alternative SID strap addresses of GC02M1;
 * 0x36 is included because it is the other rear address on cci0 and shows
 * whether a wrong die answers (REAR-NACK-COMMON-CAUSE.md P3).
 */
static void gc02m1_diag(struct gc02m1 *gc02m1)
{
	static const u16 alt_addrs[] = { 0x37, 0x3c, 0x21, 0x36 };
	struct device *dev = &gc02m1->client->dev;
	unsigned int i;

	dev_info(dev, "DIAG gc02m1: chip id read failed, dumping power state\n");

	for (i = 0; i < GC02M1_NUM_SUPPLIES; i++)
		dev_info(dev, "DIAG gc02m1 rail %s: enabled=%d uV=%d\n",
			 gc02m1->supplies[i].supply,
			 regulator_is_enabled(gc02m1->supplies[i].consumer),
			 regulator_get_voltage(gc02m1->supplies[i].consumer));

	if (!IS_ERR_OR_NULL(gc02m1->reset_gpio))
		dev_info(dev, "DIAG gc02m1 reset gpio23: dir=%d (0=out) value=%d\n",
			 gpiod_get_direction(gc02m1->reset_gpio),
			 gpiod_get_value_cansleep(gc02m1->reset_gpio));
	if (!IS_ERR_OR_NULL(gc02m1->xvclk))
		dev_info(dev, "DIAG gc02m1 mclk gpio25: rate=%lu Hz (enable count: clk_summary)\n",
			 clk_get_rate(gc02m1->xvclk));

	cam_diag_tlmm(dev, "gc02m1 micro-vio-en", 122, CAM_DIAG_WEST);
	cam_diag_tlmm(dev, "gc02m1 mclk", 25, CAM_DIAG_EAST);
	cam_diag_tlmm(dev, "gc02m1 reset", 23, CAM_DIAG_EAST);

	/* Both id bytes in one read: pid at 0xf0, ver at 0xf1. */
	cam_diag_alt_addrs(dev, gc02m1->client, "gc02m1", alt_addrs,
			   ARRAY_SIZE(alt_addrs), GC02M1_REG_CHIP_ID_H, 1, 2);
	cam_diag_pm8008(dev, "gc02m1");
}

static int gc02m1_check_sensor_id(struct gc02m1 *gc02m1,
				  struct i2c_client *client)
{
	struct device *dev = &gc02m1->client->dev;
	u8 pid, ver = 0x00;
	unsigned short id;
	int ret;

	ret = gc02m1_read_reg(client, GC02M1_REG_CHIP_ID_H, &pid);
	if (ret) {
		dev_err(dev, "failed to read chip ID high\n");
		return ret;
	}

	ret = gc02m1_read_reg(client, GC02M1_REG_CHIP_ID_L, &ver);
	if (ret) {
		dev_err(dev, "failed to read chip ID low\n");
		return ret;
	}

	id = GC02M1_SENSOR_ID(pid, ver);
	if (id != GC02M1_CHIP_ID) {
		dev_err(dev, "unexpected sensor id(0x%04x), ret(%d)\n", id, ret);
		return -ENODEV;
	}

	dev_info(dev, "detected gc02m1 sensor (0x%04x)\n", id);

	return 0;
}

static int gc02m1_set_gain_reg(struct gc02m1 *gc02m1, u32 total_gain)
{
	struct device *dev = &gc02m1->client->dev;
	int ret, i;
	u32 dgain;

	dev_dbg(dev, "total_gain = 0x%04x\n", total_gain);
	total_gain = clamp_t(u32, total_gain, GC02M1_GAIN_MIN, GC02M1_GAIN_MAX);

	for (i = 15; i > 0; i--)
		if (total_gain >= gc02m1_agc_params[i][0])
			break;

	ret = gc02m1_write_reg(gc02m1->client, GC02M1_PAGE_SELECT, 0x00);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_ANALOG_GAIN_REG,
				gc02m1_agc_params[i][1]);
	dgain = total_gain * 1024 / gc02m1_agc_params[i][0];
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_PREGAIN_H_REG,
				dgain >> 8);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_PREGAIN_L_REG,
				dgain & 0xff);
	return ret;
}

static int gc02m1_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gc02m1 *gc02m1 = container_of(ctrl->handler,
					     struct gc02m1, ctrl_handler);
	struct i2c_client *client = gc02m1->client;
	s64 max;
	int ret = 0;
	u32 vts;

	if (ctrl->id == V4L2_CID_VBLANK) {
		max = gc02m1->cur_mode->height + ctrl->val - 16;
		__v4l2_ctrl_modify_range(gc02m1->exposure,
					 gc02m1->exposure->minimum, max,
					 gc02m1->exposure->step,
					 gc02m1->exposure->default_value);
	}

	if (!pm_runtime_get_if_in_use(&client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = gc02m1_write_reg(client, GC02M1_PAGE_SELECT, 0x00);
		ret |= gc02m1_write_reg(client, GC02M1_REG_EXPOSURE_H,
					(ctrl->val >> 8) & 0x3f);
		ret |= gc02m1_write_reg(client, GC02M1_REG_EXPOSURE_L,
					ctrl->val & 0xff);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = gc02m1_set_gain_reg(gc02m1, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		vts = ctrl->val + gc02m1->cur_mode->height;
		ret = gc02m1_write_reg(client, GC02M1_PAGE_SELECT, 0x00);
		ret |= gc02m1_write_reg(client, GC02M1_REG_VTS_H,
					(vts >> 8) & 0x3f);
		ret |= gc02m1_write_reg(client, GC02M1_REG_VTS_L,
					vts & 0xff);
		if (!ret)
			gc02m1->cur_vts = vts;
		break;
	default:
		dev_warn(&client->dev, "%s unhandled id:0x%x val:0x%x\n",
			 __func__, ctrl->id, ctrl->val);
		break;
	}

	pm_runtime_put(&client->dev);

	return ret;
}

static const struct v4l2_ctrl_ops gc02m1_ctrl_ops = {
	.s_ctrl = gc02m1_set_ctrl,
};

static int gc02m1_initialize_controls(struct gc02m1 *gc02m1)
{
	const struct gc02m1_mode *mode = &supported_modes[0];
	struct v4l2_ctrl_handler *handler = &gc02m1->ctrl_handler;
	s64 exposure_max, vblank_def;
	u32 h_blank;
	int ret;

	ret = v4l2_ctrl_handler_init(handler, 8);
	if (ret)
		return ret;

	handler->lock = &gc02m1->mutex;

	gc02m1->link_freq = v4l2_ctrl_new_int_menu(handler, NULL,
						   V4L2_CID_LINK_FREQ, 0, 0,
						   link_freq_menu_items);
	if (gc02m1->link_freq)
		gc02m1->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	gc02m1->pixel_rate = v4l2_ctrl_new_std(handler, NULL,
					       V4L2_CID_PIXEL_RATE, 0,
					       GC02M1_PIXEL_RATE, 1,
					       GC02M1_PIXEL_RATE);

	h_blank = mode->hts_def - mode->width;
	gc02m1->hblank = v4l2_ctrl_new_std(handler, NULL, V4L2_CID_HBLANK,
					   h_blank, h_blank, 1, h_blank);
	if (gc02m1->hblank)
		gc02m1->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_def = mode->vts_def - mode->height;
	gc02m1->vblank = v4l2_ctrl_new_std(handler, &gc02m1_ctrl_ops,
					   V4L2_CID_VBLANK, vblank_def,
					   GC02M1_VTS_MAX - mode->height, 1,
					   vblank_def);

	exposure_max = mode->vts_def - 16;
	gc02m1->exposure = v4l2_ctrl_new_std(handler, &gc02m1_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     GC02M1_EXPOSURE_MIN, exposure_max,
					     GC02M1_EXPOSURE_STEP,
					     mode->exp_def);

	gc02m1->anal_gain = v4l2_ctrl_new_std(handler, &gc02m1_ctrl_ops,
					      V4L2_CID_ANALOGUE_GAIN,
					      GC02M1_GAIN_MIN, GC02M1_GAIN_MAX,
					      GC02M1_GAIN_STEP,
					      GC02M1_GAIN_DEFAULT);

	if (handler->error)
		return handler->error;

	gc02m1->subdev.ctrl_handler = handler;
	gc02m1->cur_vts = mode->vts_def;

	return 0;
}

static void gc02m1_fill_fmt(const struct gc02m1_mode *mode,
			    struct v4l2_mbus_framefmt *fmt)
{
	fmt->code = mode->bus_fmt;
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static int gc02m1_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	int ret;

	if (!IS_ERR_OR_NULL(gc02m1->reset_gpio))
		gpiod_set_value_cansleep(gc02m1->reset_gpio, 0);

	ret = regulator_bulk_enable(GC02M1_NUM_SUPPLIES, gc02m1->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	ret = clk_set_rate(gc02m1->xvclk, GC02M1_XVCLK_FREQ);
	if (ret)
		dev_warn(dev, "failed to set xvclk rate (19.2 MHz): %d\n", ret);

	ret = clk_prepare_enable(gc02m1->xvclk);
	if (ret) {
		dev_err(dev, "failed to enable xvclk: %d\n", ret);
		goto disable_regulators;
	}

	usleep_range(1000, 2000);

	if (!IS_ERR_OR_NULL(gc02m1->reset_gpio))
		gpiod_set_value_cansleep(gc02m1->reset_gpio, 1);

	usleep_range(6000, 8000);

	return 0;

disable_regulators:
	regulator_bulk_disable(GC02M1_NUM_SUPPLIES, gc02m1->supplies);

	return ret;
}

static int gc02m1_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	if (!IS_ERR_OR_NULL(gc02m1->reset_gpio))
		gpiod_set_value_cansleep(gc02m1->reset_gpio, 0);

	clk_disable_unprepare(gc02m1->xvclk);
	regulator_bulk_disable(GC02M1_NUM_SUPPLIES, gc02m1->supplies);

	return 0;
}

static int __gc02m1_start_stream(struct gc02m1 *gc02m1)
{
	int ret;

	ret = __v4l2_ctrl_handler_setup(&gc02m1->ctrl_handler);
	if (ret)
		return ret;

	ret = gc02m1_write_reg(gc02m1->client, GC02M1_PAGE_SELECT, 0x00);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_MODE_SELECT,
				GC02M1_MODE_STREAMING);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_PAGE_SELECT, 0x00);

	return ret;
}

static int __gc02m1_stop_stream(struct gc02m1 *gc02m1)
{
	int ret;

	ret = gc02m1_write_reg(gc02m1->client, GC02M1_PAGE_SELECT, 0x00);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_MODE_SELECT,
				GC02M1_MODE_SW_STANDBY);
	ret |= gc02m1_write_reg(gc02m1->client, GC02M1_PAGE_SELECT, 0x00);

	return ret;
}

static int gc02m1_s_stream(struct v4l2_subdev *sd, int on)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	struct i2c_client *client = gc02m1->client;
	int ret = 0;

	mutex_lock(&gc02m1->mutex);
	on = !!on;
	if (on == gc02m1->streaming)
		goto unlock_and_return;

	if (on) {
		ret = pm_runtime_resume_and_get(&client->dev);
		if (ret < 0)
			goto unlock_and_return;

		ret = __gc02m1_start_stream(gc02m1);
		if (ret) {
			v4l2_err(sd, "start stream failed\n");
			pm_runtime_put(&client->dev);
			goto unlock_and_return;
		}
	} else {
		__gc02m1_stop_stream(gc02m1);
		pm_runtime_put(&client->dev);
	}

	gc02m1->streaming = on;

unlock_and_return:
	mutex_unlock(&gc02m1->mutex);

	return ret;
}

static int gc02m1_s_power(struct v4l2_subdev *sd, int on)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	struct i2c_client *client = gc02m1->client;
	int ret = 0;

	mutex_lock(&gc02m1->mutex);

	if (on) {
		ret = pm_runtime_get_sync(&client->dev);
		if (ret < 0) {
			pm_runtime_put_noidle(&client->dev);
			goto unlock_and_return;
		}

		ret = gc02m1_write_array(client, gc02m1->cur_mode->reg_list);
		if (ret) {
			v4l2_err(sd, "could not set init registers\n");
			pm_runtime_put(&client->dev);
		}
	} else {
		pm_runtime_put(&client->dev);
	}

unlock_and_return:
	mutex_unlock(&gc02m1->mutex);

	return ret;
}

static int gc02m1_get_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	mutex_lock(&gc02m1->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		fmt->format = *v4l2_subdev_state_get_format(sd_state, fmt->pad);
	else
		gc02m1_fill_fmt(gc02m1->cur_mode, &fmt->format);
	mutex_unlock(&gc02m1->mutex);

	return 0;
}

static int gc02m1_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	const struct gc02m1_mode *mode = &supported_modes[0];

	mutex_lock(&gc02m1->mutex);
	gc02m1_fill_fmt(mode, &fmt->format);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		*v4l2_subdev_state_get_format(sd_state, fmt->pad) = fmt->format;
	else
		gc02m1->cur_mode = mode;
	mutex_unlock(&gc02m1->mutex);

	return 0;
}

static int gc02m1_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = supported_modes[0].bus_fmt;

	return 0;
}

static int gc02m1_enum_frame_sizes(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;

	if (fse->code != supported_modes[0].bus_fmt)
		return -EINVAL;

	fse->min_width = supported_modes[fse->index].width;
	fse->max_width = supported_modes[fse->index].width;
	fse->min_height = supported_modes[fse->index].height;
	fse->max_height = supported_modes[fse->index].height;

	return 0;
}

static int gc02m1_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	mutex_lock(&gc02m1->mutex);
	gc02m1_fill_fmt(&supported_modes[0],
			v4l2_subdev_state_get_format(fh->state, 0));
	mutex_unlock(&gc02m1->mutex);

	return 0;
}

static const struct v4l2_subdev_core_ops gc02m1_core_ops = {
	.s_power = gc02m1_s_power,
};

static const struct v4l2_subdev_video_ops gc02m1_video_ops = {
	.s_stream = gc02m1_s_stream,
};

static const struct v4l2_subdev_pad_ops gc02m1_pad_ops = {
	.enum_mbus_code = gc02m1_enum_mbus_code,
	.enum_frame_size = gc02m1_enum_frame_sizes,
	.get_fmt = gc02m1_get_fmt,
	.set_fmt = gc02m1_set_fmt,
};

static const struct v4l2_subdev_ops gc02m1_subdev_ops = {
	.core	= &gc02m1_core_ops,
	.video	= &gc02m1_video_ops,
	.pad	= &gc02m1_pad_ops,
};

static const struct media_entity_operations gc02m1_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static const struct v4l2_subdev_internal_ops gc02m1_internal_ops = {
	.open = gc02m1_open,
};

static int gc02m1_parse_of(struct gc02m1 *gc02m1)
{
	struct device *dev = &gc02m1->client->dev;
	struct fwnode_handle *endpoint;
	int num_lanes;

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!endpoint) {
		dev_err(dev, "failed to get endpoint\n");
		return -EINVAL;
	}
	num_lanes = fwnode_property_count_u32(endpoint, "data-lanes");
	fwnode_handle_put(endpoint);
	if (num_lanes <= 0) {
		dev_err(dev, "failed to get data-lanes\n");
		return -EINVAL;
	}

	if (num_lanes != GC02M1_LANES) {
		dev_err(dev, "unsupported data-lanes=%d (expected %d)\n",
			num_lanes, GC02M1_LANES);
		return -EINVAL;
	}

	return 0;
}

static int gc02m1_get_hwcfg(struct gc02m1 *gc02m1, struct device *dev)
{
	unsigned int i;
	int ret;

	gc02m1->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_LOW);
	if (IS_ERR(gc02m1->reset_gpio)) {
		dev_err(dev, "could not get reset gpio: %ld\n",
			PTR_ERR(gc02m1->reset_gpio));
		return PTR_ERR(gc02m1->reset_gpio);
	}

	gc02m1->xvclk = devm_clk_get(dev, "xvclk");
	if (IS_ERR(gc02m1->xvclk)) {
		dev_err(dev, "could not get xvclk: %ld\n",
			PTR_ERR(gc02m1->xvclk));
		return PTR_ERR(gc02m1->xvclk);
	}

	for (i = 0; i < GC02M1_NUM_SUPPLIES; i++)
		gc02m1->supplies[i].supply = gc02m1_supply_names[i];

	ret = devm_regulator_bulk_get(dev, GC02M1_NUM_SUPPLIES,
				      gc02m1->supplies);
	if (ret) {
		dev_err(dev, "failed to get regulators: %d\n", ret);
		return ret;
	}

	return 0;
}

static void gc02m1_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		gc02m1_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);

	mutex_destroy(&gc02m1->mutex);
}

static int gc02m1_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gc02m1 *gc02m1;
	int ret;

	gc02m1 = devm_kzalloc(dev, sizeof(*gc02m1), GFP_KERNEL);
	if (!gc02m1)
		return -ENOMEM;

	gc02m1->client = client;
	gc02m1->cur_mode = &supported_modes[0];

	ret = gc02m1_parse_of(gc02m1);
	if (ret)
		return ret;

	ret = gc02m1_get_hwcfg(gc02m1, dev);
	if (ret)
		return ret;

	mutex_init(&gc02m1->mutex);

	v4l2_i2c_subdev_init(&gc02m1->subdev, client, &gc02m1_subdev_ops);

	ret = gc02m1_initialize_controls(gc02m1);
	if (ret)
		goto err_destroy_mutex;

	ret = gc02m1_power_on(dev);
	if (ret)
		goto err_free_handler;

	ret = gc02m1_check_sensor_id(gc02m1, client);
	if (ret) {
		gc02m1_diag(gc02m1);
		goto err_power_off;
	}

	gc02m1->subdev.internal_ops = &gc02m1_internal_ops;
	gc02m1->subdev.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	gc02m1->pad.flags = MEDIA_PAD_FL_SOURCE;
	gc02m1->subdev.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	gc02m1->subdev.entity.ops = &gc02m1_entity_ops;
	ret = media_entity_pads_init(&gc02m1->subdev.entity, 1, &gc02m1->pad);
	if (ret < 0) {
		dev_err(dev, "failed to init entity pads: %d\n", ret);
		goto err_power_off;
	}

	ret = v4l2_async_register_subdev_sensor(&gc02m1->subdev);
	if (ret) {
		dev_err(dev, "v4l2 async register subdev failed\n");
		goto err_clean_entity;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	return 0;

err_clean_entity:
	media_entity_cleanup(&gc02m1->subdev.entity);
err_power_off:
	gc02m1_power_off(dev);
err_free_handler:
	v4l2_ctrl_handler_free(&gc02m1->ctrl_handler);
err_destroy_mutex:
	mutex_destroy(&gc02m1->mutex);

	return ret;
}

static const struct dev_pm_ops gc02m1_pm_ops = {
	SET_RUNTIME_PM_OPS(gc02m1_power_off, gc02m1_power_on, NULL)
};

static const struct of_device_id gc02m1_of_match[] = {
	{ .compatible = "galaxycore,gc02m1" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, gc02m1_of_match);

static const struct i2c_device_id gc02m1_match_id[] = {
	{ "gc02m1", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gc02m1_match_id);

static struct i2c_driver gc02m1_i2c_driver = {
	.driver = {
		.name = GC02M1_NAME,
		.pm = &gc02m1_pm_ops,
		.of_match_table = gc02m1_of_match,
	},
	.probe		= gc02m1_probe,
	.remove		= gc02m1_remove,
	.id_table	= gc02m1_match_id,
};

module_i2c_driver(gc02m1_i2c_driver);

MODULE_DESCRIPTION("GalaxyCore GC02M1 sensor driver");
MODULE_LICENSE("GPL");
