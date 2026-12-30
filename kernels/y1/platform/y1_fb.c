// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Boot Metadata & Inherited LK Framebuffer Driver
 *
 * 1. Parses LK ATAGs at 0x80000100 and publishes /sys/firmware/y1_boot/atags.
 * 2. Reads MT6572 DISP_OVL (0x14007000) active Layer 2/3 address, dimensions,
 *    stride, and pixel format (RGB565/RGB888/ARGB8888/ABGR8888) and registers
 *    a pixel-accurate simple-framebuffer device (/dev/fb0 + fbcon VT console).
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/platform_data/simplefb.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#define Y1_ATAG_PHYS          0x80000100UL
#define Y1_ATAG_MAX_BYTES     0x3f00U
#define ATAG_NONE             0x00000000U
#define ATAG_CORE             0x54410001U
#define ATAG_MEM              0x54410002U
#define ATAG_INITRD2          0x54420005U
#define ATAG_CMDLINE          0x54410009U

static char y1_boot_info[2048];
enum y1_lcm_type {
	Y1_LCM_GC9503V = 0,
	Y1_LCM_ST7701  = 1,
};
static bool g_lcm_from_cmdline;
static enum y1_lcm_type g_lcm_type = Y1_LCM_GC9503V;

static void y1_info_append(const char *fmt, ...)
{
	va_list ap;
	size_t cur = strnlen(y1_boot_info, sizeof(y1_boot_info));
	if (cur >= sizeof(y1_boot_info) - 1)
		return;
	va_start(ap, fmt);
	vscnprintf(y1_boot_info + cur, sizeof(y1_boot_info) - cur, fmt, ap);
	va_end(ap);
}

static void y1_parse_atags(void)
{
	const u32 *p = phys_to_virt(Y1_ATAG_PHYS);
	const u32 *end = p + (Y1_ATAG_MAX_BYTES / 4);
	int count = 0;

	if (!p || p[1] != ATAG_CORE) {
		y1_info_append("atag_core=0\n");
		return;
	}

	while (p + 2 <= end && count < 64) {
		u32 size = p[0];
		u32 tag = p[1];
		if (tag == ATAG_NONE || size < 2 || p + size > end)
			break;
		if (tag == ATAG_MEM && size >= 4) {
			pr_info("Y1BOOT: ATAG_MEM start=0x%08x size=0x%08x (%u MiB)\n",
				p[3], p[2], p[2] >> 20);
			y1_info_append("mem=0x%08x+0x%08x\n", p[3], p[2]);
		} else if (tag == ATAG_INITRD2 && size >= 4) {
			pr_info("Y1BOOT: ATAG_INITRD2 start=0x%08x size=0x%08x\n", p[2], p[3]);
			y1_info_append("initrd=0x%08x+0x%08x\n", p[2], p[3]);
		} else if (tag == ATAG_CMDLINE) {
			char cmd[512];
			size_t bytes = min_t(size_t, (size - 2) * 4, sizeof(cmd) - 1);
			memcpy(cmd, &p[2], bytes);
			cmd[bytes] = '\0';
			pr_info("Y1BOOT: ATAG_CMDLINE='%s'\n", cmd);
			y1_info_append("cmdline=%s\n", cmd);
			if (strstr(cmd, "st7701") || strstr(cmd, "ST7701")) {
				g_lcm_type = Y1_LCM_ST7701;
				g_lcm_from_cmdline = true;
			} else if (strstr(cmd, "gc9503") || strstr(cmd, "GC9503")) {
				g_lcm_type = Y1_LCM_GC9503V;
				g_lcm_from_cmdline = true;
			}
		}
		p += size;
		count++;
	}
}

struct y1_fb_mode {
	u32 phys;
	u32 width;
	u32 height;
	u32 stride;
	const char *format;
};

static void y1_detect_lk_fb(struct y1_fb_mode *m)
{
	void __iomem *ovl = ioremap(0x14007000UL, 0x1000);
	void __iomem *rdma = ioremap(0x14008000UL, 0x200);

	memset(m, 0, sizeof(*m));

	if (ovl) {
		u32 en = readl(ovl + 0x00c);
		u32 roi = readl(ovl + 0x020);
		u32 src = readl(ovl + 0x02c);
		u32 l2_con = readl(ovl + 0x070);
		u32 l2_sz  = readl(ovl + 0x078);
		u32 l2_addr = readl(ovl + 0x080);
		u32 l2_pitch = readl(ovl + 0x084);
		u32 l3_con = readl(ovl + 0x090);
		u32 l3_sz  = readl(ovl + 0x098);
		u32 l3_addr = readl(ovl + 0x0a0);
		u32 l3_pitch = readl(ovl + 0x0a4);
		u32 addr, sz, pitch, con;

		pr_info("Y1FB: OVL en=%08x roi=%08x src=%08x\n", en, roi, src);
		pr_info("Y1FB: L2 con=%08x sz=%08x addr=%08x pitch=%08x\n",
			l2_con, l2_sz, l2_addr, l2_pitch);
		pr_info("Y1FB: L3 con=%08x sz=%08x addr=%08x pitch=%08x\n",
			l3_con, l3_sz, l3_addr, l3_pitch);
		y1_info_append("ovl_roi=%08x src=%08x\nL2=%08x,%08x,%08x,%08x\nL3=%08x,%08x,%08x,%08x\n",
			       roi, src, l2_con, l2_sz, l2_addr, l2_pitch,
			       l3_con, l3_sz, l3_addr, l3_pitch);

		/* Prefer active Layer 2 (or Layer 3 if L2 is absent) */
		addr = l2_addr; sz = l2_sz; pitch = l2_pitch; con = l2_con;
		if (!(addr >= 0x80000000U && addr < 0x9ff80000U)) {
			addr = l3_addr; sz = l3_sz; pitch = l3_pitch; con = l3_con;
		} else if (src & BIT(3)) {
			/* Disable LK's Layer 3 overlay so Layer 2 fb0 is unobstructed */
			writel(src & ~BIT(3), ovl + 0x02c);
		}

		if (addr >= 0x80000000U && addr < 0x9ff80000U) {
			u32 w = sz & 0x1fff;
			u32 h = (sz >> 16) & 0x1fff;
			u32 stride = pitch & 0xffff;
			u32 fmt = (con >> 12) & 0xf;
			if (!w)
				w = roi & 0x1fff;
			if (!h)
				h = (roi >> 16) & 0x1fff;
			if (!w)
				w = 480;
			if (!h)
				h = 360;
			m->phys = addr;
			m->width = w;
			m->height = h;
			/* MT6572 OVL_Lx_CON[15:12]: 0/1=RGB565 (if pitch=w*2), 1=RGB888 (if pitch=w*3), 2=ARGB8888, 3=ABGR8888 */
			if (stride == w * 2 || fmt == 0) {
				m->format = "r5g6b5";
				m->stride = stride ? stride : w * 2;
			} else if (stride == w * 3) {
				m->format = "r8g8b8";
				m->stride = stride;
			} else if (fmt == 3) {
				m->format = "a8b8g8r8";
				m->stride = stride ? stride : w * 4;
			} else {
				m->format = "a8r8g8b8";
				m->stride = stride ? stride : w * 4;
			}
		}
		iounmap(ovl);
	}
	if (rdma) {
		u32 r14 = readl(rdma + 0x014);
		u32 r18 = readl(rdma + 0x018);
		pr_info("Y1FB: RDMA0 size0=%08x size1=%08x\n", r14, r18);
		iounmap(rdma);
	}
}

