// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572 + MT6627) CONSYS Connectivity Owner
 * Ported from Y2Linux MT6582/MT6627 driver with MT6572 SPM/INFRACFG/TOPRGU
 * power-domain, EMI remap (0x9df00000 -> 0x19df), and BTIF/APDMA bindings.
 * Exposes standard Linux Bluetooth (hci0) and cfg80211 Wi-Fi (wlan0).
 */
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include "conn.h"

#define MT6572_TOPCKGEN_BASE     0x10000000
#define MT6572_SPM_BASE          0x10006000
#define MT6572_INFRACFG_BASE     0x10001000
#define MT6572_TOPRGU_BASE       0x10007000
#define MT6572_CONN_EMI_PHYS     0x9df00000U
#define MT6572_CONN_EMI_REMAP    0x19dfU
#define MT6572_CONN_PROT_MASK    0x0011U
#define MT6572_RGU_SWSYSRST      0x0018
#define MT6572_RGU_KEY           0x88000000U
#define MT6572_RGU_CONN_BIT      BIT(12)

static void __iomem *g_topck;
static void __iomem *g_spm;
static void __iomem *g_infra;
static void __iomem *g_rgu;
static struct y2_conn *g_y1_conn;

static void y1_conn_reset_ctrl(bool assert)
{
	/* MT6572 CONSYS reset is driven by SPM_CONN_PWR_CON bit 0 (PWR_RST_B)
	 * inside spm_mtcmos_ctrl_connsys; TOPRGU+0x18 is not used on MT6572. */
	(void)assert;
}

static int y1_infra_conn_protect(bool enable)
{
	u32 val;

	if (!g_infra)
		return -ENODEV;
	val = readl(g_infra + 0x220);
	if (enable)
		val |= MT6572_CONN_PROT_MASK;
	else
		val &= ~MT6572_CONN_PROT_MASK;
	writel(val, g_infra + 0x220);
	mb();
	return readl_poll_timeout_atomic(g_infra + 0x228, val,
					 (val & MT6572_CONN_PROT_MASK) ==
					 (enable ? MT6572_CONN_PROT_MASK : 0),
					 10, 10000);
}

static int y1_infra_conn_remap(struct device *dev)
{
	u32 b310, a310, b320, a320;

	if (!g_infra)
		return -ENODEV;
	b310 = readl(g_infra + 0x310);
	b320 = readl(g_infra + 0x320);
	writel((b320 & ~0x1fffU) | MT6572_CONN_EMI_REMAP, g_infra + 0x320);
	mb();
	a310 = readl(g_infra + 0x310);
	a320 = readl(g_infra + 0x320);
	dev_info(dev, "MT6572 INFRACFG 0x310=%08x->%08x 0x320=%08x->%08x\n", b310, a310, b320, a320);
	return 0;
}

static inline void spm_upd(u32 off, u32 mask, u32 val)
{
	u32 cur = readl(g_spm + off);
	writel((cur & ~mask) | (val & mask), g_spm + off);
}

