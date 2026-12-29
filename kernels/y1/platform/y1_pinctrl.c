// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Pinctrl & GPIO Controller
 * Hardware-verified from Y1 3.4 vmlinux (mt_set_gpio_dir_base @ 0xc0020c68,
 * mt_set_gpio_out_base @ 0xc0020fc0, mt_set_gpio_mode_base @ 0xc0021078):
 *   Base: 0x10005000
 *   DIR:  0x000 (32 pins/reg, stride 0x10, SET=+4, CLR=+8)
 *   DOUT: 0x100 (32 pins/reg, stride 0x10, SET=+4, CLR=+8)
 *   DIN:  0x200 (32 pins/reg, stride 0x10)
 *   MODE: 0x300 (8 pins/reg, 4 bits/pin, stride 0x10, MWR=+0x0c with bit3=write-enable)
 */
#include <linux/gpio/driver.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#define MT6572_NUM_PINS   146
#define GPIO_DIR_BASE     0x000
#define GPIO_DOUT_BASE    0x100
#define GPIO_DIN_BASE     0x200
#define GPIO_MODE_BASE    0x300

struct y1_pinctrl {
	struct gpio_chip gpio;
	struct pinctrl_desc desc;
	struct pinctrl_dev *pctl;
	void __iomem *base;
	struct pinctrl_pin_desc pins[MT6572_NUM_PINS];
	spinlock_t lock;
};

/* MT6572 verified pin groups */
static const unsigned int msdc0_pins[] = { 0 }; /* preserve LK eMMC pinmux */
static const unsigned int msdc1_pins[] = { 91, 92, 93, 94, 95, 96 };
static const unsigned int i2c0_pins[]  = { 105, 106 };
static const unsigned int i2c1_pins[]  = { 113, 114 };
static const unsigned int wheel_eint_pins[] = { 136 };

static const char *const group_names[] = { "msdc0", "msdc1", "i2c0", "i2c1", "wheel-eint" };
static const unsigned int *const group_pins[] = { msdc0_pins, msdc1_pins, i2c0_pins, i2c1_pins, wheel_eint_pins };
static const unsigned int group_counts[] = {
	ARRAY_SIZE(msdc0_pins), ARRAY_SIZE(msdc1_pins), ARRAY_SIZE(i2c0_pins), ARRAY_SIZE(i2c1_pins), ARRAY_SIZE(wheel_eint_pins)
};

static const char *const func_names[] = { "msdc0", "msdc1", "i2c0", "i2c1", "eint" };

static void y1_gpio_set_bit(struct y1_pinctrl *p, unsigned int base_off, unsigned int pin, bool val)
{
	unsigned int reg = base_off + (pin / 32) * 0x10 + (val ? 4 : 8);
	writel(BIT(pin % 32), p->base + reg);
}

static unsigned int y1_gpio_get_mode(struct y1_pinctrl *p, unsigned int pin)
{
	unsigned int off = GPIO_MODE_BASE + (pin / 8) * 0x10;
	unsigned int shift = (pin % 8) * 4;

	return (readl(p->base + off) >> shift) & 7U;
}

static void y1_gpio_set_mode(struct y1_pinctrl *p, unsigned int pin, unsigned int mode)
{
	unsigned long flags;
	unsigned int off = GPIO_MODE_BASE + (pin / 8) * 0x10 + 0x0c; /* MWR register */
	unsigned int shift = (pin % 8) * 4;
	u32 val = ((mode & 7U) | 8U) << shift; /* bit 3 = write-enable strobe */

	spin_lock_irqsave(&p->lock, flags);
	writel(val, p->base + off);
	spin_unlock_irqrestore(&p->lock, flags);
}

static int y1_groups_count(struct pinctrl_dev *pctldev) { return ARRAY_SIZE(group_names); }
static const char *y1_group_name(struct pinctrl_dev *pctldev, unsigned int sel) { return group_names[sel]; }
static int y1_group_pins(struct pinctrl_dev *pctldev, unsigned int sel,
			 const unsigned int **pins, unsigned int *num_pins)
{
	*pins = group_pins[sel];
	*num_pins = group_counts[sel];
	return 0;
}

static const struct pinctrl_ops y1_pctl_ops = {
	.get_groups_count = y1_groups_count,
	.get_group_name = y1_group_name,
	.get_group_pins = y1_group_pins,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_all,
	.dt_free_map = pinconf_generic_dt_free_map,
};

static int y1_funcs_count(struct pinctrl_dev *pctldev) { return ARRAY_SIZE(func_names); }
static const char *y1_func_name(struct pinctrl_dev *pctldev, unsigned int sel) { return func_names[sel]; }
static int y1_func_groups(struct pinctrl_dev *pctldev, unsigned int sel,
			  const char *const **groups, unsigned int *num_groups)
{
	*groups = &group_names[sel];
	*num_groups = 1;
	return 0;
}

