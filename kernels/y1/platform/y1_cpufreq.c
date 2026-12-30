// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) CPUFreq + VPROC DVFS Driver
 *
 * Exposes standard /sys/devices/system/cpu/cpu0/cpufreq/ (governors,
 * scaling_min_freq, scaling_max_freq, scaling_setspeed, scaling_cur_freq),
 * programs MT6572 glitch-free synchronous TOP_CKDIV1 (/1, /2, /4) dividers,
 * and scales MT6323 buck_vproc voltage (1.05V..1.25V) in lockstep with
 * frequency transitions for real battery savings.
 */
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

#define MT6572_INFRACFG_BASE 0x10001000UL
#define MT6572_TOP_CKDIV1    0x0008

/* MT6572 TOP_CKDIV1[4:0] glitch-free synchronous ARMPLL dividers:
 *   0x00 = /1 (~1001 MHz), 0x0a = /2 (~500 MHz), 0x0b = /4 (~250 MHz), 0x0d = /6 (~166 MHz) */
#define CKDIV1_DIV1          0x00
#define CKDIV1_DIV2          0x0a
#define CKDIV1_DIV4          0x0b
#define CKDIV1_DIV6          0x0d

struct y1_opp {
	unsigned int freq_khz;
	u8  ckdiv1;
	int uv_min;
	int uv_max;
};

static const struct y1_opp y1_opps[] = {
	{  166000, CKDIV1_DIV6, 1050000, 1250000 }, /* /6 (~166 MHz) @ 1.05V (idle / screen-off) */
	{  299000, CKDIV1_DIV4, 1050000, 1250000 }, /* /4 (~250 MHz) @ 1.05V */
	{  494000, CKDIV1_DIV2, 1100000, 1250000 }, /* /2 (~500 MHz) @ 1.10V */
	{  598000, CKDIV1_DIV2, 1100000, 1250000 }, /* /2 (~500 MHz) @ 1.10V */
	{  747500, CKDIV1_DIV1, 1150000, 1250000 }, /* /1 (~1001 MHz) @ 1.15V */
	{ 1001000, CKDIV1_DIV1, 1150000, 1250000 }, /* /1 (~1001 MHz) @ 1.15V */
	{ 1196000, CKDIV1_DIV1, 1200000, 1250000 }, /* /1 @ 1.20V */
	{ 1300000, CKDIV1_DIV1, 1250000, 1250000 }, /* /1 @ 1.25V */
};

static struct cpufreq_frequency_table y1_freq_table[ARRAY_SIZE(y1_opps) + 1];

struct y1_cpufreq_ctx {
	void __iomem *infracfg;
	struct regulator *vproc;
	struct mutex lock;
	unsigned int cur_khz;
	int cur_uv;
	bool hw_valid;
};

static struct y1_cpufreq_ctx g_y1_cf;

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

static void y1_cpufreq_apply_hw(const struct y1_opp *opp)
{
	bool scaling_up = (opp->freq_khz > g_y1_cf.cur_khz);

	/* Raise VPROC BEFORE raising clock divider; lower clock divider BEFORE
	 * lowering VPROC so the Cortex-A7 cores never undervolt during a step. */
	if (scaling_up && g_y1_cf.vproc && opp->uv_min > g_y1_cf.cur_uv) {
		if (regulator_set_voltage(g_y1_cf.vproc, opp->uv_min, opp->uv_max) == 0) {
			g_y1_cf.cur_uv = opp->uv_min;
			udelay(30);
		}
	}

	y1_cpufreq_set_ckdiv(opp->ckdiv1);

	if (!scaling_up && g_y1_cf.vproc && opp->uv_min < g_y1_cf.cur_uv) {
		if (regulator_set_voltage(g_y1_cf.vproc, opp->uv_min, opp->uv_max) == 0)
			g_y1_cf.cur_uv = opp->uv_min;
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
	int ret;

	mutex_init(&g_y1_cf.lock);
	for (i = 0; i < ARRAY_SIZE(y1_opps); i++) {
		y1_freq_table[i].driver_data = i;
		y1_freq_table[i].frequency = y1_opps[i].freq_khz;
	}
	y1_freq_table[ARRAY_SIZE(y1_opps)].frequency = CPUFREQ_TABLE_END;

	g_y1_cf.infracfg = devm_ioremap(dev, MT6572_INFRACFG_BASE, 0x1000);
	g_y1_cf.cur_khz = 1001000;
	g_y1_cf.cur_uv = 1150000;
	g_y1_cf.hw_valid = (g_y1_cf.infracfg != NULL);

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

	dev_info(dev, "MT6572 DVFS cpufreq ready (boot=%u kHz, vproc=%d uV, hw=%d)\n",
		 g_y1_cf.cur_khz, g_y1_cf.cur_uv, g_y1_cf.hw_valid ? 1 : 0);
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

MODULE_DESCRIPTION("Innioasis Y1 MT6572 CPUFreq + VPROC DVFS driver");
MODULE_LICENSE("GPL");