static ssize_t atags_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", y1_boot_info);
}
static struct kobj_attribute atags_attr = __ATTR_RO(atags);

/* =========================================================================
 * Built-in Dynamic DSI Refresh Rate (/proc/y1_refresh), Eco Mode
 * (/proc/dispsys/eco_mode), and Full Hardware Panel Sleep / Re-Init
 * (reverse-engineered from stock Y1 3.4 vmlinux: gc9503v_hvga_dsi_vdo_hsd
 *  and st7701_hvga_dsi_vdo_boe, MIPI_TX 0x10011000, DSI 0x1400C000,
 *  DISP_DBI LCD_RSTB 0x14012010)
 * ========================================================================= */
#define Y1_DSI_PHYS      0x1400C000UL
#define Y1_MIPI_TX_PHYS  0x10011000UL
#define Y1_LCD_DBI_PHYS  0x14012000UL
#define REG_LCD_RSTB     0x10U
#define REG_DSI_START    0x00U
#define REG_DSI_INTSTA   0x0CU
#define REG_DSI_CON_CTRL 0x10U
#define REG_DSI_MODE_CTL 0x14U
#define REG_DSI_VSA_NL   0x20U
#define REG_DSI_VBP_NL   0x24U
#define REG_DSI_VFP_NL   0x28U
#define REG_DSI_VACT_NL  0x2CU
#define REG_DSI_HSA_WC   0x50U
#define REG_DSI_HBP_WC   0x54U
#define REG_DSI_HFP_WC   0x58U
#define REG_DSI_CMDQ_SZ  0x60U
#define REG_DSI_PHY_LC   0x104U
#define REG_DSI_PHY_LD0  0x108U
#define REG_DSI_TIME_C0  0x120U
#define REG_DSI_CMDQ0    0x180U
#define REG_MIPI_CON     0x00U
#define REG_MIPI_CLKLANE 0x04U
#define REG_MIPI_DLANE0  0x08U
#define REG_MIPI_DLANE1  0x0CU
#define REG_MIPI_DLANE2  0x10U
#define REG_MIPI_TOP_CON 0x40U
#define REG_MIPI_BG_CON  0x44U
#define REG_PLL_CON0     0x50U
#define REG_PLL_CON1     0x54U
#define REG_PLL_CON2     0x58U
#define REG_PLL_CON3     0x5CU
#define REG_PLL_TOP      0x64U
#define REG_PLL_PWR      0x68U
#define REG_MIPI_GS_CON  0x74U
#define REG_MIPI_SW_EN   0x80U
#define REG_MIPI_SW_C1   0x84U

static void __iomem *g_dsi_base;
static void __iomem *g_mipi_tx_base;
static void __iomem *g_lcd_dbi_base;
static void __iomem *g_ovl_base;
static void __iomem *g_rdma_base;
static u32 g_orig_vsa, g_orig_vbp, g_orig_vfp, g_orig_vact;
static u32 g_orig_hsa, g_orig_hbp, g_orig_hfp;
static u32 g_orig_mode_ctl;
static u32 g_orig_pll_con0, g_orig_pll_con1, g_orig_pll_con2, g_orig_pll_con3;
static u32 g_base_hz = 43;
static bool g_eco_mode;
static bool g_panel_asleep;

static void y1_dsi_set_vfp(u32 vfp);
static void y1_dsi_set_hfp(u32 hfp);
static void y1_dsi_set_pcw(u32 pcw);
static void y1_dsi_restore_defaults(void);

#define Y1_LCM_DELAY 0xFFEU
#define Y1_LCM_END   0xFFDU

struct y1_lcm_cmd {
	u16 cmd;
	u8  count;
	u8  data[52];
};

/* Stock Y1 LCM1: gc9503v_hvga_dsi_vdo_hsd (extracted from stock 3.4 vmlinux @ 0xc080cee4) */
static const struct y1_lcm_cmd y1_gc9503v_init[] = {
	{ 0xf0, 5,  { 0x55, 0xaa, 0x52, 0x08, 0x00 } },
	{ 0xf6, 2,  { 0x5a, 0x87 } },
	{ 0xc1, 1,  { 0x3f } },
	{ 0xcd, 1,  { 0x25 } },
	{ 0xc9, 1,  { 0x12 } },
	{ 0xa9, 1,  { 0xad } },
	{ 0xf8, 1,  { 0x8a } },
	{ 0xac, 1,  { 0x45 } },
	{ 0xa7, 1,  { 0x47 } },
	{ 0xa0, 1,  { 0xbb } },
	{ 0x86, 4,  { 0x99, 0xa3, 0xa3, 0x31 } },
	{ 0xfa, 4,  { 0x08, 0x08, 0x00, 0x04 } },
	{ 0xa3, 1,  { 0x6e } },
	{ 0xfd, 3,  { 0x28, 0x3c, 0x00 } },
	{ 0x9a, 1,  { 0x99 } },
	{ 0x9b, 1,  { 0x70 } },
	{ 0x82, 2,  { 0x5c, 0x5c } },
	{ 0xb1, 1,  { 0x10 } },
	{ 0x7a, 2,  { 0x0f, 0x13 } },
	{ 0x7b, 2,  { 0x0f, 0x13 } },
	{ 0x69, 7,  { 0x14, 0x22, 0x14, 0x22, 0x44, 0x22, 0x08 } },
	{ 0x6b, 1,  { 0x07 } },
	{ 0x6d, 32, { 0x1d, 0x07, 0x10, 0x03, 0x0e, 0x1f, 0x01, 0x1e,
		      0x09, 0x0a, 0x0b, 0x0c, 0x1e, 0x1e, 0x1e, 0x1e,
		      0x1e, 0x1e, 0x1e, 0x1e, 0x14, 0x13, 0x12, 0x11,
		      0x1e, 0x02, 0x1f, 0x0e, 0x03, 0x10, 0x08, 0x1d } },
	{ 0x60, 8,  { 0x38, 0x0d, 0x62, 0x62, 0x38, 0x0c, 0x62, 0x62 } },
	{ 0x61, 8,  { 0x38, 0x0e, 0x62, 0x62, 0x38, 0x0e, 0x62, 0x62 } },
	{ 0x63, 8,  { 0x38, 0x0b, 0x62, 0x62, 0x38, 0x0a, 0x62, 0x62 } },
	{ 0x64, 16, { 0x38, 0x09, 0x01, 0x67, 0x03, 0x03, 0x38, 0x07,
		      0x01, 0x69, 0x03, 0x03, 0x62, 0x62, 0x62, 0x62 } },
	{ 0x65, 16, { 0x38, 0x05, 0x01, 0x6b, 0x00, 0x03, 0x38, 0x03,
		      0x01, 0x6d, 0x03, 0x03, 0x62, 0x62, 0x62, 0x62 } },
	{ 0x66, 16, { 0xc1, 0x7c, 0x08, 0x13, 0x00, 0x03, 0xc1, 0x7c,
		      0x08, 0x13, 0x03, 0x03, 0x72, 0x72, 0x72, 0x72 } },
	{ 0x67, 16, { 0xc8, 0x13, 0x01, 0x7c, 0x00, 0x03, 0xc8, 0x13,
		      0x01, 0x7c, 0x03, 0x03, 0x72, 0x72, 0x72, 0x72 } },
	{ 0xd1, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0xd2, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0xd3, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0xd4, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0xd5, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0xd6, 52, { 0x00, 0x00, 0x00, 0x0c, 0x00, 0x22, 0x00, 0x32,
		      0x00, 0x46, 0x00, 0x66, 0x00, 0x84, 0x00, 0xad,
		      0x00, 0xd5, 0x01, 0x12, 0x01, 0x4a, 0x01, 0xa4,
		      0x01, 0xee, 0x01, 0xf0, 0x02, 0x36, 0x02, 0x88,
		      0x02, 0xbe, 0x03, 0x01, 0x03, 0x38, 0x03, 0x62,
		      0x03, 0x81, 0x03, 0xa1, 0x03, 0xcd, 0x03, 0xd8,
		      0x03, 0xe0, 0x03, 0xff } },
	{ 0x11, 0,  { 0 } },
	{ Y1_LCM_DELAY, 120, { 0 } },
	{ 0x29, 0,  { 0 } },
	{ Y1_LCM_DELAY, 20,  { 0 } },
	{ Y1_LCM_END, 0, { 0 } },
};

