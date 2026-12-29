// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Phase 1 UART-less Bring-up Helper
 *
 * 1. Parses LK ATAGs at physical 0x80000100 and logs memory/ramdisk/cmdline/fb.
 * 2. Reads MT6572 DISP_OVL / DISP_RDMA / DISP_BLS registers.
 * 3. Uses MT6572 PWRAP WACS2 (0x1000D000) to blink MT6323 ISINK backlight
 *    (reg 0x0356) 3 times and pulse LDO_VIBR (reg 0x0542) for 200ms so
 *    booting Linux 6.18 is unmistakable without UART.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define Y1_ATAG_PHYS       0x80000100UL
#define Y1_ATAG_MAX_BYTES  0x3f00U

#define ATAG_NONE          0x00000000U
#define ATAG_CORE          0x54410001U
#define ATAG_MEM           0x54410002U
#define ATAG_INITRD2       0x54420005U
#define ATAG_CMDLINE       0x54410009U

#define MT6572_PWRAP_BASE     0x1000F000UL
#define PWRAP_WACS2_CMD       0x09c
#define PWRAP_WACS2_RDATA     0x0a0
#define PWRAP_WACS2_VLDCLR    0x0a4

#define MT6323_ISINK_EN_CTRL  0x0356U
#define MT6323_DIGLDO_CON3    0x0504U /* VMC enable bit 12 */
#define MT6323_DIGLDO_CON5    0x0506U /* VMCH enable bit 14 */
#define MT6323_DIGLDO_CON24   0x052AU /* VMC 3.3V bit 4 */
#define MT6323_DIGLDO_CON26   0x052CU /* VMCH 3.3V bit 7 */
#define MT6323_DIGLDO_CON39   0x0542U
#define MT6323_DIGLDO_CON40   0x0544U

#define MT6572_TOPCKGEN_BASE      0x10000000UL
#define MT6572_CLR_CLK_GATING1    0x0084U
#define MT6572_MSDC1_SW_CG_BIT    (1U << 18)

#define MT6572_DISP_OVL_BASE  0x14007000UL
#define MT6572_DISP_RDMA_BASE 0x14008000UL

static char y1_boot_summary[2048];

static void y1_append_summary(const char *fmt, ...)
{
	va_list ap;
	size_t cur = strnlen(y1_boot_summary, sizeof(y1_boot_summary));
	if (cur >= sizeof(y1_boot_summary) - 1)
		return;
	va_start(ap, fmt);
	vscnprintf(y1_boot_summary + cur, sizeof(y1_boot_summary) - cur, fmt, ap);
	va_end(ap);
}

static int pwrap_wait_fsm(void __iomem *base, u32 want_fsm, u32 *out_rdata)
{
	int tries;
	for (tries = 0; tries < 2000; tries++) {
		u32 r = readl(base + PWRAP_WACS2_RDATA);
		u32 fsm = (r >> 16) & 0x7;
		if (fsm == want_fsm) {
			if (out_rdata)
				*out_rdata = r;
			return 0;
		}
		udelay(10);
	}
	return -ETIMEDOUT;
}

static int y1_pmic_read(void __iomem *base, u16 reg, u16 *val)
{
	u32 r = 0;
	if (pwrap_wait_fsm(base, 0, NULL))
		return -ETIMEDOUT;
	writel(((u32)(reg >> 1) << 16), base + PWRAP_WACS2_CMD);
	if (pwrap_wait_fsm(base, 6, &r)) /* 6 = WFVLDCLR */
		return -ETIMEDOUT;
	*val = (u16)(r & 0xffff);
	writel(1, base + PWRAP_WACS2_VLDCLR);
	return pwrap_wait_fsm(base, 0, NULL);
}

static int y1_pmic_write(void __iomem *base, u16 reg, u16 val)
{
	if (pwrap_wait_fsm(base, 0, NULL))
		return -ETIMEDOUT;
	writel((1U << 31) | ((u32)(reg >> 1) << 16) | val, base + PWRAP_WACS2_CMD);
	return pwrap_wait_fsm(base, 0, NULL);
}

static void y1_parse_atags(void)
{
	const u32 *p = phys_to_virt(Y1_ATAG_PHYS);
	const u32 *end = p + (Y1_ATAG_MAX_BYTES / 4);
	int count = 0;

	if (!p || p[1] != ATAG_CORE) {
		pr_info("Y1BOOT: no ATAG_CORE at 0x%lx (hdr=0x%08x 0x%08x)\n",
			Y1_ATAG_PHYS, p ? p[0] : 0, p ? p[1] : 0);
		y1_append_summary("atag_core=0\n");
		return;
	}

	while (p + 2 <= end && count < 64) {
		u32 size = p[0];
		u32 tag = p[1];
		if (tag == ATAG_NONE || size < 2 || p + size > end)
			break;
		switch (tag) {
		case ATAG_MEM:
			if (size >= 4) {
				pr_info("Y1BOOT: ATAG_MEM start=0x%08x size=0x%08x (%u MiB)\n",
					p[3], p[2], p[2] >> 20);
				y1_append_summary("mem=0x%08x+0x%08x\n", p[3], p[2]);
			}
			break;
		case ATAG_INITRD2:
			if (size >= 4) {
				pr_info("Y1BOOT: ATAG_INITRD2 start=0x%08x size=0x%08x\n",
					p[2], p[3]);
				y1_append_summary("initrd=0x%08x+0x%08x\n", p[2], p[3]);
			}
			break;
		case ATAG_CMDLINE: {
			char cmd[512];
			size_t bytes = min_t(size_t, (size - 2) * 4, sizeof(cmd) - 1);
			memcpy(cmd, &p[2], bytes);
			cmd[bytes] = '\0';
			pr_info("Y1BOOT: ATAG_CMDLINE='%s'\n", cmd);
			y1_append_summary("cmdline=%s\n", cmd);
			break;
		}
		default:
			pr_info("Y1BOOT: ATAG 0x%08x words=%u w0=0x%08x w1=0x%08x\n",
				tag, size,
				size > 2 ? p[2] : 0,
				size > 3 ? p[3] : 0);
			break;
		}
		p += size;
		count++;
	}
}

