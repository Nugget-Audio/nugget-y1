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
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>
#include <linux/proc_fs.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>

#define MT6323_CHR_CON0     0x0000
#define MT6323_RGS_CHRDET   BIT(5)
#define MT6323_CHRSTATUS    0x0142
#define MT6323_PWRKEY_DEB   BIT(1)
#define MT6323_HOMEKEY_DEB  BIT(2)

/* MT6323 interrupt controller registers (verified from include/linux/mfd/mt6323/registers.h & core.h) */
#define MT6323_INT_CON0       0x0160
#define MT6323_INT_CON0_SET   0x0162
#define MT6323_INT_CON0_CLR   0x0164
#define MT6323_INT_CON1       0x0166
#define MT6323_INT_CON1_SET   0x0168
#define MT6323_INT_CON1_CLR   0x016a
#define MT6323_INT_STATUS0    0x0172
#define MT6323_INT_STATUS1    0x0174
#define MT6323_INT0_PWRKEY    BIT(5)   /* MT6323_IRQ_STATUS_PWRKEY (Center button) */
#define MT6323_INT0_CHRDET    BIT(10)  /* MT6323_IRQ_STATUS_CHRDET (USB VBUS plug-in, level-high while VBUS present!) */
#define MT6323_INT1_FCHRKEY   BIT(1)   /* MT6323_IRQ_STATUS_FCHRKEY (HOMEKEY) */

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
	bool in_suspend;
	bool woke_by_irq;
	bool woke_by_key;
	bool woke_by_chrdet;
	unsigned int saved_con0;
	unsigned int saved_con1;
	bool headset_mic_present;
	bool mfb_pressed;
	int jack_state; /* 0=unplugged, 1=headset_with_mic, 2=headphone_no_mic */
	unsigned long next_irq_check_jiffies;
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

	/* mt6397 MFD probes right after us and clears INT_CON0/CON1; re-arm PWRKEY
	 * (never CHRDET while awake — CHRDET is level-high while VBUS is present
	 * and would storm EINT16 at 34 kHz!). Rate-limit this PWRAP read to once
	 * every 10s once verified so fast headset polling avoids redundant traffic. */
	if (pk->irq > 0 && time_after_eq(jiffies, pk->next_irq_check_jiffies)) {
		pk->next_irq_check_jiffies = jiffies + 10 * HZ;
		if (regmap_read(pk->map, MT6323_INT_CON0, &con0) == 0 &&
		    ((con0 & MT6323_INT0_PWRKEY) != MT6323_INT0_PWRKEY ||
		     (con0 & MT6323_INT0_CHRDET))) {
			if (con0 & MT6323_INT0_CHRDET)
				regmap_write(pk->map, MT6323_INT_CON0_CLR, MT6323_INT0_CHRDET);
			regmap_write(pk->map, MT6323_INT_CON0_SET, MT6323_INT0_PWRKEY);
			regmap_write(pk->map, MT6323_INT_CON1_SET, MT6323_INT1_FCHRKEY);
			regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
			regmap_write(pk->map, MT6323_INT_STATUS1, 0xffff);
			if (pk->eint_base) {
				writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
				writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
			}
			/* Re-verify sooner if mt6397 just overwrote INT_CON0 */
			pk->next_irq_check_jiffies = jiffies + HZ;
		}
	}

	/* When PWRKEY IRQ (EINT16) is active and button is not held, press events
	 * arrive via IRQ with zero polling needed; only sample CHRSTATUS when held
	 * (to detect release) or if IRQ is unavailable. */
	if (pk->pressed || pk->irq <= 0)
		y1_pmic_keys_sample(pk, false);
	y1_pmic_accdet_sample(pk);
	{
		unsigned int next_ms;
		unsigned long delay;

		if (pk->pressed)
			next_ms = 20;
		else if (pk->irq <= 0)
			next_ms = 60;
		else if (pk->headset_mic_present)
			next_ms = 120;
		else
			next_ms = 2000;
		delay = msecs_to_jiffies(next_ms);
		if (next_ms >= 1000)
			delay = round_jiffies_relative(delay);
		queue_delayed_work(system_power_efficient_wq, &pk->poll_work, delay);
	}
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
	if (pk->in_suspend)
		pk->woke_by_irq = true;
	/* IRQF_NO_SUSPEND handlers must explicitly call pm_system_wakeup()
	 * so Linux s2idle_loop() aborts suspend and wakes the system. */
	pm_system_wakeup();
	return IRQ_WAKE_THREAD;
}

