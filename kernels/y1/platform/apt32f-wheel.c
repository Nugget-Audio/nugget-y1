// SPDX-License-Identifier: GPL-2.0
/*
 * Innioasis Y1 APT32F1203 8-pad capacitive click-wheel + 4 nav buttons I2C driver
 *
 * Hardware-verified from stock Y1 3.4 vmlinux (0xc05944c0..0xc0594598,
 * 0xc03ab0a4..0xc03ab528, and MT6572 EINT @ 0xc0021928..0xc00231a4):
 *   - Bus: I2C1 (1100a000.i2c, native MT6572 FIFO), slave addr 0x51
 *   - Reset GPIO: 134 (active-low: HIGH 10ms -> LOW 10ms -> HIGH 150ms)
 *   - Data-ready IRQ: GPIO136 Mode 4 = MT6572 EINT2 (0x1000b000, bit 2,
 *     edge-sensitive falling-edge, GIC IRQ 108 = GIC_SPI 76).
 *   - Smooth Clickwheel (/proc/y1_wheel_pads): when patched MCU firmware is
 *     detected (reg 9 == 0x5A / 0x5B / 0xA5), exposes live 8-pad capacitive
 *     bitmask (regs 8:7, 0x00ff) via reg 5 = 2 (raw pad mode).
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/property.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define APT32F_VALID          0x55
#define APT32F_CLASS_PRESS    1
#define APT32F_CLASS_RELEASE  2
#define APT32F_CLASS_SCROLL   3

/* Patched Nugget MCU firmware registers for 8-pad smooth clickwheel */
#define APT32F_REG_MODE       5
#define APT32F_REG_MASK_LO    7
#define APT32F_REG_MASK_HI    8
#define APT32F_REG_SIG        9
#define APT32F_MODE_NORMAL    0
#define APT32F_MODE_SLEEP     1
#define APT32F_MODE_PADS      2
#define APT32F_SIG_NUGGET     0x5a
#define APT32F_SIG_NUGGET2    0x5b
#define APT32F_SIG_ALT        0xa5

/* MT6572 EINT controller registers (0x1000b000, verified from stock 3.4) */
#define MT6572_EINT_STA       0x000
#define MT6572_EINT_INTACK    0x040
#define MT6572_EINT_MASK_SET  0x0c0
#define MT6572_EINT_MASK_CLR  0x100
#define MT6572_EINT_SENS_CLR  0x1c0
#define MT6572_EINT_POL_CLR   0x380
#define MT6572_EINT_D0EN      0xf00

struct apt32f_wheel {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset;
	void __iomem *eint_base;
	u32 eint_bit;
	struct proc_dir_entry *proc_enable;
	struct proc_dir_entry *proc_pads;
	struct delayed_work poll_work;
	struct mutex io_lock;
	int reg0;
	int version;
	int sig;
	bool enabled;
	bool pad_mode;
	bool irq_seen;
	bool eint_latched;
	u8 last_btn_mask;
	u32 ev_logged;
};

static bool apt32f_sig_valid(int sig)
{
	return (sig == APT32F_SIG_NUGGET || sig == APT32F_SIG_NUGGET2 || sig == APT32F_SIG_ALT);
}

static struct apt32f_wheel *g_apt32f;

static const unsigned short apt32f_scroll_keys[] = {
	[1] = KEY_UP,
	[2] = KEY_UP,
	[3] = KEY_DOWN,
	[4] = KEY_DOWN,
};

static const unsigned short apt32f_btn_keys[4] = {
	KEY_PLAYPAUSE,     /* bit 0 (1) */
	KEY_NEXTSONG,      /* bit 1 (2) */
	KEY_BACK,          /* bit 2 (4) - Menu */
	KEY_PREVIOUSSONG,  /* bit 3 (8) */
};

static int apt32f_read_reg(struct i2c_client *client, u8 reg)
{
	u8 val = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = &val },
	};
	int ret = i2c_transfer(client->adapter, msgs, 2);

	return (ret == 2) ? (int)val : ret;
}

static int apt32f_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = 2,
		.buf = buf,
	};
	int ret = i2c_transfer(client->adapter, &msg, 1);

	return (ret == 1) ? 0 : ret;
}

