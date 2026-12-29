// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Hardware Matrix Keypad Driver (0x10002000)
 * Hardware-verified from Y1 3.4 vmlinux (kpd_keymap_handler @ 0xc041aa94,
 * keymap @ 0xc0812664):
 *   KP_BASE = 0x10002000, KP_MEM1..5 = +0x04..+0x14 (active-low, idle 0xffff).
 *   hw_keycode 0 (MEM1 bit 0) = KEY_VOLUMEDOWN (114)
 *   hw_keycode 9 (MEM1 bit 9) = KEY_VOLUMEUP (115)
 */
#include <linux/bitops.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define MT6572_KP_MEM1  0x04
#define MT6572_KP_EN    0x24

struct y1_keypad {
	void __iomem *base;
	struct input_dev *input;
	struct delayed_work poll_work;
	u16 idle_state[5];
	bool vdn_down;
	bool vup_down;
	bool enter_down;
};

static void y1_keypad_read_all(struct y1_keypad *kp, u16 out[5])
{
	int i;

	for (i = 0; i < 5; i++)
		out[i] = readw(kp->base + MT6572_KP_MEM1 + i * 4);
}

static void y1_keypad_poll(struct work_struct *work)
{
	struct y1_keypad *kp = container_of(to_delayed_work(work),
					    struct y1_keypad, poll_work);
	u16 cur[5], pressed[5];
	bool vdn, vup, other = false, sync = false;
	int i;

	y1_keypad_read_all(kp, cur);
	for (i = 0; i < 5; i++)
		pressed[i] = kp->idle_state[i] & ~cur[i];

	vdn = !!(pressed[0] & BIT(0));
	vup = !!(pressed[0] & BIT(9));
	if ((pressed[0] & ~(BIT(0) | BIT(9))) != 0)
		other = true;
	for (i = 1; i < 5; i++)
		if (pressed[i] != 0)
			other = true;

	if (vdn != kp->vdn_down) {
		kp->vdn_down = vdn;
		input_report_key(kp->input, KEY_VOLUMEDOWN, vdn ? 1 : 0);
		sync = true;
	}
	if (vup != kp->vup_down) {
		kp->vup_down = vup;
		input_report_key(kp->input, KEY_VOLUMEUP, vup ? 1 : 0);
		sync = true;
	}
	if (other != kp->enter_down) {
		kp->enter_down = other;
		input_report_key(kp->input, KEY_ENTER, other ? 1 : 0);
		sync = true;
	}
	if (sync)
		input_sync(kp->input);

	schedule_delayed_work(&kp->poll_work, msecs_to_jiffies(50));
}

static int y1_keypad_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_keypad *kp;
	int ret;

	kp = devm_kzalloc(dev, sizeof(*kp), GFP_KERNEL);
	if (!kp)
		return -ENOMEM;

	kp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(kp->base))
		return PTR_ERR(kp->base);

	kp->input = devm_input_allocate_device(dev);
	if (!kp->input)
		return -ENOMEM;
	kp->input->name = "mtk-kpd";
	kp->input->id.bustype = BUS_HOST;
	input_set_capability(kp->input, EV_KEY, KEY_VOLUMEDOWN);
	input_set_capability(kp->input, EV_KEY, KEY_VOLUMEUP);
	input_set_capability(kp->input, EV_KEY, KEY_ENTER);

	ret = input_register_device(kp->input);
	if (ret)
		return ret;

	writew(readw(kp->base + MT6572_KP_EN) | BIT(0), kp->base + MT6572_KP_EN);
	y1_keypad_read_all(kp, kp->idle_state);

	INIT_DELAYED_WORK(&kp->poll_work, y1_keypad_poll);
	schedule_delayed_work(&kp->poll_work, msecs_to_jiffies(50));
	platform_set_drvdata(pdev, kp);
	dev_info(dev, "MT6572 keypad ready @ 0x10002000 (MEM1=0x%04x MEM2=0x%04x)\n",
		 kp->idle_state[0], kp->idle_state[1]);
	return 0;
}

static void y1_keypad_remove(struct platform_device *pdev)
{
	struct y1_keypad *kp = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&kp->poll_work);
}

static const struct of_device_id y1_keypad_match[] = {
	{ .compatible = "innioasis,y1-keypad" },
	{}
};

static struct platform_driver y1_keypad_driver = {
	.probe = y1_keypad_probe,
	.remove = y1_keypad_remove,
	.driver = {
		.name = "y1-keypad",
		.of_match_table = y1_keypad_match,
	},
};
builtin_platform_driver(y1_keypad_driver);
