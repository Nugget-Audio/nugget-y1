// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572 AFE @ 0x11140000 + MT6323 Internal PMIC DAC)
 * Native Linux ALSA PCM driver exposing stereo S16LE playback (44.1 / 48 kHz).
 *
 * Uses the exact hardware-verified MT6572 AFE + MT6323 PMIC DAC / Headphone
 * Amp / NewIF clock-domain latch sequence from Nugget InniLib (inni_audio.c).
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

/* MT6572 AFE registers (0x11140000) */
#define AFE_TOP_CON0          0x0000
#define AFE_DAC_CON0          0x0010
#define AFE_DAC_CON1          0x0014
#define AFE_CONN1             0x0024
#define AFE_CONN2             0x0028
#define AFE_CONN5             0x002c
#define AFE_I2S_CON1          0x0034
#define AFE_DL1_BASE          0x0040
#define AFE_DL1_CUR           0x0044
#define AFE_DL1_END           0x0048
#define AFE_VUL_BASE          0x0080
#define AFE_VUL_END           0x0088
#define AFE_VUL_CUR           0x008c
#define AFE_ADDA_DL_SRC2_CON0 0x0108
#define AFE_ADDA_DL_SRC2_CON1 0x010c
#define AFE_ADDA_UL_SRC_CON0  0x0114
#define AFE_ADDA_TOP_CON0     0x0120
#define AFE_ADDA_UL_DL_CON0   0x0124
#define AFE_ADDA_NEWIF_CFG0   0x0138
#define AFE_ADDA_NEWIF_CFG1   0x013c
#define AFE_IRQ_MCU_CON       0x03a0
#define AFE_IRQ_MCU_STATUS    0x03a4
#define AFE_IRQ_CLR           0x03a8
#define AFE_IRQ_CNT1          0x03ac
#define AFE_IRQ_CNT2          0x03b0
#define AFE_MEMIF_PBUF_SIZE   0x04c4

/* MT6323 PMIC Audio registers (via PWRAP regmap) */
#define MT6323_TOP_CKPDN_CON0     0x0102
#define MT6323_TOP_CKPDN_CON0_CLR 0x0106
#define MT6323_TOP_CKPDN_CON1     0x0108
#define MT6323_TOP_CKPDN_CON1_SET 0x010a
#define MT6323_TOP_CKPDN_CON1_CLR 0x010c
#define MT6323_AUDTOP_CON0        0x0700
#define MT6323_AUDTOP_CON1        0x0702
#define MT6323_AUDTOP_CON2        0x0704
#define MT6323_AUDTOP_CON3        0x0706
#define MT6323_AUDTOP_CON4        0x0708
#define MT6323_AUDTOP_CON5        0x070a
#define MT6323_AUDTOP_CON6        0x070c
#define MT6323_AUDTOP_CON7        0x070e
#define MT6323_AUDTOP_CON8        0x0710
#define MT6323_ACCDET_SWCTRL      0x077e
#define MT6323_AFE_UL_DL_CON0     0x4000
#define MT6323_AFE_DL_SRC2_CON0_H 0x4002
#define MT6323_AFE_DL_SRC2_CON0_L 0x4004
#define MT6323_AFE_DL_SDM_CON0    0x4006
#define MT6323_AFE_DL_SDM_CON1    0x4008
#define MT6323_AFE_PMIC_NEWIF_CFG 0x4014
#define MT6323_AFE_TOP_CON0       0x4016
#define MT6323_AFE_NEWIF_CFG1     0x4024
#define MT6323_AFE_PMIC_NEWIF_CFG2 0x4028

struct y1_audio {
	struct device *dev;
	void __iomem *afe;
	struct clk *clk;
	struct regmap *pmic;
	struct gpio_desc *spk_gpio;
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct snd_pcm_substream *substream;
	struct snd_pcm_substream *cap_substream;
	struct hrtimer period_timer;
	struct hrtimer cap_timer;
	ktime_t period_kt;
	ktime_t cap_period_kt;
	bool running;
	bool irq_seen;
	bool cap_running;
	bool cap_irq_seen;
	bool dac_powered;
	bool clk_on;
	int clk_refs;
	struct mutex clk_lock;
	dma_addr_t dma_addr;
	void *dma_area;
	size_t dma_bytes;
	dma_addr_t cap_dma_addr;
	void *cap_dma_area;
	size_t cap_dma_bytes;
	int irq;
	int volume;
	int hp_idx_l;
	int hp_idx_r;
	bool speaker_on;
	int cap_source;      /* 0=Internal Mic (AIN0), 1=Headset Mic (AIN1) */
	int cap_pga;         /* 0..5 (0..+30 dB, 6 dB/step) */
	bool transparency_on;
	int transparency_vol; /* 0..100% */
	unsigned int active_rate;
};

static void y1_pmic_top_ctl_trigger(struct y1_audio *a)
{
	unsigned int val = 0;

	if (!a->pmic)
		return;
	regmap_read(a->pmic, MT6323_AFE_TOP_CON0, &val);
	regmap_update_bits(a->pmic, MT6323_AFE_TOP_CON0, 0x0300, (val ^ 0x0300) & 0x0300);
}

static void y1_pmic_clocks_on(struct y1_audio *a)
{
	if (!a->pmic)
		return;
	regmap_update_bits(a->pmic, MT6323_TOP_CKPDN_CON0, 0x0001, 0x0000);
	regmap_write(a->pmic, MT6323_TOP_CKPDN_CON0_CLR, 0x0001);
	regmap_update_bits(a->pmic, MT6323_TOP_CKPDN_CON1, 0x0100, 0x0000);
	regmap_write(a->pmic, MT6323_TOP_CKPDN_CON1_CLR, 0x0100);
}