static void apt32f_read_frame(struct apt32f_wheel *w)
{
	int r1, r2, r3, r4, r5, r6, i;

	mutex_lock(&w->io_lock);
	if (!w->enabled) {
		mutex_unlock(&w->io_lock);
		return;
	}

	r1 = apt32f_read_reg(w->client, 1);
	if (r1 != APT32F_VALID) {
		mutex_unlock(&w->io_lock);
		return;
	}

	r2 = apt32f_read_reg(w->client, 2);
	r3 = apt32f_read_reg(w->client, 3);
	r4 = apt32f_read_reg(w->client, 4);
	r5 = apt32f_read_reg(w->client, 5);
	r6 = apt32f_read_reg(w->client, 6);
	/* Auto-heal if the APT32F MCU ever silently drops out of raw pad mode */
	if (w->pad_mode && r5 >= 0 && r5 != APT32F_MODE_PADS)
		apt32f_write_reg(w->client, APT32F_REG_MODE, APT32F_MODE_PADS);
	(void)r6;

	if (r2 < 0 || r3 < 0 || r4 < 0) {
		mutex_unlock(&w->io_lock);
		return;
	}

	if (r2 != 0 && w->ev_logged < 12) {
		w->ev_logged++;
		dev_info(&w->client->dev, "frame r1=0x%02x r2=%d r3=0x%02x r4=%d\n",
			 r1, r2, r3, r4);
	}

	if (r2 == APT32F_CLASS_SCROLL) {
		if (!w->pad_mode &&
		    r4 > 0 && r4 < (int)ARRAY_SIZE(apt32f_scroll_keys) && apt32f_scroll_keys[r4]) {
			unsigned short key = apt32f_scroll_keys[r4];

			input_report_key(w->input, key, 1);
			input_sync(w->input);
			input_report_key(w->input, key, 0);
			input_sync(w->input);
		}
	} else if (r2 == APT32F_CLASS_PRESS || r2 == APT32F_CLASS_RELEASE) {
		u8 r3_mask = (u8)r3 & 0x0f;
		u8 mask;
		u8 diff;

		if (r2 == APT32F_CLASS_PRESS)
			mask = r3_mask;
		else
			mask = r3_mask ? (w->last_btn_mask & ~r3_mask) : 0;

		diff = mask ^ w->last_btn_mask;
		if (diff) {
			for (i = 0; i < 4; i++) {
				if (diff & BIT(i))
					input_report_key(w->input, apt32f_btn_keys[i],
							 !!(mask & BIT(i)));
			}
			input_sync(w->input);
			w->last_btn_mask = mask;
		}
	}
	mutex_unlock(&w->io_lock);
}

static void apt32f_poll_work(struct work_struct *work)
{
	struct apt32f_wheel *w = container_of(to_delayed_work(work),
					      struct apt32f_wheel, poll_work);

	if (!w->enabled)
		return;

	if (w->eint_base) {
		u32 sta = readl(w->eint_base + MT6572_EINT_STA);

		if (sta & w->eint_bit) {
			writel(w->eint_bit, w->eint_base + MT6572_EINT_INTACK);
			mb();
		}
	}

	/* Always poll regs 1..6 while display/wheel is enabled (paused when
	 * /proc/tpd_keys_enable=0 on screen-off) so mechanical nav buttons
	 * (MENU/PREV/NEXT/PLAY) never go dead even if EINT2 stops firing or
	 * smooth-wheel raw-pad mode (reg5=2) is active. */
	apt32f_read_frame(w);

	if (w->enabled) {
		/* Poll at ~33 Hz in raw-pad mode (so mechanical nav buttons stay
		 * responsive while cutting idle 100 Hz I2C wakeups by 3x), or
		 * ~20 Hz fallback when EINT2 IRQ is handling normal mode. */
		unsigned long delay = msecs_to_jiffies(w->pad_mode ? 30 : 50);

		queue_delayed_work(system_highpri_wq, &w->poll_work,
				   delay ? delay : 1);
	}
}

static irqreturn_t apt32f_eint_hardirq(int irq, void *dev_id)
{
	struct apt32f_wheel *w = dev_id;
	u32 sta;

	if (!w->eint_base)
		return IRQ_WAKE_THREAD;

	sta = readl(w->eint_base + MT6572_EINT_STA);
	if (!(sta & w->eint_bit))
		return IRQ_NONE;

	/* Mask & ack EINT2 edge latch before waking thread so a new pulse during
	 * I2C transfer latches cleanly and fires immediately after unmask. */
	writel(w->eint_bit, w->eint_base + MT6572_EINT_MASK_SET);
	writel(w->eint_bit, w->eint_base + MT6572_EINT_INTACK);
	mb();
	return IRQ_WAKE_THREAD;
}

