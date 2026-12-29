// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 MT6323 4-ISINK Extended-Range PWM Backlight Driver
 *
 * Exposes full 0..255 brightness range using both MT6323 ISINK current step
 * (CON2[14:12]: 0=4mA, 1=8mA, 2=12mA, 3=16mA, 4=20mA, 5=24mA) and PWM duty
 * (CON0[12:8]: 0..31 -> 1/32..32/32):
 *   0       : OFF
 *   1..15   : Ultra-dim (4 mA, duty 0..5)
 *   16..220 : Standard linear curve (8..16 mA, duty 0..31)
 *   221..255: High-brightness boost (20..24 mA, duty 24..31)
 */
#include <linux/backlight.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define MT6323_ISINK_EN_CTRL  0x356
#define MT6323_ISINK0_CON0    0x330
#define MT6323_ISINK0_CON2    0x334

struct y1_bl {
	struct regmap *map;
	struct mutex lock;
	unsigned int level;
};

static void y1_bl_map_level(unsigned int level, unsigned int *out_step, unsigned int *out_duty)
{
	/* Strictly monotonic brightness curve across MT6323 4-ISINK:
	 *   step 0..5 -> 4, 8, 12, 16, 20, 24 mA  (I_step = (step + 1) * 4 mA)
	 *   duty 0..31 -> (duty + 1) / 32 PWM
	 *   Effective current I_eff = (step + 1) * 4 * (duty + 1) / 32 mA
	 *     Min (step=0, duty=0):  0.125 mA  (1/8 mA)
	 *     Max (step=5, duty=31): 24.000 mA (192/8 mA)
	 *
	 * Map level 1..255 monotonically into target current in 1/8 mA units (1..192):
	 *   1..15   : ultra-dim 1..6   (0.125 .. 0.75 mA, step 0)
	 *   16..220 : smooth linear 7..128 (0.875 .. 16.0 mA)
	 *   221..255: high-brightness boost 129..192 (16.125 .. 24.0 mA)
	 * Pick the lowest step whose max current >= target_eighth_ma so effective
	 * current NEVER drops when crossing a current-step boundary. */
	unsigned int target_eighth_ma;
	unsigned int step, duty;

	if (level <= 15) {
		target_eighth_ma = 1 + ((level - 1) * 5) / 14; /* 1..6 */
	} else if (level <= 220) {
		target_eighth_ma = 7 + ((level - 16) * 121) / 204; /* 7..128 */
	} else {
		target_eighth_ma = 129 + ((level - 221) * 63) / 34; /* 129..192 */
	}

	/* Each step s has max current (s + 1) * 32 eighth-mA */
	step = (target_eighth_ma - 1) / 32;
	if (step > 5)
		step = 5;

	/* Effective current = (step + 1) * (duty + 1) eighth-mA.
	 * Solve for duty = round(target / (step + 1)) - 1. */
	duty = (target_eighth_ma + (step + 1) / 2) / (step + 1);
	if (duty > 0)
		duty -= 1;
	if (duty > 31)
		duty = 31;

	*out_step = step;
	*out_duty = duty;
}

static int y1_bl_update(struct backlight_device *bl)
{
	struct y1_bl *b = bl_get_data(bl);
	unsigned int i, level = backlight_get_brightness(bl);
	unsigned int step = 0, duty = 0;
	int ret;

	if (level > 255)
		level = 255;

	mutex_lock(&b->lock);
	if (level == 0) {
		ret = regmap_update_bits(b->map, MT6323_ISINK_EN_CTRL, 0x0f, 0);
	} else {
		y1_bl_map_level(level, &step, &duty);
		ret = 0;
		for (i = 0; i < 4; i++) {
			ret = regmap_update_bits(b->map, MT6323_ISINK0_CON2 + 8 * i,
						 0x7000, step << 12);
			if (ret)
				break;
			ret = regmap_update_bits(b->map, MT6323_ISINK0_CON0 + 8 * i,
						 0x1f00, duty << 8);
			if (ret)
				break;
		}
		if (!ret)
			ret = regmap_update_bits(b->map, MT6323_ISINK_EN_CTRL, 0x0f, 0x0f);
	}
	if (!ret)
		b->level = level;
	mutex_unlock(&b->lock);
	return ret;
}

static int y1_bl_get_brightness(struct backlight_device *bl)
{
	struct y1_bl *b = bl_get_data(bl);
	return b->level;
}

static const struct backlight_ops y1_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = y1_bl_update,
	.get_brightness = y1_bl_get_brightness,
};

static int y1_bl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regmap *map = dev_get_regmap(dev->parent, NULL);
	struct y1_bl *b;
	struct backlight_device *bl;
	struct backlight_properties props = { .type = BACKLIGHT_RAW };
	unsigned int en = 0;
	int ret;

	if (!map) {
		struct mt6397_chip *chip = dev_get_drvdata(dev->parent);
		if (chip && chip->regmap)
			map = chip->regmap;
	}
	if (!map)
		return -EPROBE_DEFER;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->map = map;
	mutex_init(&b->lock);

	ret = regmap_read(b->map, MT6323_ISINK_EN_CTRL, &en);
	if (ret)
		return ret;

	b->level = (en & 0x0f) ? 160 : 0;
	props.max_brightness = 255;
	props.brightness = b->level;
	bl = devm_backlight_device_register(dev, "y1-backlight", dev, b, &y1_bl_ops, &props);
	if (IS_ERR(bl))
		return PTR_ERR(bl);

	platform_set_drvdata(pdev, bl);
	dev_info(dev, "MT6323 ISINK extended backlight registered (0..255, step+duty)\n");
	return 0;
}

static const struct of_device_id y1_bl_match[] = {
	{ .compatible = "innioasis,y1-backlight" },
	{}
};

static struct platform_driver y1_bl_driver = {
	.probe = y1_bl_probe,
	.driver = {
		.name = "y1-backlight",
		.of_match_table = y1_bl_match,
	},
};
builtin_platform_driver(y1_bl_driver);
