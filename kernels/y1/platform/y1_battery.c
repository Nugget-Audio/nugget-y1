// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6323) Battery Fuel Gauge & Active Hardware Charger Driver
 *
 * Uses MT6323 AUXADC channel 7 (BATSNS, 4:1 divider, 15-bit 1.8V ref -> 7200mV FS)
 * with 4x oversampling, charge-current IR-drop compensation, EMA smoothing, and
 * monotonic rate-limited SOC so battery % never jumps on plug/unplug or jitters.
 *
 * Full MT6323 linear charger sequencer (CV/CC regulation, input/battery OVP,
 * CSDAC + CHR_EN, and 16s hardware charger watchdog petted every 2s).
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define MT6323_CHR_CON0        0x0000
#define MT6323_CHR_CON1        0x0002
#define MT6323_CHR_CON2        0x0004
#define MT6323_CHR_CON3        0x0006
#define MT6323_CHR_CON4        0x0008
#define MT6323_CHR_CON6        0x000c
#define MT6323_CHR_CON13       0x001a
#define MT6323_CHR_CON15       0x001e
#define MT6323_CHR_CON20       0x0028
#define MT6323_CHR_CON21       0x002a
#define MT6323_CHR_CON22       0x002c
#define MT6323_CHR_CON23       0x002e
#define MT6323_CHR_CON30       0x003c
#define MT6323_CHR_CON34       0x0044

#define MT6323_RG_VCDT_HV_EN   BIT(0)
#define MT6323_RG_CSDAC_EN     BIT(3)
#define MT6323_RG_CHR_EN       BIT(4)
#define MT6323_RGS_CHRDET      BIT(5)
#define MT6323_RGS_HV_DET      BIT(7)
#define MT6323_CHR_ENGINES     (MT6323_RG_CSDAC_EN | MT6323_RG_CHR_EN)

#define MT6323_AUXADC_BATSNS   0x0714
#define MT6323_AUXADC_ISENSE   0x0716
#define MT6323_AUXADC_HW_OCV   0x0724
#define MT6323_AUXADC_CON11    0x0758
#define MT6323_AUXADC_RQST0    0x076e

#define Y1_CS_SEL_450MA        0x000c
#define Y1_CS_SEL_800MA        0x0008
#define Y1_VBAT_FULL_MV        4180
#define Y1_OCV_FULL_MV         4070
#define Y1_VBAT_RECHARGE_MV    4000
#define Y1_VBAT_SAFETY_MV      4260
#define Y1_POLL_MS             2000
#define Y1_POLL_IDLE_MS        30000
#define Y1_IR_COMP_450MA_MV    90

extern void y1_usb_set_vbus_state(bool online) __weak;
#define Y1_IR_COMP_800MA_MV    160
#define Y1_SOC_STEP_MS         45000ULL
#define Y1_FULL_PROBE_MS       30000ULL

struct y1_battery {
	struct device *dev;
	struct regmap *map;
	struct mutex lock;
	struct power_supply *bat_psy;
	struct power_supply *usb_psy;
	struct delayed_work work;
	bool charge_enabled;
	bool fast_charge;
	bool active;
	bool full_latched;
	bool awake;
	bool last_online;
	bool was_active;
	bool sense_offset_valid;
	int last_status;
	int last_vbat_mv;
	int last_isense_mv;
	int sense_offset_mv;
	int smooth_ocv_mv;
	int soc_pct;
	u64 last_sample_ms;
	u64 last_soc_step_ms;
	u64 last_full_probe_ms;
};

static int y1_read_auxadc_mv_once_locked(struct y1_battery *b,
					 unsigned int reg, unsigned int ch_bit)
{
	unsigned int saved = 0, val = 0;
	int ret, tries;

	ret = regmap_read(b->map, MT6323_AUXADC_CON11, &saved);
	if (ret)
		return -EIO;
	regmap_update_bits(b->map, MT6323_AUXADC_CON11, BIT(4), BIT(4));
	regmap_update_bits(b->map, MT6323_AUXADC_RQST0, ch_bit, 0);
	regmap_update_bits(b->map, MT6323_AUXADC_RQST0, ch_bit, ch_bit);
	usleep_range(800, 1200);
	for (tries = 0; tries < 20; tries++) {
		ret = regmap_read(b->map, reg, &val);
		if (!ret && (val & BIT(15)))
			break;
		usleep_range(500, 900);
	}
	regmap_update_bits(b->map, MT6323_AUXADC_CON11, BIT(4), saved & BIT(4));
	if (ret || !(val & BIT(15)))
		return -EIO;
	return (int)(((u64)(val & 0x7fff) * 7200ULL) >> 15);
}

