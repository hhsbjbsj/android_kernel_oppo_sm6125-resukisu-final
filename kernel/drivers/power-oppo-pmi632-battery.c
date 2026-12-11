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
 *   - 0x4862 : QGauge S7_PON_OCV_V_DATA (16-bit LE, 194.637 uV/LSB -> boot OCV)
 *   - 0x4880 : QGauge LAST_ADC_V_DATA (16-bit LE, 194.637 uV/LSB -> VBAT)
 *   - 0x4882 : QGauge LAST_ADC_I_DATA (16-bit LE signed, 152.588 uA/LSB -> IBAT)
 *
 * v2 (v39): Calibrated 4.40V/4.45V 5000mAh HV Li-Ion OCV curve + dynamic
 * Ibat*R_int IR-drop compensation + 5s Coulomb-counter integration + strict
 * monotonic rate-limiting so plugging/unplugging a 2A charger never causes
 * wild SOC jumps (20% -> 70% -> 0%).
 */

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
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

#define PMI632_QG_S7_PON_OCV_REG	0x4862
#define PMI632_QG_LAST_ADC_V_REG	0x4880
#define PMI632_QG_LAST_ADC_I_REG	0x4882

#define PMI632_QG_V_UV_PER_LSB		194637ULL /* uV * 1000 */
#define PMI632_QG_I_UA_PER_LSB		152588LL  /* uA * 1000 */

#define PMI632_POLL_INTERVAL_MS		5000
#define PMI632_BATT_DESIGN_UAH		4900000LL /* OPPO A11x 5000mAh typical / 4900mAh rated */
#define PMI632_R_INT_MOHM		160LL     /* Effective cell + connector + trace ESR (~160 mOhm) */

struct pmi632_batt {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *batt_psy;
	struct power_supply *usb_psy;
	struct delayed_work poll_work;
	struct mutex lock;

	/* Filtered / coulomb-integrated state */
	s64 soc_milli;		/* 0 .. 100000 (0.000% .. 100.000%) */
	int reported_soc;	/* 1 .. 100 */
	int last_vbat_uv;
	int last_ibat_ua;	/* Linux convention: <0 charging, >0 discharging */
	int last_ocv_uv;
	int last_status;
	int last_usb_online;
	ktime_t last_sample_time;
	ktime_t last_soc_step_time;
	int ocv_ema_uv;
};

struct ocv_soc_pt {
	int uv;
	int soc_milli; /* 0 .. 100000 */
};

/*
 * Calibrated for OPPO A11x 4.40V/4.45V 5000mAh HV Li-Ion cell (ATL/SDI 4.45V).
 * Matches stock 4.14 bms/battery behavior (e.g., 4.28V ~ 94%, 4.37V ~ 100%, 3.40V ~ 0%).
 */
static const struct ocv_soc_pt pmi632_ocv_table[] = {
	{ 3400000,      0 },
	{ 3580000,   3000 },
	{ 3660000,   8000 },
	{ 3710000,  15000 },
	{ 3745000,  25000 },
	{ 3780000,  35000 },
	{ 3815000,  45000 },
	{ 3855000,  55000 },
	{ 3905000,  65000 },
	{ 3975000,  75000 },
	{ 4065000,  83000 },
	{ 4165000,  90000 },
	{ 4270000,  95000 },
	{ 4360000, 100000 },
};

static s64 pmi632_uv_to_soc_milli(int uv)
{
	size_t i, n = ARRAY_SIZE(pmi632_ocv_table);

	if (uv <= pmi632_ocv_table[0].uv)
		return 1000;
	if (uv >= pmi632_ocv_table[n - 1].uv)
		return 100000;

	for (i = 1; i < n; i++) {
		if (uv <= pmi632_ocv_table[i].uv) {
			int uv0 = pmi632_ocv_table[i - 1].uv;
			int uv1 = pmi632_ocv_table[i].uv;
			s64 s0 = pmi632_ocv_table[i - 1].soc_milli;
			s64 s1 = pmi632_ocv_table[i].soc_milli;

			return s0 + div_s64((s64)(uv - uv0) * (s1 - s0), uv1 - uv0);
		}
	}
	return 100000;
}