static void y1_pmic_apply_hp_pga(struct y1_audio *a, int target_l, int target_r)
{
	int cur_l = clamp(a->hp_idx_l, 0, 7);
	int cur_r = clamp(a->hp_idx_r, 0, 7);

	target_l = clamp(target_l, 0, 7);
	target_r = clamp(target_r, 0, 7);
	if (!a->pmic) {
		a->hp_idx_l = target_l;
		a->hp_idx_r = target_r;
		return;
	}
	/* Step 1 PGA index at a time to eliminate DC step pops */
	while (cur_l != target_l || cur_r != target_r) {
		if (cur_l < target_l) cur_l++;
		else if (cur_l > target_l) cur_l--;
		if (cur_r < target_r) cur_r++;
		else if (cur_r > target_r) cur_r--;
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON5, 0x7700,
				   ((unsigned int)cur_l << 12) | ((unsigned int)cur_r << 8));
		if (cur_l != target_l || cur_r != target_r)
			usleep_range(400, 600);
	}
	a->hp_idx_l = target_l;
	a->hp_idx_r = target_r;
}

static void y1_pmic_dac_enable(struct y1_audio *a, unsigned int rate)
{
	unsigned int rate_code = (rate == 48000) ? 10U : 9U;
	unsigned int pmic_newif_rate = (rate == 48000) ? 8U : 7U;
	unsigned int con5 = ((unsigned int)clamp(a->hp_idx_l, 0, 7) << 12) |
			    ((unsigned int)clamp(a->hp_idx_r, 0, 7) << 8) | 0x0014U;
	u32 dac_con1 = (rate == 48000) ? 0x83001803U : 0x73001803U;

	if (!a->pmic)
		return;

	/* 1. Enable MT6323 PMIC audio & 13 MHz clocks */
	y1_pmic_clocks_on(a);

	/* 2. Soft-mute PMIC digital downlink and latch disable BEFORE analog power-up */
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON0, 0xffff);
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON1, 0xffff);
	regmap_update_bits(a->pmic, MT6323_AFE_PMIC_NEWIF_CFG, 0x0001, 0x0000);
	regmap_update_bits(a->pmic, MT6323_AFE_UL_DL_CON0, 0x0001, 0x0000);
	y1_pmic_top_ctl_trigger(a);
	usleep_range(2000, 3000);

	/* 3. Power up MT6323 analog VREF/bias & DAC paths ONLY (leave mic preamp/ADC/MICBIAS
	 *    off during pure playback so mic noise never leaks into the headphone amp). */
	if (!a->dac_powered) {
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x7e00, 0x7800);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON2, 0x00f0, 0x00f0);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0xf000, 0x7000);
		regmap_write(a->pmic, MT6323_AUDTOP_CON6, 0xf7f2);
		regmap_write(a->pmic, MT6323_AUDTOP_CON5, con5);
		regmap_write(a->pmic, MT6323_AUDTOP_CON4, 0x007c);
		msleep(12);
		regmap_write(a->pmic, MT6323_AUDTOP_CON6, 0xf5ba);
		a->dac_powered = true;
	}

	/* 4. Lockstep AFE <-> PMIC NewIF sample rate & clock-domain latch */
	regmap_write(a->pmic, MT6323_AFE_NEWIF_CFG1, (pmic_newif_rate << 12) | 0x0330U);
	regmap_update_bits(a->pmic, MT6323_AFE_DL_SRC2_CON0_H, 0x000f, rate_code);
	writel((rate_code << 8) | 0x09U, a->afe + AFE_I2S_CON1);
	writel(dac_con1, a->afe + AFE_ADDA_DL_SRC2_CON0);
	regmap_update_bits(a->pmic, MT6323_AFE_PMIC_NEWIF_CFG, 0x0001, 0x0001);
	y1_pmic_top_ctl_trigger(a);
	regmap_update_bits(a->pmic, MT6323_AFE_UL_DL_CON0, 0x0001, 0x0001);
	usleep_range(3000, 4000);

	/* 5. Unmute PMIC digital downlink (0 dB) */
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON0, 0x0000);
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON1, 0x0000);
	a->active_rate = rate;
}

static void y1_pmic_dac_disable(struct y1_audio *a)
{
	if (!a->pmic || a->transparency_on)
		return;
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON0, 0xffff);
	regmap_write(a->pmic, MT6323_AFE_DL_SDM_CON1, 0xffff);
	usleep_range(2000, 3000);
	regmap_write(a->pmic, MT6323_AUDTOP_CON6, 0xf7f2);
	usleep_range(4000, 5000);
	regmap_update_bits(a->pmic, MT6323_AFE_PMIC_NEWIF_CFG, 0x0001, 0x0000);
	if (!a->cap_running)
		regmap_update_bits(a->pmic, MT6323_AFE_UL_DL_CON0, 0x0001, 0x0000);
	y1_pmic_top_ctl_trigger(a);
	regmap_write(a->pmic, MT6323_AUDTOP_CON5, 0x0000);
	regmap_write(a->pmic, MT6323_AUDTOP_CON4, 0x0000);
	regmap_write(a->pmic, MT6323_AUDTOP_CON6, 0x0000);
	if (!a->cap_running) {
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON2, 0x00ff, 0x0000);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x0700, 0x0000);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0xfffa, 0x0000);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON8, 0x0008, 0x0000);
		regmap_update_bits(a->pmic, MT6323_TOP_CKPDN_CON1_SET, 0x0100, 0x0100);
	}
	a->dac_powered = false;
}

