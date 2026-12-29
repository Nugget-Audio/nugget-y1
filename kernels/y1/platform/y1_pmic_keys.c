// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6323) PMIC Center Select Key Driver with Hardware Wakeup IRQ
 *
 * Hardware-verified from stock Y1 3.4 vmlinux (PMIC_EINT_SETTING @ 0xc03d5970,
 * pwrkey_int_handler @ 0xc03d76cc, MT6323_CHRSTATUS 0x0142):
 *   - Y1's physical Center Select button is wired to MT6323 PWRKEY
 *     (MT6323_CHRSTATUS 0x0142 bit 1, active-low: 0=pressed, 1=released).
 *   - Also monitors HOMEKEY (bit 2, active-low) as KEY_ENTER.
 *   - MT6323 PMIC interrupt routes to MT6572 EINT16 (0x1000b000, BIT(16),
 *     level-sensitive, active-high, GIC_SPI 76), enabling true Linux
 *     suspend-to-RAM / s2idle wakeup when Center is pressed during sleep.
 */
#include <linux/bitops.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>

#define MT6323_CHRSTATUS    0x0142
#define MT6323_PWRKEY_DEB   BIT(1)
#define MT6323_HOMEKEY_DEB  BIT(2)

/* MT6323 interrupt controller registers (verified from stock 3.4 @ 0xc03d76e8) */
#define MT6323_INT_CON0     0x0172
#define MT6323_INT_CON1     0x0174
#define MT6323_INT_STATUS0  0x017a
#define MT6323_INT_STATUS1  0x017c
#define MT6323_INT_PWRKEY   (BIT(10) | BIT(11) | BIT(12) | BIT(13)) /* PWRKEY/R + FCHRKEY/R */

/* MT6323 ACCDET headset MFB & jack detection registers */
#define MT6323_TOP_CKPDN_CON1_CLR 0x010c
#define MT6323_ACCDET_RSTB        0x077a
#define MT6323_ACCDET_CTRL        0x077c
#define MT6323_ACCDET_SWCTRL      0x077e
#define MT6323_ACCDET_DEBOUNCE0   0x0786
#define MT6323_ACCDET_DEBOUNCE1   0x0788
#define MT6323_ACCDET_STATE_RG    0x07a2

/* MT6572 EINT controller registers (0x1000b000) */
#define MT6572_EINT_STA       0x000
#define MT6572_EINT_INTACK    0x040
#define MT6572_EINT_MASK_SET  0x0c0
#define MT6572_EINT_MASK_CLR  0x100
#define MT6572_EINT_SENS_SET  0x180
#define MT6572_EINT_POL_SET   0x340
#define MT6572_EINT_D0EN_AP   0x400
#define MT6572_EINT_D0EN      0xf00

struct y1_pmic_keys {
	struct device *dev;
	struct regmap *map;
	struct input_dev *input;
	struct input_dev *accdet_input;
	struct delayed_work poll_work;
	void __iomem *eint_base;
	u32 eint_bit;
	int irq;
	bool pressed;
	bool irq_seen;
	bool headset_mic_present;
	bool mfb_pressed;
	int jack_state; /* 0=unplugged, 1=headset_with_mic, 2=headphone_no_mic */
	u32 log_count;
};

static struct y1_pmic_keys *g_y1_pk;

static void y1_pmic_accdet_enable_hw(struct y1_pmic_keys *pk)
{
	/* Ungate MT6323 ACCDET 32kHz clock (RG_ACCDET_CK_PDN bit 9), enable
	 * ACCDET PWM/MICBIAS, set fast ~12ms hook-key debounce, and enable FSM. */
	regmap_write(pk->map, MT6323_TOP_CKPDN_CON1_CLR, 0x0200);
	regmap_update_bits(pk->map, MT6323_ACCDET_SWCTRL, 0x0007, 0x0007);
	regmap_write(pk->map, MT6323_ACCDET_DEBOUNCE0, 0x0180);
	regmap_write(pk->map, MT6323_ACCDET_DEBOUNCE1, 0x0180);
	regmap_update_bits(pk->map, MT6323_ACCDET_CTRL, 0x0001, 0x0001);
}