static irqreturn_t apt32f_eint_thread(int irq, void *dev_id)
{
	struct apt32f_wheel *w = dev_id;

	w->irq_seen = true;
	apt32f_read_frame(w);

	if (w->eint_base) {
		writel(w->eint_bit, w->eint_base + MT6572_EINT_MASK_CLR);
		mb();
	}
	return IRQ_HANDLED;
}

static ssize_t tpd_enable_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	char tmp[4];
	int len = scnprintf(tmp, sizeof(tmp), "%d\n",
			    (g_apt32f && g_apt32f->enabled) ? 1 : 0);

	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t tpd_enable_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	char tmp[8];
	size_t n = min(count, sizeof(tmp) - 1);

	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';

	if (g_apt32f) {
		bool en = (tmp[0] != '0');

		if (en != g_apt32f->enabled) {
			mutex_lock(&g_apt32f->io_lock);
			g_apt32f->enabled = en;
			if (!en) {
				g_apt32f->pad_mode = false;
				apt32f_write_reg(g_apt32f->client, APT32F_REG_MODE, APT32F_MODE_SLEEP);
				apt32f_write_reg(g_apt32f->client, 6, 0x55);
			} else {
				apt32f_write_reg(g_apt32f->client, APT32F_REG_MODE, APT32F_MODE_NORMAL);
				apt32f_write_reg(g_apt32f->client, 6, 0x00);
			}
			mutex_unlock(&g_apt32f->io_lock);
			if (en)
				queue_delayed_work(system_highpri_wq, &g_apt32f->poll_work, 1);
			else
				cancel_delayed_work_sync(&g_apt32f->poll_work);
		}
	}
	return count;
}

static const struct proc_ops tpd_enable_fops = {
	.proc_read = tpd_enable_read,
	.proc_write = tpd_enable_write,
};

static ssize_t wheel_pads_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	char tmp[16];
	int len;

	if (!g_apt32f)
		return -ENODEV;

	mutex_lock(&g_apt32f->io_lock);
	if (!g_apt32f->pad_mode) {
		len = scnprintf(tmp, sizeof(tmp), "off\n");
	} else {
		int lo = apt32f_read_reg(g_apt32f->client, APT32F_REG_MASK_LO);
		int hi = apt32f_read_reg(g_apt32f->client, APT32F_REG_MASK_HI);

		if (lo < 0 || hi < 0) {
			mutex_unlock(&g_apt32f->io_lock);
			return -EIO;
		}
		len = scnprintf(tmp, sizeof(tmp), "0x%04x\n",
				((((unsigned int)hi) << 8) | (unsigned int)lo) & 0x00ffU);
	}
	mutex_unlock(&g_apt32f->io_lock);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t wheel_pads_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	char tmp[8];
	size_t n = min(count, sizeof(tmp) - 1);
	bool want_on;
	int ret;

	if (!g_apt32f)
		return -ENODEV;
	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';
	want_on = (tmp[0] == '1');

	mutex_lock(&g_apt32f->io_lock);
	if (want_on) {
		int sig = apt32f_read_reg(g_apt32f->client, APT32F_REG_SIG);

		if (!apt32f_sig_valid(sig)) {
			mutex_unlock(&g_apt32f->io_lock);
			return -ENODEV;
		}
		g_apt32f->sig = sig;
	}
	ret = apt32f_write_reg(g_apt32f->client, APT32F_REG_MODE,
			       want_on ? APT32F_MODE_PADS : APT32F_MODE_SLEEP);
	if (ret == 0)
		g_apt32f->pad_mode = want_on;
	mutex_unlock(&g_apt32f->io_lock);
	return (ret == 0) ? (ssize_t)count : -EIO;
}

static const struct proc_ops wheel_pads_fops = {
	.proc_read = wheel_pads_read,
	.proc_write = wheel_pads_write,
};