static void y1_pmic_ul_enable(struct y1_audio *a, unsigned int rate, int source, int pga_step)
{
	unsigned int ul_newif = (rate == 48000) ? 3U : 1U;
	unsigned int ul_rate_bit = (rate == 48000) ? 0x0010U : 0x0000U;
	unsigned int hw_pga = (unsigned int)clamp(pga_step, 0, 5);

	if (!a->pmic)
		return;
	y1_pmic_clocks_on(a);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x7f80, 0x7800);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON2, 0x00ff, 0x00f0);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x0700, hw_pga << 8);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x0070, hw_pga << 4);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON8, 0x0008, 0x0008); /* MICBIAS ON */
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x0180, 0x0180); /* PREAMPL/R ON */
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON2, 0x0003, 0x0003); /* ADCL/ADCR ON */
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON3, 0x0300, 0x0000);
	if (source == 1) {
		/* Headset TRRS Mic: clean DC MICBIAS1 + MUX_IN_MIC2 (AIN1) */
		regmap_update_bits(a->pmic, MT6323_ACCDET_SWCTRL, 0x0077, 0x0070);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x000f, 0x0001);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x00f0, 0x0010);
	} else {
		/* Built-in Main Mic: MUX_IN_MIC1 (AIN0) */
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x000f, 0x0000);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x00f0, 0x0000);
	}
	regmap_write(a->pmic, MT6323_AFE_PMIC_NEWIF_CFG2, 0x302fU | (ul_newif << 10));
	regmap_update_bits(a->pmic, MT6323_AFE_DL_SRC2_CON0_H, 0x0010, ul_rate_bit);
	y1_pmic_top_ctl_trigger(a);
	regmap_update_bits(a->pmic, MT6323_AFE_UL_DL_CON0, 0x0003, 0x0003);
}

static void y1_pmic_ul_disable(struct y1_audio *a)
{
	if (!a->pmic || a->cap_running || a->transparency_on)
		return;
	regmap_update_bits(a->pmic, MT6323_AFE_UL_DL_CON0, 0x0002, 0x0000);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON2, 0x0003, 0x0000);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x0180, 0x0000);
	regmap_update_bits(a->pmic, MT6323_AUDTOP_CON8, 0x0008, 0x0000);
	regmap_update_bits(a->pmic, MT6323_ACCDET_SWCTRL, 0x0077, 0x0007);
	y1_pmic_top_ctl_trigger(a);
}

static const struct snd_pcm_hardware y1_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000,
	.rate_min = 44100,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = 64 * 1024,
	.period_bytes_min = 1024,
	.period_bytes_max = 16 * 1024,
	.periods_min = 2,
	.periods_max = 16,
};

static void y1_audio_clk_get(struct y1_audio *a)
{
	mutex_lock(&a->clk_lock);
	if (a->clk_refs++ == 0) {
		clk_prepare_enable(a->clk);
		mb();
		udelay(50);
		WRITE_ONCE(a->clk_on, true);
	}
	mutex_unlock(&a->clk_lock);
}

static void y1_audio_clk_put(struct y1_audio *a)
{
	mutex_lock(&a->clk_lock);
	if (a->clk_refs > 0 && --a->clk_refs == 0) {
		/* Clear pending AFE IRQs and wait for any in-flight ISR before
		 * gating Y1_CLK_AUDIO so y1_afe_irq never reads a gated AFE bus. */
		writel(0, a->afe + AFE_IRQ_MCU_CON);
		writel(0xfU, a->afe + AFE_IRQ_CLR);
		mb();
		WRITE_ONCE(a->clk_on, false);
		if (a->irq >= 0)
			synchronize_irq(a->irq);
		clk_disable_unprepare(a->clk);
	}
	mutex_unlock(&a->clk_lock);
}

static int y1_pcm_open(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	y1_audio_clk_get(a);
	ss->runtime->hw = y1_pcm_hw;
	a->substream = ss;
	return 0;
}

static enum hrtimer_restart y1_pcm_timer_cb(struct hrtimer *t)
{
	struct y1_audio *a = container_of(t, struct y1_audio, period_timer);

	if (!a->running || !a->substream)
		return HRTIMER_NORESTART;

	if (!a->irq_seen)
		snd_pcm_period_elapsed(a->substream);

	if (a->running && !a->irq_seen) {
		hrtimer_forward_now(t, a->period_kt);
		return HRTIMER_RESTART;
	}
	return HRTIMER_NORESTART;
}

static int y1_pcm_close(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	a->running = false;
	hrtimer_cancel(&a->period_timer);
	writel(readl(a->afe + AFE_IRQ_MCU_CON) & ~0x1U, a->afe + AFE_IRQ_MCU_CON);
	writel(readl(a->afe + AFE_DAC_CON0) & ~0x3U, a->afe + AFE_DAC_CON0);
	writel(0, a->afe + AFE_I2S_CON1);
	if (a->spk_gpio)
		gpiod_set_value_cansleep(a->spk_gpio, 0);
	y1_pmic_dac_disable(a);
	a->substream = NULL;
	y1_audio_clk_put(a);
	return 0;
}

static int y1_pcm_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	size_t bytes = params_buffer_bytes(params);
	if (bytes > a->dma_bytes)
		return -ENOMEM;
	snd_pcm_set_runtime_buffer(ss, &ss->dma_buffer);
	return 0;
}

