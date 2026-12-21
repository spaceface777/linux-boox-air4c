// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025, Marc Lainez <marc.lainez@gmail.com>
 * Copyright (c) 2026, Val Packett <val@packett.cool>
 *
 * Qualcomm QGauge (QG) fuel gauge driver (PMI632, PM6150, ...).
 *
 * The QG hardware block provides battery voltage and current measurement
 * via FIFO-based sampling, open circuit voltage (OCV) measurement during
 * sleep states, and coulomb counting through V/I accumulators.
 *
 * This driver exposes battery state via the power_supply subsystem.
 * SOC is computed in-kernel using OCV-to-capacity lookup tables from
 * the monitored-battery simple-battery node.
 */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/devm-helpers.h>
#include <linux/errno.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/timekeeping.h>

/* Peripheral type register */
#define QG_PERPH_TYPE			0x04
#define QG_PERPH_TYPE_VALUE		0x0D

/* Peripheral subtype: current ADC full scale */
#define QG_PERPH_SUBTYPE		0x05
#define  QG_SUBTYPE_IBAT_10A		0x04

/* Status registers */
#define QG_STATUS1			0x08
#define  QG_STATUS1_BATT_PRESENT	BIT(0)

#define QG_STATUS2			0x09
#define  QG_STATUS2_GOOD_OCV		BIT(1)

#define QG_STATUS3			0x0A
#define  QG_STATUS3_FIFO_RT_COUNT	GENMASK(3, 0)

/* Data control */
#define QG_DATA_CTL1			0x41
#define  QG_DATA_CTL1_MASTER_HOLD	BIT(0)

#define QG_DATA_CTL2			0x42
#define  QG_DATA_CTL2_BURST_AVG_HOLD	BIT(0)

/*
 * S2 (awake) sampling: every FIFO entry averages 2^(NUM_OF_ACCUM + 1)
 * samples taken CTL3 * 10 ms apart; FIFO-done fires after FIFO_LENGTH + 1
 * entries, then the FIFO fills again from entry 0.
 */
#define QG_S2_NORMAL_MEAS_CTL2		0x51
#define  QG_S2_FIFO_LENGTH		GENMASK(5, 3)
#define  QG_S2_NUM_OF_ACCUM		GENMASK(2, 0)
#define QG_S2_NORMAL_MEAS_CTL3		0x52

/* OCV data registers (16-bit little-endian) */
#define QG_S7_PON_OCV_V		0x70
#define QG_S3_GOOD_OCV_V		0x74

/* S2 (normal-mode) running-average data registers */
#define QG_S2_NORMAL_AVG_V		0x80
#define QG_S2_NORMAL_AVG_I		0x82

/* FIFO data registers */
#define QG_V_FIFO0			0x90
#define QG_I_FIFO0			0xA0

/* Last ADC data registers */
#define QG_LAST_ADC_V			0xC0
#define QG_LAST_ADC_I			0xC2
#define QG_LAST_BURST_AVG_I		0xC6

/* Sentinel value indicating FIFO entry is not yet written */
#define QG_FIFO_RESET_VAL		0x8000

/* Maximum hardware FIFO depth */
#define QG_MAX_FIFO_LENGTH		8

/* SDAM (shared direct access memory) offsets */
#define QG_SDAM_VALID_OFFSET		0x46	/* 1-byte validity marker */
#define QG_SDAM_LEARNED_CAPACITY_OFFSET	0x68	/* 2-byte, mAh */

#define QG_OCV_STALE_SECS		180

/* Capacity is tracked in 0.01 % steps */
#define QG_CPCT_FULL			10000
/* Margin for the loaded-voltage bounds (table and temperature error) */
#define QG_BOUND_MARGIN_CPCT		100
/* Entries with less current than this give no voltage bound */
#define QG_BOUND_MIN_UA			50000
/* Re-read the FIFO this long after an entry is due */
#define QG_POLL_SLACK_MS		2000

struct qcom_qg {
	struct device *dev;
	struct regmap *regmap;
	unsigned int base;

	struct power_supply *psy;
	struct power_supply_battery_info *batt_info;

	struct iio_channel *batt_therm;
	struct nvmem_device *sdam;

	struct mutex lock; /* protects the burst hold sequence and the counter */

	/* nA per LSB of the current ADC; depends on the subtype */
	unsigned int ibat_na_per_lsb;

	/* Cached measurements (updated from IRQs and on-demand reads) */
	unsigned int vbat_uv;
	int ibat_ua;
	unsigned int ocv_uv;
	time64_t ocv_time;
	bool batt_present;