static int y1_spm_conn_power(int on)
{
	u32 v;
	int ret;

	if (!g_spm)
		return -ENODEV;

	if (!on) {
		ret = y1_infra_conn_protect(true);
		if (ret) {
			/* Don't abort power-down if AXI protect poll times out;
			 * proceed to assert ISO/CLK_DIS/RST_B so CONSYS shuts down cleanly. */
			pr_warn("y1-connectivity: infra conn protect timeout (%d), forcing power-down\n", ret);
		}
	}

	if (g_topck)
		writel(BIT(26), g_topck + 0x84); /* Ungate MT_CG_SPM_SW_CG */

	writel(0x0b160001U, g_spm + 0x000);
	if (on) {
		spm_upd(0x280, 0x04, 0x04);
		udelay(10);
		spm_upd(0x280, 0x08, 0x08);
		udelay(30);
		ret = readl_poll_timeout_atomic(g_spm + 0x60c, v, (v & 0x02) == 0x02, 10, 10000);
		if (!ret)
			ret = readl_poll_timeout_atomic(g_spm + 0x610, v, (v & 0x02) == 0x02, 10, 10000);
		if (ret)
			return ret;
		/* Exact MT6572 spm_mtcmos_ctrl_connsys (0xc00409f4..0xc0040a8c):
		 * clear SRAM PDN, glitch-free CLK_DIS/ISO/RST_B release, then unprotect AXI */
		spm_upd(0x280, 0x100, 0x00);
		spm_upd(0x280, 0x10, 0x00);
		spm_upd(0x280, 0x02, 0x00);
		spm_upd(0x280, 0x10, 0x10);
		spm_upd(0x280, 0x01, 0x01);
		spm_upd(0x280, 0x10, 0x00);
		ret = y1_infra_conn_protect(false);
	} else {
		/* Exact MT6572 spm_mtcmos_ctrl_connsys(STA_POWER_DOWN) sequence */
		spm_upd(0x280, 0x02, 0x02);   /* PWR_ISO = 1 */
		spm_upd(0x280, 0x10, 0x10);   /* PWR_CLK_DIS = 1 */
		spm_upd(0x280, 0x01, 0x00);   /* PWR_RST_B = 0 */
		spm_upd(0x280, 0x100, 0x100); /* SRAM_PDN = 1 */
		udelay(10);
		spm_upd(0x280, 0x04, 0x00);   /* PWR_ON = 0 */
		udelay(10);
		spm_upd(0x280, 0x08, 0x00);   /* PWR_ON_S = 0 */
		udelay(10);
		ret = readl_poll_timeout_atomic(g_spm + 0x60c, v, (v & 0x02) == 0, 10, 20000);
		if (!ret)
			ret = readl_poll_timeout_atomic(g_spm + 0x610, v, (v & 0x02) == 0, 10, 20000);
	}
	return ret;
}

int y2_conn_rail(struct y2_conn *c, unsigned rail, bool enable)
{
	static const unsigned reg[] = {0, 0, 0x416, 0x418};
	static const unsigned hw[] = {0, 0, BIT(5), BIT(14)};
	int ret = 0;

	if (rail >= ARRAY_SIZE(c->rails))
		return -EINVAL;
	if (enable && !c->rail_on[rail]) {
		ret = regulator_enable(c->rails[rail].consumer);
		if (ret)
			return ret;
		c->rail_on[rail] = true;
	}
	if (hw[rail])
		ret = regmap_update_bits(c->pmic, reg[rail], hw[rail], enable ? hw[rail] : 0);
	if (!enable && !ret && c->rail_on[rail]) {
		ret = regulator_disable(c->rails[rail].consumer);
		if (!ret)
			c->rail_on[rail] = false;
	}
	return ret;
}

static int pmic_prepare(struct y2_conn *c)
{
	/* Y1 (MT6572) uses dedicated 26MHz XTAL via VCN28, NOT Y2's co-clock
	 * SRCLKEN/TOP_CKPDN0 power-down bits. Do not gate MT6323 0x0102 here. */
	c->pmic_ready = true;
	return 0;
}

static int power_off(struct y2_conn *c)
{
	int ret = 0, result, stop_error;

	if (!c->powered && !c->clock_on && !c->dma_active &&
	    !c->rail_on[0] && !c->rail_on[1] && !c->rail_on[2] && !c->rail_on[3])
		return 0;
	y2_psm_stop(c);
	stop_error = y2_btif_stop(c);
	y2_stp_reset(c);
	y1_conn_reset_ctrl(true);
	result = y1_spm_conn_power(0);
	if (result) {
		dev_warn(c->dev, "SPM conn power-off poll timed out (%d); finishing teardown\n", result);
		ret = result;
	}
	c->powered = false;
	if (c->dma_active) {
		result = y2_btif_abort(c);
		if (result && !ret)
			ret = result;
		stop_error = 0;
	}
	if (!ret)
		ret = stop_error;
	if (c->clock_on) {
		clk_disable_unprepare(c->clocks[0].clk);
		c->clock_on = false;
	}
	for (int i = 3; i >= 0; i--) {
		result = y2_conn_rail(c, i, false);
		if (!ret)
			ret = result;
	}
	return ret;
}