static int y1_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	u32 rate_code = (rt->rate == 48000) ? 10U : 9U;
	u32 buf_bytes = frames_to_bytes(rt, rt->buffer_size);

	if (a->dma_area && buf_bytes <= a->dma_bytes)
		memset(a->dma_area, 0, buf_bytes);

	/* 1. Enable AFE master, clear DL1 while configuring */
	writel(0x60004000U, a->afe + AFE_TOP_CON0);
	writel((readl(a->afe + AFE_DAC_CON0) & ~0x2U) | 0x1U, a->afe + AFE_DAC_CON0);
	writel(0, a->afe + AFE_ADDA_DL_SRC2_CON0);
	writel(0, a->afe + AFE_I2S_CON1);

	/* 2. Configure DL1 DMA ring and interconnections */
	writel((u32)a->dma_addr, a->afe + AFE_DL1_BASE);
	writel((u32)(a->dma_addr + buf_bytes - 1), a->afe + AFE_DL1_END);
	writel(readl(a->afe + AFE_CONN1) | (1U << 21), a->afe + AFE_CONN1);
	writel(readl(a->afe + AFE_CONN2) | (1U << 6), a->afe + AFE_CONN2);
	writel(0xf74f0000U, a->afe + AFE_ADDA_DL_SRC2_CON1);
	writel(readl(a->afe + AFE_ADDA_UL_DL_CON0) | 1U, a->afe + AFE_ADDA_UL_DL_CON0);
	writel(readl(a->afe + AFE_MEMIF_PBUF_SIZE) & ~0x10U, a->afe + AFE_MEMIF_PBUF_SIZE);
	writel(0x00000000U, a->afe + AFE_ADDA_TOP_CON0);

	/* 3. Program sample rate on DL1 and IRQ1 */
	writel((readl(a->afe + AFE_DAC_CON1) & ~0xfU) | rate_code, a->afe + AFE_DAC_CON1);
	writel((u32)rt->period_size, a->afe + AFE_IRQ_CNT1);
	writel((readl(a->afe + AFE_IRQ_MCU_CON) & ~0xf0U) | (rate_code << 4),
	       a->afe + AFE_IRQ_MCU_CON);

	/* 4. Power up MT6323 PMIC DAC + Headphone Amp + lockstep AFE/PMIC NewIF link */
	y1_pmic_dac_enable(a, rt->rate);
	if (a->spk_gpio && a->speaker_on)
		gpiod_set_value_cansleep(a->spk_gpio, 1);
	a->period_kt = ns_to_ktime(div_u64((u64)rt->period_size * NSEC_PER_SEC, rt->rate));
	return 0;
}

static int y1_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		a->running = true;
		writel(readl(a->afe + AFE_DAC_CON0) | 0x3U, a->afe + AFE_DAC_CON0);
		writel(readl(a->afe + AFE_IRQ_MCU_CON) | 0x1U, a->afe + AFE_IRQ_MCU_CON);
		if (!a->irq_seen)
			hrtimer_start(&a->period_timer, a->period_kt, HRTIMER_MODE_REL);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		a->running = false;
		hrtimer_try_to_cancel(&a->period_timer);
		writel(readl(a->afe + AFE_IRQ_MCU_CON) & ~0x1U, a->afe + AFE_IRQ_MCU_CON);
		writel(readl(a->afe + AFE_DAC_CON0) & ~0x2U, a->afe + AFE_DAC_CON0);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t y1_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	u32 buf_bytes = frames_to_bytes(ss->runtime, ss->runtime->buffer_size);
	u32 cur;
	u32 off;

	if (!READ_ONCE(a->clk_on) || !buf_bytes)
		return 0;
	cur = readl(a->afe + AFE_DL1_CUR);
	if (cur < (u32)a->dma_addr || cur >= (u32)a->dma_addr + buf_bytes)
		return 0;
	off = cur - (u32)a->dma_addr;
	return bytes_to_frames(ss->runtime, off);
}

static const struct snd_pcm_ops y1_pcm_ops = {
	.open = y1_pcm_open,
	.close = y1_pcm_close,
	.hw_params = y1_pcm_hw_params,
	.prepare = y1_pcm_prepare,
	.trigger = y1_pcm_trigger,
	.pointer = y1_pcm_pointer,
};

static const struct snd_pcm_hardware y1_cap_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
		 SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000,
	.rate_min = 8000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = 32 * 1024,
	.period_bytes_min = 1024,
	.period_bytes_max = 8 * 1024,
	.periods_min = 2,
	.periods_max = 16,
};

static enum hrtimer_restart y1_cap_timer_cb(struct hrtimer *t)
{
	struct y1_audio *a = container_of(t, struct y1_audio, cap_timer);

	if (!a->cap_running || !a->cap_substream)
		return HRTIMER_NORESTART;
	if (!a->cap_irq_seen)
		snd_pcm_period_elapsed(a->cap_substream);
	if (a->cap_running && !a->cap_irq_seen) {
		hrtimer_forward_now(t, a->cap_period_kt);
		return HRTIMER_RESTART;
	}
	return HRTIMER_NORESTART;
}

static int y1_cap_open(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	y1_audio_clk_get(a);
	a->cap_irq_seen = false;
	ss->runtime->hw = y1_cap_hw;
	a->cap_substream = ss;
	return 0;
}

static int y1_cap_close(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	a->cap_running = false;
	hrtimer_cancel(&a->cap_timer);
	writel(readl(a->afe + AFE_IRQ_MCU_CON) & ~(1U << 1), a->afe + AFE_IRQ_MCU_CON);
	writel(readl(a->afe + AFE_DAC_CON0) & ~(1U << 3), a->afe + AFE_DAC_CON0);
	writel(readl(a->afe + AFE_CONN5) & ~((1U << 0) | (1U << 3)), a->afe + AFE_CONN5);
	if (!a->transparency_on)
		writel(readl(a->afe + AFE_ADDA_UL_SRC_CON0) & ~1U, a->afe + AFE_ADDA_UL_SRC_CON0);
	y1_pmic_ul_disable(a);
	a->cap_substream = NULL;
	y1_audio_clk_put(a);
	return 0;
}

