// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) GPT6 + ARM Generic Timer (PPI29) Local Timer Support
 *
 * Ported from Nugget Y2's verified GPT6/CNTPCT bring-up:
 *   - Configures MT6572 GPT6 (0x10008060) as a free-running 13 MHz counter
 *     feeding the Cortex-A7 Generic Timer physical counter (CNTPCT).
 *   - Programs CNTFRQ = 13000000 on every CPU during bring-up/hotplug.
 *   - Verifies CNTPCT advances in lockstep with GPT2 before admitting
 *     arm_arch_timer; falls back automatically to GPT1 if anything fails
 *     or if booted with y1.local_timer=off.
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/smp.h>
#include "y1_local_timer.h"

static bool y1_timer_ready;
static bool y1_timer_disabled;
module_param_named(ready, y1_timer_ready, bool, 0444);

static int __init y1_timer_option(char *value)
{
	if (value && strcmp(value, "off") == 0)
		y1_timer_disabled = true;
	return 1;
}
__setup("y1.local_timer=", y1_timer_option);

static inline u64 y1_physical_count(void)
{
	u32 low, high;

	isb();
	asm volatile("mrrc p15, 0, %0, %1, c14" : "=r" (low), "=r" (high));
	return ((u64)high << 32) | low;
}

bool y1_local_timer_ready(void)
{
	return READ_ONCE(y1_timer_ready);
}

int y1_local_timer_cpu_init(void)
{
	const u32 frequency = 13000000;
	u32 observed = 0;
	u64 start;
	unsigned int n;

	if (!y1_local_timer_ready())
		return -ENODEV;

	asm volatile("mcr p15, 0, %0, c14, c0, 0" : : "r" (frequency));
	isb();
	asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r" (observed));
	if (observed != frequency) {
		pr_err("Y1TIMER: CPU%u CNTFRQ mismatch (%u != %u)\n",
		       smp_processor_id(), observed, frequency);
		return -EIO;
	}

	start = y1_physical_count();
	for (n = 0; n < 10000; n++) {
		if (y1_physical_count() != start)
			return 0;
		cpu_relax();
	}
	pr_err("Y1TIMER: CPU%u CNTPCT stalled at %llu\n", smp_processor_id(), start);
	return -ETIMEDOUT;
}

void y1_local_timer_prepare(void __iomem *gpt, unsigned long rate)
{
	u32 pre_ctrl, pre_clk, pre_irq;
	u32 gpt2_start, gpt2_delta = 0, gpt6_start, gpt6_delta;
	u64 cnt_start, cnt_delta;
	unsigned int tries;
	bool changed = false;

	if (!IS_ENABLED(CONFIG_ARM_ARCH_TIMER) || y1_timer_disabled)
		return;
	if (!of_machine_is_compatible("innioasis,y1") || !gpt)
		return;
	if (rate != 13000000UL) {
		pr_warn("Y1TIMER: unexpected GPT rate %lu; retaining GPT1 fallback\n", rate);
		return;
	}

	pre_irq  = readl(gpt + 0x00);
	pre_ctrl = readl(gpt + 0x60);
	pre_clk  = readl(gpt + 0x64);

	/* Mask GPT6 IRQ (BIT 5) and ensure GPT6 runs free-running @ 13 MHz */
	writel(pre_irq & ~BIT(5), gpt + 0x00);
	if ((pre_ctrl & 0x31U) != 0x31U || pre_clk != 0) {
		writel(pre_ctrl & ~1U, gpt + 0x60);
		writel(0, gpt + 0x64);
		writel(0x31U, gpt + 0x60);
		changed = true;
	}

	/* Verify GPT6 and Cortex-A7 CNTPCT advance in lockstep with GPT2 */
	gpt6_start = readl(gpt + 0x68);
	gpt2_start = readl(gpt + 0x28);
	cnt_start  = y1_physical_count();
	for (tries = 0; tries < 100000; tries++) {
		gpt2_delta = readl(gpt + 0x28) - gpt2_start;
		if (gpt2_delta >= 13000) /* ~1 ms */
			break;
		cpu_relax();
	}
	cnt_delta  = y1_physical_count() - cnt_start;
	gpt6_delta = readl(gpt + 0x68) - gpt6_start;

	if (tries == 100000 || gpt6_delta < (gpt2_delta / 2) ||
	    cnt_delta < (gpt2_delta / 2) || cnt_delta > ((u64)gpt2_delta * 2ULL)) {
		if (changed) {
			writel(readl(gpt + 0x60) & ~1U, gpt + 0x60);
			writel(pre_clk, gpt + 0x64);
			writel(pre_ctrl, gpt + 0x60);
		}
		writel(pre_irq, gpt + 0x00);
		pr_warn("Y1TIMER: counter check failed (gpt2=%u gpt6=%u cntp=%llu); GPT1 fallback\n",
			gpt2_delta, gpt6_delta, cnt_delta);
		return;
	}

	WRITE_ONCE(y1_timer_ready, true);
	pr_info("Y1TIMER: GPT6 13MHz verified (gpt2=%u gpt6=%u cntp=%llu); NO_HZ_IDLE enabled\n",
		gpt2_delta, gpt6_delta, cnt_delta);
}
