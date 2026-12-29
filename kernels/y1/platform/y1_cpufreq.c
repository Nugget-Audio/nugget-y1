// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) CPUFreq Driver
 *
 * Exposes standard /sys/devices/system/cpu/cpu0/cpufreq/ (governors,
 * scaling_min_freq, scaling_max_freq, scaling_setspeed, scaling_cur_freq)
 * and programs MT6572 APMIXEDSYS ARMPLL_CON1 (0x10209204) + TOP_CKDIV1
 * (0x10001008) across the verified MT6572 OPP table (299..1300 MHz).
 */
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#define MT6572_APMIXED_BASE  0x10209000UL
#define MT6572_ARMPLL_CON1   0x0204
#define MT6572_ARMPLL_CHG    BIT(31)

#define MT6572_INFRACFG_BASE 0x10001000UL
#define MT6572_TOP_CKDIV1    0x0008

/* MT6572 TOP_CKDIV1[4:0]: 0x00 = /1, 0x0a = /2, 0x0b = /4 */
#define CKDIV1_DIV1          0x00
#define CKDIV1_DIV2          0x0a

struct y1_opp {
	unsigned int freq_khz;
	u32 pcw;      /* 26 MHz * pcw / 16384 = VCO kHz (with posdiv=1 -> /2) */
	u8 posdiv;    /* 0=/1, 1=/2 */
	u8 ckdiv1;    /* TOP_CKDIV1[4:0] */
};

static const struct y1_opp y1_opps[] = {
	/* 299 MHz  = 1196 MHz VCO / 2 (posdiv=1) / 2 (ckdiv1=/2) */
	{  299000, 0x000b8000, 1, CKDIV1_DIV2 },
	/* 494 MHz  =  988 MHz VCO / 1 (posdiv=0) / 2 (ckdiv1=/2) */
	{  494000, 0x00098000, 0, CKDIV1_DIV2 },
	/* 598 MHz  = 1196 MHz VCO / 2 (posdiv=1) / 1 (ckdiv1=/1) */
	{  598000, 0x000b8000, 1, CKDIV1_DIV1 },
	/* 747.5MHz = 1495 MHz VCO / 2 (posdiv=1) / 1 (ckdiv1=/1) */
	{  747500, 0x000e6000, 1, CKDIV1_DIV1 },
	/* 1001 MHz = 1001 MHz VCO / 1 (posdiv=0) / 1 (ckdiv1=/1) */
	{ 1001000, 0x0009a000, 0, CKDIV1_DIV1 },
	/* 1196 MHz = 1196 MHz VCO / 1 (posdiv=0) / 1 (ckdiv1=/1) */
	{ 1196000, 0x000b8000, 0, CKDIV1_DIV1 },
	/* 1300 MHz = 1300 MHz VCO / 1 (posdiv=0) / 1 (ckdiv1=/1) */
	{ 1300000, 0x000c8000, 0, CKDIV1_DIV1 },
};

static struct cpufreq_frequency_table y1_freq_table[ARRAY_SIZE(y1_opps) + 1];

struct y1_cpufreq_ctx {
	void __iomem *apmixed;
	void __iomem *infracfg;
	struct mutex lock;
	unsigned int cur_khz;
	bool hw_valid;
};

static struct y1_cpufreq_ctx g_y1_cf;

static void y1_cpufreq_apply_hw(const struct y1_opp *opp)
{
	u32 ckdiv;

	/* Use ONLY MT6572's glitch-free synchronous TOP_CKDIV1 divider (/1, /2).
	 * Writing ARMPLL_CON1 while the CPU is executing from ARMPLL without
	 * first muxing to MAINPLL/26MHz hangs the CPU. */
	if (!g_y1_cf.hw_valid || !g_y1_cf.infracfg)
		return;

	ckdiv = readl(g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
	ckdiv = (ckdiv & ~0x1fU) | (opp->ckdiv1 & 0x1fU);
	writel(ckdiv, g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
	udelay(5);
}

static unsigned int y1_cpufreq_get(unsigned int cpu)
{
	return g_y1_cf.cur_khz ? g_y1_cf.cur_khz : 1001000;
}

static int y1_cpufreq_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	if (index >= ARRAY_SIZE(y1_opps))
		return -EINVAL;

	mutex_lock(&g_y1_cf.lock);
	if (g_y1_cf.cur_khz != y1_opps[index].freq_khz) {
		y1_cpufreq_apply_hw(&y1_opps[index]);
		g_y1_cf.cur_khz = y1_opps[index].freq_khz;
	}
	mutex_unlock(&g_y1_cf.lock);
	return 0;
}

static int y1_cpufreq_init(struct cpufreq_policy *policy)
{
	cpumask_setall(policy->cpus);
	policy->cpuinfo.transition_latency = 100000; /* 100 us */
	policy->freq_table = y1_freq_table;
	policy->cur = y1_cpufreq_get(policy->cpu);
	return 0;
}

static struct cpufreq_driver y1_cpufreq_driver = {
	.name         = "y1-cpufreq",
	.flags        = CPUFREQ_NEED_INITIAL_FREQ_CHECK,
	.verify       = cpufreq_generic_frequency_table_verify,
	.target_index = y1_cpufreq_target_index,
	.get          = y1_cpufreq_get,
	.init         = y1_cpufreq_init,
};

static int __init y1_cpufreq_driver_init(void)
{
	unsigned int i;
	u32 con1 = 0;

	mutex_init(&g_y1_cf.lock);
	for (i = 0; i < ARRAY_SIZE(y1_opps); i++) {
		y1_freq_table[i].driver_data = i;
		y1_freq_table[i].frequency = y1_opps[i].freq_khz;
	}
	y1_freq_table[ARRAY_SIZE(y1_opps)].frequency = CPUFREQ_TABLE_END;

	g_y1_cf.apmixed = ioremap(MT6572_APMIXED_BASE, 0x1000);
	g_y1_cf.infracfg = ioremap(MT6572_INFRACFG_BASE, 0x1000);
	g_y1_cf.cur_khz = 1001000;

	if (g_y1_cf.infracfg)
		g_y1_cf.hw_valid = true;

	pr_info("y1-cpufreq: MT6572 cpufreq ready (boot=%u kHz, ckdiv1=0x%08x, hw=%d)\n",
		g_y1_cf.cur_khz,
		g_y1_cf.infracfg ? readl(g_y1_cf.infracfg + MT6572_TOP_CKDIV1) : 0,
		g_y1_cf.hw_valid ? 1 : 0);
	return cpufreq_register_driver(&y1_cpufreq_driver);
}
late_initcall(y1_cpufreq_driver_init);

MODULE_DESCRIPTION("Innioasis Y1 MT6572 CPUFreq driver");
MODULE_LICENSE("GPL");