/* Stock Y1 LCM1 suspend (extracted from stock 3.4 vmlinux @ 0xc080da24) */
static const struct y1_lcm_cmd y1_gc9503v_suspend[] = {
	{ 0xf0, 5, { 0x55, 0xaa, 0x52, 0x08, 0x00 } },
	{ 0xc1, 1, { 0x3f } },
	{ 0x6c, 1, { 0x60 } },
	{ Y1_LCM_DELAY, 20, { 0 } },
	{ 0xb1, 1, { 0x00 } },
	{ 0xfa, 4, { 0x7f, 0x00, 0x00, 0x00 } },
	{ Y1_LCM_DELAY, 20, { 0 } },
	{ 0x6c, 1, { 0x50 } },
	{ Y1_LCM_DELAY, 10, { 0 } },
	{ 0x28, 0, { 0 } },
	{ Y1_LCM_DELAY, 50, { 0 } },
	{ 0x10, 0, { 0 } },
	{ Y1_LCM_DELAY, 20, { 0 } },
	{ 0xf0, 5, { 0x55, 0xaa, 0x52, 0x08, 0x00 } },
	{ 0xc2, 1, { 0xce } },
	{ 0xc3, 1, { 0xcd } },
	{ 0xc6, 1, { 0xfc } },
	{ 0xc5, 1, { 0x03 } },
	{ 0xcd, 1, { 0x64 } },
	{ 0xc4, 1, { 0xff } },
	{ 0xc9, 1, { 0xcd } },
	{ 0xf6, 2, { 0x5a, 0x87 } },
	{ 0xfd, 3, { 0xaa, 0xaa, 0x0a } },
	{ 0xfe, 2, { 0x6a, 0x0a } },
	{ 0x78, 2, { 0x2a, 0xaa } },
	{ 0x92, 2, { 0x17, 0x08 } },
	{ 0x77, 2, { 0xaa, 0x2a } },
	{ 0x76, 2, { 0xaa, 0xaa } },
	{ 0x84, 1, { 0x00 } },
	{ 0x78, 2, { 0x2b, 0xba } },
	{ 0x89, 1, { 0x73 } },
	{ 0x88, 1, { 0x3a } },
	{ 0x85, 1, { 0xb0 } },
	{ 0x76, 2, { 0xeb, 0xaa } },
	{ 0x94, 1, { 0x80 } },
	{ 0x87, 3, { 0x04, 0x07, 0x30 } },
	{ 0x93, 1, { 0x27 } },
	{ 0xaf, 1, { 0x02 } },
	{ Y1_LCM_END, 0, { 0 } },
};

