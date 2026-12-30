// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) MUSB Peripheral Glue Driver
 * Hardware-verified from Y1 3.4 vmlinux:
 *   - MAC base: 0x11100000 (L1INTS=+0xa0, L1INTM=+0xa4, W1C INTRUSB/TX/RX)
 *   - PHY base: 0x11110800 (USB_SIF_BASE + 0x800)
 *   - IRQ:      52 (GIC_SPI 20, level low)
 *   - Clocks:   CG_CTRL1 BIT(13) (MT_CG_USB_SW_CG) + 0x10205140 BIT(28) (USB_48M)
 * Instantiates musb-hdrc in peripheral mode for USB CDC-ACM, ConfigFS,
 * Mass Storage, RNDIS/ECM, and /dev/raw-gadget (y2linux-vpod).
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/musb.h>
#include <linux/usb/otg.h>
#include <linux/usb/phy.h>
#include "../../drivers/usb/musb/musb_core.h"
#include "../../drivers/usb/musb/musb_dma.h"

#define MT6572_USB_L1INTS      0x00a0
#define MT6572_USB_L1INTM      0x00a4
#define MT6572_USB_L1_PIO      0x00000007U /* TX | RX | USBCOM */
#define MT6572_USB_L1_DMA      0x0000000fU /* TX | RX | USBCOM | HSDMA */

#define MT6572_USB_48M_PHYS    0x10205140
#define MT6572_USB_48M_BIT     BIT(28)

struct y1_usb_glue {
	struct device *dev;
	struct platform_device *musb;
	struct clk *clk;
	struct regulator *vusb;
	void __iomem *phy;
	void __iomem *mregs;
	struct usb_phy xceiv;
	struct usb_otg otg;
	struct mutex pm_lock;
	bool usb_powered;
};

static struct y1_usb_glue *g_y1_usb;
static bool y1_usb_pm_en = false;
module_param_named(usb_pm, y1_usb_pm_en, bool, 0644);
static irqreturn_t y1_musb_interrupt(int irq, void *__hci);

static void y1_usb_set_48m(bool on)
{
	void __iomem *reg = ioremap(MT6572_USB_48M_PHYS, 4);
	u32 val;
	if (!reg)
		return;
	val = readl(reg);
	if (on)
		val |= MT6572_USB_48M_BIT;
	else
		val &= ~MT6572_USB_48M_BIT;
	writel(val, reg);
	iounmap(reg);
}

static void y1_usb_enable_48m(void)
{
	y1_usb_set_48m(true);
}

static void y1_usb_phy_suspend(void __iomem *mregs, void __iomem *phy)
{
	if (mregs) {
		writel(0, mregs + MT6572_USB_L1INTM);
		writeb(readb(mregs + MUSB_POWER) & ~MUSB_POWER_SOFTCONN,
		       mregs + MUSB_POWER);
	}
	if (!phy)
		return;
	/* MT6572 USB PHY save-current sequence: release B-valid, enter SUSPENDM=0 */
	writeb(readb(phy + 0x6c) & ~0x2e, phy + 0x6c);
	writeb(readb(phy + 0x6a) | 0x04, phy + 0x6a);
	writeb(readb(phy + 0x68) | 0x40, phy + 0x68);
	udelay(100);
}