static int y1_cap_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	if (params_buffer_bytes(params) > a->cap_dma_bytes)
		return -ENOMEM;
	snd_pcm_set_runtime_buffer(ss, &ss->dma_buffer);
	return 0;
}

static int y1_cap_prepare(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	u32 buf_bytes = frames_to_bytes(rt, rt->buffer_size);
	u32 ul_src_mode, newif_cfg1, rate_code;

	switch (rt->rate) {
	case 8000:  ul_src_mode = 0x000000U; rate_code = 0;  newif_cfg1 = 0x0400U; break;
	case 16000: ul_src_mode = 0x0a0000U; rate_code = 4;  newif_cfg1 = 0x0400U; break;
	case 32000: ul_src_mode = 0x140000U; rate_code = 8;  newif_cfg1 = 0x0400U; break;
	case 48000:
	default:    ul_src_mode = 0x1e0000U; rate_code = 10; newif_cfg1 = 0x0c00U; break;
	}

	if (a->cap_dma_area && buf_bytes <= a->cap_dma_bytes)
		memset(a->cap_dma_area, 0, buf_bytes);

	writel(0x60004000U, a->afe + AFE_TOP_CON0);
	writel(readl(a->afe + AFE_DAC_CON0) | 0x1U, a->afe + AFE_DAC_CON0);
	writel((u32)a->cap_dma_addr, a->afe + AFE_VUL_BASE);
	writel((u32)(a->cap_dma_addr + buf_bytes - 1), a->afe + AFE_VUL_END);

	writel(0x00000000U, a->afe + AFE_ADDA_TOP_CON0);
	writel((readl(a->afe + AFE_ADDA_UL_SRC_CON0) & ~0x1e0001U) | ul_src_mode | 1U,
	       a->afe + AFE_ADDA_UL_SRC_CON0);
	writel(0x03f87201U, a->afe + AFE_ADDA_NEWIF_CFG0);
	writel((readl(a->afe + AFE_ADDA_NEWIF_CFG1) & ~0x0c00U) | newif_cfg1,
	       a->afe + AFE_ADDA_NEWIF_CFG1);
	writel(readl(a->afe + AFE_ADDA_UL_DL_CON0) | 1U, a->afe + AFE_ADDA_UL_DL_CON0);
	writel(readl(a->afe + AFE_CONN5) | (1U << 0) | (1U << 3), a->afe + AFE_CONN5);
	writel((readl(a->afe + AFE_DAC_CON1) & ~(0xfU << 16)) | (rate_code << 16),
	       a->afe + AFE_DAC_CON1);
	writel((u32)rt->period_size, a->afe + AFE_IRQ_CNT2);
	writel((readl(a->afe + AFE_IRQ_MCU_CON) & ~(0xfU << 8)) | (rate_code << 8),
	       a->afe + AFE_IRQ_MCU_CON);

	y1_pmic_ul_enable(a, rt->rate, a->cap_source, a->cap_pga);
	a->cap_period_kt = ns_to_ktime(div_u64((u64)rt->period_size * NSEC_PER_SEC, rt->rate));
	return 0;
}

static int y1_cap_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		a->cap_running = true;
		writel(readl(a->afe + AFE_DAC_CON0) | (1U << 3) | 1U, a->afe + AFE_DAC_CON0);
		writel(readl(a->afe + AFE_IRQ_MCU_CON) | (1U << 1), a->afe + AFE_IRQ_MCU_CON);
		if (!a->cap_irq_seen)
			hrtimer_start(&a->cap_timer, a->cap_period_kt, HRTIMER_MODE_REL);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		a->cap_running = false;
		hrtimer_try_to_cancel(&a->cap_timer);
		writel(readl(a->afe + AFE_IRQ_MCU_CON) & ~(1U << 1), a->afe + AFE_IRQ_MCU_CON);
		writel(readl(a->afe + AFE_DAC_CON0) & ~(1U << 3), a->afe + AFE_DAC_CON0);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t y1_cap_pointer(struct snd_pcm_substream *ss)
{
	struct y1_audio *a = snd_pcm_substream_chip(ss);
	u32 buf_bytes = frames_to_bytes(ss->runtime, ss->runtime->buffer_size);
	u32 cur;
	u32 off;

	if (!READ_ONCE(a->clk_on) || !buf_bytes)
		return 0;
	cur = readl(a->afe + AFE_VUL_CUR);
	if (cur < (u32)a->cap_dma_addr || cur >= (u32)a->cap_dma_addr + buf_bytes)
		return 0;
	off = cur - (u32)a->cap_dma_addr;
	return bytes_to_frames(ss->runtime, off);
}

static const struct snd_pcm_ops y1_cap_ops = {
	.open = y1_cap_open,
	.close = y1_cap_close,
	.hw_params = y1_cap_hw_params,
	.prepare = y1_cap_prepare,
	.trigger = y1_cap_trigger,
	.pointer = y1_cap_pointer,
};

static irqreturn_t y1_afe_irq(int irq, void *dev_id)
{
	struct y1_audio *a = dev_id;
	u32 st;

	if (!READ_ONCE(a->clk_on))
		return IRQ_NONE;
	st = readl(a->afe + AFE_IRQ_MCU_STATUS);
	writel(st & 0xfU, a->afe + AFE_IRQ_CLR);
	if ((st & 1U) && a->substream) {
		a->irq_seen = true;
		snd_pcm_period_elapsed(a->substream);
	}
	if ((st & 2U) && a->cap_substream) {
		a->cap_irq_seen = true;
		snd_pcm_period_elapsed(a->cap_substream);
	}
	return IRQ_HANDLED;
}

