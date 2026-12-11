// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE NT36525B 6.5" 720x1600 60Hz 3-lane DSI video-mode panel driver
 * for OPPO A11 / A11x (PCHM30 / board 19021, SM6125).
 *
 * Timings, reset sequence, and MIPI DCS init/post-on/backlight commands extracted
 * directly from the running PCHM30 hardware devicetree (nt36525b_boe_video):
 *   - on-command       : LP mode (prepare(), before HS video stream)
 *   - post-panel-on    : HS mode (enable(), after HS video stream starts)
 *   - backlight (0x51) : HS mode (bl_update_status(), during active video mode)
 *   - pre-off          : HS mode (disable(), before HS video stream stops)
 *   - off-command      : LP mode (unprepare(), after HS video stream stops)
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>

#include <video/mipi_display.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

/* Strong definitions in touch-oppo-nt36525b-spi.c (same TDDI chip shares LCD reset GPIO90) */
void __weak oppo_nt36525b_ts_notify_panel_on(void)
{
}

void __weak oppo_nt36525b_ts_notify_panel_off(void)
{
}

/* Strong definition in drivers/clk/qcom/clk-smd-rpm.c (screen-off BIMC/SNOC/CNOC/MMRT/MMNRT/QUP scaling) */
void __weak pchm30_rpm_bus_set_screen_on(bool on)
{
}

struct oppo_nt36525b {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vddio;
	struct gpio_desc *reset_gpio;
	struct mutex lock;
	bool prepared;
	bool enabled;
	u16 last_brightness;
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
		dev_err(&ctx->dsi->dev, "DCS write (0x%02x, len=%zu, lpm=%d) failed: %zd\n",
			seq[0], len, !!(ctx->dsi->mode_flags & MIPI_DSI_MODE_LPM), ret);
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

static int oppo_nt36525b_on_lp(struct oppo_nt36525b *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	/* Stock DT: qcom,mdss-dsi-on-command-state = "dsi_lp_mode" */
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

	/* Keep backlight OFF (0) during prepare() so uninitialized GRAM never flashes on wake;
	 * HWC3 sets target brightness via sysfs strictly AFTER atomic modeset + 3 clean VBlanks.
	 */
	nt36525b_write_seq(ctx, 0x51, 0x00, 0x00);

	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "Failed to exit sleep mode: %d\n", ret);
		goto out;
	}
	msleep(100);

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "Failed to set display on: %d\n", ret);
		goto out;
	}
	msleep(20);
	ret = 0;

out:
	/* CRITICAL: Clear LPM before HS video stream starts! */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	return ret;
}

static int oppo_nt36525b_send_brightness_locked(struct oppo_nt36525b *ctx,
						u16 brightness, bool use_lpm)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 cmd_bl[3] = { 0x51, (brightness >> 8) & 0x07, brightness & 0xff };
	int ret;

	if (use_lpm)
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	else
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
	if (ret < 0)
		goto out;
	usleep_range(1000, 2000);
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf0, 0xaa }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf1, 0x55 }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf2, 0x99 }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
	if (ret < 0)
		goto out;
	usleep_range(1000, 2000);
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xfb, 0x01 }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, cmd_bl, sizeof(cmd_bl));
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
	if (ret < 0)
		goto out;
	usleep_range(1000, 2000);
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf0, 0x55 }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf1, 0xaa }, 2);
	if (ret < 0)
		goto out;
	ret = nt36525b_dcs_write(ctx, (const u8[]){ 0xf2, 0x66 }, 2);

out:
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ret == 0)
		ctx->last_brightness = brightness;
	return ret;
}

static void oppo_nt36525b_log_status_locked(struct oppo_nt36525b *ctx, const char *tag)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 pwr = 0;
	u8 bl[2] = { 0, 0 };
	int r_pwr, r_bl;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	r_pwr = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_MODE, &pwr, 1);
	r_bl = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_DISPLAY_BRIGHTNESS, bl, 2);

	dev_info(&dsi->dev,
		 "[%s] HS readback: 0x0a(pwr)=0x%02x(rc=%d, expect 0x9c) 0x52(bl)=%02x,%02x(rc=%d)\n",
		 tag, pwr, r_pwr, bl[0], bl[1], r_bl);
}

