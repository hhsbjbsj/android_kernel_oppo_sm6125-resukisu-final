// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW87339 I2C Smart-K Audio Amplifier ASoC Aux-Codec Driver
 * for OPPO A11 / A11x (PCHM30 / 19021):
 *   - aw87339_rcv@58 on i2c1 (GPIO 113 reset) -> Top Earpiece / Stereo Speaker ("SpkrTop")
 *   - aw87339_spk@59 on i2c7 (GPIO 114 reset) -> Bottom Main Speaker ("SpkrBot")
 *
 * Register tables extracted directly from /vendor/firmware/aw87339_*.bin on PCHM30.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <sound/soc.h>

#define AW87339_REG_CHIPID	0x00
#define AW87339_REG_SYSCTRL	0x01
#define AW87339_CHIPID_VAL	0x39
#define AW87339_NUM_CFG_REGS	10 /* regs 0x01 .. 0x0a */

enum aw87339_mode {
	AW_MODE_OFF = 0,
	AW_MODE_KSPK,
	AW_MODE_ABRCV,
	AW_MODE_DRCV,
	AW_MODE_RCVSPK,
	AW_MODE_MAX,
};

static const char * const aw87339_mode_texts[] = {
	"Off",
	"KSPK",
	"ABRCV",
	"DRCV",
	"RCVSPK",
};

/* Factory register profiles for regs 0x01..0x0a (verified from PCHM30 /vendor/firmware/aw87339_*.bin) */
static const u8 aw87339_cfg_kspk_spk[AW87339_NUM_CFG_REGS] = {
	0x0e, 0xa3, 0x05, 0x05, 0x0c, 0x0f, 0x52, 0x09, 0x08, 0x97,
};

static const u8 aw87339_cfg_kspk_rcv[AW87339_NUM_CFG_REGS] = {
	0x0e, 0xa3, 0x02, 0x05, 0x0c, 0x0f, 0x52, 0x09, 0x08, 0x97,
};

static const u8 aw87339_cfg_abrcv[AW87339_NUM_CFG_REGS] = {
	0x0a, 0xaf, 0x06, 0x05, 0x00, 0x0f, 0x52, 0x09, 0x08, 0x97,
};

static const u8 aw87339_cfg_drcv[AW87339_NUM_CFG_REGS] = {
	0x0a, 0xab, 0x06, 0x05, 0x00, 0x0f, 0x52, 0x09, 0x08, 0x97,
};

static const u8 aw87339_cfg_rcvspk[AW87339_NUM_CFG_REGS] = {
	0x0e, 0xb3, 0x06, 0x05, 0x00, 0x07, 0x52, 0x06, 0x08, 0x96,
};

struct aw87339_priv {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	struct mutex lock;
	bool is_rcv;
	bool dapm_active;
	bool hw_enabled;
	unsigned int mode;
};

static const u8 *aw87339_get_cfg(const struct aw87339_priv *aw, unsigned int mode)
{
	switch (mode) {
	case AW_MODE_KSPK:
		return aw->is_rcv ? aw87339_cfg_kspk_rcv : aw87339_cfg_kspk_spk;
	case AW_MODE_ABRCV:
		return aw87339_cfg_abrcv;
	case AW_MODE_DRCV:
		return aw87339_cfg_drcv;
	case AW_MODE_RCVSPK:
		return aw87339_cfg_rcvspk;
	default:
		return NULL;
	}
}

static void aw87339_hw_off_locked(struct aw87339_priv *aw)
{
	if (aw->hw_enabled) {
		/* Soft-mute first and allow Class-K boost rail to discharge cleanly (anti-pop) */
		i2c_smbus_write_byte_data(aw->client, AW87339_REG_SYSCTRL, 0x00);
		msleep(12);
	}
	if (aw->reset_gpio)
		gpiod_set_value_cansleep(aw->reset_gpio, 0);
	aw->hw_enabled = false;
}

static int aw87339_hw_on_locked(struct aw87339_priv *aw, unsigned int mode)
{
	const u8 *cfg = aw87339_get_cfg(aw, mode);
	int i, ret;

	if (!cfg) {
		aw87339_hw_off_locked(aw);
		return 0;
	}

	if (!aw->hw_enabled) {
		/* Allow WCD9375 analog coupling caps to settle before unmuting AW87339 (anti-pop) */
		msleep(15);
		if (aw->reset_gpio) {
			gpiod_set_value_cansleep(aw->reset_gpio, 0);
			usleep_range(1000, 1500);
			gpiod_set_value_cansleep(aw->reset_gpio, 1);
			usleep_range(2000, 2500);
		}
		i2c_smbus_write_byte_data(aw->client, AW87339_REG_SYSCTRL, 0x00);
	}

	/* Program mode/boost/gain/AGC registers 0x02..0x0a before enabling SYSCTRL (0x01) */
	for (i = 1; i < AW87339_NUM_CFG_REGS; i++) {
		ret = i2c_smbus_write_byte_data(aw->client, AW87339_REG_SYSCTRL + i, cfg[i]);
		if (ret < 0) {
			dev_err(&aw->client->dev, "aw87339 reg 0x%02x write failed: %d\n",
				AW87339_REG_SYSCTRL + i, ret);
			return ret;
		}
	}

	ret = i2c_smbus_write_byte_data(aw->client, AW87339_REG_SYSCTRL, cfg[0]);
	if (ret < 0) {
		dev_err(&aw->client->dev, "aw87339 SYSCTRL write failed: %d\n", ret);
		return ret;
	}

	aw->hw_enabled = true;
	return 0;
}

