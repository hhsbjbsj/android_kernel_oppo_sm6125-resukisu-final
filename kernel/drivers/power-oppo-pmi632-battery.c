// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only Qualcomm PMI632 SMB5 + QGauge battery & USB power_supply driver
 * for OPPO A11 / A11x (PCHM30 / SM6125, board 19021).
 *
 * Strictly READ-ONLY on PMI632 SPMI registers (USID 2) so ABL / hardware
 * autonomous charging safety loops are never altered:
 *   - 0x1006 : SMB5 BATTERY_CHARGER_STATUS_1 (charging / full / discharging)
 *   - 0x1206 : SMB5 BATIF_INT_RT_STS (battery presence)
 *   - 0x1306 : SMB5 USBIN_INT_RT_STS (USB cable online)
 *   - 0x4880 : QGauge LAST_ADC_V_DATA (16-bit LE, 194.637 uV/LSB -> VBAT)
 *   - 0x4882 : QGauge LAST_ADC_I_DATA (16-bit LE signed, 152.588 uA/LSB -> IBAT)
 */

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define PMI632_CHGR_STATUS1_REG		0x1006
#define PMI632_CHGR_STATUS_MASK		0x07
#define PMI632_CHGR_TRICKLE		0x01
#define PMI632_CHGR_PRE			0x02
#define PMI632_CHGR_FAST		0x03
#define PMI632_CHGR_TAPER		0x04
#define PMI632_CHGR_TERM		0x05
#define PMI632_CHGR_INHIBIT		0x06

#define PMI632_BATIF_RT_STS_REG		0x1206
#define PMI632_USBIN_RT_STS_REG		0x1306
#define PMI632_USBIN_PLUGIN_BIT		BIT(0)

#define PMI632_QG_LAST_ADC_V_REG	0x4880
#define PMI632_QG_LAST_ADC_I_REG	0x4882

#define PMI632_QG_V_UV_PER_LSB		194637ULL /* uV * 1000 */
#define PMI632_QG_I_UA_PER_LSB		152588LL  /* uA * 1000 */

#define PMI632_POLL_INTERVAL_MS		10000
#define PMI632_BATT_DESIGN_UAH		5000000

struct pmi632_batt {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *batt_psy;
	struct power_supply *usb_psy;
	struct delayed_work poll_work;
	int last_soc;
	int last_status;
	int last_usb_online;
};

struct ocv_soc_pt {
	int uv;
	int soc;
};

/* Calibrated for OPPO A11x 5000mAh Li-Ion SDI cell (3.40V .. 4.35V) */
static const struct ocv_soc_pt pmi632_ocv_table[] = {
	{ 3400000,   0 },
	{ 3620000,   5 },
	{ 3680000,  10 },
	{ 3730000,  20 },
	{ 3770000,  30 },
	{ 3800000,  40 },
	{ 3840000,  50 },
	{ 3890000,  60 },
	{ 3960000,  70 },
	{ 4040000,  80 },
	{ 4130000,  90 },
	{ 4260000, 100 },
};

static int pmi632_uv_to_soc(int uv)
{
	size_t i, n = ARRAY_SIZE(pmi632_ocv_table);

	if (uv <= pmi632_ocv_table[0].uv)
		return 1; /* Avoid false 0% shutdown if reading is slightly low */
	if (uv >= pmi632_ocv_table[n - 1].uv)
		return 100;

	for (i = 1; i < n; i++) {
		if (uv <= pmi632_ocv_table[i].uv) {
			int uv0 = pmi632_ocv_table[i - 1].uv;
			int uv1 = pmi632_ocv_table[i].uv;
			int s0 = pmi632_ocv_table[i - 1].soc;
			int s1 = pmi632_ocv_table[i].soc;

			return s0 + (int)div_s64((s64)(uv - uv0) * (s1 - s0), uv1 - uv0);
		}
	}
	return 100;
}