static void y1_usb_phy_recover(void __iomem *mregs, void __iomem *phy)
{
	/* Match Y1 3.4 usb_phy_poweron (0xc03a7858..0xc03a78c4) + Y2Linux recover/session */
	static const u8 steps[][3] = {
		{ 0x1d, 0x10, 0x00 },
		{ 0x6b, 0x04, 0x00 },
		{ 0x6e, 0x01, 0x00 },
		{ 0x6a, 0x04, 0x00 },
		{ 0x68, 0x40, 0x00 },
		{ 0x68, 0x80, 0x00 },
		{ 0x68, 0x30, 0x00 },
		{ 0x68, 0x04, 0x00 },
		{ 0x69, 0x3c, 0x00 },
		{ 0x6a, 0x10, 0x00 },
		{ 0x6a, 0x20, 0x00 },
		{ 0x6a, 0x08, 0x00 },
		{ 0x6a, 0x02, 0x00 },
		{ 0x6a, 0x80, 0x00 },
		{ 0x1a, 0x80, 0x00 },
		{ 0x1a, 0x00, 0x10 },
		{ 0x6d, 0x3e, 0x00 },
	};
	unsigned int i;

	/* Quiesce MAC interrupts and disconnect before touching PHY digital inputs */
	writel(0, mregs + MT6572_USB_L1INTM);
	writeb(0, mregs + MUSB_INTRUSBE);
	writew(0, mregs + MUSB_INTRTXE);
	writew(0, mregs + MUSB_INTRRXE);
	writeb(0, mregs + MUSB_POWER);
	writeb(0, mregs + MUSB_DEVCTL);
	udelay(50);

	if (!phy)
		return;

	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		u8 v = readb(phy + steps[i][0]);
		v = (v & ~steps[i][1]) | steps[i][2];
		writeb(v, phy + steps[i][0]);
	}
	udelay(800);

	/* Peripheral session start (0xc03a78a0..0xc03a78c4): force B-device valid */
	writeb(readb(phy + 0x6c) & ~0x10, phy + 0x6c);
	writeb(readb(phy + 0x6c) | 0x2e, phy + 0x6c);
	writeb(readb(phy + 0x6d) | 0x3e, phy + 0x6d);
	udelay(100);
}

static u8 y1_musb_readb(void __iomem *base, u32 offset)
{
	return readb(base + offset);
}

static u16 y1_musb_readw(void __iomem *base, u32 offset)
{
	return readw(base + offset);
}

static void y1_musb_writeb(void __iomem *base, u32 offset, u8 value)
{
	if (offset == MUSB_DEVCTL)
		value &= ~(MUSB_DEVCTL_SESSION | MUSB_DEVCTL_HR);
	writeb(value, base + offset);
}

static void y1_musb_writew(void __iomem *base, u32 offset, u16 value)
{
	writew(value, base + offset);
}

/* MediaTek MUSB interrupt status registers are Write-1-to-Clear (W1C) */
static u8 y1_musb_clearb(void __iomem *base, u32 offset)
{
	u8 v = readb(base + offset);
	writeb(v, base + offset);
	return v;
}

static u16 y1_musb_clearw(void __iomem *base, u32 offset)
{
	u16 v = readw(base + offset);
	writew(v, base + offset);
	return v;
}

static int y1_set_peripheral(struct usb_otg *otg, struct usb_gadget *gadget)
{
	otg->gadget = gadget;
	return 0;
}

static int y1_musb_set_mode(struct musb *musb, u8 mode)
{
	return mode == MUSB_PERIPHERAL ? 0 : -EOPNOTSUPP;
}

static int y1_musb_init(struct musb *musb)
{
	if (!g_y1_usb)
		return -ENODEV;

	y1_usb_phy_recover(musb->mregs, g_y1_usb->phy);

	g_y1_usb->otg.usb_phy = &g_y1_usb->xceiv;
	g_y1_usb->otg.set_peripheral = y1_set_peripheral;
	g_y1_usb->xceiv.type = USB_PHY_TYPE_USB2;
	g_y1_usb->xceiv.otg = &g_y1_usb->otg;
	g_y1_usb->xceiv.last_event = USB_EVENT_VBUS;
	ATOMIC_INIT_NOTIFIER_HEAD(&g_y1_usb->xceiv.notifier);

	musb->xceiv = &g_y1_usb->xceiv;
	musb->is_host = false;
	musb->isr = y1_musb_interrupt;
	g_y1_usb->mregs = musb->mregs;

	dev_info(g_y1_usb->dev, "MT6572 MUSB init: devctl=0x%02x power=0x%02x cfg=0x%02x\n",
		 readb(musb->mregs + MUSB_DEVCTL),
		 readb(musb->mregs + MUSB_POWER),
		 readb(musb->mregs + 0x1f));
	return 0;
}