/* Stock Y1 LCM2: st7701_hvga_dsi_vdo_boe (extracted from stock 3.4 vmlinux @ 0xc080e564) */
static const struct y1_lcm_cmd y1_st7701_init[] = {
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x13 } },
	{ 0xef, 1,  { 0x08 } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x10 } },
	{ 0xc0, 2,  { 0x2c, 0x00 } },
	{ 0xc1, 2,  { 0x10, 0x0c } },
	{ 0xc2, 2,  { 0x21, 0x0a } },
	{ 0xcc, 1,  { 0x10 } },
	{ 0xb0, 16, { 0x00, 0x0b, 0x12, 0x0d, 0x10, 0x06, 0x02, 0x08,
		      0x07, 0x1f, 0x04, 0x11, 0x0f, 0x29, 0x31, 0x1e } },
	{ 0xb1, 16, { 0x00, 0x0b, 0x13, 0x0d, 0x11, 0x06, 0x03, 0x08,
		      0x07, 0x20, 0x04, 0x12, 0x11, 0x29, 0x31, 0x1e } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x11 } },
	{ 0xb0, 1,  { 0x5d } },
	{ 0xb1, 1,  { 0x72 } },
	{ 0xb2, 1,  { 0x84 } },
	{ 0xb3, 1,  { 0x80 } },
	{ 0xb5, 1,  { 0x4d } },
	{ 0xb7, 1,  { 0x85 } },
	{ 0xb8, 1,  { 0x20 } },
	{ 0xb9, 1,  { 0x10 } },
	{ 0xc1, 1,  { 0x78 } },
	{ 0xc2, 1,  { 0x78 } },
	{ 0xd0, 1,  { 0x88 } },
	{ Y1_LCM_DELAY, 100, { 0 } },
	{ 0xe0, 3,  { 0x80, 0x00, 0x02 } },
	{ 0xe1, 11, { 0x05, 0x00, 0x07, 0x00, 0x06, 0x00, 0x08, 0x00,
		      0x00, 0x33, 0x33 } },
	{ 0xe2, 12, { 0x00, 0x00, 0x30, 0x30, 0x01, 0x00, 0x00, 0x00,
		      0x01, 0x00, 0x00, 0x00 } },
	{ 0xe3, 4,  { 0x00, 0x00, 0x11, 0x11 } },
	{ 0xe4, 2,  { 0x44, 0x44 } },
	{ 0xe5, 16, { 0x0c, 0x78, 0x00, 0xe0, 0x0e, 0x7a, 0x00, 0xe0,
		      0x08, 0x74, 0x00, 0xe0, 0x0a, 0x76, 0x00, 0xe0 } },
	{ 0xe6, 4,  { 0x00, 0x00, 0x11, 0x11 } },
	{ 0xe7, 2,  { 0x44, 0x44 } },
	{ 0xe8, 16, { 0x0d, 0x79, 0x00, 0xe0, 0x0f, 0x7b, 0x00, 0xe0,
		      0x09, 0x75, 0x00, 0xe0, 0x0b, 0x77, 0x00, 0xe0 } },
	{ 0xe9, 2,  { 0x36, 0x00 } },
	{ 0xeb, 7,  { 0x00, 0x01, 0xe4, 0xe4, 0x44, 0x88, 0x40 } },
	{ 0xed, 16, { 0xa1, 0xc2, 0xfb, 0x0f, 0x67, 0x45, 0xff, 0xff,
		      0xff, 0xff, 0x54, 0x76, 0xf0, 0xbf, 0x2c, 0x1a } },
	{ 0xef, 6,  { 0x10, 0x0d, 0x04, 0x08, 0x3f, 0x1f } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x13 } },
	{ 0xe8, 2,  { 0x00, 0x0e } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x00 } },
	{ 0x11, 0,  { 0 } },
	{ Y1_LCM_DELAY, 120, { 0 } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x13 } },
	{ 0xe8, 2,  { 0x00, 0x0c } },
	{ Y1_LCM_DELAY, 10,  { 0 } },
	{ 0xe8, 2,  { 0x00, 0x00 } },
	{ 0xff, 5,  { 0x77, 0x01, 0x00, 0x00, 0x00 } },
	{ 0x29, 0,  { 0 } },
	{ Y1_LCM_DELAY, 20, { 0 } },
	{ Y1_LCM_END, 0, { 0 } },
};

/* Stock Y1 LCM2 suspend (extracted from stock 3.4 vmlinux @ 0xc080f29c) */
static const struct y1_lcm_cmd y1_st7701_suspend[] = {
	{ 0x28, 0, { 0 } },
	{ Y1_LCM_DELAY, 10,  { 0 } },
	{ 0x10, 0, { 0 } },
	{ Y1_LCM_DELAY, 120, { 0 } },
	{ 0xff, 6, { 0x77, 0x01, 0x00, 0x00, 0x00, 0x80 } },
	{ 0xff, 5, { 0x77, 0x01, 0x00, 0x00, 0x80 } },
	{ Y1_LCM_END, 0, { 0 } },
};

static void y1_dsi_wait_not_busy(void)
{
	int tries;

	if (!g_dsi_base)
		return;
	for (tries = 0; tries < 2000; tries++) {
		if (!(readl(g_dsi_base + REG_DSI_INTSTA) & BIT(31)))
			break;
		udelay(50);
	}
}

/* Exact MT6572 DSI_set_cmdq_V2 encoding (verified from stock vmlinux @ 0xc041f568) */
static void y1_dsi_send_dcs(u8 cmd, u8 count, const u8 *para)
{
	u32 word;
	int i, tries;

	if (!g_dsi_base)
		return;

	y1_dsi_wait_not_busy();

	if (count <= 1) {
		if (count == 0)
			word = ((u32)cmd << 16) | 0x0500U;
		else
			word = ((u32)para[0] << 24) | ((u32)cmd << 16) | 0x1500U;
		writel(word, g_dsi_base + REG_DSI_CMDQ0);
		writel(1U, g_dsi_base + REG_DSI_CMDQ_SZ);
	} else {
		u32 total = (u32)count + 1U;
		u32 slots = ((u32)count >> 2) + 2U;

		/* Type 2 Long Packet, Data Type 0x39 (DCS Long Write) */
		writel((total << 16) | 0x3902U, g_dsi_base + REG_DSI_CMDQ0);
		/* Pack cmd + para[0..count-1] little-endian into CMDQ1..CMDQ(slots-1) */
		for (i = 0; i < (int)(slots - 1U); i++) {
			u32 w = 0;
			int b;

			for (b = 0; b < 4; b++) {
				int idx = i * 4 + b;
				u8 val = 0;

				if (idx == 0)
					val = cmd;
				else if (idx - 1 < (int)count)
					val = para[idx - 1];
				w |= ((u32)val << (b * 8));
			}
			writel(w, g_dsi_base + REG_DSI_CMDQ0 + 4U + (u32)i * 4U);
		}
		writel(slots, g_dsi_base + REG_DSI_CMDQ_SZ);
	}

	writel(readl(g_dsi_base + REG_DSI_INTSTA) & ~BIT(1), g_dsi_base + REG_DSI_INTSTA);
	writel(0U, g_dsi_base + REG_DSI_START);
	writel(1U, g_dsi_base + REG_DSI_START);
	for (tries = 0; tries < 500; tries++) {
		if (readl(g_dsi_base + REG_DSI_INTSTA) & BIT(1))
			break;
		udelay(50);
	}
	writel(readl(g_dsi_base + REG_DSI_INTSTA) & ~BIT(1), g_dsi_base + REG_DSI_INTSTA);
	y1_dsi_wait_not_busy();
}

static void y1_lcm_push_table(const struct y1_lcm_cmd *tbl)
{
	int i;

	for (i = 0; tbl[i].cmd != Y1_LCM_END; i++) {
		if (tbl[i].cmd == Y1_LCM_DELAY) {
			msleep(tbl[i].count);
		} else {
			y1_dsi_send_dcs((u8)tbl[i].cmd, tbl[i].count, tbl[i].data);
		}
	}
}

static void y1_lcd_set_reset(bool high)
{
	if (!g_lcd_dbi_base)
		return;
	writel(high ? 1U : 0U, g_lcd_dbi_base + REG_LCD_RSTB);
	mb();
}

static void y1_dsi_clk_hs_mode(bool enter)
{
	u32 v = readl(g_dsi_base + REG_DSI_PHY_LC);

	if (enter) {
		if (v & BIT(0))
			return;
		writel(v & ~BIT(1), g_dsi_base + REG_DSI_PHY_LC);
		udelay(1000);
		writel(readl(g_dsi_base + REG_DSI_PHY_LC) | BIT(0), g_dsi_base + REG_DSI_PHY_LC);
		udelay(1000);
	} else {
		if (!(v & BIT(0)))
			return;
		writel(v & ~BIT(0), g_dsi_base + REG_DSI_PHY_LC);
	}
}

