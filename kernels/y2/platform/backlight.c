// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y2 MT6323 4-ISINK Extended-Range PWM Backlight Driver (0..255)
 * Preserves Y2 system-idle restore, y2_backlight_dark(), and clean shutdown.
 */
#include <linux/backlight.h>
#include "system-idle.h"
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

static bool screen_dark;
bool y2_backlight_dark(void) { return READ_ONCE(screen_dark); }

struct y2_bl {
	struct regmap *map;
	struct mutex lock;
	unsigned int level;
};

static void y2_bl_map_level(unsigned int level, unsigned int *out_step, unsigned int *out_duty)
{
	if (level <= 15) {
		*out_step = 0;
		*out_duty = ((level - 1) * 5) / 14;
	} else if (level <= 220) {
		unsigned int rel = level - 16;
		if (rel < 68) {
			*out_step = 1;
			*out_duty = 4 + (rel * 27) / 67;
		} else if (rel < 136) {
			*out_step = 2;
			*out_duty = 8 + ((rel - 68) * 23) / 67;
		} else {
			*out_step = 3;
			*out_duty = 10 + ((rel - 136) * 21) / 68;
		}
	} else if (level < 240) {
		*out_step = 4;
		*out_duty = 26 + ((level - 221) * 5) / 18;
	} else {
		*out_step = 5;
		*out_duty = 24 + ((level - 240) * 7) / 15;
	}
	if (*out_step > 5)
		*out_step = 5;
	if (*out_duty > 31)
		*out_duty = 31;
}

static int y2_bl_update(struct backlight_device *bl)
{
	struct y2_bl *b = bl_get_data(bl);
	unsigned int i, level = backlight_get_brightness(bl);
	unsigned int step = 0, duty = 0;
	int ret;

	if (level > 255)
		level = 255;
	if (level) {
		ret = y2_system_idle_restore();
		if (ret)
			return ret;
	}

	mutex_lock(&b->lock);
	if (level == 0) {
		ret = regmap_update_bits(b->map, 0x356, 15, 0);
	} else {
		y2_bl_map_level(level, &step, &duty);
		ret = regmap_update_bits(b->map, 0x356, 15, 0);
		for (i = 0; !ret && i < 4; i++) {
			ret = regmap_update_bits(b->map, 0x334 + 8 * i, 0x7000, step << 12);
			if (!ret)
				ret = regmap_update_bits(b->map, 0x330 + 8 * i, 0x1f00, duty << 8);
		}
		if (!ret)
			ret = regmap_update_bits(b->map, 0x356, 15, 15);
	}
	if (!ret) {
		b->level = level;
		WRITE_ONCE(screen_dark, !level);
	}
	mutex_unlock(&b->lock);
	return ret;
}

static int y2_bl_read(struct backlight_device *bl)
{
	struct y2_bl *b = bl_get_data(bl);
	return b->level;
}

static const struct backlight_ops y2_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = y2_bl_update,
	.get_brightness = y2_bl_read,
};

static int y2_bl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6397_chip *chip = dev_get_drvdata(dev->parent);
	struct y2_bl *b;
	struct backlight_device *bl;
	struct backlight_properties props = { .type = BACKLIGHT_RAW };
	unsigned int en = 0;
	int ret;

	if (!chip || !chip->regmap)
		return -EPROBE_DEFER;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->map = chip->regmap;
	mutex_init(&b->lock);

	ret = regmap_read(b->map, 0x356, &en);
	if (ret)
		return ret;

	b->level = (en & 15) ? 160 : 0;
	props.max_brightness = 255;
	props.brightness = b->level;
	bl = devm_backlight_device_register(dev, "y2-backlight", dev, b, &y2_bl_ops, &props);
	if (IS_ERR(bl))
		return PTR_ERR(bl);
	platform_set_drvdata(pdev, bl);
	dev_info(dev, "Y2 MT6323 ISINK extended backlight registered (0..255, step+duty)\n");
	return 0;
}

static void y2_bl_shutdown(struct platform_device *pdev)
{
	struct backlight_device *bl = platform_get_drvdata(pdev);
	struct y2_bl *b = bl ? bl_get_data(bl) : NULL;
	if (!b)
		return;
	mutex_lock(&b->lock);
	if (regmap_update_bits(b->map, 0x356, 15, 0))
		dev_err(&pdev->dev, "shutdown: backlight sinks still on\n");
	else
		WRITE_ONCE(screen_dark, true);
	mutex_unlock(&b->lock);
}

static const struct of_device_id y2_bl_match[] = {
	{ .compatible = "innioasis,y2-backlight" },
	{}
};
static struct platform_driver y2_bl_driver = {
	.probe = y2_bl_probe,
	.shutdown = y2_bl_shutdown,
	.driver = {
		.name = "y2-backlight",
		.of_match_table = y2_bl_match,
	},
};
module_platform_driver(y2_bl_driver);
MODULE_LICENSE("GPL");