static int y1_jack_proc_show(struct seq_file *m, void *v)
{
	int st = g_y1_pk ? g_y1_pk->jack_state : 0;
	seq_printf(m, "%d\n", st);
	return 0;
}

static int y1_jack_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, y1_jack_proc_show, NULL);
}

static const struct proc_ops y1_jack_proc_ops = {
	.proc_open    = y1_jack_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static void y1_pmic_keys_sample(struct y1_pmic_keys *pk, bool from_irq)
{
	unsigned int val = 0;

	if (regmap_read(pk->map, MT6323_CHRSTATUS, &val) == 0) {
		bool down = !(val & MT6323_PWRKEY_DEB) || !(val & MT6323_HOMEKEY_DEB);

		if (down != pk->pressed) {
			pk->pressed = down;
			input_report_key(pk->input, KEY_ENTER, down ? 1 : 0);
			input_sync(pk->input);
			if (from_irq)
				pm_wakeup_event(pk->dev, 2000);
			if (pk->log_count < 10) {
				pk->log_count++;
				dev_info(pk->dev, "center select %s (CHRSTATUS=0x%04x%s)\n",
					 down ? "DOWN" : "UP", val,
					 from_irq ? ", irq" : "");
			}
		} else if (from_irq) {
			pm_wakeup_event(pk->dev, 1000);
		}
	}
}

static void y1_pmic_accdet_sample(struct y1_pmic_keys *pk)
{
	unsigned int st = 0, ctrl = 0;
	unsigned int ab;

	if (!pk->accdet_input)
		return;
	/* Ensure ACCDET FSM stays enabled */
	if (regmap_read(pk->map, MT6323_ACCDET_CTRL, &ctrl) == 0 && !(ctrl & 1U))
		y1_pmic_accdet_enable_hw(pk);
	if (regmap_read(pk->map, MT6323_ACCDET_STATE_RG, &st) != 0)
		return;
	ab = (st >> 6) & 0x3U;
	if (ab == 1) {
		pk->headset_mic_present = true;
		pk->jack_state = 1;
		if (pk->mfb_pressed) {
			pk->mfb_pressed = false;
			input_report_key(pk->accdet_input, KEY_PLAYPAUSE, 0);
			input_sync(pk->accdet_input);
		}
	} else if (ab == 0) {
		if (pk->headset_mic_present) {
			pk->jack_state = 1;
			if (!pk->mfb_pressed) {
				pk->mfb_pressed = true;
				input_report_key(pk->accdet_input, KEY_PLAYPAUSE, 1);
				input_sync(pk->accdet_input);
			}
		} else {
			pk->jack_state = 2;
		}
	} else if (ab == 3) {
		pk->headset_mic_present = false;
		pk->jack_state = 0;
		if (pk->mfb_pressed) {
			pk->mfb_pressed = false;
			input_report_key(pk->accdet_input, KEY_PLAYPAUSE, 0);
			input_sync(pk->accdet_input);
		}
	}
}

static void y1_pmic_keys_poll(struct work_struct *work)
{
	struct y1_pmic_keys *pk = container_of(to_delayed_work(work),
					       struct y1_pmic_keys, poll_work);
	unsigned int con0 = 0;

	/* mt6397 MFD probes right after us and clears INT_CON0; re-arm PWRKEY bits if cleared */
	if (pk->irq > 0 && regmap_read(pk->map, MT6323_INT_CON0, &con0) == 0 &&
	    (con0 & MT6323_INT_PWRKEY) != MT6323_INT_PWRKEY) {
		regmap_write(pk->map, MT6323_INT_CON0, con0 | MT6323_INT_PWRKEY);
		regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
		if (pk->eint_base) {
			writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
			writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
		}
	}

	if (!pk->irq_seen)
		y1_pmic_keys_sample(pk, false);
	y1_pmic_accdet_sample(pk);
	/* Once hardware EINT16 IRQ is verified working, drop to 80ms ACCDET-only poll */
	schedule_delayed_work(&pk->poll_work,
			      msecs_to_jiffies(pk->irq_seen ? 80 : 25));
}

static irqreturn_t y1_pmic_eint_hardirq(int irq, void *dev_id)
{
	struct y1_pmic_keys *pk = dev_id;
	u32 sta;

	if (!pk->eint_base)
		return IRQ_NONE;

	sta = readl(pk->eint_base + MT6572_EINT_STA);
	if (!(sta & pk->eint_bit))
		return IRQ_NONE;

	/* Mask & ack EINT16 before waking threaded handler (level-high IRQ) */
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_SET);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
	mb();
	return IRQ_WAKE_THREAD;
}