static void y1_dsi_ulp_enter(void)
{
	u32 lc = readl(g_dsi_base + REG_DSI_PHY_LC);
	u32 ld = readl(g_dsi_base + REG_DSI_PHY_LD0);

	if (!(lc & BIT(1))) {
		writel(lc & ~BIT(0), g_dsi_base + REG_DSI_PHY_LC);
		udelay(1000);
		writel((lc & ~(BIT(0) | BIT(1))) | BIT(1), g_dsi_base + REG_DSI_PHY_LC);
	}
	if (!(ld & BIT(1)))
		writel(ld | BIT(1), g_dsi_base + REG_DSI_PHY_LD0);
	udelay(1000);
}

static void y1_dsi_ulp_exit(void)
{
	u32 lc = readl(g_dsi_base + REG_DSI_PHY_LC);
	u32 ld = readl(g_dsi_base + REG_DSI_PHY_LD0);

	if (lc & BIT(1)) {
		writel(lc & ~BIT(1), g_dsi_base + REG_DSI_PHY_LC);
		udelay(1000);
		writel(readl(g_dsi_base + REG_DSI_PHY_LC) | BIT(2), g_dsi_base + REG_DSI_PHY_LC);
		udelay(1000);
		writel(readl(g_dsi_base + REG_DSI_PHY_LC) & ~BIT(2), g_dsi_base + REG_DSI_PHY_LC);
	}
	if (ld & BIT(1)) {
		writel(ld & ~BIT(1), g_dsi_base + REG_DSI_PHY_LD0);
		udelay(1000);
		writel(readl(g_dsi_base + REG_DSI_PHY_LD0) | BIT(2), g_dsi_base + REG_DSI_PHY_LD0);
		udelay(1000);
		writel(readl(g_dsi_base + REG_DSI_PHY_LD0) & ~BIT(2), g_dsi_base + REG_DSI_PHY_LD0);
		udelay(1000);
	}
}

/* Exact MT6572 DSI_PHY_clk_switch(0) power-down (verified @ 0xc041d334) */
static void y1_mipi_phy_power_off(void)
{
	u32 sw = readl(g_mipi_tx_base + REG_MIPI_SW_C1);

	sw |= BIT(0) | BIT(1) | BIT(7) | BIT(8) | BIT(14) | BIT(15);
	sw &= ~(BIT(20) | BIT(21));
	writel(sw, g_mipi_tx_base + REG_MIPI_SW_C1);
	writel(readl(g_mipi_tx_base + REG_MIPI_SW_EN) | BIT(0), g_mipi_tx_base + REG_MIPI_SW_EN);

	writel(readl(g_mipi_tx_base + REG_PLL_CON0) & ~BIT(0), g_mipi_tx_base + REG_PLL_CON0);
	udelay(1000);

	writel((readl(g_mipi_tx_base + REG_MIPI_TOP_CON) | BIT(11)) & ~BIT(1),
	       g_mipi_tx_base + REG_MIPI_TOP_CON);
	writel(readl(g_mipi_tx_base + REG_MIPI_CLKLANE) & ~BIT(0), g_mipi_tx_base + REG_MIPI_CLKLANE);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE0)  & ~BIT(0), g_mipi_tx_base + REG_MIPI_DLANE0);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE1)  & ~BIT(0), g_mipi_tx_base + REG_MIPI_DLANE1);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE2)  & ~BIT(0), g_mipi_tx_base + REG_MIPI_DLANE2);
	udelay(1000);

	writel(readl(g_mipi_tx_base + REG_MIPI_CON) & ~(BIT(1) | BIT(0)), g_mipi_tx_base + REG_MIPI_CON);
	writel(readl(g_mipi_tx_base + REG_PLL_TOP) & ~(3U << 8), g_mipi_tx_base + REG_PLL_TOP);
	writel(readl(g_mipi_tx_base + REG_PLL_CON1) & ~BIT(0), g_mipi_tx_base + REG_PLL_CON1);
	writel((readl(g_mipi_tx_base + REG_PLL_PWR) | BIT(1)) & ~BIT(0), g_mipi_tx_base + REG_PLL_PWR);
	udelay(1000);

	writel(readl(g_mipi_tx_base + REG_MIPI_BG_CON) & ~(BIT(1) | BIT(0)), g_mipi_tx_base + REG_MIPI_BG_CON);
	udelay(1000);
}

/* Exact MT6572 DSI_PHY_clk_setting() + DSI_PHY_clk_switch(1) (verified @ 0xc041d094) */
static void y1_mipi_phy_power_on(void)
{
	writel(readl(g_mipi_tx_base + REG_MIPI_TOP_CON) | BIT(1), g_mipi_tx_base + REG_MIPI_TOP_CON);
	writel(readl(g_mipi_tx_base + REG_MIPI_BG_CON) | BIT(1) | BIT(0), g_mipi_tx_base + REG_MIPI_BG_CON);
	udelay(1000);

	writel(readl(g_mipi_tx_base + REG_MIPI_CON) | BIT(1) | BIT(0), g_mipi_tx_base + REG_MIPI_CON);
	writel(readl(g_mipi_tx_base + REG_PLL_PWR) | BIT(0), g_mipi_tx_base + REG_PLL_PWR);
	udelay(1000);
	writel(readl(g_mipi_tx_base + REG_PLL_PWR) & ~BIT(1), g_mipi_tx_base + REG_PLL_PWR);

	writel(g_orig_pll_con0 & ~BIT(0), g_mipi_tx_base + REG_PLL_CON0);
	writel((g_orig_pll_con1 | BIT(0) | BIT(1)) & ~BIT(2), g_mipi_tx_base + REG_PLL_CON1);
	writel(g_orig_pll_con2, g_mipi_tx_base + REG_PLL_CON2);
	writel(g_orig_pll_con3 ? g_orig_pll_con3 : 0x048b048bU, g_mipi_tx_base + REG_PLL_CON3);

	writel(readl(g_mipi_tx_base + REG_MIPI_CLKLANE) | BIT(0), g_mipi_tx_base + REG_MIPI_CLKLANE);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE0)  | BIT(0), g_mipi_tx_base + REG_MIPI_DLANE0);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE1)  | BIT(0), g_mipi_tx_base + REG_MIPI_DLANE1);
	writel(readl(g_mipi_tx_base + REG_MIPI_DLANE2)  | BIT(0), g_mipi_tx_base + REG_MIPI_DLANE2);

	writel(g_orig_pll_con0 | BIT(0), g_mipi_tx_base + REG_PLL_CON0);
	udelay(1000);
	writel(readl(g_mipi_tx_base + REG_PLL_CON1) | BIT(2), g_mipi_tx_base + REG_PLL_CON1);
	writel(readl(g_mipi_tx_base + REG_PLL_TOP) | (3U << 8), g_mipi_tx_base + REG_PLL_TOP);
	writel(readl(g_mipi_tx_base + REG_MIPI_GS_CON) | BIT(6) | BIT(7), g_mipi_tx_base + REG_MIPI_GS_CON);

	/* DSI_PHY_clk_switch(1): release SW override and enable clock path */
	writel(readl(g_mipi_tx_base + REG_MIPI_TOP_CON) & ~BIT(11), g_mipi_tx_base + REG_MIPI_TOP_CON);
	writel(readl(g_mipi_tx_base + REG_MIPI_SW_EN) & ~BIT(0), g_mipi_tx_base + REG_MIPI_SW_EN);
}