static int y1_read_hw_ocv_mv_locked(struct y1_battery *b)
{
	unsigned int val = 0;
	int mv;

	if (regmap_read(b->map, MT6323_AUXADC_HW_OCV, &val))
		return 0;
	if (!(val & BIT(15)))
		return 0;
	mv = (int)(((u64)(val & 0x7fff) * 7200ULL) >> 15) + 8;
	return (mv >= 3000 && mv <= 4400) ? mv : 0;
}

static int y1_read_vbat_mv_locked(struct y1_battery *b)
{
	int sum = 0, good = 0, i;

	for (i = 0; i < 4; i++) {
		int mv = y1_read_auxadc_mv_once_locked(b, MT6323_AUXADC_BATSNS, BIT(7));
		if (mv >= 2500 && mv <= 4600) {
			sum += mv;
			good++;
		}
	}
	if (!good)
		return b->last_vbat_mv ? b->last_vbat_mv : 3800;
	b->last_vbat_mv = sum / good;
	return b->last_vbat_mv;
}

static int y1_read_isense_mv_locked(struct y1_battery *b)
{
	int sum = 0, good = 0, i;

	for (i = 0; i < 2; i++) {
		int mv = y1_read_auxadc_mv_once_locked(b, MT6323_AUXADC_ISENSE, BIT(6));
		if (mv >= 2500 && mv <= 4800) {
			sum += mv;
			good++;
		}
	}
	if (!good)
		return -EIO;
	b->last_isense_mv = sum / good;
	return b->last_isense_mv;
}

/* Calibrated MT6323 25 C Li-Po OCV-to-SOC table (5% steps, 100% at 4100 mV rest) */
static int y1_vbat_to_pct(int mv)
{
	static const struct { int mv; int pct; } lut[] = {
		{ 4100, 100 }, { 4079, 95 }, { 4032, 90 }, { 3981, 85 },
		{ 3943, 80 },  { 3905, 75 }, { 3871, 70 }, { 3842, 65 },
		{ 3820, 60 },  { 3806, 55 }, { 3779, 50 }, { 3755, 45 },
		{ 3711, 40 },  { 3674, 35 }, { 3647, 30 }, { 3622, 25 },
		{ 3590, 20 },  { 3557, 15 }, { 3514, 10 }, { 3471, 5 },
		{ 3400, 0 },
	};
	unsigned int i;

	if (mv >= lut[0].mv)
		return 100;
	for (i = 0; i < ARRAY_SIZE(lut) - 1; i++) {
		if (mv >= lut[i + 1].mv) {
			int dv = lut[i].mv - lut[i + 1].mv;
			int dp = lut[i].pct - lut[i + 1].pct;
			return lut[i + 1].pct + ((mv - lut[i + 1].mv) * dp + dv / 2) / dv;
		}
	}
	return 0;
}

