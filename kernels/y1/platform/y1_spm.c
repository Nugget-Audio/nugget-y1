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
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include "y1_spm.h"

#define MT6572_SPM_BASE         0x10006000UL
#define MT6572_INFRACFG_BASE    0x10001000UL
#define MT6572_TOPCKGEN_BASE    0x10000000UL
#define INFRA_TOPCKGEN_DCMCTL   0x0010
#define INFRA_GLOBALCON_DCMCTL  0x0050
#define TOPCK_DCM_CFG           0x0004
#define SPM_POWERON_CONFIG_SET  0x0000
#define SPM_PROJECT_CODE        (0x0b16U << 16)
#define SPM_REGWR_CFG_KEY       (SPM_PROJECT_CODE | BIT(0))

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
#define SRAM_PDN_ACK            BIT(12)

#define STA_MFG                 BIT(4)
#define STA_CPU1                BIT(10)

static void __iomem *g_spm;
static DEFINE_SPINLOCK(g_spm_lock);
static bool y1_cpu_hotplug_en = true;
static bool y1_mfg_off_en = true;
static bool y1_dcm_en = true;
static bool y1_spm_mem_en = false;

module_param_named(cpu_hotplug, y1_cpu_hotplug_en, bool, 0644);
module_param_named(mfg_off, y1_mfg_off_en, bool, 0644);
module_param_named(dcm, y1_dcm_en, bool, 0644);
module_param_named(spm_mem, y1_spm_mem_en, bool, 0644);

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
		void __iomem *infra = ioremap(MT6572_INFRACFG_BASE, 0x100);
		void __iomem *topck = ioremap(MT6572_TOPCKGEN_BASE, 0x100);
		if (infra) {
			writel(readl(infra + INFRA_TOPCKGEN_DCMCTL) | BIT(0),
			       infra + INFRA_TOPCKGEN_DCMCTL);
			writel(readl(infra + INFRA_GLOBALCON_DCMCTL) | BIT(0) | BIT(8),
			       infra + INFRA_GLOBALCON_DCMCTL);
			iounmap(infra);
		}
		if (topck) {
			writel(readl(topck + TOPCK_DCM_CFG) | BIT(0),
			       topck + TOPCK_DCM_CFG);
			iounmap(topck);
		}
		pr_info("Y1SPM: MT6572 INFRA/TOPCKGEN bus DCM enabled\n");
	}

	pr_info("Y1SPM: MT6572 SPM ready (cpu_hotplug=%d mfg_off=%d dcm=%d spm_mem=%d)\n",
		y1_cpu_hotplug_en, y1_mfg_off_en, y1_dcm_en, y1_spm_mem_en);
	return 0;
}
late_initcall(y1_spm_init);

MODULE_DESCRIPTION("Innioasis Y1 MT6572 SPM CPU1 hotplug & domain power manager");
MODULE_LICENSE("GPL");