static int pmi632_read_vbat_uv(struct pmi632_batt *pb)
{
	u8 buf[2] = { 0, 0 };
	u16 raw;
	int ret;

	ret = regmap_bulk_read(pb->regmap, PMI632_QG_LAST_ADC_V_REG, buf, 2);
	if (ret)
		return 3850000;

	raw = ((u16)buf[1] << 8) | buf[0];
	if (raw < 10000 || raw > 26000)
		return 3850000;

	return (int)div_u64((u64)raw * PMI632_QG_V_UV_PER_LSB, 1000ULL);
}

static int pmi632_read_ibat_ua(struct pmi632_batt *pb)
{
	u8 buf[2] = { 0, 0 };
	s16 raw;
	int ret;

	ret = regmap_bulk_read(pb->regmap, PMI632_QG_LAST_ADC_I_REG, buf, 2);
	if (ret)
		return 0;

	raw = (s16)(((u16)buf[1] << 8) | buf[0]);
	return (int)div_s64((s64)raw * PMI632_QG_I_UA_PER_LSB, 1000LL);
}

static int pmi632_read_usb_online(struct pmi632_batt *pb)
{
	unsigned int val = 0;

	if (regmap_read(pb->regmap, PMI632_USBIN_RT_STS_REG, &val))
		return 0;
	return !!(val & PMI632_USBIN_PLUGIN_BIT);
}

static int pmi632_read_chgr_status(struct pmi632_batt *pb, int usb_online)
{
	unsigned int val = 0;
	u8 st;

	if (regmap_read(pb->regmap, PMI632_CHGR_STATUS1_REG, &val))
		return usb_online ? POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_DISCHARGING;

	st = val & PMI632_CHGR_STATUS_MASK;
	switch (st) {
	case PMI632_CHGR_TRICKLE:
	case PMI632_CHGR_PRE:
	case PMI632_CHGR_FAST:
	case PMI632_CHGR_TAPER:
		return POWER_SUPPLY_STATUS_CHARGING;
	case PMI632_CHGR_TERM:
	case PMI632_CHGR_INHIBIT:
		return usb_online ? POWER_SUPPLY_STATUS_FULL : POWER_SUPPLY_STATUS_DISCHARGING;
	default:
		return usb_online ? POWER_SUPPLY_STATUS_NOT_CHARGING : POWER_SUPPLY_STATUS_DISCHARGING;
	}
}

static int pmi632_read_soc(struct pmi632_batt *pb)
{
	int uv = pmi632_read_vbat_uv(pb);
	int usb = pmi632_read_usb_online(pb);
	int st = pmi632_read_chgr_status(pb, usb);

	if (st == POWER_SUPPLY_STATUS_FULL)
		return 100;

	/* Compensate IR voltage rise while actively charging */
	if (st == POWER_SUPPLY_STATUS_CHARGING && uv > 3600000)
		uv -= 60000;

	return clamp(pmi632_uv_to_soc(uv), 1, 100);
}

static enum power_supply_property pmi632_batt_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_TEMP,
};

static int pmi632_batt_get_prop(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct pmi632_batt *pb = power_supply_get_drvdata(psy);
	int usb = pmi632_read_usb_online(pb);
	int soc;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = pmi632_read_chgr_status(pb, usb);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = pmi632_read_soc(pb);
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		soc = pmi632_read_soc(pb);
		if (soc >= 100)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else if (soc >= 85)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else if (soc >= 20)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (soc >= 5)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = pmi632_read_vbat_uv(pb);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = 4400000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 3400000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = pmi632_read_ibat_ua(pb);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = PMI632_BATT_DESIGN_UAH;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = (PMI632_BATT_DESIGN_UAH / 100) * pmi632_read_soc(pb);
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = 280; /* 28.0 C nominal */
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property pmi632_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int pmi632_usb_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct pmi632_batt *pb = power_supply_get_drvdata(psy);
	int online = pmi632_read_usb_online(pb);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = online;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = online ? 5000000 : 0;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = 5000000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = 1500000;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc pmi632_batt_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pmi632_batt_props,
	.num_properties = ARRAY_SIZE(pmi632_batt_props),
	.get_property = pmi632_batt_get_prop,
};