static irqreturn_t y1_pmic_eint_thread(int irq, void *dev_id)
{
	struct y1_pmic_keys *pk = dev_id;
	unsigned int st0 = 0, st1 = 0;

	/* Clear latched MT6323 interrupt status so EINT16 line deasserts */
	regmap_read(pk->map, MT6323_INT_STATUS0, &st0);
	regmap_read(pk->map, MT6323_INT_STATUS1, &st1);
	if (st0)
		regmap_write(pk->map, MT6323_INT_STATUS0, st0);
	if (st1)
		regmap_write(pk->map, MT6323_INT_STATUS1, st1);

	pk->irq_seen = true;
	y1_pmic_keys_sample(pk, true);

	if (pk->eint_base) {
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
		mb();
	}
	return IRQ_HANDLED;
}

static void y1_pmic_setup_irq_hw(struct y1_pmic_keys *pk)
{
	/* Enable only PWRKEY/HOMEKEY press+release interrupts in MT6323 */
	regmap_write(pk->map, MT6323_INT_CON1, 0);
	regmap_write(pk->map, MT6323_INT_CON0, MT6323_INT_PWRKEY);
	regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
	regmap_write(pk->map, MT6323_INT_STATUS1, 0xffff);

	if (pk->eint_base) {
		/* Mask all stray EINT lines except our EINT16 (and EINT2 if used),
		 * configure EINT16 as level-sensitive active-high on AP Domain 0. */
		writel(~(pk->eint_bit | BIT(2)), pk->eint_base + MT6572_EINT_MASK_SET);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_SET);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_SENS_SET);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_POL_SET);
		writel(readl(pk->eint_base + MT6572_EINT_D0EN_AP) | pk->eint_bit,
		       pk->eint_base + MT6572_EINT_D0EN_AP);
		writel(readl(pk->eint_base + MT6572_EINT_D0EN) | pk->eint_bit,
		       pk->eint_base + MT6572_EINT_D0EN);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
		mb();
	}
}

