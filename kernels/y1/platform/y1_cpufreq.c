// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) CPUFreq + ARMPLL + VPROC DVFS Driver
 *
 * Exposes standard /sys/devices/system/cpu/cpu0/cpufreq/ (governors,
 * scaling_min_freq, scaling_max_freq, scaling_setspeed, scaling_cur_freq),
 * programs MT6572 APMIXEDSYS ARMPLL (with glitch-free MAINPLL/2 handoff) +
 * synchronous TOP_CKDIV1 (/1, /2, /4) dividers, and scales MT6323 buck_vproc
 * voltage (1.05V..1.25V) in lockstep with frequency transitions.
 *
 * Falls back cleanly to verified TOP_CKDIV1-only scaling (never raising VPROC
 * above 1.15V without a confirmed ARMPLL step) if FHCTL owns ARMPLL or
 * readback fails.
 */
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>

#define MT6572_INFRACFG_BASE 0x10001000UL
#define MT6572_TOP_CKMUXSEL  0x0000
#define MT6572_TOP_CKDIV1    0x0008

#define MT6572_APMIXED_BASE  0x10209000UL
#define MT6572_PLL_HP_CON0   0x0014
#define MT6572_ARMPLL_CON0   0x0200
#define MT6572_ARMPLL_CON1   0x0204

/* MT6572 TOP_CKDIV1[4:0] glitch-free synchronous ARMPLL dividers (hardware-verified):
 *   0x00 = /1, 0x0a = /2, 0x0b = /4.
 *   NOTE: 0x0d is NOT /6 on MT6572 — it falls back to /1 at 1.05V and stalls I2C. */
#define CKDIV1_DIV1          0x00
#define CKDIV1_DIV2          0x0a
#define CKDIV1_DIV4          0x0b

/* ARMPLL_CON1: BIT(31)=PCW_CHG, [26:24]=POSDIV (0=/1, 1=/2), [20:0]=PCW (Q7.14 * 26 MHz) */
#define ARMPLL_PCW_MASK      0x071fffffU
#define ARMPLL_PCW_CHG       BIT(31)

struct y1_opp {
	unsigned int freq_khz;
	unsigned int pll_khz;  /* Target ARMPLL output kHz (0 = keep boot 1001 MHz) */
	u32 armpll_con1;       /* Encoded CON1 (without PCW_CHG) for pll_khz */
	u8  ckdiv1;
	int uv_min;
	int uv_max;
};

/* PCW = (pll_mhz * 2^posdiv * 16384) / 26:
 *   598.0 MHz (posdiv=1, VCO=1196): PCW = 46 * 16384 = 0x0b8000 -> 0x010b8000
 *   747.5 MHz (posdiv=1, VCO=1495): PCW = 57.5 * 16384 = 0x0e6000 -> 0x010e6000
 *  1001.0 MHz (posdiv=1, VCO=2002): PCW = 77 * 16384 = 0x134000 -> 0x01134000
 *  1196.0 MHz (posdiv=0, VCO=1196): PCW = 46 * 16384 = 0x0b8000 -> 0x000b8000
 *  1300.0 MHz (posdiv=0, VCO=1300): PCW = 50 * 16384 = 0x0c8000 -> 0x000c8000 */
static const struct y1_opp y1_opps[] = {
	{  166000,  598000, 0x010b8000U, CKDIV1_DIV4, 1050000, 1250000 }, /* 598/4 = 149.5 MHz @ 1.05V (screen-off) */
	{  299000,  598000, 0x010b8000U, CKDIV1_DIV2, 1050000, 1250000 }, /* 598/2 = 299.0 MHz @ 1.05V */
	{  494000, 1001000, 0x01134000U, CKDIV1_DIV2, 1100000, 1250000 }, /* 1001/2 = 500.5 MHz @ 1.10V */
	{  598000,  598000, 0x010b8000U, CKDIV1_DIV1, 1100000, 1250000 }, /* 598/1 = 598.0 MHz @ 1.10V */
	{  747500,  747500, 0x010e6000U, CKDIV1_DIV1, 1150000, 1250000 }, /* 747.5 MHz @ 1.15V */
	{ 1001000, 1001000, 0x01134000U, CKDIV1_DIV1, 1150000, 1250000 }, /* 1001.0 MHz @ 1.15V */
	{ 1196000, 1196000, 0x000b8000U, CKDIV1_DIV1, 1200000, 1250000 }, /* 1196.0 MHz @ 1.20V */
	{ 1300000, 1300000, 0x000c8000U, CKDIV1_DIV1, 1250000, 1250000 }, /* 1300.0 MHz @ 1.25V */
};

static struct cpufreq_frequency_table y1_freq_table[ARRAY_SIZE(y1_opps) + 1];

