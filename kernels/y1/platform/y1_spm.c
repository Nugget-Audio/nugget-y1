// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) System Power Manager (SPM) Driver
 *
 * Provides:
 *   1. Real MT6572 CPU1 MTCMOS hotplug power-down / power-up (SPM_FC1_PWR_CON)
 *      so Single Core mode and screen-off truly power off CPU1.
 *   2. Idle Mali-400 MFG domain power-gating (SPM_MFG_PWR_CON) at boot.
 *   3. Staged SPM deep-sleep gate (y1_spm.spm_mem, default 0 = s2idle;
 *      set 1 via sysfs/cmdline to test deep mem suspend).
 */
#include <linux/cpuidle.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <asm/cpuidle.h>
#include <asm/proc-fns.h>
#include "y1_spm.h"

#define MT6572_SPM_BASE         0x10006000UL
#define MT6572_INFRACFG_BASE    0x10001000UL
#define MT6572_TOPCKGEN_BASE    0x10000000UL
#define INFRA_TOP_CKDIV1        0x0008
#define INFRA_TOPCKGEN_DCMCTL   0x0010
#define INFRA_GLOBALCON_DCMCTL  0x0050
#define TOPCK_DCM_CFG           0x0004
#define TOPCK_CG1_STA           0x0024
#define TOPCK_CG1_SET           0x0054
#define TOPCK_CG1_CLR           0x0084
#define CKDIV1_DIV4             0x0bU
/* Safe peripheral clocks to gate during PM_SUSPEND_MEM:
 * I2C0(3), I2C1(4), UART0(10), UART1(11), MSDC0(17), MSDC1(18), AUDIO(25). */
#define Y1_DEEP_SLEEP_CG1_MASK  (BIT(3) | BIT(4) | BIT(10) | BIT(11) | BIT(17) | BIT(18) | BIT(25))

/* MT6323 PMIC low-power select (verified on MT6323 >= E2, shared with Y2) */
#define MT6323_CID_REG          0x0100U
#define MT6323_CID_E2           0x2023U
#define MT6323_LP_SEL_BIT       0x0001U
#define MT6323_VIBR_REG         0x0542U
#define MT6323_VIBR_THR_SHDN    0x0004U

static const unsigned int y1_pmic_lp_regs[] = {
	0x0404, /* VA */
	0x0500, /* VIO28 */
	0x0502, /* VUSB */
	0x0552, /* VM */
	0x0556, /* VIO18 */
	0x0504, /* VMC */
	0x0506, /* VMCH */
	0x0508, /* VEMC3V3 */
};
#define SPM_POWERON_CONFIG_SET  0x0000
#define SPM_PROJECT_CODE        (0x0b16U << 16)
#define SPM_REGWR_CFG_KEY       (SPM_PROJECT_CODE | BIT(0))

#define SPM_VDE_PWR_CON         0x0210
#define SPM_MFG_PWR_CON         0x0214
#define SPM_FC1_PWR_CON         0x0218
#define SPM_PWR_STATUS          0x060c
#define SPM_PWR_STATUS_S        0x0610

#define PWR_RST_B               BIT(0)
#define PWR_ISO                 BIT(1)
#define PWR_ON                  BIT(2)
#define PWR_ON_S                BIT(3)
#define PWR_CLK_DIS             BIT(4)
#define SRAM_PDN                BIT(8)
#define SRAM_PDN_MASK           (0xfu << 8)
#define SRAM_PDN_ACK            BIT(12)
#define VDE_SRAM_ACK            BIT(12)

#define STA_MFG                 BIT(4)
#define STA_VDEC                BIT(7)
#define STA_CPU1                BIT(10)

static void __iomem *g_spm;
static void __iomem *g_infracfg;
static void __iomem *g_topckgen;
static struct regulator *g_vproc_reg;
static int g_saved_vproc_uv;
static DEFINE_SPINLOCK(g_spm_lock);
static bool y1_cpu_hotplug_en = true;
static bool y1_mfg_off_en = true;
static bool y1_dcm_en = true;
static bool y1_spm_mem_en = true;
static bool y1_cpuidle_div_en = true;
static bool y1_vproc_sleep_en = true;