	/*
	 * State of charge: anchored to an OCV, then coulomb counted from the
	 * completed S2 FIFO entries (each the average of every sample over
	 * entry_ms), and kept within what the loaded voltage allows.
	 */
	struct delayed_work cc_work;
	int full_uah;
	s64 charge_uas;		/* remaining charge, uA * s */
	unsigned int fifo_len;
	unsigned int entry_ms;
	unsigned int fifo_next;	/* next FIFO entry to count */
	u64 fifo_progress_ms;	/* monotonic time the FIFO last advanced */
	int last_dis_ua;	/* last valid entry current, + = discharge */
	int last_capacity;
	bool cc_valid;
	bool full;
};

static inline unsigned int qg_raw_to_uv(u16 raw)
{
	return div_u64(194637ULL * raw, 1000);
}

/* Hardware convention: positive = discharge, negative = charge. */
static inline int qg_raw_to_dis_ua(struct qcom_qg *qg, s16 raw)
{
	return div_s64((s64)qg->ibat_na_per_lsb * raw, 1000);
}

/* Power supply class convention (ABI): positive = charge. */
static inline int qg_raw_to_ua(struct qcom_qg *qg, s16 raw)
{
	return -qg_raw_to_dis_ua(qg, raw);
}

static int qg_read16(struct qcom_qg *qg, unsigned int reg, u16 *val)
{
	int ret;
	__le16 raw;

	ret = regmap_bulk_read(qg->regmap, qg->base + reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = le16_to_cpu(raw);
	return 0;
}

static int qg_master_hold(struct qcom_qg *qg, bool hold)
{
	int ret;

	/* Clear first (required for 0->1 transition to latch) */
	ret = regmap_update_bits(qg->regmap, qg->base + QG_DATA_CTL1,
				 QG_DATA_CTL1_MASTER_HOLD, 0);
	if (ret)
		return ret;

	if (hold)
		ret = regmap_update_bits(qg->regmap, qg->base + QG_DATA_CTL1,
					 QG_DATA_CTL1_MASTER_HOLD,
					 QG_DATA_CTL1_MASTER_HOLD);

	return ret;
}

static int qg_read_battery_present(struct qcom_qg *qg, bool *present)
{
	unsigned int val;
	int ret;

	ret = regmap_read(qg->regmap, qg->base + QG_STATUS1, &val);
	if (ret)
		return ret;

	*present = !!(val & QG_STATUS1_BATT_PRESENT);
	return 0;
}

static int qg_read_vbat(struct qcom_qg *qg, unsigned int *vbat_uv)
{
	u16 raw;
	int ret;

	ret = qg_read16(qg, QG_LAST_ADC_V, &raw);
	if (ret)
		return ret;

	*vbat_uv = qg_raw_to_uv(raw);
	return 0;
}

static int qg_read_ibat(struct qcom_qg *qg, int *ibat_ua)
{
	u16 raw;
	int ret;

	guard(mutex)(&qg->lock);

	/* Hold the burst average register to get a coherent reading */
	ret = regmap_update_bits(qg->regmap, qg->base + QG_DATA_CTL2,
				 QG_DATA_CTL2_BURST_AVG_HOLD,
				 QG_DATA_CTL2_BURST_AVG_HOLD);
	if (ret)
		return ret;

	ret = qg_read16(qg, QG_LAST_BURST_AVG_I, &raw);

	/* Always release the hold, even if the read failed */
	regmap_update_bits(qg->regmap, qg->base + QG_DATA_CTL2,
			   QG_DATA_CTL2_BURST_AVG_HOLD, 0);

	if (ret)
		return ret;

	*ibat_ua = qg_raw_to_ua(qg, (s16)raw);
	return 0;
}

static int qg_read_ocv(struct qcom_qg *qg, unsigned int reg,
		       unsigned int *ocv_uv)
{
	u16 raw;
	int ret;

	ret = qg_read16(qg, reg, &raw);
	if (ret)
		return ret;

	*ocv_uv = qg_raw_to_uv(raw);
	return 0;
}

static int qg_read_temperature(struct qcom_qg *qg, int *temp_decidegc)
{
	int ret, val;

	lockdep_assert_not_held(&qg->lock);

	if (!qg->batt_therm)
		return -ENODEV;

	ret = iio_read_channel_processed(qg->batt_therm, &val);
	if (ret < 0)
		return ret;

	/* SPMI ADC5 bat_therm channel returns millidegrees */
	*temp_decidegc = DIV_ROUND_CLOSEST(val, 100);

	return 0;
}

static bool qg_ocv_valid(struct qcom_qg *qg)
{
	return qg->ocv_uv &&
	       ktime_get_seconds() - qg->ocv_time <= QG_OCV_STALE_SECS;
}

/* Whole degrees Celsius for the OCV tables; 25 without a thermistor. */
static int qg_table_temp(struct qcom_qg *qg)
{
	int temp_decidegc;

	if (qg_read_temperature(qg, &temp_decidegc))
		return 25;

	return temp_decidegc / 10;
}

/* OCV to capacity in 0.01 % steps, interpolated within the OCV table. */
static int qg_ocv_to_cpct(struct qcom_qg *qg, int ocv_uv, int temp)
{
	const struct power_supply_battery_ocv_table *t;
	int len, i, cpct;

	t = power_supply_find_ocv2cap_table(qg->batt_info, temp, &len);
	if (!t || len < 1)
		return -EINVAL;

	/* The table is ordered by descending OCV. */
	cpct = t[len - 1].capacity * 100;
	for (i = 0; i < len; i++) {
		if (ocv_uv < t[i].ocv)
			continue;
		if (i == 0)
			cpct = t[0].capacity * 100;
		else
			cpct = t[i].capacity * 100 +
			       div_s64((s64)(ocv_uv - t[i].ocv) *
				       (t[i - 1].capacity - t[i].capacity) * 100,
				       t[i - 1].ocv - t[i].ocv);
		break;
	}

	return clamp(cpct, 0, QG_CPCT_FULL);
}

static s64 qg_cpct_to_uas(struct qcom_qg *qg, int cpct)
{
	return div_s64((s64)qg->full_uah * 3600 * cpct, QG_CPCT_FULL);
}

static int qg_uas_to_cpct(struct qcom_qg *qg, s64 uas)
{
	s64 cpct = div64_s64(uas * QG_CPCT_FULL, (s64)qg->full_uah * 3600);

	return clamp_t(s64, cpct, 0, QG_CPCT_FULL);
}

static void qg_cc_set_cpct(struct qcom_qg *qg, int cpct)
{
	qg->charge_uas = qg_cpct_to_uas(qg, clamp(cpct, 0, QG_CPCT_FULL));
}

/* Anchor the counter to an open-circuit voltage. */
static void qg_cc_anchor(struct qcom_qg *qg, unsigned int ocv_uv, int temp)
{
	int cpct;

	lockdep_assert_held(&qg->lock);

	if (!qg->full_uah)
		return;

	cpct = qg_ocv_to_cpct(qg, ocv_uv, temp);
	if (cpct < 0)
		return;

	qg_cc_set_cpct(qg, cpct);
	qg->cc_valid = true;
	qg->full = false;

	dev_dbg(qg->dev, "SOC anchored at %d.%02d %% (OCV %u uV, %d C)\n",
		cpct / 100, cpct % 100, ocv_uv, temp);
}

/*
 * Count one completed FIFO entry: the average voltage and current over
 * entry_ms. Then apply what the voltage proves, whatever was counted:
 * - a loaded voltage is below the OCV while discharging and above it while
 *   charging, so the OCV table gives a floor or a ceiling for the SOC;
 * - below the design minimum under load the battery is empty;
 * - at the float voltage with the current under the termination current
 *   on a supply, the battery is full.
 */
static void qg_cc_count_entry(struct qcom_qg *qg, unsigned int idx,
			      int temp, bool supplied)
{
	struct power_supply_battery_info *info = qg->batt_info;
	u16 vraw, iraw;
	int dis_ua, v_uv, bound, cpct;
	bool valid;

	lockdep_assert_held(&qg->lock);

	valid = !qg_read16(qg, QG_V_FIFO0 + idx * 2, &vraw) &&
		!qg_read16(qg, QG_I_FIFO0 + idx * 2, &iraw) &&
		vraw != QG_FIFO_RESET_VAL && iraw != QG_FIFO_RESET_VAL;

	/* An unreadable entry is counted at the last known current. */
	dis_ua = valid ? qg_raw_to_dis_ua(qg, (s16)iraw) : qg->last_dis_ua;
	qg->charge_uas -= div_s64((s64)dis_ua * qg->entry_ms, 1000);
	qg->charge_uas = clamp_t(s64, qg->charge_uas, 0,
				 qg_cpct_to_uas(qg, QG_CPCT_FULL));
	if (!valid)
		return;

	qg->last_dis_ua = dis_ua;
	v_uv = qg_raw_to_uv(vraw);
	qg->vbat_uv = v_uv;

	if (dis_ua > QG_BOUND_MIN_UA)
		qg->full = false;

	if (info->voltage_min_design_uv > 0 &&
	    v_uv < info->voltage_min_design_uv) {
		qg->charge_uas = 0;
		return;
	}

	if (supplied && info->constant_charge_voltage_max_uv > 0 &&
	    info->charge_term_current_ua > 0 &&
	    v_uv >= info->constant_charge_voltage_max_uv - 50000 &&
	    abs(dis_ua) < info->charge_term_current_ua) {
		qg_cc_set_cpct(qg, QG_CPCT_FULL);
		qg->full = true;
		return;
	}

	bound = qg_ocv_to_cpct(qg, v_uv, temp);
	if (bound < 0)
		return;

	cpct = qg_uas_to_cpct(qg, qg->charge_uas);
	if (dis_ua > QG_BOUND_MIN_UA && cpct < bound - QG_BOUND_MARGIN_CPCT)
		qg_cc_set_cpct(qg, bound - QG_BOUND_MARGIN_CPCT);
	else if (dis_ua < -QG_BOUND_MIN_UA &&
		 cpct > bound + QG_BOUND_MARGIN_CPCT)
		qg_cc_set_cpct(qg, bound + QG_BOUND_MARGIN_CPCT);
}

/* Entries completed in the current FIFO cycle. */
static int qg_fifo_rt_count(struct qcom_qg *qg, unsigned int *count)
{
	unsigned int val;
	int ret;

	ret = regmap_read(qg->regmap, qg->base + QG_STATUS3, &val);
	if (ret)
		return ret;

	*count = min_t(unsigned int, FIELD_GET(QG_STATUS3_FIFO_RT_COUNT, val),
		       qg->fifo_len);
	return 0;
}

/*
 * Count every FIFO entry completed since the last call. The hardware
 * refills the FIFO from entry 0 after FIFO-done, so a count below the last
 * one means the rest of the previous cycle is still waiting in the upper
 * entries. FIFO-done and the poll (once per entry) both land here, so no
 * cycle can pass unseen while the system is awake.
 */
static void qg_cc_update(struct qcom_qg *qg)
{
	unsigned int rt, i;
	bool supplied;
	u64 now_ms;
	int temp;

	if (!qg->cc_valid)
		return;

	/* Outside the lock: ADC read and the supplier's properties. */
	temp = qg_table_temp(qg);
	supplied = power_supply_am_i_supplied(qg->psy) > 0;

	guard(mutex)(&qg->lock);

	if (qg_fifo_rt_count(qg, &rt))
		return;

	now_ms = ktime_get_ns() / NSEC_PER_MSEC;
	if (rt != qg->fifo_next) {
		qg->fifo_progress_ms = now_ms;
	} else if (now_ms - qg->fifo_progress_ms > 3ULL * qg->entry_ms) {
		/*
		 * Not expected: the FIFO refills by itself after FIFO-done.
		 * Releasing the master hold restarts it (as the downstream
		 * driver does); the stalled time is counted at the last
		 * known current.
		 */
		dev_warn_once(qg->dev, "FIFO stalled at %u, restarting\n", rt);
		qg->charge_uas -= div_s64((s64)qg->last_dis_ua *
					  (now_ms - qg->fifo_progress_ms), 1000);
		qg->charge_uas = clamp_t(s64, qg->charge_uas, 0,
					 qg_cpct_to_uas(qg, QG_CPCT_FULL));
		qg_master_hold(qg, true);
		qg_master_hold(qg, false);
		qg->fifo_next = 0;
		qg->fifo_progress_ms = now_ms;
		return;
	}

	if (rt < qg->fifo_next) {
		for (i = qg->fifo_next; i < qg->fifo_len; i++)
			qg_cc_count_entry(qg, i, temp, supplied);
		qg->fifo_next = 0;
	}

	for (i = qg->fifo_next; i < rt; i++)
		qg_cc_count_entry(qg, i, temp, supplied);
	qg->fifo_next = rt;
}

static int qg_cc_capacity(struct qcom_qg *qg)
{
	guard(mutex)(&qg->lock);

	return DIV_ROUND_CLOSEST(qg_uas_to_cpct(qg, qg->charge_uas), 100);
}

static void qg_cc_changed(struct qcom_qg *qg)
{
	int capacity;

	if (!qg->cc_valid) {
		power_supply_changed(qg->psy);
		return;
	}

	capacity = qg_cc_capacity(qg);
	if (capacity != qg->last_capacity) {
		qg->last_capacity = capacity;
		power_supply_changed(qg->psy);
	}
}

static void qg_cc_work(struct work_struct *work)
{
	struct qcom_qg *qg = container_of(to_delayed_work(work),
					  struct qcom_qg, cc_work);

	qg_cc_update(qg);
	qg_cc_changed(qg);

	queue_delayed_work(system_freezable_power_efficient_wq, &qg->cc_work,
			   msecs_to_jiffies(qg->entry_ms + QG_POLL_SLACK_MS));
}

/* Returns 1 when the hardware took a new good OCV. */
static int qg_update_ocv(struct qcom_qg *qg)
{
	unsigned int status2;
	unsigned int ocv_uv;
	int ret;

	lockdep_assert_held(&qg->lock);

	ret = regmap_read(qg->regmap, qg->base + QG_STATUS2, &status2);
	if (ret)
		return ret;

	/* Clear the sticky register by writing back */
	regmap_write(qg->regmap, qg->base + QG_STATUS2, 0);

	if (!(status2 & QG_STATUS2_GOOD_OCV))
		return 0;

	ret = qg_read_ocv(qg, QG_S3_GOOD_OCV_V, &ocv_uv);
	if (ret)
		return ret;

	qg->ocv_uv = ocv_uv;
	qg->ocv_time = ktime_get_seconds();

	return 1;
}

static int qg_get_capacity(struct qcom_qg *qg, int *capacity)
{
	int temp_decidegc;
	int cap, ret;

	if (!qg->batt_info)
		return -ENODATA;

	if (qg->cc_valid) {
		*capacity = qg_cc_capacity(qg);
		return 0;
	}

	/*
	 * Without OCV, it's impossible to calculate state-of-charge.
	 * Well, you could try, but you'd get *massive* load swings.
	 */
	if (!qg->ocv_uv)
		return -ENODATA;

	ret = qg_read_temperature(qg, &temp_decidegc);
	if (ret)
		temp_decidegc = 250; /* default 25.0 degC */

	/* The OCV tables are indexed by whole degrees Celsius. */
	cap = power_supply_batinfo_ocv2cap(qg->batt_info, qg->ocv_uv,
					   temp_decidegc / 10);
	if (cap < 0)
		return cap;

	*capacity = clamp(cap, 0, 100);

	return 0;
}

static int qg_get_charge_full(struct qcom_qg *qg, int *charge_uah)
{
	u8 valid;
	__le16 raw;
	int ret;

	if (!qg->sdam)
		return -ENODATA;

	ret = nvmem_device_read(qg->sdam, QG_SDAM_VALID_OFFSET, 1, &valid);
	if (ret < 0)
		return ret;
	if (ret != 1 || !valid)
		return -ENODATA;

	ret = nvmem_device_read(qg->sdam, QG_SDAM_LEARNED_CAPACITY_OFFSET,
				sizeof(raw), &raw);
	if (ret < 0)
		return ret;
	if (ret != sizeof(raw))
		return -EIO;

	/* 0 mAh means no full-charge learning cycle has completed yet */
	if (!le16_to_cpu(raw))
		return -ENODATA;

	*charge_uah = le16_to_cpu(raw) * 1000;

	return 0;
}

static int qg_get_health(struct qcom_qg *qg, int *health)
{
	struct power_supply_battery_info *info = qg->batt_info;
	int temp_decidegc;
	int ret;

	if (!qg->batt_present) {
		*health = POWER_SUPPLY_HEALTH_UNKNOWN;
		return 0;
	}

	if (info) {
		ret = qg_read_temperature(qg, &temp_decidegc);

		/* No thermistor is not a health fault */
		if (ret && ret != -ENODEV)
			return ret;

		if (!ret) {
			/* Unset thresholds stay 0; 0 degC is a valid reading. */
			if (info->temp_alert_max > 0 &&
			    temp_decidegc >= info->temp_alert_max) {
				*health = POWER_SUPPLY_HEALTH_HOT;
				return 0;
			}
			if (info->temp_alert_min > 0 &&
			    temp_decidegc <= info->temp_alert_min) {
				*health = POWER_SUPPLY_HEALTH_COLD;
				return 0;
			}
			if (info->temp_max > 0 &&
			    temp_decidegc >= info->temp_max) {
				*health = POWER_SUPPLY_HEALTH_WARM;
				return 0;
			}
			if (info->temp_min > 0 &&
			    temp_decidegc <= info->temp_min) {
				*health = POWER_SUPPLY_HEALTH_COOL;
				return 0;
			}
		}
	}

	*health = POWER_SUPPLY_HEALTH_GOOD;

	if (info && qg->vbat_uv) {
		if (qg->vbat_uv < info->voltage_min_design_uv)
			*health = POWER_SUPPLY_HEALTH_DEAD;
		/* CV charging sits slightly above float; as downstream's
		 * charger, only 40 mV over counts. */
		else if (qg->vbat_uv >= info->voltage_max_design_uv + 40000)
			*health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	}

	return 0;
}

/*
 * The FIFO is read without the master hold: releasing the hold restarts
 * the FIFOs and drops the samples of the entry in progress.
 */
static irqreturn_t qg_fifo_done_irq(int irq, void *data)
{
	struct qcom_qg *qg = data;

	qg_cc_update(qg);
	qg_cc_changed(qg);

	return IRQ_HANDLED;
}

/* Take a new good OCV, and re-anchor the SOC to it. */
static void qg_take_ocv(struct qcom_qg *qg)
{
	int temp = qg_table_temp(qg);
	unsigned int rt;

	scoped_guard(mutex, &qg->lock) {
		if (qg_update_ocv(qg) > 0)
			qg_cc_anchor(qg, qg->ocv_uv, temp);

		/* What the FIFO holds now predates the new state. */
		if (!qg_fifo_rt_count(qg, &rt)) {
			qg->fifo_next = rt;
			qg->fifo_progress_ms = ktime_get_ns() / NSEC_PER_MSEC;
		}
	}
}

static irqreturn_t qg_good_ocv_irq(int irq, void *data)
{
	struct qcom_qg *qg = data;

	qg_take_ocv(qg);
	qg->last_capacity = -1;
	qg_cc_changed(qg);

	return IRQ_HANDLED;
}

static irqreturn_t qg_batt_missing_irq(int irq, void *data)
{
	struct qcom_qg *qg = data;
	bool present;

	if (!qg_read_battery_present(qg, &present))
		qg->batt_present = present;

	power_supply_changed(qg->psy);

	return IRQ_HANDLED;
}

static int qg_get_property(struct power_supply *psy,
			   enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct qcom_qg *qg = power_supply_get_drvdata(psy);
	int ret;

	/*
	 * Not locking the mutex as we can't hold locks across the
	 * temperature ADC read. No writes here, should be fine.
	 */

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = qg->batt_present;
		return 0;

	case POWER_SUPPLY_PROP_STATUS:
		if (!qg->batt_present) {
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
			return 0;
		}
		ret = power_supply_am_i_supplied(psy);
		if (ret < 0 && ret != -ENODEV)
			return ret;
		if (ret > 0 && qg->full)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (ret > 0)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;

	case POWER_SUPPLY_PROP_HEALTH:
		return qg_get_health(qg, &val->intval);

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (!qg->batt_present)
			return -ENODATA;
		/* Refresh from last ADC register */
		ret = qg_read_vbat(qg, &qg->vbat_uv);
		if (ret)
			return ret;
		val->intval = qg->vbat_uv;
		return 0;

	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (!qg->batt_present)
			return -ENODATA;
		ret = qg_read_ibat(qg, &qg->ibat_ua);
		if (ret)
			return ret;
		val->intval = qg->ibat_ua;
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		if (!qg->batt_present)
			return -ENODATA;
		if (!qg_ocv_valid(qg))
			return -ENODATA;
		val->intval = qg->ocv_uv;
		return 0;

	case POWER_SUPPLY_PROP_CAPACITY:
		if (!qg->batt_present)
			return -ENODATA;
		return qg_get_capacity(qg, &val->intval);

	case POWER_SUPPLY_PROP_TEMP:
		if (!qg->batt_present)
			return -ENODATA;
		return qg_read_temperature(qg, &val->intval);

	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		if (!qg->batt_info)
			return -ENODATA;
		val->intval = qg->batt_info->voltage_max_design_uv;
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		if (!qg->batt_info)
			return -ENODATA;
		val->intval = qg->batt_info->voltage_min_design_uv;
		return 0;

	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (!qg->batt_info ||
		    qg->batt_info->charge_full_design_uah < 0)
			return -ENODATA;
		val->intval = qg->batt_info->charge_full_design_uah;
		return 0;

	case POWER_SUPPLY_PROP_CHARGE_FULL:
		return qg_get_charge_full(qg, &val->intval);

	case POWER_SUPPLY_PROP_CHARGE_NOW:
		if (!qg->batt_present || !qg->cc_valid)
			return -ENODATA;
		scoped_guard(mutex, &qg->lock)
			val->intval = div_s64(qg->charge_uas, 3600);
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_AVG: {
		u16 raw;

		if (!qg->batt_present)
			return -ENODATA;
		ret = qg_read16(qg, QG_S2_NORMAL_AVG_V, &raw);
		if (ret)
			return ret;
		val->intval = qg_raw_to_uv(raw);
		return 0;
	}

	case POWER_SUPPLY_PROP_CURRENT_AVG: {
		u16 raw;

		if (!qg->batt_present)
			return -ENODATA;
		ret = qg_read16(qg, QG_S2_NORMAL_AVG_I, &raw);
		if (ret)
			return ret;
		val->intval = qg_raw_to_ua(qg, (s16)raw);
		return 0;
	}

	default:
		return -EINVAL;
	}
}