static irqreturn_t y1_pmic_eint_thread(int irq, void *dev_id)
{
	struct y1_pmic_keys *pk = dev_id;
	unsigned int st0 = 0, st1 = 0;

	/* Clear latched MT6323 interrupt status so EINT16 line deasserts */
	regmap_read(pk->map, MT6323_INT_STATUS0, &st0);
	regmap_read(pk->map, MT6323_INT_STATUS1, &st1);
	if (st0 & MT6323_INT0_CHRDET) {
		/* CHRDET is level-high while VBUS is plugged in; mask immediately
		 * so it cannot re-assert EINT16 in an infinite IRQ storm. */
		regmap_write(pk->map, MT6323_INT_CON0_CLR, MT6323_INT0_CHRDET);
		if (pk->in_suspend && !(st0 & MT6323_INT0_PWRKEY) && !(st1 & MT6323_INT1_FCHRKEY))
			pk->woke_by_chrdet = true;
	}
	if ((st0 & MT6323_INT0_PWRKEY) || (st1 & MT6323_INT1_FCHRKEY)) {
		if (pk->in_suspend)
			pk->woke_by_key = true;
	}
	if (st0)
		regmap_write(pk->map, MT6323_INT_STATUS0, st0);
	if (st1)
		regmap_write(pk->map, MT6323_INT_STATUS1, st1);

	pk->irq_seen = true;
	y1_pmic_keys_sample(pk, !(st0 & MT6323_INT0_CHRDET) ||
				(st0 & MT6323_INT0_PWRKEY) ||
				(st1 & MT6323_INT1_FCHRKEY));
	/* Kick fast 20ms release poll immediately while button is held */
	if (pk->pressed && !pk->in_suspend)
		mod_delayed_work(system_wq, &pk->poll_work, msecs_to_jiffies(20));

	if (pk->eint_base) {
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
		writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
		mb();
	}
	return IRQ_HANDLED;
}

static void y1_pmic_setup_irq_hw(struct y1_pmic_keys *pk)
{
	/* Enable PWRKEY (Center) in CON0 and FCHRKEY in CON1.
	 * Keep CHRDET masked while awake (it is level-high while VBUS is present). */
	regmap_write(pk->map, MT6323_INT_CON0_CLR, MT6323_INT0_CHRDET);
	regmap_write(pk->map, MT6323_INT_CON0_SET, MT6323_INT0_PWRKEY);
	regmap_write(pk->map, MT6323_INT_CON1_SET, MT6323_INT1_FCHRKEY);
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

	pk->next_irq_check_jiffies = jiffies;
	INIT_DELAYED_WORK(&pk->poll_work, y1_pmic_keys_poll);
	queue_delayed_work(system_power_efficient_wq, &pk->poll_work,
			   msecs_to_jiffies(20));
	platform_set_drvdata(pdev, pk);

	dev_info(dev, "MT6323 center select key ready (CHRSTATUS=0x%04x)\n", val);
	return 0;
}

static int y1_pmic_keys_suspend(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);

	if (pk->irq <= 0 || !pk->eint_base) {
		dev_warn_ratelimited(dev, "refusing suspend: PMIC wakeup IRQ unavailable\n");
		return -EBUSY;
	}

	cancel_delayed_work_sync(&pk->poll_work);
	pk->in_suspend = true;
	pk->woke_by_irq = false;
	pk->woke_by_key = false;
	pk->woke_by_chrdet = false;
	return 0;
}

/* Runs AFTER parent mt6397_irq_pm_notifier() (which overwrites INT_CON0 with its
 * wake_mask and would otherwise mask out MT6323_INT0_PWRKEY!). Write ONLY
 * PWRKEY (plus CHRDET only when USB VBUS is currently unplugged) in CON0 and
 * FCHRKEY in CON1 so stray PMIC IRQs or level-high CHRDET cannot storm EINT16
 * during s2idle. */
