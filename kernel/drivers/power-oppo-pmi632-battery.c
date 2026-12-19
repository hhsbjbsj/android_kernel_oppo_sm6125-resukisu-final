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
 *   - 0x4850 : QGauge QG_S7_PON_OCV_V_DATA0_REG (16-bit LE, 194.637 uV/LSB)
 *   - 0x4880 : QGauge QG_S2_NORMAL_AVG_V_DATA0_REG (fallback VBAT)
 *   - 0x4882 : QGauge QG_S2_NORMAL_AVG_I_DATA0_REG (fallback IBAT)
 *   - 0x48C0 : QGauge QG_LAST_ADC_V_DATA0_REG (16-bit LE, 194.637 uV/LSB -> live VBAT)
 *   - 0x48C2 : QGauge QG_LAST_ADC_I_DATA0_REG (16-bit LE signed, 152.588 uA/LSB -> live IBAT)
 *
 * v3 (v40):
 *   - Exact Qualcomm qg-reg.h register offsets (0x4850 / 0x48C0 / 0x48C2)
 *   - Exact factory SDI 5000mAh OCV curve (3998380_OPPO_Brondon_SDI_5000mAH_PMI632)
 *   - Hardware-measured 280 mOhm ESR IR-drop compensation + 15s plug/unplug blanking
 *   - Deferred anchoring (`gauge_anchored`) so driver never locks onto fake boot fallback
 *   - Smooth Coulomb-counter integration + monotonic rate-limiting + read-only `qg_diag` sysfs
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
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

#define PMI632_QG_S7_PON_OCV_REG	0x4850
#define PMI632_QG_S2_AVG_V_REG		0x4880
#define PMI632_QG_S2_AVG_I_REG		0x4882
#define PMI632_QG_LAST_ADC_V_REG	0x48C0
#define PMI632_QG_LAST_ADC_I_REG	0x48C2

#define PMI632_QG_V_UV_PER_LSB		194637ULL /* uV * 1000 */
#define PMI632_QG_I_UA_PER_LSB		152588LL  /* uA * 1000 */

#define PMI632_INIT_POLL_MS		2000
#define PMI632_POLL_INTERVAL_MS		15000
#define PMI632_BATT_DESIGN_UAH		4906000LL /* Factory SDI 5000mAh design */
#define PMI632_BATT_FULL_UAH		4710000LL /* Factory learned full */
#define PMI632_R_INT_MOHM		310LL     /* Loaded cell + trace ESR (prevents active load sag error) */

struct pmi632_batt {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *batt_psy;
	struct power_supply *usb_psy;
	struct delayed_work poll_work;
	struct mutex lock;