static enum power_supply_property qg_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc qg_psy_desc = {
	.name = "qcom-qg",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = qg_properties,
	.num_properties = ARRAY_SIZE(qg_properties),
	.get_property = qg_get_property,
};

static int qg_get_optional_irq(struct qcom_qg *qg, struct platform_device *pdev,
			       const char *name, irq_handler_t handler)
{
	int irq, ret;

	irq = platform_get_irq_byname_optional(pdev, name);
	if (irq < 0)
		return irq;

	ret = devm_request_threaded_irq(qg->dev, irq, NULL, handler,
					IRQF_ONESHOT, name, qg);
	if (ret)
		return dev_err_probe(qg->dev, ret,
				     "Failed to request %s IRQ", name);

	return 0;
}

/*
 * Start the counter from the PON OCV, with the S2 sampling the hardware
 * runs (not reprogrammed here) and the learned capacity, else the design.
 * Without either the SOC stays the OCV lookup.
 */
static int qg_cc_init(struct qcom_qg *qg)
{
	struct power_supply_battery_info *info = qg->batt_info;
	unsigned int ctl2, ctl3, rt, ocv_uv = qg->ocv_uv;
	int full_uah, temp, ret;

	ret = regmap_read(qg->regmap, qg->base + QG_S2_NORMAL_MEAS_CTL2, &ctl2);
	if (ret)
		return ret;
	ret = regmap_read(qg->regmap, qg->base + QG_S2_NORMAL_MEAS_CTL3, &ctl3);
	if (ret)
		return ret;

	qg->fifo_len = FIELD_GET(QG_S2_FIFO_LENGTH, ctl2) + 1;
	qg->entry_ms = (1U << (FIELD_GET(QG_S2_NUM_OF_ACCUM, ctl2) + 1)) *
		       ctl3 * 10;
	if (!qg->entry_ms) {
		dev_warn(qg->dev, "S2 sampling off, no coulomb counting\n");
		return 0;
	}

	if (qg_get_charge_full(qg, &full_uah))
		full_uah = info->charge_full_design_uah;
	if (full_uah <= 0) {
		dev_warn(qg->dev, "No battery capacity, no coulomb counting\n");
		return 0;
	}
	qg->full_uah = full_uah;

	/* Unwritten (0x8000) or out of range: start from the loaded VBAT. */
	if (ocv_uv < 2500000 || ocv_uv > 4600000) {
		dev_warn(qg->dev, "PON OCV %u uV implausible, using VBAT %u uV\n",
			 ocv_uv, qg->vbat_uv);
		ocv_uv = qg->vbat_uv;
	}

	temp = qg_table_temp(qg);
	scoped_guard(mutex, &qg->lock) {
		qg_cc_anchor(qg, ocv_uv, temp);
		if (!qg_fifo_rt_count(qg, &rt))
			qg->fifo_next = rt;
		qg->fifo_progress_ms = ktime_get_ns() / NSEC_PER_MSEC;
	}
	if (!qg->cc_valid)
		return 0;

	qg->last_capacity = qg_cc_capacity(qg);
	dev_info(qg->dev,
		 "IBAT %s, FIFO %u x %u ms, %d mAh, OCV %u uV: %d %%\n",
		 qg->ibat_na_per_lsb == 305176 ? "10 A" : "5 A",
		 qg->fifo_len, qg->entry_ms, full_uah / 1000, ocv_uv,
		 qg->last_capacity);

	ret = devm_delayed_work_autocancel(qg->dev, &qg->cc_work, qg_cc_work);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_power_efficient_wq, &qg->cc_work,
			   msecs_to_jiffies(qg->entry_ms + QG_POLL_SLACK_MS));
	return 0;
}