/* Exact stock MT6572 OVL/RDMA stop & reset/start (verified @ 0xc0437a3c, 0xc043a058) */
static void y1_ovl_rdma_stop(void)
{
	if (g_ovl_base) {
		writel(0U, g_ovl_base + 0x004U);
		writel(0U, g_ovl_base + 0x00CU); /* OVL_EN = 0 */
		writel(0U, g_ovl_base + 0x008U);
	}
	if (g_rdma_base) {
		writel(readl(g_rdma_base + 0x010U) & ~BIT(0), g_rdma_base + 0x010U); /* RDMA_EN = 0 */
		writel(0U, g_rdma_base + 0x000U);
		writel(0U, g_rdma_base + 0x004U);
	}
	mb();
}

static void y1_ovl_rdma_reset_start(void)
{
	int tries;

	if (g_ovl_base) {
		writel(1U, g_ovl_base + 0x014U); /* OVL_RST = 1 */
		udelay(100);
		writel(0U, g_ovl_base + 0x014U);
		writel(0xFU, g_ovl_base + 0x004U);
		writel(1U, g_ovl_base + 0x00CU); /* OVL_EN = 1 */
	}
	if (g_rdma_base) {
		u32 gc = readl(g_rdma_base + 0x010U);

		writel(gc | BIT(4), g_rdma_base + 0x010U); /* RDMA SOFT_RESET */
		for (tries = 0; tries < 2000; tries++) {
			if ((readl(g_rdma_base + 0x010U) & 0x700U) == 0x100U)
				break;
			udelay(10);
		}
		writel(gc & ~BIT(4), g_rdma_base + 0x010U);
		writel(0x3FU, g_rdma_base + 0x000U);
		writel((readl(g_rdma_base + 0x010U) & ~BIT(4)) | BIT(0), g_rdma_base + 0x010U);
	}
	mb();
}

static void y1_dsi_panel_enter_sleep(void)
{
	if (!g_dsi_base || !g_mipi_tx_base || g_panel_asleep)
		return;

	/* 1. Stop OVL & RDMA0 FIRST so RDMA FIFO never overflows while DSI is off */
	y1_ovl_rdma_stop();

	/* 2. Stop DSI video mode, exit HS clock, switch to Command Mode */
	writel(readl(g_dsi_base + REG_DSI_START) & ~BIT(0), g_dsi_base + REG_DSI_START);
	msleep(25);
	writel(readl(g_dsi_base + REG_DSI_MODE_CTL) & ~3U, g_dsi_base + REG_DSI_MODE_CTL);
	y1_dsi_clk_hs_mode(false);
	y1_dsi_wait_not_busy();

	/* 3. Push stock panel deep-standby suspend table */
	if (g_lcm_type == Y1_LCM_ST7701) {
		y1_lcm_push_table(y1_st7701_suspend);
		msleep(50);
	} else {
		y1_lcm_push_table(y1_gc9503v_suspend);
		y1_lcd_set_reset(true);
		msleep(50);
	}

	/* 4. Enter ULP mode on clock & data lane 0, disable DSI clk, power off MIPI_TX PHY */
	y1_dsi_wait_not_busy();
	y1_dsi_ulp_enter();
	writel(readl(g_dsi_base + REG_DSI_CON_CTRL) & ~BIT(1), g_dsi_base + REG_DSI_CON_CTRL);
	y1_mipi_phy_power_off();
	g_panel_asleep = true;
}

static void y1_dsi_panel_exit_sleep(void)
{
	u32 t0;

	if (!g_dsi_base || !g_mipi_tx_base || !g_panel_asleep)
		return;

	/* 1. Full MIPI_TX PHY power-up (LDOs, lanes, PLL) */
	y1_mipi_phy_power_on();

	/* 2. DSI_SleepOut + DSI_Wakeup + DSI_EnableClk + DSI_Reset (verified @ 0xc0424cec) */
	writel(readl(g_dsi_base + REG_DSI_MODE_CTL) | BIT(20), g_dsi_base + REG_DSI_MODE_CTL);
	t0 = (readl(g_dsi_base + REG_DSI_TIME_C0) & ~0xFFFFFU) | 0x1B207U;
	writel(t0, g_dsi_base + REG_DSI_TIME_C0);
	writel(readl(g_dsi_base + REG_DSI_START) & ~BIT(2), g_dsi_base + REG_DSI_START);
	writel(readl(g_dsi_base + REG_DSI_START) | BIT(2), g_dsi_base + REG_DSI_START);
	udelay(1000);
	writel(readl(g_dsi_base + REG_DSI_MODE_CTL) & ~BIT(20), g_dsi_base + REG_DSI_MODE_CTL);
	y1_dsi_ulp_exit();

	writel(readl(g_dsi_base + REG_DSI_CON_CTRL) | BIT(1), g_dsi_base + REG_DSI_CON_CTRL);
	writel(readl(g_dsi_base + REG_DSI_CON_CTRL) | BIT(0), g_dsi_base + REG_DSI_CON_CTRL);
	writel(readl(g_dsi_base + REG_DSI_CON_CTRL) & ~BIT(0), g_dsi_base + REG_DSI_CON_CTRL);

	/* 3. Switch to Command Mode and run FULL stock lcm_init() (HW reset + init table) */
	writel(readl(g_dsi_base + REG_DSI_MODE_CTL) & ~3U, g_dsi_base + REG_DSI_MODE_CTL);
	if (g_lcm_type == Y1_LCM_ST7701) {
		y1_lcd_set_reset(true);
		msleep(20);
		y1_lcd_set_reset(false);
		msleep(50);
		y1_lcd_set_reset(true);
		msleep(150);
		y1_lcm_push_table(y1_st7701_init);
	} else {
		y1_lcd_set_reset(true);
		msleep(10);
		y1_lcd_set_reset(false);
		msleep(10);
		y1_lcd_set_reset(true);
		msleep(120);
		y1_lcm_push_table(y1_gc9503v_init);
	}

	/* 4. Enter HS clock mode, restore native Video Mode timings, and restart
	 *    OVL -> RDMA0 -> DSI in frame-synchronized lockstep */
	y1_dsi_clk_hs_mode(true);
	writel(g_orig_mode_ctl, g_dsi_base + REG_DSI_MODE_CTL);
	y1_dsi_restore_defaults();
	y1_ovl_rdma_reset_start();
	writel(0U, g_dsi_base + REG_DSI_START);
	writel(1U, g_dsi_base + REG_DSI_START);
	g_panel_asleep = false;
}