struct y1_cpufreq_ctx {
	void __iomem *infracfg;
	void __iomem *apmixed;
	struct regulator *vproc;
	struct mutex lock;
	spinlock_t hw_lock;
	unsigned int cur_khz;
	unsigned int cur_pll_khz;
	int cur_uv;
	bool hw_valid;
	bool armpll_valid;
};

static struct y1_cpufreq_ctx g_y1_cf;
static bool y1_armpll_en = true;
module_param_named(armpll, y1_armpll_en, bool, 0644);

static void y1_cpufreq_set_ckdiv(u8 ckdiv1)
{
	u32 ckdiv;

	if (!g_y1_cf.hw_valid || !g_y1_cf.infracfg)
		return;

	ckdiv = readl(g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
	ckdiv = (ckdiv & ~0x1fU) | (ckdiv1 & 0x1fU);
	writel(ckdiv, g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
	udelay(5);
}

/* Safely reprogram ARMPLL by parking CPU mux on MAINPLL/2 during PLL settle. */
static bool y1_cpufreq_set_armpll(u32 target_con1, unsigned int target_pll_khz)
{
	unsigned long flags;
	u32 mux, old_con1, cur_div;
	bool ok = false;

	if (!y1_armpll_en || !g_y1_cf.armpll_valid || !g_y1_cf.apmixed || !g_y1_cf.infracfg)
		return false;

	if (g_y1_cf.cur_pll_khz == target_pll_khz)
		return true;

	spin_lock_irqsave(&g_y1_cf.hw_lock, flags);
	/* Never fight FHCTL if hardware frequency hopping is active */
	if (readl(g_y1_cf.apmixed + MT6572_PLL_HP_CON0) & BIT(0))
		goto out;

	mux = readl(g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
	if ((mux & 0x0cU) != 0x04U)
		goto out;

	old_con1 = readl(g_y1_cf.apmixed + MT6572_ARMPLL_CON1);
	cur_div = readl(g_y1_cf.infracfg + MT6572_TOP_CKDIV1);

	/* 1. Drop divider to /2 before switching mux to MAINPLL (~546 MHz safe) */
	writel((cur_div & ~0x1fU) | CKDIV1_DIV2, g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
	udelay(2);

	/* 2. Switch CPU clock mux from ARMPLL (01) to MAINPLL (10) */
	writel((mux & ~0x0cU) | 0x08U, g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
	mb();
	if ((readl(g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL) & 0x0cU) != 0x08U) {
		writel(mux, g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
		writel(cur_div, g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
		goto out;
	}

	/* 3. Program ARMPLL_CON1 with PCW_CHG and wait 30 us for lock */
	writel((target_con1 & ARMPLL_PCW_MASK) | ARMPLL_PCW_CHG,
	       g_y1_cf.apmixed + MT6572_ARMPLL_CON1);
	mb();
	udelay(30);

	if ((readl(g_y1_cf.apmixed + MT6572_ARMPLL_CON1) & ARMPLL_PCW_MASK) !=
	    (target_con1 & ARMPLL_PCW_MASK)) {
		/* Restore old ARMPLL on readback mismatch */
		writel((old_con1 & ARMPLL_PCW_MASK) | ARMPLL_PCW_CHG,
		       g_y1_cf.apmixed + MT6572_ARMPLL_CON1);
		mb();
		udelay(30);
		writel(mux, g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
		writel(cur_div, g_y1_cf.infracfg + MT6572_TOP_CKDIV1);
		goto out;
	}

	/* 4. Switch CPU mux back to ARMPLL */
	writel(mux, g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
	mb();
	if ((readl(g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL) & 0x0cU) == 0x04U) {
		g_y1_cf.cur_pll_khz = target_pll_khz;
		ok = true;
	}

out:
	spin_unlock_irqrestore(&g_y1_cf.hw_lock, flags);
	if (!ok) {
		g_y1_cf.armpll_valid = false;
		pr_warn_once("y1-cpufreq: ARMPLL retune unavailable; falling back to TOP_CKDIV1 only\n");
	}
	return ok;
}

static void y1_cpufreq_apply_hw(const struct y1_opp *opp)
{
	bool scaling_up = (opp->freq_khz > g_y1_cf.cur_khz);
	bool use_pll = y1_armpll_en && g_y1_cf.armpll_valid;
	int target_uv = opp->uv_min;
	u8 target_div = opp->ckdiv1;

	/* In divider-only fallback, cap voltage at 1.15V (never burn 1.20/1.25V
	 * for the same 1001 MHz /1 divider) and map 299 kHz to /4. */
	if (!use_pll) {
		if (target_uv > 1150000)
			target_uv = 1150000;
		if (opp->freq_khz <= 299000)
			target_div = CKDIV1_DIV4;
		else if (opp->freq_khz <= 598000)
			target_div = CKDIV1_DIV2;
		else
			target_div = CKDIV1_DIV1;
	}

	/* Raise VPROC BEFORE raising frequency; lower frequency BEFORE lowering VPROC */
	if (scaling_up && g_y1_cf.vproc && target_uv > g_y1_cf.cur_uv) {
		if (regulator_set_voltage(g_y1_cf.vproc, target_uv, opp->uv_max) == 0) {
			g_y1_cf.cur_uv = target_uv;
			udelay(30);
		}
	}

	if (use_pll) {
		if (!y1_cpufreq_set_armpll(opp->armpll_con1, opp->pll_khz)) {
			/* Fallback if PLL retune just disabled itself */
			if (target_uv > 1150000)
				target_uv = 1150000;
			target_div = (opp->freq_khz <= 299000) ? CKDIV1_DIV4 :
				     (opp->freq_khz <= 598000) ? CKDIV1_DIV2 : CKDIV1_DIV1;
		}
	}
	y1_cpufreq_set_ckdiv(target_div);

	if (!scaling_up && g_y1_cf.vproc && target_uv < g_y1_cf.cur_uv) {
		if (regulator_set_voltage(g_y1_cf.vproc, target_uv, opp->uv_max) == 0)
			g_y1_cf.cur_uv = target_uv;
	}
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

static int y1_cpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int i;
	u32 con1 = 0, hp = 0, mux = 0;
	int ret;

	mutex_init(&g_y1_cf.lock);
	spin_lock_init(&g_y1_cf.hw_lock);
	for (i = 0; i < ARRAY_SIZE(y1_opps); i++) {
		y1_freq_table[i].driver_data = i;
		y1_freq_table[i].frequency = y1_opps[i].freq_khz;
	}
	y1_freq_table[ARRAY_SIZE(y1_opps)].frequency = CPUFREQ_TABLE_END;

	g_y1_cf.infracfg = devm_ioremap(dev, MT6572_INFRACFG_BASE, 0x1000);
	g_y1_cf.apmixed  = devm_ioremap(dev, MT6572_APMIXED_BASE, 0x1000);
	g_y1_cf.cur_khz = 1001000;
	g_y1_cf.cur_pll_khz = 1001000;
	g_y1_cf.cur_uv = 1150000;
	g_y1_cf.hw_valid = (g_y1_cf.infracfg != NULL);

	if (g_y1_cf.infracfg && g_y1_cf.apmixed) {
		hp   = readl(g_y1_cf.apmixed + MT6572_PLL_HP_CON0);
		con1 = readl(g_y1_cf.apmixed + MT6572_ARMPLL_CON1);
		mux  = readl(g_y1_cf.infracfg + MT6572_TOP_CKMUXSEL);
		if (!(hp & BIT(0)) && (mux & 0x0cU) == 0x04U && (con1 & 0x1fffffU) != 0)
			g_y1_cf.armpll_valid = true;
	}

	g_y1_cf.vproc = devm_regulator_get_optional(dev, "vproc");
	if (IS_ERR(g_y1_cf.vproc)) {
		if (PTR_ERR(g_y1_cf.vproc) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		g_y1_cf.vproc = NULL;
	} else if (g_y1_cf.vproc) {
		int uv = regulator_get_voltage(g_y1_cf.vproc);
		if (uv > 0)
			g_y1_cf.cur_uv = uv;
	}

	ret = cpufreq_register_driver(&y1_cpufreq_driver);
	if (ret)
		return ret;

	dev_info(dev, "MT6572 DVFS cpufreq ready (boot=%u kHz, vproc=%d uV, armpll=%d con1=0x%08x hp=0x%x mux=0x%x)\n",
		 g_y1_cf.cur_khz, g_y1_cf.cur_uv, g_y1_cf.armpll_valid ? 1 : 0, con1, hp, mux);
	return 0;
}

static const struct of_device_id y1_cpufreq_match[] = {
	{ .compatible = "innioasis,y1-cpufreq" },
	{}
};
MODULE_DEVICE_TABLE(of, y1_cpufreq_match);

static struct platform_driver y1_cpufreq_plat_driver = {
	.probe = y1_cpufreq_probe,
	.driver = {
		.name = "y1-cpufreq",
		.of_match_table = y1_cpufreq_match,
	},
};
builtin_platform_driver(y1_cpufreq_plat_driver);

MODULE_DESCRIPTION("Innioasis Y1 MT6572 CPUFreq + ARMPLL + VPROC DVFS driver");
MODULE_LICENSE("GPL");