static int power_on_once(struct y2_conn *c)
{
	unsigned id;
	int ret;

	if (!c->factory_ready || c->removing)
		return -EHOSTDOWN;
	ret = pmic_prepare(c);
	if (ret)
		return ret;
	c->calibrated = true;
	if (READ_ONCE(c->removing))
		return -ESHUTDOWN;

	y1_conn_reset_ctrl(true);
	y1_spm_conn_power(0);
	ret = regmap_update_bits(c->pmic, 0x512, BIT(1), 0);
	if (!ret)
		ret = regmap_update_bits(c->pmic, 0x41c, BIT(14), 0); /* SW-controlled VCN28 */
	if (!ret)
		ret = y2_conn_rail(c, 0, true);
	if (!ret)
		ret = y2_conn_rail(c, 1, true); /* Y1 MT6627 requires VCN28 ON */
	if (ret)
		goto fail;
	usleep_range(150, 250);
	memset_io(c->emi, 0, 0x100000);
	ret = y1_infra_conn_remap(c->dev);
	if (ret)
		goto fail;
	/* Start BTIF BEFORE releasing CONSYS via SPM so BTIF is ready the instant MCU ROM boots */
	ret = y2_btif_start(c);
	if (ret)
		goto fail;
	dev_info(c->dev, "MT6572 CONSYS powering on via SPM...\n");
	ret = y1_spm_conn_power(1);
	if (ret) {
		dev_err(c->dev, "SPM conn power-on failed: %d (pwr_sta=%08x/%08x con=%08x)\n",
			ret, readl(g_spm + 0x60c), readl(g_spm + 0x610), readl(g_spm + 0x280));
		goto fail;
	}
	c->powered = true;
	ret = clk_prepare_enable(c->clocks[0].clk);
	if (ret)
		goto fail;
	c->clock_on = true;
	ret = readl_poll_timeout(c->mcu + 8, id,
				 ((id & 0xffff) == 0x6572 || (id & 0xffff) == 0x6582),
				 1000, 200000);
	if (!ret) {
		unsigned int v41c = 0, v512 = 0;
		u32 pc1 = readl(c->mcu + 0x160);
		/* Exact MT6572 hal_btif_raise_wak_sig: 0 -> 64..96us -> 1 rising edge */
		writel(0, c->btif + 0x64);
		usleep_range(64, 96);
		writel(1, c->btif + 0x64);
		msleep(5);
		u32 pc2 = readl(c->mcu + 0x160);
		regmap_read(c->pmic, 0x41c, &v41c);
		regmap_read(c->pmic, 0x512, &v512);
		dev_info(c->dev, "CONSYS chip=%04x pc1=%08x pc2=%08x vcn28=%04x vcn18=%04x; WMT boot\n",
			 id & 0xffff, pc1, pc2, v41c, v512);
	}
	if (ret)
		goto fail;
	WRITE_ONCE(c->failure, 0);
	ret = y2_wmt_boot(c);
	if (!ret) {
		y2_psm_start(c);
		return 0;
	}
fail:
	dev_err(c->dev, "connectivity start failed: %d\n", ret);
	{
		int stopped = power_off(c);
		return stopped ? stopped : ret;
	}
}

static unsigned boot_retries;
static int power_on(struct y2_conn *c)
{
	int ret = power_on_once(c);
	if ((ret == -ETIMEDOUT || ret == -EIO) && !c->powered && !c->dma_active &&
	    !c->clock_on && !c->rail_on[0] && !c->rail_on[1] && !c->rail_on[2] && !c->rail_on[3]) {
		boot_retries++;
		dev_warn(c->dev, "controller boot failed %d; retrying once\n", ret);
		msleep(20);
		ret = power_on_once(c);
	}
	return ret;
}

static int runtime_resume(struct device *dev)
{
	struct y2_conn *c = dev_get_drvdata(dev);
	int ret;
	mutex_lock(&c->lifecycle);
	ret = power_on(c);
	if (ret)
		WRITE_ONCE(c->failure, ret);
	mutex_unlock(&c->lifecycle);
	return ret;
}

