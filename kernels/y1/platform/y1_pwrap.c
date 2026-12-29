// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) PMIC Wrapper (PWRAP @ 0x1000F000)
 * Provides a clean regmap bus for upstream mediatek,mt6323 MFD (regulators,
 * RTC, poweroff, keys, AUXADC, ISINK backlight, and audio codec).
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define PWRAP_WACS2_CMD    0x09c
#define PWRAP_WACS2_RDATA  0x0a0
#define PWRAP_WACS2_VLDCLR 0x0a4

struct y1_pwrap {
	void __iomem *base;
	struct regmap *regmap;
};

static int y1_pwrap_wait_fsm(struct y1_pwrap *w, u32 want_fsm, u32 *out_rdata)
{
	int tries;
	for (tries = 0; tries < 2000; tries++) {
		u32 r = readl(w->base + PWRAP_WACS2_RDATA);
		u32 fsm = (r >> 16) & 0x7;
		if (fsm == want_fsm) {
			if (out_rdata)
				*out_rdata = r;
			return 0;
		}
		udelay(10);
	}
	return -ETIMEDOUT;
}

static int y1_pwrap_reg_read(void *ctx, unsigned int reg, unsigned int *val)
{
	struct y1_pwrap *w = ctx;
	u32 r = 0;
	int ret;

	if (reg & 1)
		return -EINVAL;
	ret = y1_pwrap_wait_fsm(w, 0, NULL);
	if (ret)
		return ret;
	writel((reg >> 1) << 16, w->base + PWRAP_WACS2_CMD);
	ret = y1_pwrap_wait_fsm(w, 6, &r);
	if (ret)
		return ret;
	*val = r & 0xffff;
	writel(1, w->base + PWRAP_WACS2_VLDCLR);
	return y1_pwrap_wait_fsm(w, 0, NULL);
}

static int y1_pwrap_reg_write(void *ctx, unsigned int reg, unsigned int val)
{
	struct y1_pwrap *w = ctx;
	int ret;

	if (reg & 1)
		return -EINVAL;
	ret = y1_pwrap_wait_fsm(w, 0, NULL);
	if (ret)
		return ret;
	writel((1U << 31) | ((reg >> 1) << 16) | (val & 0xffff), w->base + PWRAP_WACS2_CMD);
	return y1_pwrap_wait_fsm(w, 0, NULL);
}

static const struct regmap_config y1_pwrap_regmap_cfg = {
	.reg_bits = 16,
	.val_bits = 16,
	.reg_stride = 2,
	.max_register = 0xffff,
	.reg_read = y1_pwrap_reg_read,
	.reg_write = y1_pwrap_reg_write,
};

static int y1_pwrap_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_pwrap *w;
	unsigned int cid = 0;
	int ret;

	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;

	w->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(w->base))
		return PTR_ERR(w->base);

	w->regmap = devm_regmap_init(dev, NULL, w, &y1_pwrap_regmap_cfg);
	if (IS_ERR(w->regmap))
		return PTR_ERR(w->regmap);

	ret = regmap_read(w->regmap, 0x0100, &cid);
	dev_info(dev, "MT6572 PWRAP ready (MT6323 CID=0x%04x, ret=%d)\n", cid, ret);
	{
		unsigned int s = 0, m = 0, h = 0, d = 0, mo = 0, y = 0;

		regmap_read(w->regmap, 0x800a, &s);
		regmap_read(w->regmap, 0x800c, &m);
		regmap_read(w->regmap, 0x800e, &h);
		regmap_read(w->regmap, 0x8010, &d);
		regmap_read(w->regmap, 0x8014, &mo);
		regmap_read(w->regmap, 0x8016, &y);
		dev_info(dev, "MT6323 RTC raw: %04u-%02u-%02u %02u:%02u:%02u (y=0x%x mo=0x%x d=0x%x)\n",
			 (y & 0x7f) + 1968, mo & 0xf, d & 0x1f, h & 0x1f, m & 0x3f, s & 0x3f,
			 y, mo, d);
	}

	platform_set_drvdata(pdev, w);
	return devm_of_platform_populate(dev);
}

static const struct of_device_id y1_pwrap_match[] = {
	{ .compatible = "innioasis,y1-pwrap" },
	{}
};

static struct platform_driver y1_pwrap_driver = {
	.probe = y1_pwrap_probe,
	.driver = {
		.name = "y1-pwrap",
		.of_match_table = y1_pwrap_match,
	},
};
builtin_platform_driver(y1_pwrap_driver);
