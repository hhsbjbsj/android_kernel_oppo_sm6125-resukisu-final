// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE NT36525B 6.5" 720x1600 60Hz 3-lane DSI video-mode panel driver
 * for OPPO A11 / A11x (PCHM30 / board 19021, SM6125).
 *
 * Timings, reset sequence, and MIPI DCS init/backlight commands extracted
 * directly from the running PCHM30 hardware devicetree (nt36525b_boe_video).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct oppo_nt36525b {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vddio;
	struct gpio_desc *reset_gpio;
	bool prepared;
};

static inline struct oppo_nt36525b *to_oppo_nt36525b(struct drm_panel *panel)
{
	return container_of(panel, struct oppo_nt36525b, panel);
}

static int nt36525b_dcs_write(struct oppo_nt36525b *ctx, const u8 *seq, size_t len)
{
	ssize_t ret;

	ret = mipi_dsi_dcs_write_buffer(ctx->dsi, seq, len);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "DCS write (0x%02x, len=%zu) failed: %zd\n",
			seq[0], len, ret);
		return ret;
	}
	return 0;
}

#define nt36525b_write_seq(ctx, seq...) do {				\
	static const u8 d[] = { seq };					\
	int __ret = nt36525b_dcs_write((ctx), d, ARRAY_SIZE(d));	\
	if (__ret < 0)							\
		return __ret;						\
} while (0)

static void oppo_nt36525b_reset(struct oppo_nt36525b *ctx)
{
	/*
	 * Hardware reset sequence from PCHM30 DT: [1,10, 0,5, 1,10, 0,5, 1,10]
	 * reset-gpios is GPIO_ACTIVE_LOW: logical 0 = physical HIGH, 1 = LOW.
	 */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(10);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(10);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(10);
}