static int runtime_suspend(struct device *dev)
{
	struct y2_conn *c = dev_get_drvdata(dev);
	int ret;
	mutex_lock(&c->lifecycle);
	if (c->functions) {
		mutex_unlock(&c->lifecycle);
		return -EBUSY;
	}
	ret = power_off(c);
	if (ret) {
		/* Teardown is complete (powered=false, clocks/rails off). Never return
		 * -ETIMEDOUT to PM core, which would poison dev->power.runtime_error
		 * and block every subsequent Bluetooth/Wi-Fi open until reboot. */
		dev_warn(dev, "runtime_suspend power_off warning %d (cleared)\n", ret);
		ret = 0;
	}
	mutex_unlock(&c->lifecycle);
	return ret;
}

static int function_rail(unsigned function)
{
	return function == Y2_CONN_BT ? 2 : function == Y2_CONN_WIFI ? 3 : function == Y2_CONN_FM ? 1 : -EINVAL;
}

int y2_conn_get(struct y2_conn *c, unsigned function)
{
	int ret, rail = function_rail(function);
	if (rail < 0)
		return rail;
	if (!READ_ONCE(c->activated) || READ_ONCE(c->recovering) || c->removing)
		return -EHOSTDOWN;
	ret = pm_runtime_resume_and_get(c->dev);
	if (ret < 0) {
		y2_conn_failed(c, ret);
		return ret;
	}
	mutex_lock(&c->lifecycle);
	if (!c->powered && !c->failure) {
		ret = power_on(c);
		if (ret) {
			WRITE_ONCE(c->failure, ret);
			goto unused;
		}
	}
	if (c->functions & BIT(function)) {
		ret = 0;
		goto unused;
	}
	ret = c->failure ? c->failure : y2_conn_rail(c, rail, true);
	if (!ret)
		ret = y2_wmt_function(c, function, true);
	if (ret) {
		y2_conn_rail(c, rail, false);
		goto unused;
	}
	c->functions |= BIT(function);
	c->wanted |= BIT(function);
	mutex_unlock(&c->lifecycle);
	return 0;
unused:
	mutex_unlock(&c->lifecycle);
	pm_runtime_put(c->dev);
	return ret;
}
EXPORT_SYMBOL_GPL(y2_conn_get);

int y2_conn_put(struct y2_conn *c, unsigned function)
{
	int ret = 0, rail = function_rail(function);
	if (rail < 0)
		return rail;
	mutex_lock(&c->lifecycle);
	c->wanted &= ~BIT(function);
	if (!(c->functions & BIT(function))) {
		mutex_unlock(&c->lifecycle);
		return 0;
	}
	if (!c->failure && c->powered)
		ret = y2_wmt_function(c, function, false);
	rail = y2_conn_rail(c, rail, false);
	if (!ret)
		ret = rail;
	c->functions &= ~BIT(function);
	mutex_unlock(&c->lifecycle);
	pm_runtime_mark_last_busy(c->dev);
	pm_runtime_put_autosuspend(c->dev);
	if (ret)
		y2_conn_failed(c, ret);
	return ret;
}
EXPORT_SYMBOL_GPL(y2_conn_put);

static int recover_locked(struct y2_conn *c)
{
	int ret;
	mutex_lock(&c->lifecycle);
	if (!c->activated || c->removing || c->recovering) {
		mutex_unlock(&c->lifecycle);
		return -EHOSTDOWN;
	}
	if (time_after(jiffies, c->last_recovery + msecs_to_jiffies(300000)))
		c->automatic_recoveries = 0;
	if (c->automatic_recoveries++ >= 3) {
		mutex_unlock(&c->lifecycle);
		return -EIO;
	}
	c->last_recovery = jiffies;
	c->recovering = true;
	WRITE_ONCE(c->hci_paused, true);
	mutex_unlock(&c->lifecycle);
	if (c->wifi)
		device_release_driver(&c->wifi->dev);
	if (c->hdev)
		cancel_work_sync(&c->hci_work);
	pm_runtime_disable(c->dev);
	mutex_lock(&c->lifecycle);
	ret = power_off(c);
	if (!ret) {
		WRITE_ONCE(c->failure, 0);
		c->recoveries++;
		pm_runtime_set_suspended(c->dev);
	}
	pm_runtime_enable(c->dev);
	c->recovering = false;
	mutex_unlock(&c->lifecycle);
	if (!ret && c->wifi) {
		int attached = device_attach(&c->wifi->dev);
		if (attached < 0)
			dev_warn(c->dev, "Wi-Fi recovery rebind: %d\n", attached);
	}
	return ret;
}