static int y1_musb_exit(struct musb *musb)
{
	writel(0, musb->mregs + MT6572_USB_L1INTM);
	writeb(readb(musb->mregs + MUSB_POWER) & ~MUSB_POWER_SOFTCONN,
	       musb->mregs + MUSB_POWER);
	return 0;
}

static void y1_musb_enable(struct musb *musb)
{
	/* Ensure HS enabled & unmask MediaTek L1 TX/RX/USBCOM (+ HSDMA if active) */
	writeb(readb(musb->mregs + MUSB_POWER) | MUSB_POWER_HSENAB,
	       musb->mregs + MUSB_POWER);
	writel(musb->dma_controller ? MT6572_USB_L1_DMA : MT6572_USB_L1_PIO,
	       musb->mregs + MT6572_USB_L1INTM);
}

static void y1_musb_disable(struct musb *musb)
{
	writel(0, musb->mregs + MT6572_USB_L1INTM);
}

#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
static struct dma_controller y1_dma_orig;
static struct {
	struct dma_channel *ch;
	bool transmit;
} y1_dma_ch[8];

static struct dma_channel *y1_dma_alloc(struct dma_controller *c,
					struct musb_hw_ep *ep, u8 transmit)
{
	struct dma_channel *ch = y1_dma_orig.channel_alloc(c, ep, transmit);
	unsigned int i;

	if (!ch)
		return NULL;
	for (i = 0; i < ARRAY_SIZE(y1_dma_ch); i++) {
		if (!y1_dma_ch[i].ch) {
			y1_dma_ch[i].ch = ch;
			y1_dma_ch[i].transmit = !!transmit;
			break;
		}
	}
	return ch;
}

static void y1_dma_release(struct dma_channel *ch)
{
	unsigned int i;

	y1_dma_orig.channel_release(ch);
	for (i = 0; i < ARRAY_SIZE(y1_dma_ch); i++) {
		if (y1_dma_ch[i].ch == ch) {
			y1_dma_ch[i].ch = NULL;
			break;
		}
	}
}

static int y1_dma_is_compatible(struct dma_channel *ch, u16 packet,
				void *buf, u32 len)
{
	unsigned int i;

	if (len < 64 || ((uintptr_t)buf & 3))
		return false;
	for (i = 0; i < ARRAY_SIZE(y1_dma_ch); i++) {
		if (y1_dma_ch[i].ch == ch)
			return y1_dma_ch[i].transmit;
	}
	return false;
}

static struct dma_controller *y1_musb_dma_init(struct musb *musb, void __iomem *base)
{
	struct dma_controller *dma = musbhs_dma_controller_create_noirq(musb, base);
	if (IS_ERR_OR_NULL(dma)) {
		dev_warn(musb->controller, "MT6572 MUSB HSDMA unavailable, using PIO\n");
		return NULL;
	}
	y1_dma_orig = *dma;
	memset(y1_dma_ch, 0, sizeof(y1_dma_ch));
	dma->channel_alloc = y1_dma_alloc;
	dma->channel_release = y1_dma_release;
	dma->is_compatible = y1_dma_is_compatible;
	musb->g.quirk_avoids_skb_reserve = 1;
	writel(0xff0000ff, base + 0x200);
	dev_info(musb->controller, "MT6572 MUSB Inventra HSDMA enabled (TX DMA + double-FIFO RX PIO)\n");
	return dma;
}

static void y1_musb_dma_exit(struct dma_controller *dma)
{
	musbhs_dma_controller_destroy(dma);
	memset(y1_dma_ch, 0, sizeof(y1_dma_ch));
}
#endif