static int y1_pmic_keys_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_pmic_keys *pk;
	u32 eint_phys = 0, eint_num = 16;
	unsigned int val = 0;
	int ret;

	pk = devm_kzalloc(dev, sizeof(*pk), GFP_KERNEL);
	if (!pk)
		return -ENOMEM;

	pk->dev = dev;
	pk->map = dev_get_regmap(dev->parent, NULL);
	if (!pk->map)
		return dev_err_probe(dev, -ENODEV, "parent pwrap regmap missing\n");

	pk->input = devm_input_allocate_device(dev);
	if (!pk->input)
		return -ENOMEM;

	pk->input->name = "y1-pmic-keys";
	pk->input->id.bustype = BUS_HOST;
	pk->input->dev.parent = dev;
	input_set_capability(pk->input, EV_KEY, KEY_ENTER);

	ret = input_register_device(pk->input);
	if (ret)
		return ret;

	/* Register ACCDET input device for wired headset Multi-Function Button (MFB) */
	pk->accdet_input = devm_input_allocate_device(dev);
	if (pk->accdet_input) {
		pk->accdet_input->name = "ACCDET";
		pk->accdet_input->id.bustype = BUS_HOST;
		pk->accdet_input->dev.parent = dev;
		input_set_capability(pk->accdet_input, EV_KEY, KEY_PLAYPAUSE);
		if (input_register_device(pk->accdet_input) != 0) {
			pk->accdet_input = NULL;
		} else {
			y1_pmic_accdet_enable_hw(pk);
			g_y1_pk = pk;
			proc_create("y1_jack", 0444, NULL, &y1_jack_proc_ops);
		}
	}

	regmap_read(pk->map, MT6323_CHRSTATUS, &val);
	pk->pressed = !(val & MT6323_PWRKEY_DEB) || !(val & MT6323_HOMEKEY_DEB);

	pk->irq = platform_get_irq_optional(pdev, 0);
	if (pk->irq > 0 && of_property_read_u32(dev->of_node, "innioasis,eint-base", &eint_phys) == 0) {
		of_property_read_u32(dev->of_node, "innioasis,eint-num", &eint_num);
		pk->eint_bit = BIT(eint_num & 31);
		pk->eint_base = devm_ioremap(dev, eint_phys, 0x1000);
		if (pk->eint_base) {
			/* Mask EINT16 before requesting IRQ so we don't fire before setup */
			writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_SET);
			writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
			mb();
			ret = devm_request_threaded_irq(dev, pk->irq,
							y1_pmic_eint_hardirq,
							y1_pmic_eint_thread,
							IRQF_SHARED | IRQF_NO_SUSPEND,
							"y1-pmic-keys", pk);
			if (!ret) {
				y1_pmic_setup_irq_hw(pk);
				device_init_wakeup(dev, true);
				enable_irq_wake(pk->irq);
				dev_info(dev, "MT6323 PWRKEY wakeup IRQ active (EINT%u, irq=%d)\n",
					 eint_num, pk->irq);
			} else {
				dev_warn(dev, "failed to request PMIC EINT IRQ %d (%d); polling only\n",
					 pk->irq, ret);
				pk->irq = -1;
			}
		}
	}

	INIT_DELAYED_WORK(&pk->poll_work, y1_pmic_keys_poll);
	schedule_delayed_work(&pk->poll_work, msecs_to_jiffies(20));
	platform_set_drvdata(pdev, pk);

	dev_info(dev, "MT6323 center select key ready (CHRSTATUS=0x%04x)\n", val);
	return 0;
}

static int y1_pmic_keys_suspend(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);

	/* Safety guard: NEVER enter s2idle/mem suspend (which halts polling)
	 * unless the hardware EINT16 PWRKEY wakeup IRQ has actually fired at
	 * least once on this boot, otherwise Center button cannot wake the device. */
	if (pk->irq <= 0 || !pk->eint_base || !pk->irq_seen) {
		dev_warn_ratelimited(dev, "refusing suspend: PMIC wakeup IRQ not verified active\n");
		return -EBUSY;
	}

	cancel_delayed_work_sync(&pk->poll_work);
	regmap_write(pk->map, MT6323_INT_CON0, MT6323_INT_PWRKEY);
	regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
	mb();
	return 0;
}

static int y1_pmic_keys_resume(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);

	pk->irq_seen = true;
	y1_pmic_keys_sample(pk, true);
	schedule_delayed_work(&pk->poll_work, msecs_to_jiffies(20));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(y1_pmic_keys_pm_ops,
				y1_pmic_keys_suspend,
				y1_pmic_keys_resume);

static void y1_pmic_keys_remove(struct platform_device *pdev)
{
	struct y1_pmic_keys *pk = platform_get_drvdata(pdev);

	if (pk) {
		cancel_delayed_work_sync(&pk->poll_work);
		if (pk->eint_base)
			writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_SET);
	}
}

static const struct of_device_id y1_pmic_keys_match[] = {
	{ .compatible = "innioasis,y1-pmic-keys" },
	{}
};
MODULE_DEVICE_TABLE(of, y1_pmic_keys_match);

static struct platform_driver y1_pmic_keys_driver = {
	.probe = y1_pmic_keys_probe,
	.remove = y1_pmic_keys_remove,
	.driver = {
		.name = "y1-pmic-keys",
		.of_match_table = y1_pmic_keys_match,
		.pm = pm_sleep_ptr(&y1_pmic_keys_pm_ops),
	},
};
builtin_platform_driver(y1_pmic_keys_driver);

MODULE_DESCRIPTION("Innioasis Y1 (MT6323) PMIC Center Select Key Driver");
MODULE_LICENSE("GPL");