static int oppo_nt36525b_prepare(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);
	int ret;

	/* Raise SM6125 BIMC/SNOC/CNOC/MMRT/MMNRT/QUP clocks back to turbo BEFORE DSI/MDP5 scanout starts */
	pchm30_rpm_bus_set_screen_on(true);

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	if (ctx->vddio) {
		ret = regulator_enable(ctx->vddio);
		if (ret < 0) {
			mutex_unlock(&ctx->lock);
			return ret;
		}
		msleep(20);
	}

	oppo_nt36525b_reset(ctx);

	ret = oppo_nt36525b_on_lp(ctx);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "Failed to initialize BOE NT36525B panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		if (ctx->vddio)
			regulator_disable(ctx->vddio);
		mutex_unlock(&ctx->lock);
		return ret;
	}

	ctx->prepared = true;
	dev_info(&ctx->dsi->dev, "BOE NT36525B prepared (LP init done, LPM cleared)\n");
	mutex_unlock(&ctx->lock);
	return 0;
}

static int oppo_nt36525b_enable(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);
	u16 bl_val;
	int ret;

	mutex_lock(&ctx->lock);
	if (ctx->enabled) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	/* Stock DT: qcom,mdss-dsi-post-on-command-state = "dsi_hs_mode"
	 * Honor ctx->last_brightness (including 0 when waking from sleep!) so HWC3's
	 * 3-VBlank post-modeset settle window stays dark until the first clean frame latches.
	 */
	bl_val = ctx->last_brightness;
	if (bl_val > 0) {
		ret = oppo_nt36525b_send_brightness_locked(ctx, bl_val, false);
		if (ret < 0)
			dev_err(&ctx->dsi->dev, "HS post-panel-on brightness (0x%03x) failed: %d\n",
				bl_val, ret);
	}

	ctx->enabled = true;
	oppo_nt36525b_log_status_locked(ctx, "enable");
	mutex_unlock(&ctx->lock);
	oppo_nt36525b_ts_notify_panel_on();
	return 0;
}

static int oppo_nt36525b_disable(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);

	mutex_lock(&ctx->lock);
	if (!ctx->enabled) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	/* Stock DT: qcom,mdss-dsi-pre-off-command-state = "dsi_hs_mode" */
	oppo_nt36525b_send_brightness_locked(ctx, 0, false);
	ctx->enabled = false;
	mutex_unlock(&ctx->lock);
	oppo_nt36525b_ts_notify_panel_off();
	return 0;
}

static int oppo_nt36525b_unprepare(struct drm_panel *panel)
{
	struct oppo_nt36525b *ctx = to_oppo_nt36525b(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	/* Stock DT: qcom,mdss-dsi-off-command-state = "dsi_lp_mode" */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
	usleep_range(1000, 2000);
	nt36525b_dcs_write(ctx, (const u8[]){ 0xf0, 0xaa }, 2);
	nt36525b_dcs_write(ctx, (const u8[]){ 0xf1, 0x55 }, 2);
	nt36525b_dcs_write(ctx, (const u8[]){ 0xf2, 0x99 }, 2);

	ret = mipi_dsi_dcs_set_display_off(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to set display off: %d\n", ret);
	msleep(20);

	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to enter sleep mode: %d\n", ret);
	msleep(60);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->vddio)
		regulator_disable(ctx->vddio);

	ctx->enabled = false;
	ctx->prepared = false;
	mutex_unlock(&ctx->lock);

	/* Drop SM6125 MMRT/MMNRT to 0 and BIMC/SNOC/CNOC/QUP to low-power standby floor after panel is off */
	pchm30_rpm_bus_set_screen_on(false);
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
	.enable = oppo_nt36525b_enable,
	.disable = oppo_nt36525b_disable,
	.unprepare = oppo_nt36525b_unprepare,
	.get_modes = oppo_nt36525b_get_modes,
};

static int oppo_nt36525b_bl_update_status(struct backlight_device *bl)
{
	struct oppo_nt36525b *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->lock);
	ctx->last_brightness = brightness;
	if (!ctx->prepared || !ctx->enabled) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	/* Video mode is active: send 0x51 brightness sequence in HS mode! */
	ret = oppo_nt36525b_send_brightness_locked(ctx, brightness, false);
	mutex_unlock(&ctx->lock);
	return ret;
}

static const struct backlight_ops oppo_nt36525b_bl_ops = {
	.update_status = oppo_nt36525b_bl_update_status,
};

