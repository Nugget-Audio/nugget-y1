// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Native Hardware FIFO I2C Master Driver
 *
 * Hardware-verified from stock Y1 3.4 vmlinux (mt_i2c @ 0xc042fd34..0xc0431140):
 *   - MT6572 APDMA uses separate TX/RX channels (unlike mt6577/mt6582 combined
 *     single-channel APDMA assumed by upstream i2c-mt65xx.c), and WRRD uses
 *     OFFSET_TRANSFER_LEN_AUX (+0x6c) for the read length.
 *   - Using MT6572's native 8-byte hardware FIFO (DATA_PORT +0x00) with the
 *     exact stock register sequence handles all <=8 byte W, R, and WRRD
 *     transactions cleanly with zero APDMA channel mismatch.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define MT6572_I2C_DATA_PORT        0x00
#define MT6572_I2C_SLAVE_ADDR       0x04
#define MT6572_I2C_INTR_MASK        0x08
#define MT6572_I2C_INTR_STAT        0x0c
#define MT6572_I2C_CONTROL          0x10
#define MT6572_I2C_TRANSFER_LEN     0x14
#define MT6572_I2C_TRANSAC_LEN      0x18
#define MT6572_I2C_DELAY_LEN        0x1c
#define MT6572_I2C_TIMING           0x20
#define MT6572_I2C_START            0x24
#define MT6572_I2C_FIFO_STAT        0x30
#define MT6572_I2C_FIFO_ADDR_CLR    0x38
#define MT6572_I2C_IO_CONFIG        0x40
#define MT6572_I2C_HS               0x48
#define MT6572_I2C_SOFTRESET        0x50
#define MT6572_I2C_DEBUGSTAT        0x64
#define MT6572_I2C_TRANSFER_LEN_AUX 0x6c

#define I2C_INTR_TRANSAC_COMP       BIT(0)
#define I2C_INTR_ACKERR             BIT(1)
#define I2C_INTR_HS_NACKERR         BIT(2)
#define I2C_INTR_ARB_LOST           BIT(4)
#define I2C_INTR_ALL                (I2C_INTR_TRANSAC_COMP | I2C_INTR_ACKERR | \
				     I2C_INTR_HS_NACKERR | I2C_INTR_ARB_LOST)

/* Stock MT6572 CONTROL base = 0x0128: ACKERR_DET_EN(0x20) | CLK_EXT_EN(0x08) | 0x100 */
#define I2C_CTRL_RS                 BIT(1)
#define I2C_CTRL_CLK_EXT_EN         BIT(3)
#define I2C_CTRL_DIR_CHANGE         BIT(4)
#define I2C_CTRL_ACKERR_DET_EN      BIT(5)
#define I2C_CTRL_BASE               (0x0100 | I2C_CTRL_ACKERR_DET_EN | I2C_CTRL_CLK_EXT_EN)

struct y1_i2c {
	struct device *dev;
	void __iomem *base;
	struct clk *clk;
	struct i2c_adapter adap;
	struct mutex lock;
	u16 timing_reg;
	u32 err_logged;
};

static void y1_i2c_reset_hw(struct y1_i2c *i2c)
{
	writew(1, i2c->base + MT6572_I2C_SOFTRESET);
	mb();
	writew(0, i2c->base + MT6572_I2C_SLAVE_ADDR);
	writew(I2C_INTR_ALL, i2c->base + MT6572_I2C_INTR_STAT);
	writew(1, i2c->base + MT6572_I2C_FIFO_ADDR_CLR);
	writew(0x0003, i2c->base + MT6572_I2C_IO_CONFIG);
	writew(i2c->timing_reg, i2c->base + MT6572_I2C_TIMING);
	writew(readw(i2c->base + MT6572_I2C_HS) & ~BIT(0), i2c->base + MT6572_I2C_HS);
	mb();
}