static void recover(struct work_struct *work)
{
	struct y2_conn *c = container_of(work, struct y2_conn, recovery_work);
	mutex_lock(&c->recovery_lock);
	if (!recover_locked(c) && c->hdev && c->hci_open) {
		c->hci_recovery_pending = true;
		if (hci_reset_dev(c->hdev))
			c->hci_recovery_pending = false;
	}
	mutex_unlock(&c->recovery_lock);
}

void y2_conn_hci_error(struct y2_conn *c)
{
	mutex_lock(&c->recovery_lock);
	if (c->hci_recovery_pending)
		c->hci_recovery_pending = false;
	else {
		WRITE_ONCE(c->failure, -EIO);
		complete_all(&c->response);
		wake_up_all(&c->tx_wait);
		recover_locked(c);
	}
	mutex_unlock(&c->recovery_lock);
}

void y2_conn_failed(struct y2_conn *c, int error)
{
	if (error >= 0)
		error = -EIO;
	if (!cmpxchg(&c->failure, 0, error)) {
		c->transport_errors++;
		dev_crit(c->dev, "connectivity failure %d from %pS\n", error, __builtin_return_address(0));
	}
	complete_all(&c->response);
	wake_up_all(&c->tx_wait);
	if (READ_ONCE(c->activated) && !READ_ONCE(c->removing) && !READ_ONCE(c->recovering))
		schedule_work(&c->recovery_work);
}
EXPORT_SYMBOL_GPL(y2_conn_failed);

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t n)
{
	struct y2_conn *c = dev_get_drvdata(dev);
	bool val;
	int ret;

	if (kstrtobool(buf, &val) || !val)
		return -EINVAL;
	mutex_lock(&c->lifecycle);
	if (c->activated) {
		mutex_unlock(&c->lifecycle);
		return n;
	}
	c->activated = true;
	mutex_unlock(&c->lifecycle);

	ret = y2_hci_register(c);
	if (ret)
		dev_warn(dev, "HCI register failed (%d), continuing for Wi-Fi\n", ret);

	{
		struct platform_device_info info = {
			.parent = dev,
			.name = "y2-mt6582-wifi",
			.id = PLATFORM_DEVID_NONE,
			.data = &c,
			.size_data = sizeof(c),
		};
		c->wifi = platform_device_register_full(&info);
		if (IS_ERR(c->wifi)) {
			dev_warn(dev, "Wi-Fi child device register failed (%ld)\n", PTR_ERR(c->wifi));
			c->wifi = NULL;
		}
	}
	return n;
}
static DEVICE_ATTR_WO(activate);

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct y2_conn *c = dev_get_drvdata(dev);
	return sysfs_emit(buf, "activated=%u powered=%u functions=%#x chip=%04x hvr=%04x fvr=%04x error=%d recoveries=%u\n",
			  c->activated, c->powered, c->functions, c->chip, c->hvr, c->fvr,
			  c->failure, c->recoveries);
}
static DEVICE_ATTR_RO(status);

static struct attribute *attrs[] = { &dev_attr_activate.attr, &dev_attr_status.attr, NULL };
static const struct attribute_group group = { .attrs = attrs };

static const struct dev_pm_ops pm = {
	SET_RUNTIME_PM_OPS(runtime_suspend, runtime_resume, NULL)
};