static void y1_update_soc_locked(struct y1_battery *b, int vbat_mv, bool online)
{
	int isense_mv = online ? y1_read_isense_mv_locked(b) : -EIO;
	int ir_comp = 0;
	int ocv_mv;
	int target_pct;
	u64 now_ms = ktime_to_ms(ktime_get_boottime());

	if (!online) {
		b->sense_offset_valid = false;
	} else if (!b->active && isense_mv > 0) {
		int drop = isense_mv - vbat_mv;
		b->sense_offset_mv = b->sense_offset_valid ?
			(b->sense_offset_mv * 3 + drop) / 4 : drop;
		b->sense_offset_valid = true;
	}

	if (b->active) {
		if (isense_mv > 0) {
			/* R_sense (~200 mOhm) ~ R_bat (~200 mOhm): net ISENSE-BATSNS
			 * drop tracks actual CC/CV taper IR drop dynamically. */
			int net_drop = isense_mv - vbat_mv -
				       (b->sense_offset_valid ? b->sense_offset_mv : 0);
			ir_comp = clamp(net_drop, 0, 200);
		} else {
			ir_comp = b->fast_charge ? Y1_IR_COMP_800MA_MV : Y1_IR_COMP_450MA_MV;
		}
	}
	ocv_mv = vbat_mv - ir_comp;

	if (b->smooth_ocv_mv <= 0) {
		b->smooth_ocv_mv = ocv_mv;
		b->soc_pct = y1_vbat_to_pct(ocv_mv);
		b->last_sample_ms = now_ms;
		b->last_soc_step_ms = now_ms;
		b->was_active = b->active;
		return;
	}

	/* On charger state transition, blend quickly so charging/discharging offset doesn't linger */
	if (b->active != b->was_active) {
		b->smooth_ocv_mv = (b->smooth_ocv_mv + ocv_mv) / 2;
		b->was_active = b->active;
	} else {
		/* Time-aware EMA (tau = 30s) consistent across 2s USB poll, 30s idle poll, and resume */
		u32 dt_ms = (now_ms > b->last_sample_ms)
			    ? (u32)min_t(u64, now_ms - b->last_sample_ms, 300000ULL)
			    : 1000U;
		int dt_s = clamp((int)((dt_ms + 500U) / 1000U), 1, 300);
		b->smooth_ocv_mv += ((ocv_mv - b->smooth_ocv_mv) * dt_s) / (30 + dt_s);
	}
	b->last_sample_ms = now_ms;

	target_pct = b->full_latched ? 100 : y1_vbat_to_pct(b->smooth_ocv_mv);

	if (now_ms - b->last_soc_step_ms < Y1_SOC_STEP_MS)
		return;

	{
		u32 elapsed = (u32)min_t(u64, now_ms - b->last_soc_step_ms,
					 Y1_SOC_STEP_MS * 15ULL);
		int max_steps = clamp((int)(elapsed / (u32)Y1_SOC_STEP_MS), 1, 15);

		if (b->full_latched) {
			if (b->soc_pct < 100) {
				b->soc_pct = min(100, b->soc_pct + max_steps);
				b->last_soc_step_ms = now_ms;
			}
			return;
		}

		if (b->active) {
			/* Monotonic upward only while actively charging */
			if (target_pct > b->soc_pct && b->soc_pct < 99) {
				int delta = min(target_pct - b->soc_pct, max_steps);
				b->soc_pct = min(99, b->soc_pct + delta);
				b->last_soc_step_ms = now_ms;
			}
		} else if (!online) {
			/* Monotonic downward only while discharging on battery */
			if (target_pct < b->soc_pct && b->soc_pct > 0) {
				int delta = min(b->soc_pct - target_pct, max_steps);
				b->soc_pct = max(0, b->soc_pct - delta);
				b->last_soc_step_ms = now_ms;
			}
		}
	}
}

static bool y1_usb_online_locked(struct y1_battery *b)
{
	unsigned int val = 0;
	if (regmap_read(b->map, MT6323_CHR_CON0, &val))
		return false;
	return !!(val & MT6323_RGS_CHRDET);
}

static void y1_set_awake_locked(struct y1_battery *b, bool awake)
{
	if (b->awake == awake)
		return;
	b->awake = awake;
	if (awake)
		pm_stay_awake(b->dev);
	else
		pm_relax(b->dev);
}

static void y1_charger_pet_wdt_locked(struct y1_battery *b)
{
	regmap_write_bits(b->map, MT6323_CHR_CON13, 0x011f, 0x0112);
	regmap_write_bits(b->map, MT6323_CHR_CON15, 0x0003, 0x0003);
}

static void y1_charger_stop_locked(struct y1_battery *b)
{
	regmap_write_bits(b->map, MT6323_CHR_CON0, MT6323_CHR_ENGINES, 0);
	regmap_update_bits(b->map, MT6323_CHR_CON13, 0x001f, 0);
	regmap_update_bits(b->map, MT6323_CHR_CON15, 0x0003, 0);
	regmap_update_bits(b->map, MT6323_CHR_CON23, 0x0040, 0);
	b->active = false;
	y1_set_awake_locked(b, false);
}