static int y1_i2c_do_fifo(struct y1_i2c *i2c, u16 addr,
			  const u8 *tx, u16 tx_len,
			  u8 *rx, u16 rx_len)
{
	bool wrrd = (tx_len > 0 && rx_len > 0);
	bool is_rd = (tx_len == 0 && rx_len > 0);
	u16 ctrl = I2C_CTRL_BASE;
	u16 slave = (addr << 1) | (is_rd ? 1 : 0);
	u16 stat = 0;
	int i, tries;

	if (tx_len > 8 || rx_len > 8 || (tx_len == 0 && rx_len == 0))
		return -EOPNOTSUPP;

	if (wrrd)
		ctrl |= I2C_CTRL_DIR_CHANGE | I2C_CTRL_RS;

	/* Match stock MT6572 mt_i2c FIFO sequence (0xc04306e0..0xc0430b94) */
	writew(0x0003, i2c->base + MT6572_I2C_IO_CONFIG);
	writew(i2c->timing_reg, i2c->base + MT6572_I2C_TIMING);
	writew(ctrl, i2c->base + MT6572_I2C_CONTROL);
	if (!(ctrl & I2C_CTRL_RS))
		writew(2, i2c->base + MT6572_I2C_DELAY_LEN);
	writew(slave, i2c->base + MT6572_I2C_SLAVE_ADDR);
	writew(I2C_INTR_ALL, i2c->base + MT6572_I2C_INTR_STAT);
	writew(1, i2c->base + MT6572_I2C_FIFO_ADDR_CLR);
	writew(0, i2c->base + MT6572_I2C_INTR_MASK);

	if (wrrd) {
		writew(tx_len, i2c->base + MT6572_I2C_TRANSFER_LEN);
		writew(rx_len, i2c->base + MT6572_I2C_TRANSFER_LEN_AUX);
		writew(2, i2c->base + MT6572_I2C_TRANSAC_LEN);
	} else {
		writew(is_rd ? rx_len : tx_len, i2c->base + MT6572_I2C_TRANSFER_LEN);
		writew(0, i2c->base + MT6572_I2C_TRANSFER_LEN_AUX);
		writew(1, i2c->base + MT6572_I2C_TRANSAC_LEN);
	}

	for (i = 0; i < tx_len; i++)
		writew(tx[i], i2c->base + MT6572_I2C_DATA_PORT);

	mb();
	writew(1, i2c->base + MT6572_I2C_START);
	mb();

	/* Poll INTR_STAT (a 2-byte 100kHz transfer completes in ~300 us) */
	for (tries = 0; tries < 500; tries++) {
		stat = readw(i2c->base + MT6572_I2C_INTR_STAT);
		if (stat & I2C_INTR_ALL)
			break;
		if (tries < 40)
			udelay(25);
		else
			usleep_range(100, 200);
	}

	writew(I2C_INTR_ALL, i2c->base + MT6572_I2C_INTR_STAT);

	if (!(stat & I2C_INTR_ALL)) {
		if (i2c->err_logged < 8) {
			i2c->err_logged++;
			dev_warn(i2c->dev,
				 "I2C timeout addr=0x%02x tx=%u rx=%u dbg=0x%04x fifo=0x%04x timing=0x%04x\n",
				 addr, tx_len, rx_len,
				 readw(i2c->base + MT6572_I2C_DEBUGSTAT),
				 readw(i2c->base + MT6572_I2C_FIFO_STAT),
				 i2c->timing_reg);
		}
		y1_i2c_reset_hw(i2c);
		return -ETIMEDOUT;
	}

	if (stat & (I2C_INTR_ACKERR | I2C_INTR_HS_NACKERR | I2C_INTR_ARB_LOST)) {
		if (i2c->err_logged < 8) {
			i2c->err_logged++;
			dev_warn(i2c->dev,
				 "I2C err stat=0x%04x addr=0x%02x tx=%u rx=%u dbg=0x%04x\n",
				 stat, addr, tx_len, rx_len,
				 readw(i2c->base + MT6572_I2C_DEBUGSTAT));
		}
		y1_i2c_reset_hw(i2c);
		return (stat & I2C_INTR_ARB_LOST) ? -EAGAIN : -ENXIO;
	}

	if (rx_len > 0) {
		for (i = 0; i < rx_len; i++)
			rx[i] = (u8)(readw(i2c->base + MT6572_I2C_DATA_PORT) & 0xff);
	}

	return 0;
}

