// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Common Clock Framework (CCF) Provider
 * Controls TOPCKGEN (0x10000000) CLK_GATING_CTRL0/1 SET/CLR registers.
 */
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include "y1_clocks.h"

#define MT6572_CG0_STA   0x0020
#define MT6572_CG1_STA   0x0024
#define MT6572_CG0_SET   0x0050
#define MT6572_CG1_SET   0x0054
#define MT6572_CG0_CLR   0x0080
#define MT6572_CG1_CLR   0x0084

struct y1_clk_gate {
	struct clk_hw hw;
	void __iomem *base;
	u16 sta_off;
	u16 set_off;
	u16 clr_off;
	u8 bit;
	unsigned long rate;
	spinlock_t *lock;
};

struct y1_clk_def {
	const char *name;
	u16 sta_off;
	u16 set_off;
	u16 clr_off;
	u8 bit;
	unsigned long rate;
};

static const struct y1_clk_def y1_clk_defs[Y1_CLK_COUNT] = {
	[Y1_CLK_MSDC0]    = { "y1_msdc0",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 17, 26000000 },
	[Y1_CLK_MSDC1]    = { "y1_msdc1",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 18, 26000000 },
	[Y1_CLK_USB0]     = { "y1_usb0",     MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 13, 48000000 },
	[Y1_CLK_I2C0]     = { "y1_i2c0",     MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 3,  26000000 },
	[Y1_CLK_I2C1]     = { "y1_i2c1",     MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 4,  26000000 },
	[Y1_CLK_APDMA]    = { "y1_apdma",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 2,  26000000 },
	[Y1_CLK_UART0]    = { "y1_uart0",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 10, 26000000 },
	[Y1_CLK_UART1]    = { "y1_uart1",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 11, 26000000 },
	[Y1_CLK_AUDIO]    = { "y1_audio",    MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 25, 26000000 },
	[Y1_CLK_PWRAP]    = { "y1_pwrap",    0,              0,              0,              0,  26000000 },
	[Y1_CLK_KP]       = { "y1_kp",       0,              0,              0,              0,  32768 },
	[Y1_CLK_MSDC_SRC] = { "y1_msdc_src", 0,              0,              0,              0,  50000000 },
	[Y1_CLK_MFG]      = { "y1_mfg",      MT6572_CG0_STA, MT6572_CG0_SET, MT6572_CG0_CLR, 27, 299000000 },
	[Y1_CLK_BTIF]     = { "y1_btif",     MT6572_CG1_STA, MT6572_CG1_SET, MT6572_CG1_CLR, 12, 26000000 },
	[Y1_CLK_CONNMCU]  = { "y1_connmcu",  0,              0,              0,              0,  26000000 },
};

static inline struct y1_clk_gate *to_y1_gate(struct clk_hw *hw)
{
	return container_of(hw, struct y1_clk_gate, hw);
}

static int y1_gate_enable(struct clk_hw *hw)
{
	struct y1_clk_gate *g = to_y1_gate(hw);
	unsigned long flags;
	if (!g->clr_off)
		return 0;
	spin_lock_irqsave(g->lock, flags);
	writel(BIT(g->bit), g->base + g->clr_off);
	spin_unlock_irqrestore(g->lock, flags);
	return 0;
}

static void y1_gate_disable(struct clk_hw *hw)
{
	struct y1_clk_gate *g = to_y1_gate(hw);
	unsigned long flags;
	if (!g->set_off)
		return;
	spin_lock_irqsave(g->lock, flags);
	writel(BIT(g->bit), g->base + g->set_off);
	spin_unlock_irqrestore(g->lock, flags);
}

static int y1_gate_is_enabled(struct clk_hw *hw)
{
	struct y1_clk_gate *g = to_y1_gate(hw);
	if (!g->sta_off)
		return 1;
	return !(readl(g->base + g->sta_off) & BIT(g->bit));
}

static unsigned long y1_gate_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct y1_clk_gate *g = to_y1_gate(hw);
	return g->rate ? g->rate : parent_rate;
}

static const struct clk_ops y1_gate_ops = {
	.enable = y1_gate_enable,
	.disable = y1_gate_disable,
	.is_enabled = y1_gate_is_enabled,
	.recalc_rate = y1_gate_recalc_rate,
};

static int y1_clocks_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *base = devm_platform_ioremap_resource(pdev, 0);
	struct clk_hw_onecell_data *data;
	spinlock_t *lock;
	int i, ret;

	if (IS_ERR(base))
		return PTR_ERR(base);

	lock = devm_kzalloc(dev, sizeof(*lock), GFP_KERNEL);
	if (!lock)
		return -ENOMEM;
	spin_lock_init(lock);

	data = devm_kzalloc(dev, struct_size(data, hws, Y1_CLK_COUNT), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->num = Y1_CLK_COUNT;

	for (i = 0; i < Y1_CLK_COUNT; i++) {
		struct y1_clk_gate *g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
		struct clk_init_data init = {};
		if (!g)
			return -ENOMEM;
		g->base = base;
		g->sta_off = y1_clk_defs[i].sta_off;
		g->set_off = y1_clk_defs[i].set_off;
		g->clr_off = y1_clk_defs[i].clr_off;
		g->bit = y1_clk_defs[i].bit;
		g->rate = y1_clk_defs[i].rate;
		g->lock = lock;
		init.name = y1_clk_defs[i].name;
		init.ops = &y1_gate_ops;
		/* Allow CCF to gate unused GPU, Audio, UART0/1, I2C0, MSDC0 (when eMMC
		 * is disabled by --nugget-trim), and BTIF clocks; keep USB0 & APDMA
		 * ungated so USB plug-in detection, I2C1 clickwheel, and MMC1 DMA never stall. */
		init.flags = (i == Y1_CLK_MFG || i == Y1_CLK_AUDIO ||
			      i == Y1_CLK_UART0 || i == Y1_CLK_UART1 ||
			      i == Y1_CLK_I2C0 || i == Y1_CLK_MSDC0 ||
			      i == Y1_CLK_BTIF)
			     ? 0 : CLK_IGNORE_UNUSED;
		g->hw.init = &init;
		ret = devm_clk_hw_register(dev, &g->hw);
		if (ret)
			return ret;
		data->hws[i] = &g->hw;
	}

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
	if (ret)
		return ret;

	dev_info(dev, "MT6572 CCF provider registered (%d clocks)\n", Y1_CLK_COUNT);
	return 0;
}

static const struct of_device_id y1_clocks_match[] = {
	{ .compatible = "innioasis,y1-clocks" },
	{}
};

static struct platform_driver y1_clocks_driver = {
	.probe = y1_clocks_probe,
	.driver = {
		.name = "y1-clocks",
		.of_match_table = y1_clocks_match,
	},
};
builtin_platform_driver(y1_clocks_driver);
