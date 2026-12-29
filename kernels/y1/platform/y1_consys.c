// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572 + MT6627) CONSYS Connectivity Power & RFKILL Driver
 * Manages MT6323 VCN18 / VCN28 / VCN33_BT / VCN33_WIFI rails, CONSYS MMIO
 * (0x18000000), and BTIF (0x1100c000) with standard Linux rfkill switches.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/rfkill.h>

struct y1_consys {
	struct device *dev;
	void __iomem *consys;
	void __iomem *btif;
	struct regulator *vcn18;
	struct regulator *vcn28;
	struct regulator *vcn33_bt;
	struct regulator *vcn33_wifi;
	struct rfkill *bt_rfkill;
	struct rfkill *wifi_rfkill;
	bool bt_on;
	bool wifi_on;
};

static void y1_consys_update_common(struct y1_consys *c)
{
	bool need = c->bt_on || c->wifi_on;
	if (c->vcn18) {
		if (need && !regulator_is_enabled(c->vcn18)) {
			if (regulator_enable(c->vcn18))
				dev_warn(c->dev, "vcn18 enable failed\n");
		} else if (!need && regulator_is_enabled(c->vcn18)) {
			regulator_disable(c->vcn18);
		}
	}
	if (c->vcn28) {
		if (need && !regulator_is_enabled(c->vcn28)) {
			if (regulator_enable(c->vcn28))
				dev_warn(c->dev, "vcn28 enable failed\n");
		} else if (!need && regulator_is_enabled(c->vcn28)) {
			regulator_disable(c->vcn28);
		}
	}
}

static int y1_bt_set_block(void *data, bool blocked)
{
	struct y1_consys *c = data;
	c->bt_on = !blocked;
	y1_consys_update_common(c);
	if (c->vcn33_bt) {
		if (c->bt_on && !regulator_is_enabled(c->vcn33_bt))
			return regulator_enable(c->vcn33_bt);
		if (!c->bt_on && regulator_is_enabled(c->vcn33_bt))
			return regulator_disable(c->vcn33_bt);
	}
	return 0;
}

static int y1_wifi_set_block(void *data, bool blocked)
{
	struct y1_consys *c = data;
	c->wifi_on = !blocked;
	y1_consys_update_common(c);
	if (c->vcn33_wifi) {
		if (c->wifi_on && !regulator_is_enabled(c->vcn33_wifi))
			return regulator_enable(c->vcn33_wifi);
		if (!c->wifi_on && regulator_is_enabled(c->vcn33_wifi))
			return regulator_disable(c->vcn33_wifi);
	}
	return 0;
}

static const struct rfkill_ops y1_bt_rfkill_ops = { .set_block = y1_bt_set_block };
static const struct rfkill_ops y1_wifi_rfkill_ops = { .set_block = y1_wifi_set_block };

static int y1_consys_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_consys *c;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;

	c->consys = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(c->consys))
		return PTR_ERR(c->consys);
	c->btif = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(c->btif))
		c->btif = NULL;

	c->vcn18 = devm_regulator_get_optional(dev, "vcn18");
	if (IS_ERR(c->vcn18)) c->vcn18 = NULL;
	c->vcn28 = devm_regulator_get_optional(dev, "vcn28");
	if (IS_ERR(c->vcn28)) c->vcn28 = NULL;
	c->vcn33_bt = devm_regulator_get_optional(dev, "vcn33-bt");
	if (IS_ERR(c->vcn33_bt)) c->vcn33_bt = NULL;
	c->vcn33_wifi = devm_regulator_get_optional(dev, "vcn33-wifi");
	if (IS_ERR(c->vcn33_wifi)) c->vcn33_wifi = NULL;

	c->bt_rfkill = rfkill_alloc("mt6627-bt", dev, RFKILL_TYPE_BLUETOOTH, &y1_bt_rfkill_ops, c);
	if (c->bt_rfkill) {
		rfkill_init_sw_state(c->bt_rfkill, true);
		ret = rfkill_register(c->bt_rfkill);
		if (ret) {
			rfkill_destroy(c->bt_rfkill);
			c->bt_rfkill = NULL;
		}
	}

	c->wifi_rfkill = rfkill_alloc("mt6627-wifi", dev, RFKILL_TYPE_WLAN, &y1_wifi_rfkill_ops, c);
	if (c->wifi_rfkill) {
		rfkill_init_sw_state(c->wifi_rfkill, true);
		ret = rfkill_register(c->wifi_rfkill);
		if (ret) {
			rfkill_destroy(c->wifi_rfkill);
			c->wifi_rfkill = NULL;
		}
	}

	platform_set_drvdata(pdev, c);
	dev_info(dev, "MT6572/MT6627 CONSYS power & rfkill controller ready\n");
	return 0;
}

static const struct of_device_id y1_consys_match[] = {
	{ .compatible = "innioasis,y1-consys" },
	{}
};

static struct platform_driver y1_consys_driver = {
	.probe = y1_consys_probe,
	.driver = {
		.name = "y1-consys",
		.of_match_table = y1_consys_match,
	},
};
builtin_platform_driver(y1_consys_driver);