static int aw87339_pa_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *comp = snd_soc_dapm_to_component(w->dapm);
	struct aw87339_priv *aw = snd_soc_component_get_drvdata(comp);
	int ret = 0;

	mutex_lock(&aw->lock);
	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		aw->dapm_active = true;
		if (aw->mode != AW_MODE_OFF)
			ret = aw87339_hw_on_locked(aw, aw->mode);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		aw->dapm_active = false;
		aw87339_hw_off_locked(aw);
		break;
	default:
		break;
	}
	mutex_unlock(&aw->lock);
	return ret;
}

static SOC_ENUM_SINGLE_EXT_DECL(aw87339_mode_enum, aw87339_mode_texts);

static int aw87339_mode_get(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct aw87339_priv *aw = snd_soc_component_get_drvdata(comp);

	mutex_lock(&aw->lock);
	ucontrol->value.enumerated.item[0] = aw->mode;
	mutex_unlock(&aw->lock);
	return 0;
}

static int aw87339_mode_put(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct aw87339_priv *aw = snd_soc_component_get_drvdata(comp);
	unsigned int val = ucontrol->value.enumerated.item[0];
	int changed = 0;

	if (val >= AW_MODE_MAX)
		return -EINVAL;

	mutex_lock(&aw->lock);
	if (aw->mode != val) {
		aw->mode = val;
		changed = 1;
		if (aw->dapm_active) {
			if (aw->mode == AW_MODE_OFF)
				aw87339_hw_off_locked(aw);
			else
				aw87339_hw_on_locked(aw, aw->mode);
		}
	}
	mutex_unlock(&aw->lock);
	return changed;
}

static const struct snd_kcontrol_new aw87339_controls[] = {
	SOC_ENUM_EXT("Mode", aw87339_mode_enum, aw87339_mode_get, aw87339_mode_put),
};

static const struct snd_soc_dapm_widget aw87339_dapm_widgets[] = {
	SND_SOC_DAPM_INPUT("IN"),
	SND_SOC_DAPM_OUT_DRV_E("PA", SND_SOC_NOPM, 0, 0, NULL, 0,
			       aw87339_pa_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route aw87339_dapm_routes[] = {
	{ "PA", NULL, "IN" },
	{ "OUT", NULL, "PA" },
};

static const struct snd_soc_component_driver aw87339_component_driver = {
	.controls = aw87339_controls,
	.num_controls = ARRAY_SIZE(aw87339_controls),
	.dapm_widgets = aw87339_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(aw87339_dapm_widgets),
	.dapm_routes = aw87339_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(aw87339_dapm_routes),
	.endianness = 1,
};

static int aw87339_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw87339_priv *aw;
	const char *role = NULL;
	int chip_id, ret;

	aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->client = client;
	mutex_init(&aw->lock);
	aw->mode = AW_MODE_KSPK;

	if (!of_property_read_string(dev->of_node, "oppo,pa-role", &role) &&
	    !strcmp(role, "rcv"))
		aw->is_rcv = true;

	aw->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(aw->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(aw->reset_gpio),
				     "failed to get reset gpio\n");

	/* Wake briefly to verify chip ID 0x39, then return to low-power standby */
	if (aw->reset_gpio) {
		gpiod_set_value_cansleep(aw->reset_gpio, 1);
		usleep_range(2000, 2500);
	}

	chip_id = i2c_smbus_read_byte_data(client, AW87339_REG_CHIPID);
	if (chip_id < 0) {
		if (aw->reset_gpio)
			gpiod_set_value_cansleep(aw->reset_gpio, 0);
		return dev_err_probe(dev, chip_id, "failed to read AW87339 chip ID\n");
	}
	if (chip_id != AW87339_CHIPID_VAL) {
		dev_warn(dev, "unexpected AW87339 chip ID 0x%02x (expected 0x%02x)\n",
			 chip_id, AW87339_CHIPID_VAL);
	} else {
		dev_info(dev, "AW87339 (%s) @ 0x%02x verified (chip ID 0x%02x)\n",
			 aw->is_rcv ? "rcv/top" : "spk/bot", client->addr, chip_id);
	}

	i2c_smbus_write_byte_data(client, AW87339_REG_SYSCTRL, 0x00);
	if (aw->reset_gpio)
		gpiod_set_value_cansleep(aw->reset_gpio, 0);

	i2c_set_clientdata(client, aw);

	ret = devm_snd_soc_register_component(dev, &aw87339_component_driver, NULL, 0);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register AW87339 ASoC component\n");

	return 0;
}

static void aw87339_i2c_remove(struct i2c_client *client)
{
	struct aw87339_priv *aw = i2c_get_clientdata(client);

	if (!aw)
		return;
	mutex_lock(&aw->lock);
	aw87339_hw_off_locked(aw);
	mutex_unlock(&aw->lock);
}

static const struct of_device_id aw87339_of_match[] = {
	{ .compatible = "awinic,aw87339-pa" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw87339_of_match);

static const struct i2c_device_id aw87339_id[] = {
	{ "aw87339-pa" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw87339_id);

static struct i2c_driver aw87339_i2c_driver = {
	.driver = {
		.name = "aw87339-oppo-pa",
		.of_match_table = aw87339_of_match,
	},
	.probe = aw87339_i2c_probe,
	.remove = aw87339_i2c_remove,
	.id_table = aw87339_id,
};
module_i2c_driver(aw87339_i2c_driver);

MODULE_DESCRIPTION("Awinic AW87339 Smart-K PA ASoC driver for OPPO A11x PCHM30");
MODULE_LICENSE("GPL");