static int y1_vol_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 100;
	return 0;
}

static int y1_vol_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->volume;
	return 0;
}

static int y1_vol_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	int v = clamp((int)u->value.integer.value[0], 0, 100);
	int hp_idx = clamp(7 - ((v * 7 + 50) / 100), 0, 7);
	if (a->volume == v && a->hp_idx_l == hp_idx && a->hp_idx_r == hp_idx)
		return 0;
	a->volume = v;
	y1_pmic_apply_hp_pga(a, hp_idx, hp_idx);
	return 1;
}

static int y1_hp_pga_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 2;
	u->value.integer.min = 0;
	u->value.integer.max = 7;
	return 0;
}

static int y1_hp_pga_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->hp_idx_l;
	u->value.integer.value[1] = a->hp_idx_r;
	return 0;
}

static int y1_hp_pga_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	int l = clamp((int)u->value.integer.value[0], 0, 7);
	int r = clamp((int)u->value.integer.value[1], 0, 7);
	if (a->hp_idx_l == l && a->hp_idx_r == r)
		return 0;
	y1_pmic_apply_hp_pga(a, l, r);
	a->volume = ((7 - ((l + r) / 2)) * 100) / 7;
	return 1;
}

static void y1_apply_transparency_gain(struct y1_audio *a)
{
	int step;

	if (!a->transparency_on)
		return;
	if (a->transparency_vol <= 0) {
		writel(readl(a->afe + AFE_CONN1) & ~(1U << 19), a->afe + AFE_CONN1);
		writel(readl(a->afe + AFE_CONN2) & ~(1U << 3), a->afe + AFE_CONN2);
		return;
	}
	writel(readl(a->afe + AFE_CONN1) | (1U << 19), a->afe + AFE_CONN1);
	writel(readl(a->afe + AFE_CONN2) | (1U << 3), a->afe + AFE_CONN2);
	step = clamp(1 + ((a->transparency_vol * 4 + 50) / 100), 1, 5);
	if (a->pmic) {
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x0070, (unsigned int)step << 4);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x0700, (unsigned int)step << 8);
	}
}

static int y1_trans_sw_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 1;
	return 0;
}

static int y1_trans_sw_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->transparency_on ? 1 : 0;
	return 0;
}

static int y1_trans_sw_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	bool on = !!u->value.integer.value[0];

	if (a->transparency_on == on)
		return 0;
	a->transparency_on = on;
	if (on) {
		unsigned int rate = a->active_rate ? a->active_rate : 48000;
		y1_audio_clk_get(a);
		writel(0x60004000U, a->afe + AFE_TOP_CON0);
		writel(readl(a->afe + AFE_DAC_CON0) | 1U, a->afe + AFE_DAC_CON0);
		writel(0xf74f0000U, a->afe + AFE_ADDA_DL_SRC2_CON1);
		writel(readl(a->afe + AFE_ADDA_UL_DL_CON0) | 1U, a->afe + AFE_ADDA_UL_DL_CON0);
		if (!a->dac_powered)
			y1_pmic_dac_enable(a, rate);
		writel(0x00000000U, a->afe + AFE_ADDA_TOP_CON0);
		writel((readl(a->afe + AFE_ADDA_UL_SRC_CON0) & ~0x1e0001U) | 0x1e0001U,
		       a->afe + AFE_ADDA_UL_SRC_CON0);
		writel(0x03f87201U, a->afe + AFE_ADDA_NEWIF_CFG0);
		writel((readl(a->afe + AFE_ADDA_NEWIF_CFG1) & ~0x0c00U) | 0x0c00U,
		       a->afe + AFE_ADDA_NEWIF_CFG1);
		y1_pmic_ul_enable(a, 48000, a->cap_source,
				  clamp(1 + ((a->transparency_vol * 4 + 50) / 100), 1, 5));
		y1_apply_transparency_gain(a);
	} else {
		writel(readl(a->afe + AFE_CONN1) & ~(1U << 19), a->afe + AFE_CONN1);
		writel(readl(a->afe + AFE_CONN2) & ~(1U << 3), a->afe + AFE_CONN2);
		if (!a->cap_running) {
			writel(readl(a->afe + AFE_ADDA_UL_SRC_CON0) & ~1U,
			       a->afe + AFE_ADDA_UL_SRC_CON0);
			y1_pmic_ul_disable(a);
		}
		if (!a->running && !a->substream)
			y1_pmic_dac_disable(a);
		y1_audio_clk_put(a);
	}
	return 1;
}

static int y1_trans_vol_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 100;
	return 0;
}

static int y1_trans_vol_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->transparency_vol;
	return 0;
}

static int y1_trans_vol_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	int v = clamp((int)u->value.integer.value[0], 0, 100);
	if (a->transparency_vol == v)
		return 0;
	a->transparency_vol = v;
	y1_apply_transparency_gain(a);
	return 1;
}

static int y1_cap_src_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 1;
	return 0;
}

static int y1_cap_src_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->cap_source;
	return 0;
}

static int y1_cap_src_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	int s = clamp((int)u->value.integer.value[0], 0, 1);
	if (a->cap_source == s)
		return 0;
	a->cap_source = s;
	if (a->cap_running || a->transparency_on)
		y1_pmic_ul_enable(a, 48000, a->cap_source, a->cap_pga);
	return 1;
}

static int y1_cap_pga_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 5;
	return 0;
}

static int y1_cap_pga_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->cap_pga;
	return 0;
}