	bool gauge_anchored;
	int usb_transient_ticks;	/* Skip OCV fusion right after plug/unplug step */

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
 * Exact factory 25C OCV lookup table extracted directly from live PCHM30 stock DT:
 * /proc/device-tree/soc/qcom,battery-data/qcom,3998380_OPPO_Brondon_SDI_5000mAH_PMI632
 * Mapped with OPPO's UI linearize (95.5% BMS -> 100% UI, matching stock 4.14).
 */
static const struct ocv_soc_pt pmi632_ocv_table[] = {
	{ 3000000,      0 },
	{ 3377600,   1000 },
	{ 3498500,   2000 },
	{ 3575500,   3000 },
	{ 3632000,   4000 },
	{ 3675100,   5000 },
	{ 3696500,   6000 },
	{ 3709600,  10000 },
	{ 3735100,  14000 },
	{ 3751200,  16000 },
	{ 3776300,  20000 },
	{ 3795200,  24000 },
	{ 3811200,  30000 },
	{ 3826200,  36000 },
	{ 3838000,  40000 },
	{ 3859500,  46000 },
	{ 3876100,  50000 },
	{ 3911300,  54000 },
	{ 3971100,  60000 },
	{ 4022700,  66000 },
	{ 4061500,  70000 },
	{ 4122500,  76000 },
	{ 4166500,  80000 },
	{ 4212800,  84000 },
	{ 4260900,  88000 },
	{ 4285700,  90000 },
	{ 4310200,  94000 },
	{ 4333900,  98000 },
	{ 4357600, 100000 },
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

static bool pmi632_read_reg_uv_checked(struct pmi632_batt *pb, unsigned int reg, int *out_uv)
{
	u8 buf[2] = { 0, 0 };
	u16 raw;

	if (regmap_bulk_read(pb->regmap, reg, buf, 2))
		return false;

	raw = ((u16)buf[1] << 8) | buf[0];
	/* Valid Li-Ion range: ~2.7V (raw ~13872) .. ~4.65V (raw ~23890) */
	if (raw < 13500 || raw > 24500)
		return false;

	*out_uv = (int)div_u64((u64)raw * PMI632_QG_V_UV_PER_LSB, 1000ULL);
	return true;
}

static bool pmi632_read_vbat_uv_checked(struct pmi632_batt *pb, int *out_uv)
{
	/* Prefer live LAST_ADC_V (0x48C0); fallback to S2_NORMAL_AVG_V (0x4880) */
	if (pmi632_read_reg_uv_checked(pb, PMI632_QG_LAST_ADC_V_REG, out_uv))
		return true;
	if (pmi632_read_reg_uv_checked(pb, PMI632_QG_S2_AVG_V_REG, out_uv))
		return true;
	return false;
}

static bool pmi632_read_reg_ibat_ua(struct pmi632_batt *pb, unsigned int reg, int *out_ua)
{
	u8 buf[2] = { 0, 0 };
	s16 raw;

	if (regmap_bulk_read(pb->regmap, reg, buf, 2))
		return false;

	raw = (s16)(((u16)buf[1] << 8) | buf[0]);
	/* Reject zero/uninitialized or saturated rails (> 4.5A) */
	if (raw == 0 || raw > 29500 || raw < -29500)
		return false;

	*out_ua = (int)div_s64((s64)raw * PMI632_QG_I_UA_PER_LSB, 1000LL);
	return true;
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
	int raw_ua = 0;
	bool ok = pmi632_read_reg_ibat_ua(pb, PMI632_QG_LAST_ADC_I_REG, &raw_ua);

	if (!ok)
		ok = pmi632_read_reg_ibat_ua(pb, PMI632_QG_S2_AVG_I_REG, &raw_ua);

	if (!ok) {
		if (st == POWER_SUPPLY_STATUS_CHARGING)
			return -500000;
		if (st == POWER_SUPPLY_STATUS_DISCHARGING)
			return 400000;
		return 0;
	}

	/* When USB is unplugged, battery MUST be discharging (> 0) */
	if (!usb && raw_ua < 0)
		raw_ua = -raw_ua;

	return raw_ua;
}

/*
 * Update IR-compensated OCV, integrate coulomb counter, and smoothly advance reported SOC.
 * Caller must hold pb->lock.
 */
static void pmi632_update_gauge_locked(struct pmi632_batt *pb)
{
	ktime_t now = ktime_get_boottime();
	int usb = pmi632_read_usb_online(pb);
	int st = pmi632_read_chgr_status(pb, usb);
	int vbat_uv = 0;
	bool vbat_valid = pmi632_read_vbat_uv_checked(pb, &vbat_uv);
	int ibat_ua = pmi632_get_signed_ibat_ua(pb, st, usb);
	s64 ir_drop_uv;
	int ocv_uv;
	s64 ocv_soc_milli;
	s64 dt_ms = 0;

	if (!vbat_valid) {
		/* Hardware ADC not ready yet: keep safe temporary state without anchoring */
		pb->last_status = st;
		pb->last_usb_online = usb;
		pb->last_ibat_ua = ibat_ua;
		if (!pb->gauge_anchored) {
			pb->last_vbat_uv = 3900000;
			pb->last_ocv_uv = 3900000;
			pb->reported_soc = 50;
		}
		return;
	}

	/*
	 * IR-drop compensation:
	 *   Discharging (ibat_ua > 0): Vbat sags below OCV -> OCV = Vbat + I * R
	 *   Charging    (ibat_ua < 0): Vbat rises above OCV -> OCV = Vbat + I * R (subtracts)
	 * Clamp to [-450mV, +400mV] for 280 mOhm ESR up to ~1.5A.
	 */
	ir_drop_uv = div_s64((s64)ibat_ua * PMI632_R_INT_MOHM, 1000LL);
	ir_drop_uv = clamp_t(s64, ir_drop_uv, -450000LL, 400000LL);
	ocv_uv = clamp(vbat_uv + (int)ir_drop_uv, 3100000, 4450000);

	if (!pb->gauge_anchored) {
		int pon_ocv = 0;
		int init_ocv = ocv_uv;

		if (pmi632_read_reg_uv_checked(pb, PMI632_QG_S7_PON_OCV_REG, &pon_ocv) &&
		    pon_ocv >= 3300000 && pon_ocv <= 4450000 &&
		    abs(pon_ocv - ocv_uv) < 300000)
			init_ocv = (pon_ocv + ocv_uv) / 2;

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
		pb->usb_transient_ticks = 0;
		pb->gauge_anchored = true;
		dev_info(pb->dev,
			 "PMI632 gauge anchored: vbat=%dmV ibat=%dmA pon_ocv=%dmV ocv=%dmV soc=%d%% usb=%d st=%d\n",
			 vbat_uv / 1000, ibat_ua / 1000, pon_ocv / 1000,
			 init_ocv / 1000, pb->reported_soc, usb, st);
		return;
	}

	/* Detect USB plug/unplug transition -> blank OCV updates for 15s (3 ticks) */
	if (usb != pb->last_usb_online)
		pb->usb_transient_ticks = 3;

	dt_ms = ktime_ms_delta(now, pb->last_sample_time);
	if (dt_ms < 500)
		dt_ms = 500;
	pb->last_sample_time = now;

	if (pb->usb_transient_ticks > 0) {
		pb->usb_transient_ticks--;
	} else if (dt_ms > 60000) {
		pb->ocv_ema_uv = (pb->ocv_ema_uv + ocv_uv) / 2;
		dt_ms = 60000;
	} else {
		/* Slow EMA (alpha = 1/8) rejects load/charger step noise */
		pb->ocv_ema_uv = (pb->ocv_ema_uv * 7 + ocv_uv) / 8;
	}
	ocv_soc_milli = pmi632_uv_to_soc_milli(pb->ocv_ema_uv);

	/* 1. Coulomb-counter integration: delta = -ibat_ua * dt_ms / (FULL_UAH * 36) */
	{
		s64 delta_milli = div_s64(-(s64)ibat_ua * dt_ms, PMI632_BATT_FULL_UAH * 36LL);

		pb->soc_milli += delta_milli;
	}

	/* 2. Gentle OCV drift fusion (ONLY when near-idle <350mA so active load voltage sag
	 *    never triggers fake 1%/min SOC drops; under active load pure Coulomb counting rules!) */
	if (st == POWER_SUPPLY_STATUS_FULL) {
		if (pb->soc_milli < 100000)
			pb->soc_milli += 500;
	} else if (pb->usb_transient_ticks == 0) {
		s64 err = ocv_soc_milli - pb->soc_milli;
		bool near_idle = (abs(ibat_ua) < 350000);

		if (near_idle &&
		    ((st == POWER_SUPPLY_STATUS_CHARGING && err > 0) ||
		     (st == POWER_SUPPLY_STATUS_DISCHARGING && err < 0))) {
			s64 corr = clamp_t(s64, div_s64(err, 120), -50LL, 50LL);

			pb->soc_milli += corr;
		} else if (err > 18000 || err < -18000) {
			/* Large drift safety catch-up (very gentle, max 0.3%/min) */
			s64 corr = clamp_t(s64, div_s64(err, 240), -25LL, 25LL);

			pb->soc_milli += corr;
		}
	}

	pb->soc_milli = clamp_t(s64, pb->soc_milli, 1000LL, 100000LL);

	/* 3. Strict monotonic, rate-limited integer SOC reporting (max +/-1% per 15-25s) */
	{
		int target = clamp((int)div_s64(pb->soc_milli + 500, 1000), 1, 100);
		s64 since_step_ms = ktime_ms_delta(now, pb->last_soc_step_time);

		if (st == POWER_SUPPLY_STATUS_FULL) {
			if (pb->reported_soc < 100 && since_step_ms >= 10000) {
				pb->reported_soc++;
				pb->last_soc_step_time = now;
			}
		} else if (st == POWER_SUPPLY_STATUS_CHARGING) {
			if (target > pb->reported_soc && since_step_ms >= 15000) {
				pb->reported_soc++;
				pb->last_soc_step_time = now;
			} else if (target < pb->reported_soc - 2 && ibat_ua > 100000 &&
				   since_step_ms >= 30000) {
				/* Net-discharging on weak 500mA USB under heavy load */
				pb->reported_soc--;
				pb->last_soc_step_time = now;
			}
		} else {
			s64 min_step = (pb->ocv_ema_uv < 3500000) ? 10000 : 25000;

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

static ssize_t qg_diag_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pmi632_batt *pb = dev_get_drvdata(dev);
	u8 r50[2] = {}, r80[2] = {}, r82[2] = {}, rc0[2] = {}, rc2[2] = {};
	unsigned int r1006 = 0, r1306 = 0;
	u16 v50, v80, vc0;
	s16 i82, ic2;
	ssize_t n;

	regmap_bulk_read(pb->regmap, PMI632_QG_S7_PON_OCV_REG, r50, 2);
	regmap_bulk_read(pb->regmap, PMI632_QG_S2_AVG_V_REG, r80, 2);
	regmap_bulk_read(pb->regmap, PMI632_QG_S2_AVG_I_REG, r82, 2);
	regmap_bulk_read(pb->regmap, PMI632_QG_LAST_ADC_V_REG, rc0, 2);
	regmap_bulk_read(pb->regmap, PMI632_QG_LAST_ADC_I_REG, rc2, 2);
	regmap_read(pb->regmap, PMI632_CHGR_STATUS1_REG, &r1006);
	regmap_read(pb->regmap, PMI632_USBIN_RT_STS_REG, &r1306);

	v50 = ((u16)r50[1] << 8) | r50[0];
	v80 = ((u16)r80[1] << 8) | r80[0];
	i82 = (s16)(((u16)r82[1] << 8) | r82[0]);
	vc0 = ((u16)rc0[1] << 8) | rc0[0];
	ic2 = (s16)(((u16)rc2[1] << 8) | rc2[0]);

	mutex_lock(&pb->lock);
	n = sysfs_emit(buf,
		"anchored=%d soc=%d soc_milli=%lld vbat=%d ibat=%d ocv_ema=%d st=%d usb=%d\n"
		"r1006=0x%02x r1306=0x%02x r4850=%u(%lluuv) r4880=%u(%lluuv) r4882=%d(%lldua) r48c0=%u(%lluuv) r48c2=%d(%lldua)\n",
		pb->gauge_anchored, pb->reported_soc, pb->soc_milli,
		pb->last_vbat_uv, pb->last_ibat_ua, pb->last_ocv_uv,
		pb->last_status, pb->last_usb_online,
		r1006, r1306,
		v50, div_u64((u64)v50 * PMI632_QG_V_UV_PER_LSB, 1000ULL),
		v80, div_u64((u64)v80 * PMI632_QG_V_UV_PER_LSB, 1000ULL),
		i82, div_s64((s64)i82 * PMI632_QG_I_UA_PER_LSB, 1000LL),
		vc0, div_u64((u64)vc0 * PMI632_QG_V_UV_PER_LSB, 1000ULL),
		ic2, div_s64((s64)ic2 * PMI632_QG_I_UA_PER_LSB, 1000LL));
	mutex_unlock(&pb->lock);
	return n;
}
static DEVICE_ATTR_RO(qg_diag);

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
		val->intval = 4435000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 3400000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = pb->last_ibat_ua;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = (int)PMI632_BATT_DESIGN_UAH;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = (int)PMI632_BATT_FULL_UAH;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = (int)div_s64(PMI632_BATT_FULL_UAH * pb->soc_milli, 100000LL);
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = 260;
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
	bool changed_usb, changed_batt, anchored;

	mutex_lock(&pb->lock);
	prev_usb = pb->last_usb_online;
	prev_st = pb->last_status;
	prev_soc = pb->reported_soc;
	pmi632_update_gauge_locked(pb);
	changed_usb = (pb->last_usb_online != prev_usb);
	changed_batt = changed_usb || (pb->last_status != prev_st) || (pb->reported_soc != prev_soc);
	anchored = pb->gauge_anchored;
	mutex_unlock(&pb->lock);

	if (changed_usb)
		power_supply_changed(pb->usb_psy);
	if (changed_batt)
		power_supply_changed(pb->batt_psy);

	schedule_delayed_work(&pb->poll_work,
			      msecs_to_jiffies(anchored ? PMI632_POLL_INTERVAL_MS : PMI632_INIT_POLL_MS));
}

static irqreturn_t pmi632_usbin_irq_handler(int irq, void *data)
{
	struct pmi632_batt *pb = data;
	int prev_usb, prev_st, prev_soc;
	bool changed_usb, changed_batt;

	/* Short settle so SMB5 CHGR_STATUS1 (0x1006) latches right after USBIN_RT_STS (0x1306) */
	msleep(20);

	mutex_lock(&pb->lock);
	prev_usb = pb->last_usb_online;
	prev_st = pb->last_status;
	prev_soc = pb->reported_soc;
	pmi632_update_gauge_locked(pb);
	changed_usb = (pb->last_usb_online != prev_usb);
	changed_batt = changed_usb || (pb->last_status != prev_st) || (pb->reported_soc != prev_soc);
	mutex_unlock(&pb->lock);

	if (changed_usb)
		power_supply_changed(pb->usb_psy);
	if (changed_batt)
		power_supply_changed(pb->batt_psy);

	/* Re-check once after 350ms in case charger transitions from NOT_CHARGING -> FAST_CHARGING */
	mod_delayed_work(system_wq, &pb->poll_work, msecs_to_jiffies(350));
	return IRQ_HANDLED;
}

static int oppo_pmi632_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct pmi632_batt *pb;
	int irq, ret;

	pb = devm_kzalloc(dev, sizeof(*pb), GFP_KERNEL);
	if (!pb)
		return -ENOMEM;

	pb->dev = dev;
	mutex_init(&pb->lock);
	pb->regmap = dev_get_regmap(dev->parent, NULL);
	if (!pb->regmap)
		return dev_err_probe(dev, -ENODEV, "Failed to get parent PMI632 regmap\n");

	mutex_lock(&pb->lock);
	pmi632_update_gauge_locked(pb);
	mutex_unlock(&pb->lock);

	cfg.drv_data = pb;
	cfg.fwnode = dev_fwnode(dev);

	pb->batt_psy = devm_power_supply_register(dev, &pmi632_batt_desc, &cfg);
	if (IS_ERR(pb->batt_psy))
		return dev_err_probe(dev, PTR_ERR(pb->batt_psy), "Failed to register battery psy\n");

	pb->usb_psy = devm_power_supply_register(dev, &pmi632_usb_desc, &cfg);
	if (IS_ERR(pb->usb_psy))
		return dev_err_probe(dev, PTR_ERR(pb->usb_psy), "Failed to register usb psy\n");

	platform_set_drvdata(pdev, pb);
	device_create_file(dev, &dev_attr_qg_diag);

	INIT_DELAYED_WORK(&pb->poll_work, pmi632_poll_work_fn);

	irq = platform_get_irq_byname_optional(pdev, "usbin-plugin");
	if (irq > 0) {
		ret = devm_request_threaded_irq(dev, irq, NULL, pmi632_usbin_irq_handler,
						IRQF_ONESHOT, "pmi632-usbin-plugin", pb);
		if (ret)
			dev_warn(dev, "Failed to request usbin-plugin IRQ %d: %d\n", irq, ret);
		else
			dev_info(dev, "PMI632 instant usbin-plugin IRQ %d registered\n", irq);
	}

	irq = platform_get_irq_byname_optional(pdev, "chg-state-change");
	if (irq > 0) {
		ret = devm_request_threaded_irq(dev, irq, NULL, pmi632_usbin_irq_handler,
						IRQF_ONESHOT, "pmi632-chg-state", pb);
		if (ret)
			dev_warn(dev, "Failed to request chg-state-change IRQ %d: %d\n", irq, ret);
	}

	schedule_delayed_work(&pb->poll_work,
			      msecs_to_jiffies(pb->gauge_anchored ? PMI632_POLL_INTERVAL_MS : PMI632_INIT_POLL_MS));

	return 0;
}

static void oppo_pmi632_battery_remove(struct platform_device *pdev)
{
	struct pmi632_batt *pb = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_qg_diag);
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