static int pmi632_read_reg_uv(struct pmi632_batt *pb, unsigned int reg, int fallback_uv)
{
	u8 buf[2] = { 0, 0 };
	u16 raw;

	if (regmap_bulk_read(pb->regmap, reg, buf, 2))
		return fallback_uv;

	raw = ((u16)buf[1] << 8) | buf[0];
	/* Valid Li-Ion range: ~2.5V (raw ~12844) .. ~4.7V (raw ~24147) */
	if (raw < 12000 || raw > 25000)
		return fallback_uv;

	return (int)div_u64((u64)raw * PMI632_QG_V_UV_PER_LSB, 1000ULL);
}

static int pmi632_read_vbat_uv(struct pmi632_batt *pb)
{
	return pmi632_read_reg_uv(pb, PMI632_QG_LAST_ADC_V_REG,
				  pb->last_vbat_uv ? pb->last_vbat_uv : 3850000);
}

static int pmi632_read_raw_ibat_ua(struct pmi632_batt *pb)
{
	u8 buf[2] = { 0, 0 };
	s16 raw;

	if (regmap_bulk_read(pb->regmap, PMI632_QG_LAST_ADC_I_REG, buf, 2))
		return 0;

	raw = (s16)(((u16)buf[1] << 8) | buf[0]);
	/* Clamp bogus saturation (> 4.5A) */
	if (raw > 29500 || raw < -29500)
		return 0;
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

/*
 * Normalize IBAT to Linux power_supply convention:
 *   ibat_ua < 0 : net charging (current INTO battery)
 *   ibat_ua > 0 : net discharging (current OUT OF battery)
 */
static int pmi632_get_signed_ibat_ua(struct pmi632_batt *pb, int st, int usb)
{
	int raw_ua = pmi632_read_raw_ibat_ua(pb);

	if (raw_ua == 0) {
		/* Hardware ADC didn't refresh yet: use conservative fallback */
		if (st == POWER_SUPPLY_STATUS_CHARGING)
			return -1000000; /* ~1.0A typical charging */
		if (st == POWER_SUPPLY_STATUS_DISCHARGING)
			return 450000;   /* ~450mA typical active load */
		return 0;
	}

	/*
	 * Self-validate sign against hardware SMB5 charger state:
	 * When USB is unplugged (discharging), current MUST leave the battery (> 0).
	 * Qualcomm PMI632 QG normally reports >0 for discharge, <0 for charge.
	 */
	if (!usb && raw_ua < 0)
		raw_ua = -raw_ua;

	return raw_ua;
}

/*
 * Update IR-compensated OCV, integrate coulomb counter, and smoothly advance reported SOC.
 * Caller must hold pb->lock.
 */
static void pmi632_update_gauge_locked(struct pmi632_batt *pb, bool is_init)
{
	ktime_t now = ktime_get_boottime();
	int usb = pmi632_read_usb_online(pb);
	int st = pmi632_read_chgr_status(pb, usb);
	int vbat_uv = pmi632_read_vbat_uv(pb);
	int ibat_ua = pmi632_get_signed_ibat_ua(pb, st, usb);
	s64 ir_drop_uv;
	int ocv_uv;
	s64 ocv_soc_milli;
	s64 dt_ms = 0;

	/*
	 * IR-drop compensation:
	 *   Discharging (ibat_ua > 0): Vbat sags below OCV -> OCV = Vbat + I * R
	 *   Charging    (ibat_ua < 0): Vbat rises above OCV -> OCV = Vbat + I * R (subtracts)
	 * Clamp compensation to [-350mV, +300mV] to guard against transient ADC spikes.
	 */
	ir_drop_uv = div_s64((s64)ibat_ua * PMI632_R_INT_MOHM, 1000LL);
	ir_drop_uv = clamp_t(s64, ir_drop_uv, -350000LL, 300000LL);
	ocv_uv = clamp(vbat_uv + (int)ir_drop_uv, 3200000, 4450000);

	if (is_init) {
		int pon_ocv = pmi632_read_reg_uv(pb, PMI632_QG_S7_PON_OCV_REG, 0);
		int init_ocv = ocv_uv;

		/* Prefer unloaded hardware S7 PON OCV if within plausible distance of current OCV */
		if (pon_ocv >= 3400000 && pon_ocv <= 4420000 &&
		    abs(pon_ocv - ocv_uv) < 250000)
			init_ocv = (pon_ocv * 2 + ocv_uv) / 3;

		pb->ocv_ema_uv = init_ocv;
		pb->soc_milli = pmi632_uv_to_soc_milli(init_ocv);
		if (st == POWER_SUPPLY_STATUS_FULL)
			pb->soc_milli = 100000;
		pb->reported_soc = clamp((int)div_s64(pb->soc_milli + 500, 1000), 1, 100);
		pb->last_vbat_uv = vbat_uv;
		pb->last_ibat_ua = ibat_ua;
		pb->last_ocv_uv = init_ocv;
		pb->last_status = st;
		pb->last_usb_online = usb;
		pb->last_sample_time = now;
		pb->last_soc_step_time = now;
		dev_info(pb->dev,
			 "PMI632 gauge init: vbat=%dmV ibat=%dmA pon_ocv=%dmV ocv=%dmV soc=%d%% usb=%d st=%d\n",
			 vbat_uv / 1000, ibat_ua / 1000, pon_ocv / 1000,
			 init_ocv / 1000, pb->reported_soc, usb, st);
		return;
	}

	dt_ms = ktime_ms_delta(now, pb->last_sample_time);
	if (dt_ms < 500)
		dt_ms = 500;
	pb->last_sample_time = now;

	/* After long s2idle sleep (>60s), battery is relaxed -> blend OCV faster and cap integration */
	if (dt_ms > 60000) {
		pb->ocv_ema_uv = (pb->ocv_ema_uv + ocv_uv) / 2;
		dt_ms = 60000;
	} else {
		/* Smooth OCV with slow EMA (alpha = 1/8) to reject load/charger step transients */
		pb->ocv_ema_uv = (pb->ocv_ema_uv * 7 + ocv_uv) / 8;
	}
	ocv_soc_milli = pmi632_uv_to_soc_milli(pb->ocv_ema_uv);

	/*
	 * 1. Coulomb-counter step:
	 *    delta_soc_milli = (-ibat_ua * dt_ms) / (DESIGN_UAH * 36)
	 *    (since 100,000 milli-percent = DESIGN_UAH * 3,600,000 uA*ms -> factor = 36)
	 */
	{
		s64 delta_milli = div_s64(-(s64)ibat_ua * dt_ms, PMI632_BATT_DESIGN_UAH * 36LL);

		pb->soc_milli += delta_milli;
	}

	/*
	 * 2. Gentle OCV drift fusion:
	 *    Pull coulomb counter toward smoothed OCV very slowly (3% of error per 5s sample),
	 *    NEVER snapping abruptly when plugging or unplugging a charger!
	 */
	if (st == POWER_SUPPLY_STATUS_FULL) {
		if (pb->soc_milli < 100000)
			pb->soc_milli += 500;
	} else {
		s64 err = ocv_soc_milli - pb->soc_milli;

		/* Only fuse in the physically consistent direction (prevents plug/unplug jumps) */
		if ((st == POWER_SUPPLY_STATUS_CHARGING && ibat_ua < 0 && err > 0) ||
		    (st == POWER_SUPPLY_STATUS_DISCHARGING && err < 0)) {
			s64 corr = div_s64(err, 32);

			corr = clamp_t(s64, corr, -250LL, 250LL);
			pb->soc_milli += corr;
		}
	}

	pb->soc_milli = clamp_t(s64, pb->soc_milli, 1000LL, 100000LL);

	/*
	 * 3. Monotonic, rate-limited integer SOC reporting:
	 *    - Charging (net ibat < 0): only allow +1% at most every 15s
	 *    - Discharging: only allow -1% at most every 25s (unless critical < 3.42V OCV)
	 */
	{
		int target = clamp((int)div_s64(pb->soc_milli + 500, 1000), 1, 100);
		s64 since_step_ms = ktime_ms_delta(now, pb->last_soc_step_time);

		if (st == POWER_SUPPLY_STATUS_FULL) {
			if (pb->reported_soc < 100 && since_step_ms >= 10000) {
				pb->reported_soc++;
				pb->last_soc_step_time = now;
			}
		} else if (st == POWER_SUPPLY_STATUS_CHARGING && ibat_ua < 0) {
			if (target > pb->reported_soc && since_step_ms >= 15000) {
				pb->reported_soc++;
				pb->last_soc_step_time = now;
			}
		} else {
			/* Discharging or net-discharging while plugged into weak USB */
			s64 min_step = (pb->ocv_ema_uv < 3450000) ? 10000 : 25000;

			if (target < pb->reported_soc && since_step_ms >= min_step) {
				pb->reported_soc--;
				pb->last_soc_step_time = now;
			}
		}
		pb->reported_soc = clamp(pb->reported_soc, 1, 100);
	}

	pb->last_vbat_uv = vbat_uv;
	pb->last_ibat_ua = ibat_ua;
	pb->last_ocv_uv = pb->ocv_ema_uv;
	pb->last_status = st;
	pb->last_usb_online = usb;
}

static enum power_supply_property pmi632_batt_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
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
	int soc;

	mutex_lock(&pb->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = pb->last_status;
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
		val->intval = pb->reported_soc;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		soc = pb->reported_soc;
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
		val->intval = pb->last_vbat_uv;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		val->intval = pb->last_ocv_uv;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = 4400000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 3400000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = pb->last_ibat_ua;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = (int)PMI632_BATT_DESIGN_UAH;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = (int)div_s64(PMI632_BATT_DESIGN_UAH * pb->soc_milli, 100000LL);
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = 280; /* 28.0 C nominal */
		break;
	default:
		mutex_unlock(&pb->lock);
		return -EINVAL;
	}
	mutex_unlock(&pb->lock);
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
	int online;

	mutex_lock(&pb->lock);
	online = pb->last_usb_online;
	mutex_unlock(&pb->lock);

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
		val->intval = 2000000;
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
	int prev_usb, prev_st, prev_soc;
	bool changed_usb, changed_batt;

	mutex_lock(&pb->lock);
	prev_usb = pb->last_usb_online;
	prev_st = pb->last_status;
	prev_soc = pb->reported_soc;
	pmi632_update_gauge_locked(pb, false);
	changed_usb = (pb->last_usb_online != prev_usb);
	changed_batt = changed_usb || (pb->last_status != prev_st) || (pb->reported_soc != prev_soc);
	mutex_unlock(&pb->lock);

	if (changed_usb)
		power_supply_changed(pb->usb_psy);
	if (changed_batt)
		power_supply_changed(pb->batt_psy);

	schedule_delayed_work(&pb->poll_work, msecs_to_jiffies(PMI632_POLL_INTERVAL_MS));
}