static int y1_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct y1_i2c *i2c = i2c_get_adapdata(adap);
	int ret = 0, i = 0;

	mutex_lock(&i2c->lock);

	/* Combine write-then-read to the same slave into hardware WRRD */
	if (num == 2 &&
	    !(msgs[0].flags & I2C_M_RD) &&
	    (msgs[1].flags & I2C_M_RD) &&
	    msgs[0].addr == msgs[1].addr &&
	    msgs[0].len <= 8 && msgs[1].len <= 8) {
		ret = y1_i2c_do_fifo(i2c, msgs[0].addr,
				     msgs[0].buf, msgs[0].len,
				     msgs[1].buf, msgs[1].len);
		mutex_unlock(&i2c->lock);
		return ret ? ret : 2;
	}

	for (i = 0; i < num; i++) {
		if (msgs[i].flags & I2C_M_RD)
			ret = y1_i2c_do_fifo(i2c, msgs[i].addr, NULL, 0,
					     msgs[i].buf, msgs[i].len);
		else
			ret = y1_i2c_do_fifo(i2c, msgs[i].addr,
					     msgs[i].buf, msgs[i].len, NULL, 0);
		if (ret)
			break;
	}

	mutex_unlock(&i2c->lock);
	return ret ? ret : num;
}

static u32 y1_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm y1_i2c_algo = {
	.xfer = y1_i2c_xfer,
	.functionality = y1_i2c_func,
};

static int y1_i2c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_i2c *i2c;
	u16 boot_timing;
	int ret;

	i2c = devm_kzalloc(dev, sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return -ENOMEM;

	i2c->dev = dev;
	mutex_init(&i2c->lock);

	i2c->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2c->base))
		return PTR_ERR(i2c->base);

	i2c->clk = devm_clk_get_enabled(dev, "main");
	if (IS_ERR(i2c->clk))
		return dev_err_probe(dev, PTR_ERR(i2c->clk), "failed to get main clk\n");

	/* MT6572 I2C clock is bus_freq/12 (~11.375 MHz):
	 * sample_cnt_div=1 (div 2), step_cnt_div=28 (div 29) -> ~98 kHz.
	 * Preserve LK's timing if already programmed to a sane non-zero value. */
	boot_timing = readw(i2c->base + MT6572_I2C_TIMING);
	if (boot_timing && boot_timing != 0xffff && (boot_timing & 0x3f) >= 4)
		i2c->timing_reg = boot_timing;
	else
		i2c->timing_reg = (1 << 8) | 28; /* 0x011c */

	y1_i2c_reset_hw(i2c);

	strscpy(i2c->adap.name, dev_name(dev), sizeof(i2c->adap.name));
	i2c->adap.owner = THIS_MODULE;
	i2c->adap.algo = &y1_i2c_algo;
	i2c->adap.dev.parent = dev;
	i2c->adap.dev.of_node = dev->of_node;
	i2c_set_adapdata(&i2c->adap, i2c);

	platform_set_drvdata(pdev, i2c);
	ret = devm_i2c_add_adapter(dev, &i2c->adap);
	if (ret)
		return ret;

	dev_info(dev, "MT6572 FIFO I2C ready (boot_timing=0x%04x, use=0x%04x)\n",
		 boot_timing, i2c->timing_reg);
	return 0;
}

static const struct of_device_id y1_i2c_match[] = {
	{ .compatible = "innioasis,y1-i2c" },
	{}
};
MODULE_DEVICE_TABLE(of, y1_i2c_match);

static struct platform_driver y1_i2c_driver = {
	.probe = y1_i2c_probe,
	.driver = {
		.name = "y1-i2c",
		.of_match_table = y1_i2c_match,
	},
};
builtin_platform_driver(y1_i2c_driver);

MODULE_DESCRIPTION("Innioasis Y1 (MT6572) Hardware FIFO I2C Master Driver");
MODULE_LICENSE("GPL");