static void qg_batt_info_cleanup(void *data)
{
	struct qcom_qg *qg = data;

	power_supply_put_battery_info(qg->psy, qg->batt_info);
}

static int qcom_qg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_qg *qg;
	struct power_supply_config psy_cfg = {};
	unsigned int perph_type, subtype;
	int ret;

	qg = devm_kzalloc(dev, sizeof(*qg), GFP_KERNEL);
	if (!qg)
		return -ENOMEM;

	qg->dev = dev;
	mutex_init(&qg->lock);

	qg->regmap = dev_get_regmap(dev->parent, NULL);
	if (!qg->regmap)
		return dev_err_probe(dev, -ENODEV,
				     "Failed to get parent regmap");

	ret = device_property_read_u32(dev, "reg", &qg->base);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read reg property");

	ret = regmap_read(qg->regmap, qg->base + QG_PERPH_TYPE, &perph_type);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read peripheral type");

	if (perph_type != QG_PERPH_TYPE_VALUE)
		return dev_err_probe(dev, -ENODEV,
				     "Unexpected peripheral type: 0x%02x",
				     perph_type);

	ret = regmap_read(qg->regmap, qg->base + QG_PERPH_SUBTYPE, &subtype);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read peripheral subtype");

	/* The 10 A current ADC has twice the step of the 5 A one. */
	qg->ibat_na_per_lsb = subtype == QG_SUBTYPE_IBAT_10A ? 305176 : 152588;

	ret = qg_read_battery_present(qg, &qg->batt_present);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read battery presence");

	ret = qg_read_ocv(qg, QG_S7_PON_OCV_V, &qg->ocv_uv);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read PON OCV");

	qg->ocv_time = ktime_get_seconds();

	ret = qg_read_vbat(qg, &qg->vbat_uv);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to read battery voltage");

	qg->batt_therm = devm_iio_channel_get(dev, "batt-therm");
	if (IS_ERR(qg->batt_therm)) {
		ret = PTR_ERR(qg->batt_therm);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_dbg(dev, "No batt-therm IIO channel: %d\n", ret);
		qg->batt_therm = NULL;
	}

	qg->sdam = devm_nvmem_device_get(dev, NULL);
	if (IS_ERR(qg->sdam)) {
		ret = PTR_ERR(qg->sdam);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_dbg(dev, "No SDAM nvmem device: %d\n", ret);
		qg->sdam = NULL;
	}

	psy_cfg.drv_data = qg;
	psy_cfg.fwnode = dev_fwnode(dev);

	qg->psy = devm_power_supply_register(dev, &qg_psy_desc, &psy_cfg);
	if (IS_ERR(qg->psy))
		return dev_err_probe(dev, PTR_ERR(qg->psy),
				     "Failed to register power supply");

	ret = power_supply_get_battery_info(qg->psy, &qg->batt_info);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get battery info");

	ret = devm_add_action_or_reset(dev, qg_batt_info_cleanup, qg);
	if (ret)
		return ret;

	ret = qg_cc_init(qg);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to start the SOC counter");

	ret = qg_get_optional_irq(qg, pdev, "fifo-done", qg_fifo_done_irq);
	if (ret && ret != -ENXIO)
		return ret;

	ret = qg_get_optional_irq(qg, pdev, "good-ocv", qg_good_ocv_irq);
	if (ret && ret != -ENXIO)
		return ret;

	ret = qg_get_optional_irq(qg, pdev, "batt-missing",
				  qg_batt_missing_irq);
	if (ret && ret != -ENXIO)
		return ret;

	platform_set_drvdata(pdev, qg);

	dev_dbg(dev, "QG: batt=%s OCV=%u uV VBAT=%u uV\n",
		qg->batt_present ? "present" : "absent",
		qg->ocv_uv, qg->vbat_uv);

	return 0;
}