static int oppo_nt36525b_on(struct oppo_nt36525b *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	nt36525b_write_seq(ctx, 0xff, 0x23);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xfb, 0x01);
	nt36525b_write_seq(ctx, 0x00, 0x68);
	nt36525b_write_seq(ctx, 0x07, 0x00);
	nt36525b_write_seq(ctx, 0x08, 0x01);
	nt36525b_write_seq(ctx, 0x09, 0x00);
	nt36525b_write_seq(ctx, 0x10, 0x3a);
	nt36525b_write_seq(ctx, 0x11, 0x00);
	nt36525b_write_seq(ctx, 0x12, 0xab);
	nt36525b_write_seq(ctx, 0x15, 0xeb);
	nt36525b_write_seq(ctx, 0x16, 0x0b);
	nt36525b_write_seq(ctx, 0x29, 0x20);
	nt36525b_write_seq(ctx, 0x2a, 0x20);
	nt36525b_write_seq(ctx, 0x2b, 0x20);
	nt36525b_write_seq(ctx, 0x30, 0xff);
	nt36525b_write_seq(ctx, 0x31, 0xfd);
	nt36525b_write_seq(ctx, 0x32, 0xfa);
	nt36525b_write_seq(ctx, 0x33, 0xf7);
	nt36525b_write_seq(ctx, 0x34, 0xf4);
	nt36525b_write_seq(ctx, 0x35, 0xf0);
	nt36525b_write_seq(ctx, 0x36, 0xed);
	nt36525b_write_seq(ctx, 0x37, 0xec);
	nt36525b_write_seq(ctx, 0x38, 0xeb);
	nt36525b_write_seq(ctx, 0x39, 0xea);
	nt36525b_write_seq(ctx, 0x3a, 0xe9);
	nt36525b_write_seq(ctx, 0x3b, 0xe8);
	nt36525b_write_seq(ctx, 0x3d, 0xe7);
	nt36525b_write_seq(ctx, 0x3f, 0xe6);
	nt36525b_write_seq(ctx, 0x40, 0xe5);
	nt36525b_write_seq(ctx, 0x41, 0xe4);
	nt36525b_write_seq(ctx, 0x45, 0xff);
	nt36525b_write_seq(ctx, 0x46, 0xfa);
	nt36525b_write_seq(ctx, 0x47, 0xf2);
	nt36525b_write_seq(ctx, 0x48, 0xe8);
	nt36525b_write_seq(ctx, 0x49, 0xe4);
	nt36525b_write_seq(ctx, 0x4a, 0xdc);
	nt36525b_write_seq(ctx, 0x4b, 0xd7);
	nt36525b_write_seq(ctx, 0x4c, 0xd5);
	nt36525b_write_seq(ctx, 0x4d, 0xd3);
	nt36525b_write_seq(ctx, 0x4e, 0xd2);
	nt36525b_write_seq(ctx, 0x4f, 0xd0);
	nt36525b_write_seq(ctx, 0x50, 0xce);
	nt36525b_write_seq(ctx, 0x51, 0xcd);
	nt36525b_write_seq(ctx, 0x52, 0xcb);
	nt36525b_write_seq(ctx, 0x53, 0xc6);
	nt36525b_write_seq(ctx, 0x54, 0xc3);

	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xfb, 0x01);
	nt36525b_write_seq(ctx, 0x68, 0x04, 0x01);
	/* 3-lane DSI configuration */
	nt36525b_write_seq(ctx, 0xba, 0x02);
	nt36525b_write_seq(ctx, 0x53, 0x24);
	nt36525b_write_seq(ctx, 0x55, 0x01);
	nt36525b_write_seq(ctx, 0x35, 0x00);

	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "Failed to exit sleep mode: %d\n", ret);
		return ret;
	}
	msleep(100);

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "Failed to set display on: %d\n", ret);
		return ret;
	}
	msleep(20);

	/* Post-panel-on: set default brightness (11-bit DCS 0x51) & lock page */
	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xfb, 0x01);
	nt36525b_write_seq(ctx, 0x51, 0x06, 0x40);
	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xf0, 0x55);
	nt36525b_write_seq(ctx, 0xf1, 0xaa);
	nt36525b_write_seq(ctx, 0xf2, 0x66);

	return 0;
}

static int oppo_nt36525b_off(struct oppo_nt36525b *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xf0, 0xaa);
	nt36525b_write_seq(ctx, 0xf1, 0x55);
	nt36525b_write_seq(ctx, 0xf2, 0x99);
	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xfb, 0x01);
	nt36525b_write_seq(ctx, 0x51, 0x00, 0x00);

	ret = mipi_dsi_dcs_set_display_off(dsi);
	if (ret < 0)
		return ret;
	msleep(20);

	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret < 0)
		return ret;
	msleep(60);

	return 0;
}

static int oppo_nt36525b_prepare(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);
	int ret;

	if (ctx->prepared)
		return 0;

	if (ctx->vddio) {
		ret = regulator_enable(ctx->vddio);
		if (ret < 0)
			return ret;
		msleep(20);
	}

	oppo_nt36525b_reset(ctx);

	ret = oppo_nt36525b_on(ctx);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "Failed to initialize BOE NT36525B panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		if (ctx->vddio)
			regulator_disable(ctx->vddio);
		return ret;
	}

	ctx->prepared = true;
	return 0;
}

static int oppo_nt36525b_unprepare(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);
	int ret;

	if (!ctx->prepared)
		return 0;

	ret = oppo_nt36525b_off(ctx);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "Failed to uninitialize BOE NT36525B panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->vddio)
		regulator_disable(ctx->vddio);

	ctx->prepared = false;
	return 0;
}