static ssize_t panel_diag_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct oppo_nt36525b *ctx = dev_get_drvdata(dev);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 pwr_hs = 0, pxfmt = 0, ctrl = 0, cabc = 0, pwr_lp = 0;
	u8 bl[2] = { 0, 0 };
	int r_pwr_hs = -1, r_px = -1, r_bl = -1, r_ctrl = -1, r_cabc = -1, r_pwr_lp = -1;

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		r_pwr_hs = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_MODE, &pwr_hs, 1);
		r_px = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_PIXEL_FORMAT, &pxfmt, 1);
		r_bl = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_DISPLAY_BRIGHTNESS, bl, 2);
		r_ctrl = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_CONTROL_DISPLAY, &ctrl, 1);
		r_cabc = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_SAVE, &cabc, 1);

		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
		r_pwr_lp = mipi_dsi_dcs_read(dsi, MIPI_DCS_GET_POWER_MODE, &pwr_lp, 1);
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	}
	mutex_unlock(&ctx->lock);

	return sysfs_emit(buf,
		"prepared=%d enabled=%d last_bl=%u mode_flags=0x%lx\n"
		"hs_0x0a=0x%02x(rc=%d) lp_0x0a=0x%02x(rc=%d)\n"
		"0x0c_fmt=0x%02x(rc=%d) 0x52_bl=%02x,%02x(rc=%d) 0x54_ctrl=0x%02x(rc=%d) 0x56_cabc=0x%02x(rc=%d)\n",
		ctx->prepared, ctx->enabled, ctx->last_brightness, dsi->mode_flags,
		pwr_hs, r_pwr_hs, pwr_lp, r_pwr_lp,
		pxfmt, r_px, bl[0], bl[1], r_bl, ctrl, r_ctrl, cabc, r_cabc);
}

static ssize_t panel_diag_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct oppo_nt36525b *ctx = dev_get_drvdata(dev);
	struct mipi_dsi_device *dsi = ctx->dsi;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return -ENODEV;
	}

	if (sysfs_streq(buf, "allon")) {
		/* MIPI DCS 0x23: All Pixels ON (pure white panel self-test) */
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		nt36525b_dcs_write(ctx, (const u8[]){ 0x23 }, 1);
	} else if (sysfs_streq(buf, "normal")) {
		/* MIPI DCS 0x13: Normal Display Mode ON */
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		nt36525b_dcs_write(ctx, (const u8[]){ 0x13 }, 1);
	} else if (sysfs_streq(buf, "hs_max")) {
		oppo_nt36525b_send_brightness_locked(ctx, 0x7ff, false);
	} else if (sysfs_streq(buf, "lp_max")) {
		oppo_nt36525b_send_brightness_locked(ctx, 0x7ff, true);
	} else if (sysfs_streq(buf, "cabc_off")) {
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
		usleep_range(1000, 2000);
		nt36525b_dcs_write(ctx, (const u8[]){ 0xf0, 0xaa }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0xf1, 0x55 }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0xf2, 0x99 }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0xff, 0x10 }, 2);
		usleep_range(1000, 2000);
		nt36525b_dcs_write(ctx, (const u8[]){ 0xfb, 0x01 }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0x55, 0x00 }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0x53, 0x24 }, 2);
		nt36525b_dcs_write(ctx, (const u8[]){ 0x51, 0x07, 0xff }, 3);
	}
	mutex_unlock(&ctx->lock);
	return count;
}
static DEVICE_ATTR_RW(panel_diag);

static struct attribute *oppo_nt36525b_attrs[] = {
	&dev_attr_panel_diag.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oppo_nt36525b);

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

	mutex_init(&ctx->lock);
	ctx->last_brightness = 0x640;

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
	/* Do NOT stamp MIPI_DSI_MODE_LPM permanently on a Video Mode DSI panel! */
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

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

	dev_info(dev, "OPPO PCHM30 BOE NT36525B 720x1600@60Hz 3-lane DSI panel probed (HS/LP fixed)\n");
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
		.dev_groups = oppo_nt36525b_groups,
	},
};
module_mipi_dsi_driver(oppo_nt36525b_driver);

MODULE_AUTHOR("PCHM30 Mainline Bring-up");
MODULE_DESCRIPTION("BOE NT36525B 3-lane DSI video panel driver for OPPO PCHM30");
MODULE_LICENSE("GPL");