static int y1_consys_proc_show(struct seq_file *m, void *v)
{
	struct y2_conn *c = g_y1_conn;
	if (!c)
		return 0;
	seq_printf(m, "act=%d pwr=%d fn=%#x chip=%04x err=%d\n",
		   c->activated, c->powered, c->functions, c->chip, c->failure);
	if (g_topck)
		seq_printf(m, "TOPCK CG0=%08x CG1=%08x\n",
			   readl(g_topck + 0x20), readl(g_topck + 0x24));
	if (g_infra)
		seq_printf(m, "INFRA PROT_EN=%08x PROT_STA=%08x 0x310=%08x 0x320=%08x\n",
			   readl(g_infra + 0x220), readl(g_infra + 0x228),
			   readl(g_infra + 0x310), readl(g_infra + 0x320));
	if (g_spm)
		seq_printf(m, "SPM CON=%08x STA=%08x STAS=%08x\n",
			   readl(g_spm + 0x280), readl(g_spm + 0x60c), readl(g_spm + 0x610));
	if (c->powered && c->mcu)
		seq_printf(m, "MCU id=%08x hvr=%08x fvr=%08x pc=%08x\n",
			   readl(c->mcu + 8), readl(c->mcu + 0),
			   readl(c->mcu + 4), readl(c->mcu + 0x160));
	if (c->dma_active && c->btif)
		seq_printf(m, "BTIF IER=%x IIR=%x LCR=%x LSR=%x SLP=%x DMA=%x TRI=%x WAK=%x HS=%x\n",
			   readl(c->btif + 0x04), readl(c->btif + 0x08),
			   readl(c->btif + 0x0c), readl(c->btif + 0x14),
			   readl(c->btif + 0x48), readl(c->btif + 0x4c),
			   readl(c->btif + 0x60), readl(c->btif + 0x64),
			   readl(c->btif + 0x6c));
	return 0;
}

static int y1_consys_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, y1_consys_proc_show, NULL);
}

