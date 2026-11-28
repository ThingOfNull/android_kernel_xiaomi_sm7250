// SPDX-License-Identifier: GPL-2.0-only
// Xiaomi J9 (38 0a 0a) FHD video mode panel (Novatek NT36672C), used on
// the Xiaomi Mi 10 Lite Zoom (vangogh / sm7250).
// Init sequence generated from the vendor DT node
// qcom,mdss_dsi_j9_38_0a_0a_fhd_video of the vangogh device tree.

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_notifier_mi.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Supplies per the vendor dsi_panel_pwr_supply (vddio, vdd, lab, ibb). */
static const char * const j9_38_0a_0a_supply_names[] = {
	"vddio",
	"vdd",
	"lab",
	"ibb",
};

struct j9_38_0a_0a {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(j9_38_0a_0a_supply_names)];
};

static inline struct j9_38_0a_0a *to_j9_38_0a_0a(struct drm_panel *panel)
{
	return container_of_const(panel, struct j9_38_0a_0a, panel);
}

static void j9_38_0a_0a_reset(struct j9_38_0a_0a *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int j9_38_0a_0a_on(struct j9_38_0a_0a *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x03, 0xed);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed, 0x40, 0x04, 0x08, 0xa8, 0x84,
				     0x4a, 0x73, 0x02, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed, 0x01, 0xcd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x93);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x09, 0x30, 0x95, 0x43, 0x3b,
				     0x05, 0x00, 0x27, 0x50, 0x2e, 0x4f, 0x7a,
				     0x77, 0x10, 0x3d, 0x73, 0x00, 0xff, 0x01,
				     0x8b, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x06, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x04, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x05, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x93);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x11, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xb1, 0xb5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_msleep(&dsi_ctx, 100);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);

	/* The vendor init leaves brightness at 0 (0x51 00 00); turn it up so
	 * the panel is actually visible after a modeset. */
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0x07ff);

	return dsi_ctx.accum_err;
}

static int j9_38_0a_0a_off(struct j9_38_0a_0a *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 150);

	return dsi_ctx.accum_err;
}

static int j9_38_0a_0a_prepare(struct drm_panel *panel)
{
	struct j9_38_0a_0a *ctx = to_j9_38_0a_0a(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	/* Vendor supply sequence: vddio, vdd, lab, ibb (20ms post-on). */
	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret) {
		dev_err(dev, "Failed to enable panel supplies: %d\n", ret);
		return ret;
	}
	usleep_range(20000, 21000);

	j9_38_0a_0a_reset(ctx);

	ret = j9_38_0a_0a_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	{
		int blank = MI_DRM_BLANK_UNBLANK;
		struct mi_drm_notifier evdata = {
			.id = MSM_DRM_PRIMARY_DISPLAY,
			.data = &blank,
		};

		mi_drm_notifier_call_chain(MI_DRM_EVENT_BLANK, &evdata);
	}

	return 0;
}

static int j9_38_0a_0a_unprepare(struct drm_panel *panel)
{
	struct j9_38_0a_0a *ctx = to_j9_38_0a_0a(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	{
		int blank = MI_DRM_BLANK_POWERDOWN;
		struct mi_drm_notifier evdata = {
			.id = MSM_DRM_PRIMARY_DISPLAY,
			.data = &blank,
		};

		mi_drm_notifier_call_chain(MI_DRM_EVENT_BLANK, &evdata);
	}

	ret = j9_38_0a_0a_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode j9_38_0a_0a_mode = {
	.clock = (1080 + 100 + 16 + 68) * (2400 + 21 + 4 + 7) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 100,
	.hsync_end = 1080 + 100 + 16,
	.htotal = 1080 + 100 + 16 + 68,
	.vdisplay = 2400,
	.vsync_start = 2400 + 21,
	.vsync_end = 2400 + 21 + 4,
	.vtotal = 2400 + 21 + 4 + 7,
	.width_mm = 71,
	.height_mm = 158,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int j9_38_0a_0a_get_modes(struct drm_panel *panel,
				 struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &j9_38_0a_0a_mode);
}

static const struct drm_panel_funcs j9_38_0a_0a_panel_funcs = {
	.prepare = j9_38_0a_0a_prepare,
	.unprepare = j9_38_0a_0a_unprepare,
	.get_modes = j9_38_0a_0a_get_modes,
};

static int j9_38_0a_0a_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct j9_38_0a_0a *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct j9_38_0a_0a, panel,
				   &j9_38_0a_0a_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	for (int i = 0; i < ARRAY_SIZE(ctx->supplies); i++)
		ctx->supplies[i].supply = j9_38_0a_0a_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get panel supplies\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void j9_38_0a_0a_remove(struct mipi_dsi_device *dsi)
{
	struct j9_38_0a_0a *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id j9_38_0a_0a_of_match[] = {
	{ .compatible = "mdss,j9-38-0a-0a-fhd-video" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, j9_38_0a_0a_of_match);

static struct mipi_dsi_driver j9_38_0a_0a_driver = {
	.probe = j9_38_0a_0a_probe,
	.remove = j9_38_0a_0a_remove,
	.driver = {
		.name = "panel-j9-38-0a-0a",
		.of_match_table = j9_38_0a_0a_of_match,
	},
};
module_mipi_dsi_driver(j9_38_0a_0a_driver);

MODULE_DESCRIPTION("DRM driver for xiaomi 38 0a 0a video mode fhd dsi panel");
MODULE_LICENSE("GPL");