static bool y1_charger_has_fault_locked(struct y1_battery *b, int vbat_mv)
{
	unsigned int con0 = 0, ov = 0, thr = 0;

	if (vbat_mv >= Y1_VBAT_SAFETY_MV)
		return true;
	if (regmap_read(b->map, MT6323_CHR_CON0, &con0))
		return true;
	if (regmap_read(b->map, MT6323_CHR_CON6, &ov))
		return true;
	if (regmap_read(b->map, MT6323_CHR_CON34, &thr))
		return true;
	if ((con0 & MT6323_RGS_HV_DET) || (ov & BIT(6)) || (thr & 0x0700))
		return true;
	return false;
}

static void y1_charger_start_locked(struct y1_battery *b)
{
	unsigned int cs_sel = b->fast_charge ? Y1_CS_SEL_800MA : Y1_CS_SEL_450MA;

	regmap_write_bits(b->map, MT6323_CHR_CON0, MT6323_CHR_ENGINES, 0);

	regmap_update_bits(b->map, MT6323_CHR_CON0, MT6323_RG_VCDT_HV_EN, MT6323_RG_VCDT_HV_EN);
	regmap_update_bits(b->map, MT6323_CHR_CON1, 0x00f0, 0x00b0);
	regmap_update_bits(b->map, MT6323_CHR_CON30, 0x0020, 0x0020);
	regmap_update_bits(b->map, MT6323_CHR_CON6, 0x000f, 0x0003);

	regmap_update_bits(b->map, MT6323_CHR_CON4, 0x000f, cs_sel);
	regmap_update_bits(b->map, MT6323_CHR_CON3, 0x001f, 30);
	regmap_update_bits(b->map, MT6323_CHR_CON20, 0x0077, 0x0021);
	regmap_update_bits(b->map, MT6323_CHR_CON21, 0x0077, 0x0014);
	regmap_update_bits(b->map, MT6323_CHR_CON22, 0x003f, 0x0001);
	regmap_update_bits(b->map, MT6323_CHR_CON23, 0x00c4, 0x00c4);
	regmap_update_bits(b->map, MT6323_CHR_CON2, 0x000a, 0x000a);

	y1_charger_pet_wdt_locked(b);

	regmap_write_bits(b->map, MT6323_CHR_CON0, MT6323_RG_CSDAC_EN, MT6323_RG_CSDAC_EN);
	regmap_write_bits(b->map, MT6323_CHR_CON0, MT6323_RG_CHR_EN, MT6323_RG_CHR_EN);

	b->active = true;
	y1_set_awake_locked(b, true);
}