static ssize_t y1_consys_proc_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *ppos)
{
	struct y2_conn *c = g_y1_conn;
	char buf[64], kind[12];
	unsigned int off = 0, val = 0;

	if (!c || len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (!strncmp(buf, "on", 2)) {
		mutex_lock(&c->lifecycle);
		y1_spm_conn_power(1);
		c->powered = true;
		y2_btif_start(c);
		mutex_unlock(&c->lifecycle);
	} else if (!strncmp(buf, "wak", 3) && c->btif) {
		writel(0, c->btif + 0x64);
		usleep_range(64, 96);
		writel(1, c->btif + 0x64);
	} else if (sscanf(buf, "%11s %x %x", kind, &off, &val) == 3) {
		if (!strcmp(kind, "btif") && c->btif && off < 0x100)
			writel(val, c->btif + off);
		else if (!strcmp(kind, "infra") && g_infra && off < 0x1000)
			writel(val, g_infra + off);
		else if (!strcmp(kind, "mcu") && c->mcu && off < 0x1000)
			writel(val, c->mcu + off);
	}
	return len;
}

static const struct proc_ops y1_consys_proc_ops = {
	.proc_open    = y1_consys_proc_open,
	.proc_read    = seq_read,
	.proc_write   = y1_consys_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y2_conn *c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	struct device_node *node;
	struct platform_device *supplier;
	int ret;

	if (!c)
		return -ENOMEM;

	g_topck = devm_ioremap(dev, MT6572_TOPCKGEN_BASE, 0x100);
	g_spm = devm_ioremap(dev, MT6572_SPM_BASE, 0x1000);
	g_infra = devm_ioremap(dev, MT6572_INFRACFG_BASE, 0x1000);
	g_rgu = devm_ioremap(dev, MT6572_TOPRGU_BASE, 0x100);
	if (!g_topck || !g_spm || !g_infra || !g_rgu)
		return -ENOMEM;

	c->dev = dev;
	mutex_init(&c->lifecycle);
	mutex_init(&c->command);
	mutex_init(&c->recovery_lock);
	mutex_init(&c->dma_tx);
	mutex_init(&c->dma_rx);
	init_completion(&c->response);
	y2_stp_init(c);
	y2_psm_init(c);
	INIT_WORK(&c->recovery_work, recover);

	c->clocks[0].id = "connmcu";
	c->clocks[1].id = "btif";
	c->clocks[2].id = "dma";
	ret = devm_clk_bulk_get(dev, 3, c->clocks);
	if (ret)
		return ret;

	c->rails[0].supply = "vcn18";
	c->rails[1].supply = "vcn28";
	c->rails[2].supply = "vcn33-bt";
	c->rails[3].supply = "vcn33-wifi";
	ret = devm_regulator_bulk_get(dev, 4, c->rails);
	if (ret)
		return ret;

	node = of_parse_phandle(dev->of_node, "innioasis,pwrap", 0);
	if (!node)
		return -EINVAL;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	c->pmic = dev_get_regmap(&supplier->dev, NULL);
	put_device(&supplier->dev);
	if (!c->pmic)
		return -EPROBE_DEFER;

	c->mcu = devm_platform_ioremap_resource_byname(pdev, "mcu");
	c->emi = devm_platform_ioremap_resource_byname(pdev, "conn-emi");
	if (IS_ERR(c->mcu))
		return PTR_ERR(c->mcu);
	if (IS_ERR(c->emi))
		return PTR_ERR(c->emi);

	ret = y2_btif_probe(pdev, c);
	if (ret)
		return ret;

	/* Default locally-administered Wi-Fi & BT factory MACs for Y1 */
	memset(c->wifi_factory, 0, sizeof(c->wifi_factory));
	c->wifi_factory[0] = 0x04;
	c->wifi_factory[1] = 0x01;
	c->wifi_factory[4] = 0x02;
	c->wifi_factory[5] = 0x65;
	c->wifi_factory[6] = 0x72;
	c->wifi_factory[7] = 0x59;
	c->wifi_factory[8] = 0x31;
	c->wifi_factory[9] = 0x01;
	memset(c->bt_factory, 0, sizeof(c->bt_factory));
	c->bt_factory[0] = 0x02;
	c->bt_factory[1] = 0x65;
	c->bt_factory[2] = 0x72;
	c->bt_factory[3] = 0x59;
	c->bt_factory[4] = 0x31;
	c->bt_factory[5] = 0x02;
	/* MT6572/MT6627 stock GORM radio/sleep/TX-power-offset defaults:
	 * +12 (0xFC79 Set_Radio): init_pwr=0x07 (+7 dBm), max_pwr=0x07 (+7 dBm)
	 * +18 (0xFC7A Set_Sleep_Timeout): standard MT6572 sleep parameters
	 * +27 (0xFC93 Set_TX_Power_Offset): {0xFF, 0xFF, 0xFF}
	 * Leaving these zeroed programs 0 dBm max TX power into the BT radio! */
	c->bt_factory[12] = 0x07;
	c->bt_factory[13] = 0x80;
	c->bt_factory[14] = 0x00;
	c->bt_factory[15] = 0x06;
	c->bt_factory[16] = 0x05;
	c->bt_factory[17] = 0x07;
	c->bt_factory[18] = 0x03;
	c->bt_factory[19] = 0x40;
	c->bt_factory[20] = 0x1F;
	c->bt_factory[21] = 0x40;
	c->bt_factory[22] = 0x1F;
	c->bt_factory[23] = 0x00;
	c->bt_factory[24] = 0x04;
	c->bt_factory[27] = 0xFF;
	c->bt_factory[28] = 0xFF;
	c->bt_factory[29] = 0xFF;
	c->factory_ready = true;
	c->activated = false;

	platform_set_drvdata(pdev, c);
	g_y1_conn = c;
	proc_create("y1_consys", 0644, NULL, &y1_consys_proc_ops);
	pm_runtime_set_suspended(dev);
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_suspend_ignore_children(dev, true);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);

	ret = devm_device_add_group(dev, &group);
	if (ret)
		goto err_pm;

	dev_info(dev, "MT6572/MT6627 CONSYS ready (write 1 to activate after SD mount)\n");
	return 0;

err_pm:
	pm_runtime_disable(dev);
	return ret;
}

static void remove(struct platform_device *pdev)
{
	struct y2_conn *c = platform_get_drvdata(pdev);
	c->removing = true;
	cancel_work_sync(&c->recovery_work);
	if (c->wifi) {
		platform_device_unregister(c->wifi);
		c->wifi = NULL;
	}
	y2_hci_unregister(c);
	pm_runtime_disable(c->dev);
	mutex_lock(&c->lifecycle);
	power_off(c);
	mutex_unlock(&c->lifecycle);
}

static const struct of_device_id match[] = {
	{ .compatible = "innioasis,y1-mt6572-connectivity" },
	{}
};
MODULE_DEVICE_TABLE(of, match);

static struct platform_driver y1_conn_driver = {
	.probe = probe,
	.remove = remove,
	.shutdown = remove,
	.driver = {
		.name = "y1-connectivity",
		.of_match_table = match,
		.pm = &pm,
	},
};
module_platform_driver(y1_conn_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Innioasis Y1 MT6572/MT6627 CONSYS Connectivity Owner");