static int apt32f_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct apt32f_wheel *w;
	u32 eint_phys = 0, eint_num = 2;
	int i, ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->client = client;
	w->enabled = true;
	mutex_init(&w->io_lock);
	INIT_DELAYED_WORK(&w->poll_work, apt32f_poll_work);
	w->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(w->reset))
		return dev_err_probe(dev, PTR_ERR(w->reset), "reset gpio\n");

	if (of_property_read_u32(dev->of_node, "innioasis,eint-base", &eint_phys) == 0 && eint_phys) {
		of_property_read_u32(dev->of_node, "innioasis,eint-num", &eint_num);
		w->eint_bit = BIT(eint_num & 31);
		w->eint_base = devm_ioremap(dev, eint_phys, 0x1000);
		if (!w->eint_base)
			return -ENOMEM;
	}

	/* Exact Y1 3.4 tpd_probe reset sequence on GPIO134 (active-low):
	 * physical HIGH 10ms -> LOW 10ms -> HIGH 150ms */
	if (w->reset) {
		gpiod_set_value_cansleep(w->reset, 0);
		msleep(10);
		gpiod_set_value_cansleep(w->reset, 1);
		msleep(10);
		gpiod_set_value_cansleep(w->reset, 0);
		msleep(150);
	}

	w->reg0 = apt32f_read_reg(client, 0);
	w->version = apt32f_read_reg(client, 6);
	w->sig = apt32f_read_reg(client, APT32F_REG_SIG);
	i2c_set_clientdata(client, w);
	g_apt32f = w;

	w->input = devm_input_allocate_device(dev);
	if (!w->input)
		return -ENOMEM;

	w->input->name = "APT32F click-wheel";
	w->input->id.bustype = BUS_I2C;
	w->input->dev.parent = dev;
	for (i = 0; i < (int)ARRAY_SIZE(apt32f_scroll_keys); i++)
		if (apt32f_scroll_keys[i])
			input_set_capability(w->input, EV_KEY, apt32f_scroll_keys[i]);
	for (i = 0; i < (int)ARRAY_SIZE(apt32f_btn_keys); i++)
		input_set_capability(w->input, EV_KEY, apt32f_btn_keys[i]);

	ret = input_register_device(w->input);
	if (ret)
		return ret;

	w->proc_enable = proc_create("tpd_keys_enable", 0666, NULL, &tpd_enable_fops);
	if (apt32f_sig_valid(w->sig)) {
		w->proc_pads = proc_create("y1_wheel_pads", 0666, NULL, &wheel_pads_fops);
		dev_info(dev, "8-pad smooth clickwheel enabled (/proc/y1_wheel_pads, sig=0x%02x)\n",
			 w->sig);
	}

	if (w->eint_base) {
		/* Mask & ack only our EINT2 line so we never clobber PMIC EINT16. */
		writel(w->eint_bit, w->eint_base + MT6572_EINT_MASK_SET);
		writel(w->eint_bit, w->eint_base + MT6572_EINT_INTACK);
		/* Configure MT6572 EINT2: edge-sensitive, falling-edge, Domain 0 AP */
		writel(w->eint_bit, w->eint_base + MT6572_EINT_SENS_CLR);
		writel(w->eint_bit, w->eint_base + MT6572_EINT_POL_CLR);
		writel(readl(w->eint_base + MT6572_EINT_D0EN) | w->eint_bit,
		       w->eint_base + MT6572_EINT_D0EN);
		writel(w->eint_bit, w->eint_base + MT6572_EINT_INTACK);
		mb();
	}

	/* Poll regs 1..6 every 1 jiffy (10ms / 100 Hz) on high-priority workqueue
	 * while enabled (stops completely when /proc/tpd_keys_enable=0 on sleep).
	 * Avoid requesting EINT2 GIC IRQ 33 which storms on MT6572 sysirq. */
	queue_delayed_work(system_highpri_wq, &w->poll_work, 1);

	dev_info(dev, "APT32F click-wheel ready (r0=%d, fw=%d, 10ms highpri poll)\n",
		 w->reg0, w->version);
	return 0;
}

static void apt32f_remove(struct i2c_client *client)
{
	struct apt32f_wheel *w = i2c_get_clientdata(client);

	if (w) {
		cancel_delayed_work_sync(&w->poll_work);
		if (w->eint_base)
			writel(w->eint_bit, w->eint_base + MT6572_EINT_MASK_SET);
		if (w->proc_pads)
			proc_remove(w->proc_pads);
		if (w->proc_enable)
			proc_remove(w->proc_enable);
		if (g_apt32f == w)
			g_apt32f = NULL;
	}
}

static const struct of_device_id apt32f_of_match[] = {
	{ .compatible = "innioasis,apt32f-wheel" },
	{}
};
MODULE_DEVICE_TABLE(of, apt32f_of_match);

static const struct i2c_device_id apt32f_id[] = {
	{ "apt32f-wheel" },
	{}
};
MODULE_DEVICE_TABLE(i2c, apt32f_id);

static struct i2c_driver apt32f_driver = {
	.driver = {
		.name = "apt32f-wheel",
		.of_match_table = apt32f_of_match,
	},
	.probe = apt32f_probe,
	.remove = apt32f_remove,
	.id_table = apt32f_id,
};
module_i2c_driver(apt32f_driver);

MODULE_DESCRIPTION("Innioasis Y1 APT32F1203 click-wheel and nav button driver");
MODULE_LICENSE("GPL");