module_param_named(cpu_hotplug, y1_cpu_hotplug_en, bool, 0644);
module_param_named(mfg_off, y1_mfg_off_en, bool, 0644);
module_param_named(dcm, y1_dcm_en, bool, 0644);
module_param_named(spm_mem, y1_spm_mem_en, bool, 0644);
module_param_named(cpuidle_div, y1_cpuidle_div_en, bool, 0644);
module_param_named(vproc_sleep, y1_vproc_sleep_en, bool, 0644);

static void __iomem *y1_spm_map(void)
{
	if (!g_spm)
		g_spm = ioremap(MT6572_SPM_BASE, 0x1000);
	return g_spm;
}

static void y1_spm_unlock(void __iomem *spm)
{
	writel(SPM_REGWR_CFG_KEY, spm + SPM_POWERON_CONFIG_SET);
}

int y1_spm_cpu_disable(unsigned int cpu)
{
	if (cpu != 1 || !y1_cpu_hotplug_en)
		return -EPERM;
	return 0;
}

int y1_spm_cpu_kill(unsigned int cpu)
{
	void __iomem *spm = y1_spm_map();
	unsigned long flags;
	u32 con;
	int tries;

	if (cpu != 1 || !spm || !y1_cpu_hotplug_en)
		return 0;

	/* Give CPU1 time to finish cache flush and enter WFI */
	mdelay(2);

	spin_lock_irqsave(&g_spm_lock, flags);
	y1_spm_unlock(spm);
	con = readl(spm + SPM_FC1_PWR_CON);
	con |= PWR_CLK_DIS;
	writel(con, spm + SPM_FC1_PWR_CON);
	con |= PWR_ISO;
	writel(con, spm + SPM_FC1_PWR_CON);
	con |= SRAM_PDN;
	writel(con, spm + SPM_FC1_PWR_CON);
	for (tries = 0; tries < 200; tries++) {
		if (readl(spm + SPM_FC1_PWR_CON) & SRAM_PDN_ACK)
			break;
		udelay(5);
	}
	con &= ~(PWR_ON | PWR_ON_S | PWR_RST_B);
	writel(con, spm + SPM_FC1_PWR_CON);
	spin_unlock_irqrestore(&g_spm_lock, flags);
	return 1;
}

int y1_spm_vdec_power_on(void)
{
	void __iomem *spm = y1_spm_map();
	unsigned long flags;
	u32 con;
	int tries, ret = 0;

	if (!spm)
		return -ENOMEM;
	if ((readl(spm + SPM_PWR_STATUS) & STA_VDEC) &&
	    (readl(spm + SPM_PWR_STATUS_S) & STA_VDEC))
		return 0;

	spin_lock_irqsave(&g_spm_lock, flags);
	y1_spm_unlock(spm);
	con = readl(spm + SPM_VDE_PWR_CON);
	con |= PWR_ON;
	writel(con, spm + SPM_VDE_PWR_CON);
	udelay(1);
	con |= PWR_ON_S;
	writel(con, spm + SPM_VDE_PWR_CON);
	udelay(1);
	for (tries = 0; tries < 200; tries++) {
		if ((readl(spm + SPM_PWR_STATUS) & STA_VDEC) &&
		    (readl(spm + SPM_PWR_STATUS_S) & STA_VDEC))
			break;
		udelay(5);
	}
	con = readl(spm + SPM_VDE_PWR_CON);
	con &= ~(PWR_CLK_DIS | PWR_ISO);
	con |= PWR_RST_B;
	writel(con, spm + SPM_VDE_PWR_CON);
	con &= ~SRAM_PDN_MASK;
	writel(con, spm + SPM_VDE_PWR_CON);
	for (tries = 0; tries < 200; tries++) {
		if (!(readl(spm + SPM_VDE_PWR_CON) & VDE_SRAM_ACK))
			break;
		udelay(5);
	}
	if (!(readl(spm + SPM_PWR_STATUS) & STA_VDEC) ||
	    !(readl(spm + SPM_PWR_STATUS_S) & STA_VDEC))
		ret = -ETIMEDOUT;
	spin_unlock_irqrestore(&g_spm_lock, flags);
	return ret;
}