static irqreturn_t y1_musb_interrupt(int irq, void *__hci)
{
	struct musb *musb = __hci;
	unsigned long flags;
	u32 status, mask, owned, unowned, pending;
	irqreturn_t retval = IRQ_NONE;

	spin_lock_irqsave(&musb->lock, flags);
	owned = musb->dma_controller ? MT6572_USB_L1_DMA : MT6572_USB_L1_PIO;
	status = readl(musb->mregs + MT6572_USB_L1INTS);
	mask = readl(musb->mregs + MT6572_USB_L1INTM);
	unowned = status & mask & ~owned;
	if (unowned) {
		mask &= ~unowned;
		writel(mask, musb->mregs + MT6572_USB_L1INTM);
		retval = IRQ_HANDLED;
	}
	pending = status & mask;
	if (pending & MT6572_USB_L1_PIO) {
		musb->int_usb = y1_musb_clearb(musb->mregs, MUSB_INTRUSB) &
				readb(musb->mregs + MUSB_INTRUSBE);
		musb->int_tx = y1_musb_clearw(musb->mregs, MUSB_INTRTX) &
			       readw(musb->mregs + MUSB_INTRTXE);
		musb->int_rx = y1_musb_clearw(musb->mregs, MUSB_INTRRX) &
			       readw(musb->mregs + MUSB_INTRRXE);
		musb->int_usb &= MUSB_INTR_SUSPEND | MUSB_INTR_RESUME |
				 MUSB_INTR_RESET | MUSB_INTR_DISCONNECT;
		if (musb->int_usb & MUSB_INTR_RESET) {
			writeb(0, musb->mregs + MUSB_INDEX);
			writeb(0, musb->mregs + MUSB_FADDR);
		}
		if (musb->int_usb || musb->int_tx || musb->int_rx)
			retval = musb_interrupt(musb);
		else
			retval = IRQ_HANDLED;
	}
	spin_unlock_irqrestore(&musb->lock, flags);

#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
	if ((pending & BIT(3)) && musb->dma_controller &&
	    !(musb->int_usb & (MUSB_INTR_DISCONNECT | MUSB_INTR_RESET))) {
		if (dma_controller_irq(irq, musb->dma_controller) == IRQ_HANDLED)
			retval = IRQ_HANDLED;
	}
#endif
	return retval;
}

static const struct musb_platform_ops y1_musb_ops = {
	.quirks = MUSB_INDEXED_EP | MUSB_PRESERVE_SESSION |
		  (IS_ENABLED(CONFIG_USB_INVENTRA_DMA) ? MUSB_DMA_INVENTRA : 0),
	.init = y1_musb_init,
	.exit = y1_musb_exit,
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
	.dma_init = y1_musb_dma_init,
	.dma_exit = y1_musb_dma_exit,
#endif
	.enable = y1_musb_enable,
	.disable = y1_musb_disable,
	.set_mode = y1_musb_set_mode,
	.readb = y1_musb_readb,
	.readw = y1_musb_readw,
	.writeb = y1_musb_writeb,
	.writew = y1_musb_writew,
	.clearb = y1_musb_clearb,
	.clearw = y1_musb_clearw,
};