static int y1_cap_pga_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	int p = clamp((int)u->value.integer.value[0], 0, 5);
	if (a->cap_pga == p)
		return 0;
	a->cap_pga = p;
	if (a->pmic && (a->cap_running || a->transparency_on)) {
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON0, 0x0070, (unsigned int)p << 4);
		regmap_update_bits(a->pmic, MT6323_AUDTOP_CON1, 0x0700, (unsigned int)p << 8);
	}
	return 1;
}

static int y1_spk_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 1;
	return 0;
}

static int y1_spk_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	u->value.integer.value[0] = a->speaker_on ? 1 : 0;
	return 0;
}

static int y1_spk_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *u)
{
	struct y1_audio *a = snd_kcontrol_chip(kc);
	bool on = !!u->value.integer.value[0];
	if (a->speaker_on == on)
		return 0;
	a->speaker_on = on;
	if (a->spk_gpio)
		gpiod_set_value_cansleep(a->spk_gpio, on ? 1 : 0);
	return 1;
}

static const struct snd_kcontrol_new y1_audio_ctls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Master Playback Volume",
		.info = y1_vol_info,
		.get = y1_vol_get,
		.put = y1_vol_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Headphone PGA Index",
		.info = y1_hp_pga_info,
		.get = y1_hp_pga_get,
		.put = y1_hp_pga_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Speaker Playback Switch",
		.info = y1_spk_info,
		.get = y1_spk_get,
		.put = y1_spk_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Transparency Switch",
		.info = y1_trans_sw_info,
		.get = y1_trans_sw_get,
		.put = y1_trans_sw_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Transparency Volume",
		.info = y1_trans_vol_info,
		.get = y1_trans_vol_get,
		.put = y1_trans_vol_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Capture Source",
		.info = y1_cap_src_info,
		.get = y1_cap_src_get,
		.put = y1_cap_src_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Capture PGA",
		.info = y1_cap_pga_info,
		.get = y1_cap_pga_get,
		.put = y1_cap_pga_put,
	},
};

static struct y1_audio *g_y1_audio;

static int y1_audio_proc_show(struct seq_file *m, void *v)
{
	struct y1_audio *a = g_y1_audio;
	unsigned int r, val;

	if (!a)
		return 0;

	y1_audio_clk_get(a);
	seq_printf(m, "running=%d irq_seen=%d dma=%pad bytes=%zu vol=%d spk=%d\n",
		   a->running, a->irq_seen, &a->dma_addr, a->dma_bytes, a->volume, a->speaker_on);
	seq_printf(m, "AFE TOP=%08x DAC0=%08x DAC1=%08x CONN1=%08x CONN2=%08x I2S1=%08x\n",
		   readl(a->afe + AFE_TOP_CON0), readl(a->afe + AFE_DAC_CON0),
		   readl(a->afe + AFE_DAC_CON1), readl(a->afe + AFE_CONN1),
		   readl(a->afe + AFE_CONN2), readl(a->afe + AFE_I2S_CON1));
	seq_printf(m, "AFE DL1 BASE=%08x CUR=%08x END=%08x SRC0=%08x SRC1=%08x ULDL=%08x\n",
		   readl(a->afe + AFE_DL1_BASE), readl(a->afe + AFE_DL1_CUR),
		   readl(a->afe + AFE_DL1_END), readl(a->afe + AFE_ADDA_DL_SRC2_CON0),
		   readl(a->afe + AFE_ADDA_DL_SRC2_CON1), readl(a->afe + AFE_ADDA_UL_DL_CON0));
	seq_printf(m, "AFE IRQ CON=%08x STA=%08x CNT1=%08x PBUF=%08x\n",
		   readl(a->afe + AFE_IRQ_MCU_CON), readl(a->afe + AFE_IRQ_MCU_STATUS),
		   readl(a->afe + AFE_IRQ_CNT1), readl(a->afe + AFE_MEMIF_PBUF_SIZE));
	y1_audio_clk_put(a);

	if (a->pmic) {
		static const unsigned int regs[] = {
			0x0102, 0x0108, 0x0120, 0x0126,
			0x0700, 0x0702, 0x0704, 0x0708, 0x070a, 0x070c, 0x070e, 0x0710,
			0x4000, 0x4002, 0x4004, 0x4006, 0x4008, 0x400a, 0x400c, 0x400e,
			0x4010, 0x4012, 0x4014, 0x4016, 0x4018, 0x401a, 0x401c,
			0x4022, 0x4024, 0x4026, 0x4028, 0x402a,
		};
		seq_puts(m, "PMIC:");
		for (r = 0; r < ARRAY_SIZE(regs); r++) {
			val = 0;
			regmap_read(a->pmic, regs[r], &val);
			seq_printf(m, " %04x=%04x", regs[r], val);
			if ((r & 7) == 7)
				seq_puts(m, "\nPMIC:");
		}
		seq_puts(m, "\n");
	}
	return 0;
}

static int y1_audio_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, y1_audio_proc_show, NULL);
}

static ssize_t y1_audio_proc_write(struct file *file, const char __user *ubuf,
				   size_t len, loff_t *ppos)
{
	struct y1_audio *a = g_y1_audio;
	char buf[64], kind[8];
	unsigned int reg = 0, val = 0;

	if (!a || len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%7s %x %x", kind, &reg, &val) == 3) {
		if (!strcmp(kind, "afe") && reg < 0x1000)
			writel(val, a->afe + reg);
		else if (!strcmp(kind, "ana") && a->pmic)
			regmap_write(a->pmic, reg, val);
	}
	return len;
}