int y1_spm_cpu_boot(unsigned int cpu, phys_addr_t entry_pa)
{
	void __iomem *spm = y1_spm_map();
	unsigned long flags;
	u32 con;
	int tries;

	(void)entry_pa;
	if (cpu != 1 || !spm)
		return 0;

	/* If CPU1 is already powered on (initial boot), nothing to do */
	if ((readl(spm + SPM_PWR_STATUS) & STA_CPU1) &&
	    (readl(spm + SPM_PWR_STATUS_S) & STA_CPU1))
		return 0;

	spin_lock_irqsave(&g_spm_lock, flags);
	y1_spm_unlock(spm);
	con = readl(spm + SPM_FC1_PWR_CON);
	con |= PWR_ON;
	writel(con, spm + SPM_FC1_PWR_CON);
	udelay(10);
	con |= PWR_ON_S;
	writel(con, spm + SPM_FC1_PWR_CON);
	for (tries = 0; tries < 200; tries++) {
		if ((readl(spm + SPM_PWR_STATUS) & STA_CPU1) &&
		    (readl(spm + SPM_PWR_STATUS_S) & STA_CPU1))
			break;
		udelay(5);
	}
	con &= ~PWR_CLK_DIS;
	writel(con, spm + SPM_FC1_PWR_CON);
	con &= ~SRAM_PDN;
	writel(con, spm + SPM_FC1_PWR_CON);
	for (tries = 0; tries < 200; tries++) {
		if (!(readl(spm + SPM_FC1_PWR_CON) & SRAM_PDN_ACK))
			break;
		udelay(5);
	}
	con &= ~PWR_ISO;
	writel(con, spm + SPM_FC1_PWR_CON);
	con |= PWR_RST_B;
	writel(con, spm + SPM_FC1_PWR_CON);
	spin_unlock_irqrestore(&g_spm_lock, flags);
	return 0;
}

static int y1_spm_suspend_valid(suspend_state_t state)
{
	return y1_spm_mem_en && suspend_valid_only_mem(state);
}

static int y1_spm_suspend_enter(suspend_state_t state)
{
	u32 saved_ckdiv = 0;
	u32 gated_cg1 = 0;

	if (state != PM_SUSPEND_MEM)
		return -EINVAL;

	/* Drop CPU0 synchronous divider to verified /4 (~250 MHz) before WFI */
	if (g_infracfg) {
		saved_ckdiv = readl(g_infracfg + INFRA_TOP_CKDIV1);
		writel((saved_ckdiv & ~0x1fU) | CKDIV1_DIV4,
		       g_infracfg + INFRA_TOP_CKDIV1);
	}

	/* Gate active peripheral clocks during deep sleep (keep PWRAP/EINT/APDMA/USB0) */
	if (g_topckgen) {
		u32 cur_cg1 = readl(g_topckgen + TOPCK_CG1_STA);
		/* CG1 bit == 0 means clock is currently UNGATED (enabled) */
		gated_cg1 = (~cur_cg1) & Y1_DEEP_SLEEP_CG1_MASK;
		if (gated_cg1)
			writel(gated_cg1, g_topckgen + TOPCK_CG1_SET);
	}

	/* Halt CPU0 in WFI with all timers stopped by syscore_suspend(),
	 * CPU1 and Mali-400 MFG MTCMOS-powered off, and INFRA/TOPCKGEN DCM
	 * active. Any armed wakeup IRQ (EINT16 MT6323 PWRKEY Center button
	 * or CHRDET USB plug-in) wakes CPU0 out of WFI immediately. */
	dsb();
	isb();
	wfi();
	isb();

	/* Restore peripheral clocks and CPU0 divider immediately on wake */
	if (g_topckgen && gated_cg1)
		writel(gated_cg1, g_topckgen + TOPCK_CG1_CLR);
	if (g_infracfg)
		writel(saved_ckdiv, g_infracfg + INFRA_TOP_CKDIV1);

	return 0;
}