static int qcom_qg_suspend(struct device *dev)
{
	struct qcom_qg *qg = dev_get_drvdata(dev);

	/*
	 * The QG hardware FSM will automatically transition to sleep
	 * states (S3) and measure OCV. Nothing special is needed here
	 * beyond ensuring we pick up the new OCV on resume.
	 */
	dev_dbg(qg->dev, "Suspending, last OCV=%u uV\n", qg->ocv_uv);

	return 0;
}

static int qcom_qg_resume(struct device *dev)
{
	struct qcom_qg *qg = dev_get_drvdata(dev);

	/*
	 * After resume, the hardware may have measured a good OCV during
	 * the sleep state: re-anchor the SOC to it. Sleep-time charge is
	 * not counted (the S3 current is below the 20 mA entry threshold).
	 * Also refresh the battery voltage.
	 */
	qg_take_ocv(qg);

	qg_read_vbat(qg, &qg->vbat_uv);
	qg->last_capacity = -1;
	if (qg->cc_valid)
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &qg->cc_work, 0);

	dev_dbg(qg->dev, "Resumed, OCV=%u uV VBAT=%u uV\n",
		qg->ocv_uv, qg->vbat_uv);

	power_supply_changed(qg->psy);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(qcom_qg_pm_ops,
				qcom_qg_suspend, qcom_qg_resume);

static const struct of_device_id qcom_qg_of_match[] = {
	{ .compatible = "qcom,pm6150-qg" },
	{ .compatible = "qcom,pm7250b-qg" },
	{ .compatible = "qcom,pmi632-qg" },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_qg_of_match);

static struct platform_driver qcom_qg_driver = {
	.driver = {
		.name = "qcom-qg",
		.of_match_table = qcom_qg_of_match,
		.pm = pm_sleep_ptr(&qcom_qg_pm_ops),
	},
	.probe = qcom_qg_probe,
};
module_platform_driver(qcom_qg_driver);

MODULE_DESCRIPTION("Qualcomm QGauge fuel gauge driver");
MODULE_AUTHOR("Marc Lainez <marc.lainez@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