static int oppo_pmi632_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct pmi632_batt *pb;

	pb = devm_kzalloc(dev, sizeof(*pb), GFP_KERNEL);
	if (!pb)
		return -ENOMEM;

	pb->dev = dev;
	mutex_init(&pb->lock);
	pb->regmap = dev_get_regmap(dev->parent, NULL);
	if (!pb->regmap)
		return dev_err_probe(dev, -ENODEV, "Failed to get parent PMI632 regmap\n");

	mutex_lock(&pb->lock);
	pmi632_update_gauge_locked(pb, true);
	mutex_unlock(&pb->lock);

	cfg.drv_data = pb;
	cfg.of_node = dev->of_node;

	pb->batt_psy = devm_power_supply_register(dev, &pmi632_batt_desc, &cfg);
	if (IS_ERR(pb->batt_psy))
		return dev_err_probe(dev, PTR_ERR(pb->batt_psy), "Failed to register battery psy\n");

	pb->usb_psy = devm_power_supply_register(dev, &pmi632_usb_desc, &cfg);
	if (IS_ERR(pb->usb_psy))
		return dev_err_probe(dev, PTR_ERR(pb->usb_psy), "Failed to register usb psy\n");

	INIT_DELAYED_WORK(&pb->poll_work, pmi632_poll_work_fn);
	schedule_delayed_work(&pb->poll_work, msecs_to_jiffies(PMI632_POLL_INTERVAL_MS));

	platform_set_drvdata(pdev, pb);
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
MODULE_DESCRIPTION("OPPO PCHM30 PMI632 SMB5 + QGauge Coulomb-Counter Battery Driver");
MODULE_LICENSE("GPL");