static int y1_spm_suspend_prepare(void)
{
	g_saved_vproc_uv = 0;
	if (y1_vproc_sleep_en && g_vproc_reg) {
		int cur = regulator_get_voltage(g_vproc_reg);
		if (cur > 1000000) {
			if (regulator_set_voltage(g_vproc_reg, 1000000, 1250000) == 0)
				g_saved_vproc_uv = cur;
		}
	}
	return 0;
}

static void y1_spm_suspend_finish(void)
{
	if (g_saved_vproc_uv > 0 && g_vproc_reg) {
		regulator_set_voltage(g_vproc_reg, g_saved_vproc_uv, 1250000);
		g_saved_vproc_uv = 0;
	}
}

static const struct platform_suspend_ops y1_spm_suspend_ops = {
	.valid   = y1_spm_suspend_valid,
	.prepare = y1_spm_suspend_prepare,
	.enter   = y1_spm_suspend_enter,
	.finish  = y1_spm_suspend_finish,
};

/* Real Y1 ARM cpuidle driver:
 *   State 0: WFI (1 us latency)
 *   State 1: DCM-idle — drops TOP_CKDIV1 to /4 during single-CPU WFI so active
 *            screen-on bursts save dynamic power between frames/events. */
static int y1_cpuidle_enter_wfi(struct cpuidle_device *dev,
				struct cpuidle_driver *drv, int index)
{
	cpu_do_idle();
	return index;
}

static int y1_cpuidle_enter_div(struct cpuidle_device *dev,
				struct cpuidle_driver *drv, int index)
{
	u32 saved = 0;
	bool lowered = false;

	if (y1_cpuidle_div_en && g_infracfg && num_online_cpus() == 1) {
		saved = readl(g_infracfg + INFRA_TOP_CKDIV1);
		if ((saved & 0x1fU) != CKDIV1_DIV4) {
			writel((saved & ~0x1fU) | CKDIV1_DIV4,
			       g_infracfg + INFRA_TOP_CKDIV1);
			lowered = true;
		}
	}

	cpu_do_idle();

	if (lowered)
		writel(saved, g_infracfg + INFRA_TOP_CKDIV1);
	return index;
}

static struct cpuidle_driver y1_cpuidle_driver = {
	.name = "y1_idle",
	.owner = THIS_MODULE,
	.states = {
		{
			.enter            = y1_cpuidle_enter_wfi,
			.exit_latency     = 1,
			.target_residency = 1,
			.name             = "WFI",
			.desc             = "ARM Cortex-A7 WFI",
		},
		{
			.enter            = y1_cpuidle_enter_div,
			.exit_latency     = 10,
			.target_residency = 50,
			.name             = "DCM-DIV4",
			.desc             = "MT6572 single-core /4 WFI",
		},
	},
	.state_count = 2,
};

static void y1_spm_apply_pmic_lowpower(void)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct regmap *map;
	unsigned int cid = 0, i, applied = 0;

	node = of_find_compatible_node(NULL, NULL, "innioasis,y1-pwrap");
	if (!node)
		return;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return;
	map = dev_get_regmap(&pdev->dev, NULL);
	if (map && regmap_read(map, MT6323_CID_REG, &cid) == 0 && cid >= MT6323_CID_E2) {
		for (i = 0; i < ARRAY_SIZE(y1_pmic_lp_regs); i++) {
			if (regmap_update_bits(map, y1_pmic_lp_regs[i],
					       MT6323_LP_SEL_BIT,
					       MT6323_LP_SEL_BIT) == 0)
				applied++;
		}
		regmap_update_bits(map, MT6323_VIBR_REG,
				   MT6323_VIBR_THR_SHDN, MT6323_VIBR_THR_SHDN);
		pr_info("Y1SPM: MT6323 PMIC LP_SEL applied on %u/%zu LDOs (CID=0x%04x)\n",
			applied, ARRAY_SIZE(y1_pmic_lp_regs), cid);
	}
	put_device(&pdev->dev);
}