static void y1_charger_step_locked(struct y1_battery *b)
{
	bool online = y1_usb_online_locked(b);
	int vbat = y1_read_vbat_mv_locked(b);
	int new_status;
	int prev_soc = b->soc_pct;
	bool full_probe = false;

	/* Sample SOC BEFORE toggling charger on/off so plug-in baseline is clean OCV */
	y1_update_soc_locked(b, vbat, online);

	if (!online) {
		if (b->active)
			y1_charger_stop_locked(b);
		b->full_latched = false;
		new_status = POWER_SUPPLY_STATUS_DISCHARGING;
		goto done;
	}

	if (y1_charger_has_fault_locked(b, vbat)) {
		if (b->active) {
			dev_warn_ratelimited(b->dev, "charger fault at %d mV, stopping\n", vbat);
			y1_charger_stop_locked(b);
		}
		new_status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		goto done;
	}

	if (!b->charge_enabled) {
		if (b->active)
			y1_charger_stop_locked(b);
		new_status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		goto done;
	}

	if (b->full_latched) {
		if (vbat < Y1_VBAT_RECHARGE_MV)
			b->full_latched = false;
	} else if (b->active && vbat >= Y1_VBAT_FULL_MV) {
		u64 now_ms = ktime_to_ms(ktime_get_boottime());

		if (now_ms - b->last_full_probe_ms >= Y1_FULL_PROBE_MS) {
			int rest_mv;

			b->last_full_probe_ms = now_ms;
			y1_charger_stop_locked(b);
			usleep_range(90000, 110000);
			rest_mv = y1_read_vbat_mv_locked(b);
			full_probe = true;
			if (rest_mv >= Y1_OCV_FULL_MV) {
				b->full_latched = true;
				b->smooth_ocv_mv = rest_mv;
				b->soc_pct = 100;
				b->last_soc_step_ms = now_ms;
				new_status = POWER_SUPPLY_STATUS_FULL;
				dev_info(b->dev,
					 "battery full (rest %d mV, soc=100%%)\n",
					 rest_mv);
				goto done;
			} else if (rest_mv > 3000) {
				/* Feed true zero-charge-current rest reading into OCV filter */
				b->smooth_ocv_mv = (b->smooth_ocv_mv + rest_mv) / 2;
			}
		}
	}

	if (b->full_latched) {
		new_status = POWER_SUPPLY_STATUS_FULL;
		goto done;
	}

	if (!b->active) {
		y1_charger_start_locked(b);
		if (!full_probe)
			dev_info(b->dev, "charging started (%s, %d mV, soc=%d%%)\n",
				 b->fast_charge ? "800mA" : "450mA", vbat, b->soc_pct);
	} else {
		unsigned int con0 = 0;
		if (!regmap_read(b->map, MT6323_CHR_CON0, &con0) &&
		    (con0 & MT6323_CHR_ENGINES) != MT6323_CHR_ENGINES) {
			y1_charger_start_locked(b);
		} else {
			y1_charger_pet_wdt_locked(b);
		}
	}
	new_status = POWER_SUPPLY_STATUS_CHARGING;

done:
	if (online != b->last_online) {
		b->last_online = online;
		if (b->usb_psy)
			power_supply_changed(b->usb_psy);
		if (y1_usb_set_vbus_state)
			y1_usb_set_vbus_state(online);
	}
	if (new_status != b->last_status || b->soc_pct != prev_soc) {
		b->last_status = new_status;
		if (b->bat_psy)
			power_supply_changed(b->bat_psy);
	}
}

static void y1_charger_work(struct work_struct *work)
{
	struct y1_battery *b = container_of(to_delayed_work(work), struct y1_battery, work);
	bool online;

	mutex_lock(&b->lock);
	y1_charger_step_locked(b);
	online = b->last_online;
	mutex_unlock(&b->lock);

	/* Pet MT6323 hardware charger watchdog every 2s while USB/charging;
	 * relax to 30s (timer-coalesced on power-efficient wq) on battery. */
	queue_delayed_work(system_power_efficient_wq, &b->work,
			   online ? msecs_to_jiffies(Y1_POLL_MS) :
				    round_jiffies_relative(msecs_to_jiffies(Y1_POLL_IDLE_MS)));
}

static enum power_supply_property y1_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

static int y1_bat_get_prop(struct power_supply *psy, enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct y1_battery *b = power_supply_get_drvdata(psy);

	mutex_lock(&b->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = (b->last_vbat_mv ? b->last_vbat_mv : 3800) * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = b->soc_pct;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = b->last_status;
		break;
	default:
		mutex_unlock(&b->lock);
		return -EINVAL;
	}
	mutex_unlock(&b->lock);
	return 0;
}

static const struct power_supply_desc y1_bat_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = y1_bat_props,
	.num_properties = ARRAY_SIZE(y1_bat_props),
	.get_property = y1_bat_get_prop,
};

static enum power_supply_property y1_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static int y1_usb_get_prop(struct power_supply *psy, enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct y1_battery *b = power_supply_get_drvdata(psy);
	if (psp != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	mutex_lock(&b->lock);
	val->intval = y1_usb_online_locked(b) ? 1 : 0;
	mutex_unlock(&b->lock);
	return 0;
}

static const struct power_supply_desc y1_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = y1_usb_props,
	.num_properties = ARRAY_SIZE(y1_usb_props),
	.get_property = y1_usb_get_prop,
};

static ssize_t fast_charge_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct y1_battery *b = power_supply_get_drvdata(psy);
	bool en;
	if (kstrtobool(buf, &en))
		return -EINVAL;
	mutex_lock(&b->lock);
	b->fast_charge = en;
	if (b->active) {
		regmap_update_bits(b->map, MT6323_CHR_CON4, 0x000f,
				   en ? Y1_CS_SEL_800MA : Y1_CS_SEL_450MA);
	}
	mutex_unlock(&b->lock);
	return count;
}
static DEVICE_ATTR_WO(fast_charge);