/* Double-buffered EP1 TX/RX for high-speed USB Mass Storage + HSDMA (3904 + 64 EP0 = 3968 <= 4096B) */
static const struct musb_fifo_cfg y1_fifo_cfg[] = {
	MUSB_EP_FIFO_DOUBLE(1, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(1, FIFO_RX, 512),
	MUSB_EP_FIFO_SINGLE(2, FIFO_TX, 512),
	MUSB_EP_FIFO_SINGLE(3, FIFO_TX, 512),
	MUSB_EP_FIFO_SINGLE(3, FIFO_RX, 512),
	MUSB_EP_FIFO_SINGLE(4, FIFO_TX, 256),
};

static const struct musb_hdrc_config y1_musb_config = {
	.fifo_cfg = y1_fifo_cfg,
	.fifo_cfg_size = ARRAY_SIZE(y1_fifo_cfg),
	.multipoint = true,
	.num_eps = 5,
	.ram_bits = 10,
	.maximum_speed = USB_SPEED_HIGH,
};

static const struct musb_hdrc_platform_data y1_musb_pdata = {
	.mode = MUSB_PERIPHERAL,
	.config = &y1_musb_config,
	.platform_ops = &y1_musb_ops,
};

static int y1_usb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_usb_glue *glue;
	struct resource *mac_res;
	struct resource musb_res[2];
	struct platform_device_info pinfo = {};
	int irq, ret;

	glue = devm_kzalloc(dev, sizeof(*glue), GFP_KERNEL);
	if (!glue)
		return -ENOMEM;
	glue->dev = dev;

	mac_res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!mac_res)
		return -EINVAL;

	glue->phy = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(glue->phy))
		glue->phy = NULL;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	mutex_init(&glue->pm_lock);
	glue->vusb = devm_regulator_get_optional(dev, "vusb");
	if (IS_ERR(glue->vusb))
		glue->vusb = NULL;
	if (glue->vusb)
		(void)regulator_enable(glue->vusb);

	y1_usb_enable_48m();

	glue->clk = devm_clk_get_optional(dev, "usb");
	if (IS_ERR(glue->clk))
		return PTR_ERR(glue->clk);
	ret = clk_prepare_enable(glue->clk);
	if (ret)
		return ret;
	glue->usb_powered = true;

	glue->xceiv.dev = dev;
	glue->xceiv.label = "y1-usb-phy";
	glue->xceiv.otg = &glue->otg;
	g_y1_usb = glue;

	memset(musb_res, 0, sizeof(musb_res));
	musb_res[0] = *mac_res;
	musb_res[1].start = irq;
	musb_res[1].end = irq;
	musb_res[1].flags = IORESOURCE_IRQ;
	musb_res[1].name = "mc";

	pinfo.parent = dev;
	pinfo.name = "musb-hdrc";
	pinfo.id = PLATFORM_DEVID_AUTO;
	pinfo.res = musb_res;
	pinfo.num_res = ARRAY_SIZE(musb_res);
	pinfo.data = &y1_musb_pdata;
	pinfo.size_data = sizeof(y1_musb_pdata);
	pinfo.dma_mask = DMA_BIT_MASK(32);

	glue->musb = platform_device_register_full(&pinfo);
	if (IS_ERR(glue->musb)) {
		clk_disable_unprepare(glue->clk);
		return PTR_ERR(glue->musb);
	}

	platform_set_drvdata(pdev, glue);
	dev_info(dev, "MT6572 MUSB peripheral glue registered (mac=%pR irq=%d)\n", mac_res, irq);
	return 0;
}

void y1_usb_set_vbus_state(bool online)
{
	struct y1_usb_glue *glue = g_y1_usb;

	if (!glue || !y1_usb_pm_en)
		return;

	mutex_lock(&glue->pm_lock);
	if (!online && glue->usb_powered) {
		y1_usb_phy_suspend(glue->mregs, glue->phy);
		y1_usb_set_48m(false);
		clk_disable_unprepare(glue->clk);
		if (glue->vusb)
			regulator_disable(glue->vusb);
		glue->usb_powered = false;
		dev_info(glue->dev, "USB unplugged: PHY/48M/VUSB powered down\n");
	} else if (online && !glue->usb_powered) {
		if (glue->vusb)
			(void)regulator_enable(glue->vusb);
		(void)clk_prepare_enable(glue->clk);
		y1_usb_set_48m(true);
		if (glue->mregs) {
			y1_usb_phy_recover(glue->mregs, glue->phy);
			writeb(readb(glue->mregs + MUSB_POWER) | MUSB_POWER_HSENAB | MUSB_POWER_SOFTCONN,
			       glue->mregs + MUSB_POWER);
			writel(MT6572_USB_L1_DMA, glue->mregs + MT6572_USB_L1INTM);
		}
		glue->usb_powered = true;
		dev_info(glue->dev, "USB plugged in: PHY/48M/VUSB restored\n");
	}
	mutex_unlock(&glue->pm_lock);
}
EXPORT_SYMBOL_GPL(y1_usb_set_vbus_state);

static const struct of_device_id y1_usb_match[] = {
	{ .compatible = "innioasis,y1-usb" },
	{}
};

static struct platform_driver y1_usb_driver = {
	.probe = y1_usb_probe,
	.driver = {
		.name = "y1-usb",
		.of_match_table = y1_usb_match,
	},
};
builtin_platform_driver(y1_usb_driver);