static int __init y1_spm_init(void)
{
	void __iomem *spm;
	unsigned long flags;
	u32 con;

	if (!of_machine_is_compatible("innioasis,y1"))
		return 0;

	spm = y1_spm_map();
	if (!spm)
		return -ENOMEM;

	g_infracfg = ioremap(MT6572_INFRACFG_BASE, 0x100);
	g_topckgen = ioremap(MT6572_TOPCKGEN_BASE, 0x100);

	/* Power-gate unused Mali-400 MFG domain to eliminate idle GPU leakage */
	if (y1_mfg_off_en && (readl(spm + SPM_PWR_STATUS) & STA_MFG)) {
		spin_lock_irqsave(&g_spm_lock, flags);
		y1_spm_unlock(spm);
		con = readl(spm + SPM_MFG_PWR_CON);
		con |= PWR_CLK_DIS | PWR_ISO | SRAM_PDN;
		writel(con, spm + SPM_MFG_PWR_CON);
		udelay(20);
		con &= ~(PWR_ON | PWR_ON_S | PWR_RST_B);
		writel(con, spm + SPM_MFG_PWR_CON);
		spin_unlock_irqrestore(&g_spm_lock, flags);
		pr_info("Y1SPM: Mali-400 MFG power domain gated off\n");
	}

	/* Enable MT6572 INFRA/TOPCKGEN hardware DCM (Dynamic Clock Management) so
	 * AXI/AHB/EMI buses automatically throttle down when the CPUs enter WFI. */
	if (y1_dcm_en) {
		if (g_infracfg) {
			writel(readl(g_infracfg + INFRA_TOPCKGEN_DCMCTL) | BIT(0),
			       g_infracfg + INFRA_TOPCKGEN_DCMCTL);
			writel(readl(g_infracfg + INFRA_GLOBALCON_DCMCTL) | BIT(0) | BIT(8),
			       g_infracfg + INFRA_GLOBALCON_DCMCTL);
		}
		if (g_topckgen) {
			writel(readl(g_topckgen + TOPCK_DCM_CFG) | BIT(0),
			       g_topckgen + TOPCK_DCM_CFG);
		}
		pr_info("Y1SPM: MT6572 INFRA/TOPCKGEN bus DCM enabled\n");
	}

	/* Register real Linux PM_SUSPEND_MEM (deep) ops so /sys/power/mem_sleep
	 * defaults to [deep] instead of s2idle. */
	g_vproc_reg = regulator_get_optional(NULL, "vproc");
	if (IS_ERR(g_vproc_reg))
		g_vproc_reg = NULL;
	suspend_set_ops(&y1_spm_suspend_ops);

	/* Apply MT6323 PMIC low-power LDO select (LP_SEL) & register cpuidle */
	y1_spm_apply_pmic_lowpower();
	if (cpuidle_register(&y1_cpuidle_driver, NULL) == 0)
		pr_info("Y1SPM: registered y1_idle cpuidle driver (WFI + DCM-DIV4)\n");

	pr_info("Y1SPM: MT6572 SPM ready (cpu_hotplug=%d mfg_off=%d dcm=%d spm_mem=%d, mem_sleep=deep)\n",
		y1_cpu_hotplug_en, y1_mfg_off_en, y1_dcm_en, y1_spm_mem_en);
	return 0;
}
late_initcall(y1_spm_init);

MODULE_DESCRIPTION("Innioasis Y1 MT6572 SPM CPU1 hotplug & domain power manager");
MODULE_LICENSE("GPL");