static int y1_set_mux(struct pinctrl_dev *pctldev, unsigned int func_sel, unsigned int group_sel)
{
	struct y1_pinctrl *p = pinctrl_dev_get_drvdata(pctldev);
	unsigned int i;

	if (func_sel != group_sel || group_sel >= ARRAY_SIZE(group_names))
		return -EINVAL;

	/* msdc0 preserves LK's active eMMC pinmux */
	if (group_sel == 0)
		return 0;

	/* For I2C0/I2C1, preserve LK's alternate mode if already non-GPIO;
	 * otherwise select Mode 1 (MT6572 SCL/SDA). */
	if (group_sel == 2 || group_sel == 3) {
		for (i = 0; i < group_counts[group_sel]; i++) {
			unsigned int pin = group_pins[group_sel][i];
			unsigned int cur = y1_gpio_get_mode(p, pin);
			if (cur == 0)
				y1_gpio_set_mode(p, pin, 1);
			dev_info(p->gpio.parent, "%s GPIO%u mode=%u -> %u\n",
				 group_names[group_sel], pin, cur,
				 y1_gpio_get_mode(p, pin));
		}
		return 0;
	}

	/* wheel-eint: GPIO136 Mode 4 (EINT2), direction input */
	if (group_sel == 4) {
		y1_gpio_set_mode(p, 136, 4);
		y1_gpio_set_bit(p, GPIO_DIR_BASE, 136, false);
		dev_info(p->gpio.parent, "wheel-eint GPIO136 mode=%u (EINT2)\n",
			 y1_gpio_get_mode(p, 136));
		return 0;
	}

	/* Mode 1 selects MSDC1 on GPIO91..96 */
	for (i = 0; i < group_counts[group_sel]; i++)
		y1_gpio_set_mode(p, group_pins[group_sel][i], 1);

	return 0;
}

static const struct pinmux_ops y1_pmx_ops = {
	.get_functions_count = y1_funcs_count,
	.get_function_name = y1_func_name,
	.get_function_groups = y1_func_groups,
	.set_mux = y1_set_mux,
};

static int y1_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct y1_pinctrl *p = gpiochip_get_data(gc);
	return !!(readl(p->base + GPIO_DIN_BASE + (offset / 32) * 0x10) & BIT(offset % 32));
}

static int y1_gpio_set(struct gpio_chip *gc, unsigned int offset, int val)
{
	struct y1_pinctrl *p = gpiochip_get_data(gc);
	y1_gpio_set_bit(p, GPIO_DOUT_BASE, offset, val != 0);
	return 0;
}

static int y1_gpio_dir_in(struct gpio_chip *gc, unsigned int offset)
{
	struct y1_pinctrl *p = gpiochip_get_data(gc);
	y1_gpio_set_mode(p, offset, 0);
	y1_gpio_set_bit(p, GPIO_DIR_BASE, offset, false);
	return 0;
}

static int y1_gpio_dir_out(struct gpio_chip *gc, unsigned int offset, int val)
{
	struct y1_pinctrl *p = gpiochip_get_data(gc);
	y1_gpio_set_mode(p, offset, 0);
	y1_gpio_set_bit(p, GPIO_DOUT_BASE, offset, val != 0);
	y1_gpio_set_bit(p, GPIO_DIR_BASE, offset, true);
	return 0;
}

static int y1_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_pinctrl *p;
	unsigned int i;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);

	spin_lock_init(&p->lock);
	for (i = 0; i < MT6572_NUM_PINS; i++) {
		p->pins[i].number = i;
		p->pins[i].name = devm_kasprintf(dev, GFP_KERNEL, "GPIO%u", i);
	}

	p->desc.name = "y1-pinctrl";
	p->desc.pins = p->pins;
	p->desc.npins = MT6572_NUM_PINS;
	p->desc.pctlops = &y1_pctl_ops;
	p->desc.pmxops = &y1_pmx_ops;
	p->desc.owner = THIS_MODULE;

	p->pctl = devm_pinctrl_register(dev, &p->desc, p);
	if (IS_ERR(p->pctl))
		return PTR_ERR(p->pctl);

	p->gpio.label = "y1-gpio";
	p->gpio.parent = dev;
	p->gpio.owner = THIS_MODULE;
	p->gpio.base = -1;
	p->gpio.ngpio = MT6572_NUM_PINS;
	p->gpio.get = y1_gpio_get;
	p->gpio.set = y1_gpio_set;
	p->gpio.direction_input = y1_gpio_dir_in;
	p->gpio.direction_output = y1_gpio_dir_out;

	ret = devm_gpiochip_add_data(dev, &p->gpio, p);
	if (ret)
		return ret;

	dev_info(dev, "MT6572 pinctrl/GPIO registered (%u pins, 32-bit DIR/DOUT, 4-bit MWR MODE)\n",
		 MT6572_NUM_PINS);
	return 0;
}

static const struct of_device_id y1_pinctrl_match[] = {
	{ .compatible = "innioasis,y1-pinctrl" },
	{}
};

static struct platform_driver y1_pinctrl_driver = {
	.probe = y1_pinctrl_probe,
	.driver = {
		.name = "y1-pinctrl",
		.of_match_table = y1_pinctrl_match,
	},
};
builtin_platform_driver(y1_pinctrl_driver);