static ssize_t charge_enable_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct y1_battery *b = power_supply_get_drvdata(psy);
	bool en;
	if (kstrtobool(buf, &en))
		return -EINVAL;
	mutex_lock(&b->lock);
	b->charge_enabled = en;
	y1_charger_step_locked(b);
	mutex_unlock(&b->lock);
	return count;
}
static DEVICE_ATTR_WO(charge_enable);

static struct attribute *y1_bat_attrs[] = {
	&dev_attr_fast_charge.attr,
	&dev_attr_charge_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(y1_bat);

static int y1_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct y1_battery *b;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->dev = dev;
	b->map = dev_get_regmap(dev->parent, NULL);
	if (!b->map)
		return -EPROBE_DEFER;
	mutex_init(&b->lock);
	b->charge_enabled = true;
	b->fast_charge = false;
	b->last_status = POWER_SUPPLY_STATUS_DISCHARGING;
	platform_set_drvdata(pdev, b);
	device_init_wakeup(dev, true);
	INIT_DELAYED_WORK(&b->work, y1_charger_work);

	cfg.drv_data = b;
	cfg.attr_grp = y1_bat_groups;
	b->bat_psy = devm_power_supply_register(dev, &y1_bat_desc, &cfg);
	if (IS_ERR(b->bat_psy))
		return PTR_ERR(b->bat_psy);
	cfg.attr_grp = NULL;
	b->usb_psy = devm_power_supply_register(dev, &y1_usb_desc, &cfg);
	if (IS_ERR(b->usb_psy))
		return PTR_ERR(b->usb_psy);

	mutex_lock(&b->lock);
	/* Ensure charger is off for 10ms on probe; prefer MT6323 pre-boot HW OCV latch
	 * (0x0724) over loaded boot voltage so initial SOC isn't dragged down by boot sag. */
	y1_charger_stop_locked(b);
	usleep_range(8000, 12000);
	{
		int hw_ocv = y1_read_hw_ocv_mv_locked(b);
		int live_vbat = y1_read_vbat_mv_locked(b);
		if (hw_ocv > 0 && abs(hw_ocv - live_vbat) <= 250) {
			b->smooth_ocv_mv = hw_ocv;
			b->soc_pct = y1_vbat_to_pct(hw_ocv);
			b->last_sample_ms = ktime_to_ms(ktime_get_boottime());
			b->last_soc_step_ms = b->last_sample_ms;
		}
	}
	y1_charger_step_locked(b);
	mutex_unlock(&b->lock);

	queue_delayed_work(system_power_efficient_wq, &b->work,
			   msecs_to_jiffies(Y1_POLL_MS));
	dev_info(dev, "MT6323 charger ready: %d mV (OCV %d mV, %d%%), usb=%d, active=%d\n",
		 b->last_vbat_mv, b->smooth_ocv_mv, b->soc_pct, b->last_online, b->active);
	return 0;
}

static void y1_battery_shutdown(struct platform_device *pdev)
{
	struct y1_battery *b = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&b->work);
	mutex_lock(&b->lock);
	y1_charger_stop_locked(b);
	mutex_unlock(&b->lock);
}

static int y1_battery_suspend(struct device *dev)
{
	struct y1_battery *b = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&b->work);
	return 0;
}

static int y1_battery_resume(struct device *dev)
{
	struct y1_battery *b = dev_get_drvdata(dev);

	queue_delayed_work(system_power_efficient_wq, &b->work,
			   msecs_to_jiffies(200));
	return 0;
}

static const struct dev_pm_ops y1_battery_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(y1_battery_suspend, y1_battery_resume)
};

static const struct of_device_id y1_battery_match[] = {
	{ .compatible = "innioasis,y1-battery" },
	{}
};

static struct platform_driver y1_battery_driver = {
	.probe = y1_battery_probe,
	.shutdown = y1_battery_shutdown,
	.driver = {
		.name = "y1-battery",
		.of_match_table = y1_battery_match,
		.pm = pm_sleep_ptr(&y1_battery_pm_ops),
	},
};
builtin_platform_driver(y1_battery_driver);