static int y1_pmic_keys_suspend_noirq(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);
	unsigned int chr_con0 = 0;
	bool usb_online;
	unsigned int wake_con0;

	if (pk->irq <= 0 || !pk->eint_base)
		return 0;

	usb_online = (regmap_read(pk->map, MT6323_CHR_CON0, &chr_con0) == 0) &&
		     !!(chr_con0 & MT6323_RGS_CHRDET);
	wake_con0 = MT6323_INT0_PWRKEY | (usb_online ? 0 : MT6323_INT0_CHRDET);

	regmap_read(pk->map, MT6323_INT_CON0, &pk->saved_con0);
	regmap_read(pk->map, MT6323_INT_CON1, &pk->saved_con1);
	regmap_write(pk->map, MT6323_INT_CON0, wake_con0);
	regmap_write(pk->map, MT6323_INT_CON1, MT6323_INT1_FCHRKEY);
	regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
	regmap_write(pk->map, MT6323_INT_STATUS1, 0xffff);

	writel(~pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_SET);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_SENS_SET);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_POL_SET);
	writel(readl(pk->eint_base + MT6572_EINT_D0EN_AP) | pk->eint_bit,
	       pk->eint_base + MT6572_EINT_D0EN_AP);
	writel(readl(pk->eint_base + MT6572_EINT_D0EN) | pk->eint_bit,
	       pk->eint_base + MT6572_EINT_D0EN);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
	mb();
	return 0;
}

static int y1_pmic_keys_resume_noirq(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);
	unsigned int st0 = 0, st1 = 0;

	if (pk->irq <= 0 || !pk->eint_base)
		return 0;

	regmap_read(pk->map, MT6323_INT_STATUS0, &st0);
	regmap_read(pk->map, MT6323_INT_STATUS1, &st1);
	if ((st0 & MT6323_INT0_PWRKEY) || (st1 & MT6323_INT1_FCHRKEY))
		pk->woke_by_key = true;
	else if (st0 & MT6323_INT0_CHRDET)
		pk->woke_by_chrdet = true;

	/* Mask CHRDET before clearing status so VBUS plug-in wakeup cannot storm */
	regmap_write(pk->map, MT6323_INT_CON0,
		     (pk->saved_con0 & ~MT6323_INT0_CHRDET) | MT6323_INT0_PWRKEY);
	regmap_write(pk->map, MT6323_INT_CON1, pk->saved_con1 | MT6323_INT1_FCHRKEY);
	regmap_write(pk->map, MT6323_INT_STATUS0, 0xffff);
	regmap_write(pk->map, MT6323_INT_STATUS1, 0xffff);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_INTACK);
	writel(pk->eint_bit, pk->eint_base + MT6572_EINT_MASK_CLR);
	mb();
	return 0;
}

static int y1_pmic_keys_resume(struct device *dev)
{
	struct y1_pmic_keys *pk = dev_get_drvdata(dev);
	bool woke_irq = pk->woke_by_irq;
	bool woke_key = pk->woke_by_key;
	bool woke_chrdet = pk->woke_by_chrdet;

	pk->in_suspend = false;
	pk->woke_by_irq = false;
	pk->woke_by_key = false;
	pk->woke_by_chrdet = false;
	pk->irq_seen = true;
	y1_pmic_keys_sample(pk, true);
	/* If Center woke us from s2idle and was already released before userspace
	 * thawed, synthesize a clean KEY_ENTER pulse so apps always wake backlight.
	 * Do not synthesize KEY_ENTER if wake was purely from USB VBUS plug-in. */
	if ((woke_key || (woke_irq && !woke_chrdet)) && !pk->pressed) {
		input_report_key(pk->input, KEY_ENTER, 1);
		input_sync(pk->input);
		input_report_key(pk->input, KEY_ENTER, 0);
		input_sync(pk->input);
	}
	dev_info(dev, "resumed from sleep (irq=%d key=%d chrdet=%d pressed=%d)\n",
		 woke_irq ? 1 : 0, woke_key ? 1 : 0, woke_chrdet ? 1 : 0,
		 pk->pressed ? 1 : 0);
	pk->next_irq_check_jiffies = jiffies;
	queue_delayed_work(system_power_efficient_wq, &pk->poll_work,
			   msecs_to_jiffies(20));
	return 0;
}

static const struct dev_pm_ops y1_pmic_keys_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(y1_pmic_keys_suspend, y1_pmic_keys_resume)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(y1_pmic_keys_suspend_noirq, y1_pmic_keys_resume_noirq)
};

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