static const struct proc_ops y1_audio_proc_ops = {
	.proc_open    = y1_audio_proc_open,
	.proc_read    = seq_read,
	.proc_write   = y1_audio_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int y1_audio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct y1_audio *a;
	unsigned int i;
	int ret;

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dev = dev;
	a->volume = 85;
	a->hp_idx_l = 1;
	a->hp_idx_r = 1;
	a->speaker_on = false;
	a->cap_source = 0;
	a->cap_pga = 3;
	a->transparency_vol = 50;
	hrtimer_setup(&a->period_timer, y1_pcm_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_setup(&a->cap_timer, y1_cap_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	a->spk_gpio = devm_gpiod_get_optional(dev, "speaker", GPIOD_OUT_LOW);
	if (IS_ERR(a->spk_gpio))
		a->spk_gpio = NULL;

	{
		struct device_node *pwn = of_parse_phandle(dev->of_node, "innioasis,pwrap", 0);
		if (pwn) {
			struct platform_device *pwdev = of_find_device_by_node(pwn);
			of_node_put(pwn);
			if (pwdev) {
				a->pmic = dev_get_regmap(&pwdev->dev, NULL);
				put_device(&pwdev->dev);
			}
		}
	}
	if (!a->pmic)
		return -EPROBE_DEFER;

	a->afe = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(a->afe))
		return PTR_ERR(a->afe);

	mutex_init(&a->clk_lock);
	a->clk = devm_clk_get_optional(dev, "audio");
	if (IS_ERR(a->clk))
		return PTR_ERR(a->clk);
	y1_audio_clk_get(a);

	a->dma_bytes = 64 * 1024;
	a->dma_area = dmam_alloc_coherent(dev, a->dma_bytes, &a->dma_addr, GFP_KERNEL);
	if (!a->dma_area)
		return -ENOMEM;

	a->cap_dma_bytes = 32 * 1024;
	a->cap_dma_area = dmam_alloc_coherent(dev, a->cap_dma_bytes, &a->cap_dma_addr, GFP_KERNEL);
	if (!a->cap_dma_area)
		return -ENOMEM;

	a->irq = platform_get_irq(pdev, 0);
	if (a->irq >= 0) {
		ret = devm_request_irq(dev, a->irq, y1_afe_irq, 0, "y1-afe", a);
		if (ret)
			dev_warn(dev, "AFE IRQ %d failed (%d)\n", a->irq, ret);
	}

	ret = snd_card_new(dev, -1, "y1audio", THIS_MODULE, 0, &a->card);
	if (ret)
		return ret;
	strscpy(a->card->driver, "y1-audio", sizeof(a->card->driver));
	strscpy(a->card->shortname, "Innioasis Y1 Audio", sizeof(a->card->shortname));
	strscpy(a->card->longname, "MT6572 AFE + MT6323 PMIC DAC", sizeof(a->card->longname));

	ret = snd_pcm_new(a->card, "Y1 Audio", 0, 1, 1, &a->pcm);
	if (ret)
		goto err_card;
	a->pcm->private_data = a;
	strscpy(a->pcm->name, "MT6572 DL1/VUL Audio", sizeof(a->pcm->name));
	snd_pcm_set_ops(a->pcm, SNDRV_PCM_STREAM_PLAYBACK, &y1_pcm_ops);
	a->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream->dma_buffer.area = a->dma_area;
	a->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream->dma_buffer.addr = a->dma_addr;
	a->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream->dma_buffer.bytes = a->dma_bytes;
	a->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream->dma_buffer.dev.type = SNDRV_DMA_TYPE_DEV;
	a->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream->dma_buffer.dev.dev = dev;
	snd_pcm_set_ops(a->pcm, SNDRV_PCM_STREAM_CAPTURE, &y1_cap_ops);
	a->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream->dma_buffer.area = a->cap_dma_area;
	a->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream->dma_buffer.addr = a->cap_dma_addr;
	a->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream->dma_buffer.bytes = a->cap_dma_bytes;
	a->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream->dma_buffer.dev.type = SNDRV_DMA_TYPE_DEV;
	a->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream->dma_buffer.dev.dev = dev;

	for (i = 0; i < ARRAY_SIZE(y1_audio_ctls); i++) {
		ret = snd_ctl_add(a->card, snd_ctl_new1(&y1_audio_ctls[i], a));
		if (ret)
			goto err_card;
	}

	ret = snd_card_register(a->card);
	if (ret)
		goto err_card;

	platform_set_drvdata(pdev, a);
	g_y1_audio = a;
	/* Power down preloader-leftover MT6323 analog DAC/HP rails and gate AFE clock
	 * at boot so idle and BT-only sessions don't waste power on unused audio hardware. */
	y1_pmic_dac_disable(a);
	y1_audio_clk_put(a);
	proc_create("y1_audio", 0644, NULL, &y1_audio_proc_ops);
	dev_info(dev, "MT6572 AFE + MT6323 DAC ALSA card ready (pmic=%p, dma=%pad, irq=%d)\n",
		 a->pmic, &a->dma_addr, a->irq);
	return 0;

err_card:
	snd_card_free(a->card);
	return ret;
}

static void y1_audio_remove(struct platform_device *pdev)
{
	struct y1_audio *a = platform_get_drvdata(pdev);
	if (a && a->card)
		snd_card_free(a->card);
}

static const struct of_device_id y1_audio_match[] = {
	{ .compatible = "innioasis,y1-audio" },
	{}
};

static struct platform_driver y1_audio_driver = {
	.probe = y1_audio_probe,
	.remove = y1_audio_remove,
	.driver = {
		.name = "y1-audio",
		.of_match_table = y1_audio_match,
	},
};
builtin_platform_driver(y1_audio_driver);