static void y1_signal_alive(void)
{
	void __iomem *pwrap = ioremap(MT6572_PWRAP_BASE, 0x200);
	if (pwrap) {
		u16 isink = 0, vibr = 0, vibr_v = 0;
		if (y1_pmic_read(pwrap, MT6323_ISINK_EN_CTRL, &isink) == 0) {
			int i;
			pr_info("Y1BOOT: MT6323 ISINK_EN_CTRL=0x%04x\n", isink);
			y1_append_summary("isink=0x%04x\n", isink);
			if (isink & 0x000f) {
				for (i = 0; i < 3; i++) {
					y1_pmic_write(pwrap, MT6323_ISINK_EN_CTRL, isink & ~0x000f);
					mdelay(220);
					y1_pmic_write(pwrap, MT6323_ISINK_EN_CTRL, isink);
					mdelay(220);
				}
			}
		} else {
			pr_warn("Y1BOOT: PWRAP read ISINK_EN_CTRL timed out\n");
		}

		/* Buzz vibration motor (MT6323 LDO_VIBR) for 200ms */
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON39, &vibr) == 0 &&
		    y1_pmic_read(pwrap, MT6323_DIGLDO_CON40, &vibr_v) == 0) {
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON40, (vibr_v & ~0x00e0) | (5U << 5));
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON39, vibr | (1U << 15));
			mdelay(200);
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON39, vibr & ~(1U << 15));
		}
		iounmap(pwrap);
	}

	void __iomem *ovl = ioremap(MT6572_DISP_OVL_BASE, 0x200);
	if (ovl) {
		pr_info("Y1BOOT: DISP_OVL en=0x%08x l0_040=0x%08x l0_0f4=0x%08x\n",
			readl(ovl + 0x00c), readl(ovl + 0x040), readl(ovl + 0x0f4));
		iounmap(ovl);
	}
	void __iomem *rdma = ioremap(MT6572_DISP_RDMA_BASE, 0x100);
	if (rdma) {
		pr_info("Y1BOOT: DISP_RDMA gcon=0x%08x maddr=0x%08x\n",
			readl(rdma + 0x010), readl(rdma + 0x028));
		iounmap(rdma);
	}
}

static ssize_t atags_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", y1_boot_summary);
}
static struct kobj_attribute atags_attr = __ATTR_RO(atags);

static ssize_t buzz_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	void __iomem *pwrap = ioremap(MT6572_PWRAP_BASE, 0x200);
	if (pwrap) {
		u16 vibr = 0, vibr_v = 0;
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON39, &vibr) == 0 &&
		    y1_pmic_read(pwrap, MT6323_DIGLDO_CON40, &vibr_v) == 0) {
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON40, (vibr_v & ~0x00e0) | (5U << 5));
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON39, vibr | (1U << 15));
			msleep(120);
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON39, vibr & ~(1U << 15));
		}
		iounmap(pwrap);
	}
	return count;
}
static struct kobj_attribute buzz_attr = __ATTR_WO(buzz);

/* Power on MT6323 VMC + VMCH (3.3V) and ungate MT6572 MSDC1 clock BEFORE mtk-sd probes */
static int __init y1_sd_power_init(void)
{
	void __iomem *pwrap = ioremap(MT6572_PWRAP_BASE, 0x200);
	if (pwrap) {
		u16 v = 0;
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON24, &v) == 0)
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON24, v | 0x0010);
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON26, &v) == 0)
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON26, v | 0x0080);
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON3, &v) == 0)
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON3, v | (1U << 12));
		if (y1_pmic_read(pwrap, MT6323_DIGLDO_CON5, &v) == 0)
			y1_pmic_write(pwrap, MT6323_DIGLDO_CON5, v | (1U << 14));
		iounmap(pwrap);
		mdelay(15);
	}
	void __iomem *topck = ioremap(MT6572_TOPCKGEN_BASE, 0x100);
	if (topck) {
		writel(MT6572_MSDC1_SW_CG_BIT, topck + MT6572_CLR_CLK_GATING1);
		iounmap(topck);
	}
	pr_info("Y1BOOT: Enabled MT6323 VMC/VMCH (3.3V) and ungated MSDC1 clock\n");
	return 0;
}
subsys_initcall(y1_sd_power_init);

static int __init y1_bringup_init(void)
{
	struct kobject *kobj;

	pr_info("Y1BOOT: === Innioasis Y1 Linux 6.18 Phase 1 alive ===\n");
	y1_parse_atags();
	y1_signal_alive();

	kobj = kobject_create_and_add("y1_boot", firmware_kobj);
	if (kobj) {
		if (sysfs_create_file(kobj, &atags_attr.attr))
			kobject_put(kobj);
		else
			(void)sysfs_create_file(kobj, &buzz_attr.attr);
	}
	return 0;
}
late_initcall(y1_bringup_init);