static const struct power_supply_desc pmi632_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = pmi632_usb_props,
	.num_properties = ARRAY_SIZE(pmi632_usb_props),
	.get_property = pmi632_usb_get_prop,
};

static void pmi632_poll_work_fn(struct work_struct *work)
{
	struct pmi632_batt *pb = container_of(to_delayed_work(work), struct pmi632_batt, poll_work);
	int usb = pmi632_read_usb_online(pb);
	int st = pmi632_read_chgr_status(pb, usb);
	int soc = pmi632_read_soc(pb);

	if (usb != pb->last_usb_online) {
		pb->last_usb_online = usb;
		power_supply_changed(pb->usb_psy);
		power_supply_changed(pb->batt_psy);
	} else if (st != pb->last_status || soc != pb->last_soc) {
		pb->last_status = st;
		pb->last_soc = soc;
		power_supply_changed(pb->batt_psy);
	}

	schedule_delayed_work(&pb->poll_work, msecs_to_jiffies(PMI632_POLL_INTERVAL_MS));
}

static int oppo_pmi632_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct pmi632_batt *pb;
	int vbat, soc, usb, st;

	pb = devm_kzalloc(dev, sizeof(*pb), GFP_KERNEL);
	if (!pb)
		return -ENOMEM;

	pb->dev = dev;
	pb->regmap = dev_get_regmap(dev->parent, NULL);
	if (!pb->regmap)
		return dev_err_probe(dev, -ENODEV, "Failed to get parent PMI632 regmap\n");

	cfg.drv_data = pb;
	cfg.of_node = dev->of_node;

	pb->batt_psy = devm_power_supply_register(dev, &pmi632_batt_desc, &cfg);
	if (IS_ERR(pb->batt_psy))
		return dev_err_probe(dev, PTR_ERR(pb->batt_psy), "Failed to register battery psy\n");

	pb->usb_psy = devm_power_supply_register(dev, &pmi632_usb_desc, &cfg);
	if (IS_ERR(pb->usb_psy))
		return dev_err_probe(dev, PTR_ERR(pb->usb_psy), "Failed to register usb psy\n");

	usb = pmi632_read_usb_online(pb);
	st = pmi632_read_chgr_status(pb, usb);
	vbat = pmi632_read_vbat_uv(pb);
	soc = pmi632_read_soc(pb);
	pb->last_usb_online = usb;
	pb->last_status = st;
	pb->last_soc = soc;

	INIT_DELAYED_WORK(&pb->poll_work, pmi632_poll_work_fn);
	schedule_delayed_work(&pb->poll_work, msecs_to_jiffies(PMI632_POLL_INTERVAL_MS));

	platform_set_drvdata(pdev, pb);
	dev_info(dev, "OPPO PCHM30 PMI632 battery probed: vbat=%dmV soc=%d%% usb=%d chg_st=%d\n",
		 vbat / 1000, soc, usb, st);
	return 0;
}

static void oppo_pmi632_battery_remove(struct platform_device *pdev)
{
	struct pmi632_batt *pb = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&pb->poll_work);
}

static const struct of_device_id oppo_pmi632_battery_of_match[] = {
	{ .compatible = "oppo,pchm30-pmi632-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, oppo_pmi632_battery_of_match);

static struct platform_driver oppo_pmi632_battery_driver = {
	.probe = oppo_pmi632_battery_probe,
	.remove = oppo_pmi632_battery_remove,
	.driver = {
		.name = "power-oppo-pmi632-battery",
		.of_match_table = oppo_pmi632_battery_of_match,
	},
};
module_platform_driver(oppo_pmi632_battery_driver);

MODULE_AUTHOR("PCHM30 Mainline Bring-up");
MODULE_DESCRIPTION("Read-only PMI632 SMB5/QGauge battery & USB driver for OPPO PCHM30");
MODULE_LICENSE("GPL");