static void y1_dsi_set_vfp(u32 vfp)
{
	u32 r;
	if (!g_dsi_base)
		return;
	if (vfp > 127U)
		vfp = 127U;
	r = (readl(g_dsi_base + REG_DSI_VFP_NL) & ~0x7FU) | (vfp & 0x7FU);
	writel(r, g_dsi_base + REG_DSI_VFP_NL);
}

static void y1_dsi_set_hfp(u32 hfp)
{
	u32 r;
	if (!g_dsi_base)
		return;
	if (hfp > 4095U)
		hfp = 4095U;
	r = (readl(g_dsi_base + REG_DSI_HFP_WC) & ~0xFFFU) | (hfp & 0xFFFU);
	writel(r, g_dsi_base + REG_DSI_HFP_WC);
}

static void y1_dsi_set_pcw(u32 pcw)
{
	u32 r;
	if (!g_mipi_tx_base)
		return;
	if (pcw < 1U)
		pcw = 1U;
	if (pcw > 127U)
		pcw = 127U;
	r = (readl(g_mipi_tx_base + REG_PLL_CON2) & ~(0x7FU << 24)) | ((pcw & 0x7FU) << 24);
	writel(r, g_mipi_tx_base + REG_PLL_CON2);
}

static void y1_dsi_restore_defaults(void)
{
	y1_dsi_set_vfp(g_orig_vfp);
	y1_dsi_set_hfp(g_orig_hfp);
	y1_dsi_set_pcw((g_orig_pll_con2 >> 24) & 0x7FU);
}

static void y1_dsi_apply_target_hz(u32 target_hz)
{
	u32 orig_lines = g_orig_vsa + g_orig_vbp + g_orig_vact + g_orig_vfp;
	u32 active_bytes = 480U * 3U;
	u32 orig_line_bytes = g_orig_hsa + g_orig_hbp + active_bytes + g_orig_hfp + 24U;
	u32 orig_pcw = (g_orig_pll_con2 >> 24) & 0x7FU;

	if (!g_dsi_base || !g_mipi_tx_base || orig_lines == 0 || orig_pcw == 0)
		return;
	/* Clamp to 30..60 Hz: dropping below 30 Hz or stretching HFP to 4095
	 * violates TFT pixel-hold / line-time limits and causes blocky flicker. */
	if (target_hz < 30U)
		target_hz = 30U;
	if (target_hz > 60U)
		target_hz = 60U;

	if (target_hz == g_base_hz) {
		y1_dsi_restore_defaults();
		return;
	}
	if (target_hz > g_base_hz) {
		u32 new_pcw = (orig_pcw * target_hz + (g_base_hz / 2U)) / g_base_hz;
		if (new_pcw > 127U)
			new_pcw = 127U;
		y1_dsi_set_vfp(g_orig_vfp);
		y1_dsi_set_hfp(g_orig_hfp);
		y1_dsi_set_pcw(new_pcw);
		return;
	}

	/* Lower than baseline (30..42 Hz): keep native PLL & active line timing
	 * intact by stretching VFP first (up to 127), then gentle HFP extension
	 * (capped at orig_hfp + 512) so TFT scanlines never flicker or tear. */
	y1_dsi_set_pcw(orig_pcw);
	{
		u32 want_lines = (u32)div_u64((u64)orig_lines * g_base_hz, target_hz);
		u32 extra_v = (want_lines > orig_lines) ? (want_lines - orig_lines) : 0;
		u32 new_vfp = g_orig_vfp + extra_v;

		if (new_vfp <= 127U) {
			y1_dsi_set_hfp(g_orig_hfp);
			y1_dsi_set_vfp(new_vfp);
			return;
		}
		y1_dsi_set_vfp(127U);
		{
			u32 max_lines = g_orig_vsa + g_orig_vbp + g_orig_vact + 127U;
			u32 want_line_bytes = (u32)div_u64(
				(u64)orig_lines * orig_line_bytes * g_base_hz,
				(u64)max_lines * target_hz);
			u32 extra_h = (want_line_bytes > orig_line_bytes)
					      ? (want_line_bytes - orig_line_bytes)
					      : 0;
			u32 max_safe_hfp = min_t(u32, g_orig_hfp + 512U, 4095U);
			u32 new_hfp = min_t(u32, g_orig_hfp + extra_h, max_safe_hfp);

			y1_dsi_set_hfp(new_hfp);
		}
	}
}

static ssize_t y1_refresh_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	char tmp[256];
	u32 vfp = g_dsi_base ? (readl(g_dsi_base + REG_DSI_VFP_NL) & 0x7FU) : 0;
	u32 hfp = g_dsi_base ? (readl(g_dsi_base + REG_DSI_HFP_WC) & 0xFFFU) : 0;
	u32 pcw = g_mipi_tx_base ? ((readl(g_mipi_tx_base + REG_PLL_CON2) >> 24) & 0x7FU) : 0;
	int len = scnprintf(tmp, sizeof(tmp),
			    "vsa=%u vbp=%u vfp=%u vact=%u hfp=%u pcw=%u base_hz=%u eco=%d\n",
			    g_orig_vsa, g_orig_vbp, vfp, g_orig_vact, hfp, pcw, g_base_hz,
			    g_eco_mode ? 1 : 0);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t y1_refresh_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	char kbuf[64];
	size_t n = min(count, sizeof(kbuf) - 1);
	unsigned int val = 0;

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	if (strncmp(kbuf, "default", 7) == 0) {
		y1_dsi_restore_defaults();
	} else if (strncmp(kbuf, "sleep", 5) == 0) {
		/* Safe low-power scanout throttle without resetting OVL/RDMA/MIPI PHY
		 * or panel GRAM, which desyncs DSI video mode on wake. */
		y1_dsi_apply_target_hz(30);
	} else if (sscanf(kbuf, "hz %u", &val) == 1) {
		y1_dsi_apply_target_hz(val);
	} else if (sscanf(kbuf, "vfp %u", &val) == 1) {
		y1_dsi_set_vfp(val);
	} else if (sscanf(kbuf, "hfp %u", &val) == 1) {
		y1_dsi_set_hfp(val);
	} else if (sscanf(kbuf, "pcw %u", &val) == 1) {
		y1_dsi_set_pcw(val);
	}
	return count;
}