static const struct drm_display_mode oppo_nt36525b_mode = {
	/* htotal = 720 + 36 + 4 + 44 = 804, vtotal = 1600 + 10 + 2 + 254 = 1866 -> 60 Hz */
	.clock = 90016,
	.hdisplay = 720,
	.hsync_start = 720 + 36,
	.hsync_end = 720 + 36 + 4,
	.htotal = 720 + 36 + 4 + 44,
	.vdisplay = 1600,
	.vsync_start = 1600 + 10,
	.vsync_end = 1600 + 10 + 2,
	.vtotal = 1600 + 10 + 2 + 254,
	.width_mm = 68,
	.height_mm = 151,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int oppo_nt36525b_get_modes(struct drm_panel *panel,
				   struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &oppo_nt36525b_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = oppo_nt36525b_mode.width_mm;
	connector->display_info.height_mm = oppo_nt36525b_mode.height_mm;

	return 1;
}

static const struct drm_panel_funcs oppo_nt36525b_panel_funcs = {
	.prepare = oppo_nt36525b_prepare,
	.unprepare = oppo_nt36525b_unprepare,
	.get_modes = oppo_nt36525b_get_modes,
};

static int oppo_nt36525b_bl_update_status(struct backlight_device *bl)
{
	struct oppo_nt36525b *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	u8 cmd_bl[3] = { 0x51, (brightness >> 8) & 0x07, brightness & 0xff };
	int ret;

	if (!ctx->prepared)
		return 0;

	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xf0, 0xaa);
	nt36525b_write_seq(ctx, 0xf1, 0x55);
	nt36525b_write_seq(ctx, 0xf2, 0x99);
	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xfb, 0x01);

	ret = nt36525b_dcs_write(ctx, cmd_bl, sizeof(cmd_bl));
	if (ret < 0)
		return ret;

	nt36525b_write_seq(ctx, 0xff, 0x10);
	usleep_range(1000, 2000);
	nt36525b_write_seq(ctx, 0xf0, 0x55);
	nt36525b_write_seq(ctx, 0xf1, 0xaa);
	nt36525b_write_seq(ctx, 0xf2, 0x66);

	return 0;
}

static const struct backlight_ops oppo_nt36525b_bl_ops = {
	.update_status = oppo_nt36525b_bl_update_status,
};

static int oppo_nt36525b_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct oppo_nt36525b *ctx;
	struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 0x7ff,
		.brightness = 0x640,
	};
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vddio = devm_regulator_get_optional(dev, "vddio");
	if (IS_ERR(ctx->vddio)) {
		if (PTR_ERR(ctx->vddio) == -ENODEV)
			ctx->vddio = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(ctx->vddio),
					     "Failed to get vddio regulator\n");
	}

	/* Keep reset deasserted (logical 0 = physical HIGH) until prepare() */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 3;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	drm_panel_init(&ctx->panel, dev, &oppo_nt36525b_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = devm_backlight_device_register(
		dev, dev_name(dev), dev, ctx, &oppo_nt36525b_bl_ops, &bl_props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to register DCS backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	dev_info(dev, "OPPO PCHM30 BOE NT36525B 720x1600@60Hz 3-lane DSI panel probed\n");
	return 0;
}

static void oppo_nt36525b_remove(struct mipi_dsi_device *dsi)
{
	struct oppo_nt36525b *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id oppo_nt36525b_of_match[] = {
	{ .compatible = "oppo,pchm30-nt36525b-boe" },
	{ }
};
MODULE_DEVICE_TABLE(of, oppo_nt36525b_of_match);

static struct mipi_dsi_driver oppo_nt36525b_driver = {
	.probe = oppo_nt36525b_probe,
	.remove = oppo_nt36525b_remove,
	.driver = {
		.name = "panel-oppo-nt36525b-boe",
		.of_match_table = oppo_nt36525b_of_match,
	},
};
module_mipi_dsi_driver(oppo_nt36525b_driver);

MODULE_AUTHOR("PCHM30 Mainline Bring-up");
MODULE_DESCRIPTION("BOE NT36525B 3-lane DSI video panel driver for OPPO PCHM30");
MODULE_LICENSE("GPL");