static const struct proc_ops y1_refresh_fops = {
	.proc_read = y1_refresh_read,
	.proc_write = y1_refresh_write,
};

static ssize_t y1_eco_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	char tmp[8];
	int len = scnprintf(tmp, sizeof(tmp), "%d\n", g_eco_mode ? 1 : 0);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t y1_eco_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	char tmp[8];
	size_t n = min(count, sizeof(tmp) - 1);

	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';
	g_eco_mode = (tmp[0] == '1');
	if (g_eco_mode)
		y1_dsi_apply_target_hz(30);
	else
		y1_dsi_restore_defaults();
	return count;
}

static const struct proc_ops y1_eco_fops = {
	.proc_read = y1_eco_read,
	.proc_write = y1_eco_write,
};

static bool g_vsync_disabled;

/* Wait for start of VBLANK (OVL frame-complete / RDMA frame-end) to eliminate
 * single-buffered simplefb screen tearing. Auto-disables if hardware status
 * bit does not toggle so FPS is never artificially capped. */
static ssize_t y1_vsync_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	char tmp[4] = "1\n";
	unsigned long deadline = jiffies + msecs_to_jiffies(24);
	bool hit = false;

	if (*ppos > 0)
		return 0;

	if (!g_vsync_disabled && (g_ovl_base || g_rdma_base)) {
		if (g_ovl_base)
			writel(readl(g_ovl_base + 0x004) & ~BIT(1), g_ovl_base + 0x004);
		if (g_rdma_base)
			writel(readl(g_rdma_base + 0x004) & ~BIT(2), g_rdma_base + 0x004);

		while (time_before(jiffies, deadline)) {
			if ((g_ovl_base && (readl(g_ovl_base + 0x004) & BIT(1))) ||
			    (g_rdma_base && (readl(g_rdma_base + 0x004) & BIT(2)))) {
				hit = true;
				break;
			}
			usleep_range(250, 500);
		}
		if (!hit)
			g_vsync_disabled = true;
	}
	return simple_read_from_buffer(buf, count, ppos, tmp, 2);
}

static const struct proc_ops y1_vsync_fops = {
	.proc_read = y1_vsync_read,
};

static void y1_fb_init_refresh_proc(void)
{
	struct proc_dir_entry *dispsys_dir;

	g_ovl_base = ioremap(0x14007000UL, 0x100);
	g_rdma_base = ioremap(0x14008000UL, 0x100);
	if (g_ovl_base)
		writel(readl(g_ovl_base + 0x000) | BIT(1), g_ovl_base + 0x000);
	if (g_rdma_base)
		writel(readl(g_rdma_base + 0x000) | BIT(2), g_rdma_base + 0x000);
	if (g_ovl_base || g_rdma_base)
		proc_create("y1_vsync", 0444, NULL, &y1_vsync_fops);

	g_dsi_base = ioremap(Y1_DSI_PHYS, 0x1000);
	g_mipi_tx_base = ioremap(Y1_MIPI_TX_PHYS, 0x1000);
	g_lcd_dbi_base = ioremap(Y1_LCD_DBI_PHYS, 0x100);
	if (g_dsi_base && g_mipi_tx_base) {
		g_orig_vsa = readl(g_dsi_base + REG_DSI_VSA_NL) & 0x7FU;
		g_orig_vbp = readl(g_dsi_base + REG_DSI_VBP_NL) & 0x7FU;
		g_orig_vfp = readl(g_dsi_base + REG_DSI_VFP_NL) & 0x7FU;
		g_orig_vact = readl(g_dsi_base + REG_DSI_VACT_NL) & 0xFFFU;
		g_orig_hsa = readl(g_dsi_base + REG_DSI_HSA_WC) & 0xFFFU;
		g_orig_hbp = readl(g_dsi_base + REG_DSI_HBP_WC) & 0xFFFU;
		g_orig_hfp = readl(g_dsi_base + REG_DSI_HFP_WC) & 0xFFFU;
		g_orig_mode_ctl = readl(g_dsi_base + REG_DSI_MODE_CTL);
		g_orig_pll_con0 = readl(g_mipi_tx_base + REG_PLL_CON0);
		g_orig_pll_con1 = readl(g_mipi_tx_base + REG_PLL_CON1);
		g_orig_pll_con2 = readl(g_mipi_tx_base + REG_PLL_CON2);
		g_orig_pll_con3 = readl(g_mipi_tx_base + REG_PLL_CON3);
		/* Hardware-verified fallback panel detection if ATAG cmdline lacked lcm=:
		 * ST7701 uses vbp=100, vfp=100; GC9503V uses vbp=60, vfp=60. */
		if (!g_lcm_from_cmdline) {
			if (g_orig_vbp >= 80U || g_orig_vfp >= 80U)
				g_lcm_type = Y1_LCM_ST7701;
			else
				g_lcm_type = Y1_LCM_GC9503V;
		}
		proc_create("y1_refresh", 0666, NULL, &y1_refresh_fops);
		dispsys_dir = proc_mkdir("dispsys", NULL);
		if (dispsys_dir)
			proc_create("eco_mode", 0666, dispsys_dir, &y1_eco_fops);
		pr_info("Y1FB: /proc/y1_refresh & full %s panel sleep/re-init ready (vfp=%u hfp=%u pcw=%u)\n",
			g_lcm_type == Y1_LCM_ST7701 ? "st7701" : "gc9503v",
			g_orig_vfp, g_orig_hfp, (g_orig_pll_con2 >> 24) & 0x7FU);
	}
}

static int __init y1_fb_boot_init(void)
{
	struct kobject *kobj;
	struct y1_fb_mode mode;

	y1_parse_atags();
	y1_detect_lk_fb(&mode);

	if (mode.phys) {
		struct simplefb_platform_data pdata = {
			.width = mode.width,
			.height = mode.height,
			.stride = mode.stride,
			.format = mode.format,
		};
		struct resource res = {
			.start = mode.phys,
			.end = mode.phys + (mode.stride * mode.height) - 1,
			.flags = IORESOURCE_MEM,
		};
		struct platform_device *pdev;

		pdev = platform_device_register_resndata(NULL, "simple-framebuffer", 0,
							 &res, 1, &pdata, sizeof(pdata));
		if (!IS_ERR(pdev))
			pr_info("Y1FB: registered %ux%u (%s, stride=%u) simple-framebuffer @ 0x%08x\n",
				mode.width, mode.height, mode.format, mode.stride, mode.phys);
	}

	kobj = kobject_create_and_add("y1_boot", firmware_kobj);
	if (kobj && sysfs_create_file(kobj, &atags_attr.attr))
		pr_warn("Y1FB: failed to create sysfs atags node\n");
	y1_fb_init_refresh_proc();
	return 0;
}
subsys_initcall(y1_fb_boot_init);
