/*
 * nugget_refresh.c - Standalone Linux 3.4.5 ARMv7 kernel module for MT6572 (Y1)
 *                    Dynamic DSI Video Mode refresh-rate inspection & control.
 *
 * Verified directly against Y1 stock kernel (DSI_Config_VDO_Timing / DSI_PHY_clk_setting):
 *   DSI_REG      = 0xF400C000
 *     +0x20: DSI_VSA_NL  [6:0]
 *     +0x24: DSI_VBP_NL  [6:0]
 *     +0x28: DSI_VFP_NL  [6:0]   (0..127)
 *     +0x2C: DSI_VACT_NL [11:0]
 *     +0x50: DSI_HSA_WC  [11:0]
 *     +0x54: DSI_HBP_WC  [11:0]
 *     +0x58: DSI_HFP_WC  [11:0]  (0..4095)
 *   MIPI_TX_REG  = 0xF0011000
 *     +0x50: MIPI_TX_DSI_PLL_CON0 ([2:1]=PREDIV, [4:3]=TXDIV0, [6:5]=TXDIV1, [9:7]=POSDIV)
 *     +0x54: MIPI_TX_DSI_PLL_CON1
 *     +0x58: MIPI_TX_DSI_PLL_CON2 ([30:24]=SDM_PCW_H)
 *
 * Interface (/proc/y1_refresh, mode 0666):
 *   read               -> prints live DSI timing, PLL registers, and boot baseline
 *   write "default"    -> restores exact boot VFP, HFP, and PLL PCW
 *   write "vfp <N>"    -> sets DSI_VFP_NL (0..127)
 *   write "hfp <N>"    -> sets DSI_HFP_WC (0..4095)
 *   write "pcw <N>"    -> sets MIPI_TX_DSI_PLL_CON2[30:24] (1..127)
 *   write "hz <N>"     -> adjusts HFP/VFP (relative to measured 43Hz baseline) to target Hz (5..60)
 */

#include <stdint.h>
#include <stddef.h>

#define DSI_BASE      0xF400C000UL
#define MIPI_TX_BASE  0xF0011000UL

#define REG_DSI_VSA_NL   0x20U
#define REG_DSI_VBP_NL   0x24U
#define REG_DSI_VFP_NL   0x28U
#define REG_DSI_VACT_NL  0x2CU
#define REG_DSI_HSA_WC   0x50U
#define REG_DSI_HBP_WC   0x54U
#define REG_DSI_HFP_WC   0x58U

#define REG_PLL_CON0     0x50U
#define REG_PLL_CON1     0x54U
#define REG_PLL_CON2     0x58U

extern int printk(const char *fmt, ...);
extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern unsigned long copy_from_user(void *to, const void *from, unsigned long n);
extern void *create_proc_entry(const char *name, uint16_t mode, void *parent);
extern void remove_proc_entry(const char *name, void *parent);

typedef int (*proc_read_cb)(char *page, char **start, long off,
                            int count, int *eof, void *data);
typedef int (*proc_write_cb)(void *file, const char *buffer,
                             unsigned long count, void *data);

static void    *g_proc_node;
static uint32_t g_orig_vsa, g_orig_vbp, g_orig_vfp, g_orig_vact;
static uint32_t g_orig_hsa, g_orig_hbp, g_orig_hfp;
static uint32_t g_orig_pll_con0, g_orig_pll_con1, g_orig_pll_con2;
static uint32_t g_base_hz = 43; /* measured live from /proc/interrupts on Y1 */

static inline uint32_t reg_rd(unsigned long base, uint32_t off)
{
    volatile uint32_t *p = (volatile uint32_t *)(base + off);
    return *p;
}

static inline void reg_wr(unsigned long base, uint32_t off, uint32_t val)
{
    volatile uint32_t *p = (volatile uint32_t *)(base + off);
    __asm__ volatile("dsb sy" ::: "memory");
    *p = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void set_vfp(uint32_t vfp)
{
    uint32_t r;
    if (vfp > 127U) vfp = 127U;
    r = reg_rd(DSI_BASE, REG_DSI_VFP_NL);
    r = (r & ~0x7FU) | (vfp & 0x7FU);
    reg_wr(DSI_BASE, REG_DSI_VFP_NL, r);
}

static void set_hfp(uint32_t hfp)
{
    uint32_t r;
    if (hfp > 4095U) hfp = 4095U;
    r = reg_rd(DSI_BASE, REG_DSI_HFP_WC);
    r = (r & ~0xFFFU) | (hfp & 0xFFFU);
    reg_wr(DSI_BASE, REG_DSI_HFP_WC, r);
}

static void set_pcw(uint32_t pcw)
{
    uint32_t r;
    if (pcw < 1U) pcw = 1U;
    if (pcw > 127U) pcw = 127U;
    r = reg_rd(MIPI_TX_BASE, REG_PLL_CON2);
    r = (r & ~(0x7FU << 24)) | ((pcw & 0x7FU) << 24);
    reg_wr(MIPI_TX_BASE, REG_PLL_CON2, r);
}

static void restore_defaults(void)
{
    set_vfp(g_orig_vfp);
    set_hfp(g_orig_hfp);
    set_pcw((g_orig_pll_con2 >> 24) & 0x7FU);
}

static void apply_target_hz(uint32_t target_hz)
{
    uint32_t orig_lines = g_orig_vsa + g_orig_vbp + g_orig_vact + g_orig_vfp;
    uint32_t active_bytes = 480U * 3U; /* RGB888 active line bytes */
    uint32_t orig_line_bytes = g_orig_hsa + g_orig_hbp + active_bytes + g_orig_hfp + 24U;
    uint32_t orig_pcw = (g_orig_pll_con2 >> 24) & 0x7FU;

    if (target_hz < 5U) target_hz = 5U;
    if (target_hz > 65U) target_hz = 65U;

    if (target_hz == g_base_hz) {
        restore_defaults();
        return;
    }

    if (target_hz > g_base_hz) {
        /* Boost above baseline using PLL PCW while keeping original porches */
        uint32_t new_pcw = (orig_pcw * target_hz + (g_base_hz / 2U)) / g_base_hz;
        if (new_pcw > 127U) new_pcw = 127U;
        set_vfp(g_orig_vfp);
        set_hfp(g_orig_hfp);
        set_pcw(new_pcw);
        return;
    }

    /* Lower than baseline: restore original PLL, stretch HFP first (up to 4095),
     * then VFP (up to 127), and finally step down PLL PCW if still needed. */
    set_pcw(orig_pcw);

    uint32_t want_line_bytes = (orig_line_bytes * g_base_hz) / target_hz;
    uint32_t extra_bytes = (want_line_bytes > orig_line_bytes) ? (want_line_bytes - orig_line_bytes) : 0U;
    uint32_t new_hfp = g_orig_hfp + extra_bytes;

    if (new_hfp <= 4095U) {
        set_vfp(g_orig_vfp);
        set_hfp(new_hfp);
        return;
    }

    /* Max out HFP=4095, absorb remaining slowdown in VFP (up to 127) */
    set_hfp(4095U);
    uint32_t max_line_bytes = g_orig_hsa + g_orig_hbp + active_bytes + 4095U + 24U;
    uint32_t want_lines = (orig_lines * orig_line_bytes * g_base_hz) / (max_line_bytes * target_hz);
    uint32_t extra_lines = (want_lines > orig_lines) ? (want_lines - orig_lines) : 0U;
    uint32_t new_vfp = g_orig_vfp + extra_lines;

    if (new_vfp <= 127U) {
        set_vfp(new_vfp);
        return;
    }

    /* Max out both HFP=4095 and VFP=127, absorb rest in PLL PCW */
    set_vfp(127U);
    uint32_t max_lines = g_orig_vsa + g_orig_vbp + g_orig_vact + 127U;
    uint32_t eff_hz = (g_base_hz * orig_lines * orig_line_bytes) / (max_lines * max_line_bytes);
    if (eff_hz < 1U) eff_hz = 1U;
    if (target_hz < eff_hz) {
        uint32_t new_pcw = (orig_pcw * target_hz + (eff_hz / 2U)) / eff_hz;
        if (new_pcw < 8U) new_pcw = 8U;
        set_pcw(new_pcw);
    }
}

static uint32_t parse_u32(const char *s)
{
    uint32_t v = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10U + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

static int str_starts_with(const char *s, const char *pfx)
{
    while (*pfx) {
        if (*s++ != *pfx++) return 0;
    }
    return 1;
}

static int refresh_proc_read(char *page, char **start, long off,
                             int count, int *eof, void *data)
{
    uint32_t vsa  = reg_rd(DSI_BASE, REG_DSI_VSA_NL) & 0x7FU;
    uint32_t vbp  = reg_rd(DSI_BASE, REG_DSI_VBP_NL) & 0x7FU;
    uint32_t vfp  = reg_rd(DSI_BASE, REG_DSI_VFP_NL) & 0x7FU;
    uint32_t vact = reg_rd(DSI_BASE, REG_DSI_VACT_NL) & 0xFFFU;
    uint32_t hsa  = reg_rd(DSI_BASE, REG_DSI_HSA_WC) & 0xFFFU;
    uint32_t hbp  = reg_rd(DSI_BASE, REG_DSI_HBP_WC) & 0xFFFU;
    uint32_t hfp  = reg_rd(DSI_BASE, REG_DSI_HFP_WC) & 0xFFFU;
    uint32_t con0 = reg_rd(MIPI_TX_BASE, REG_PLL_CON0);
    uint32_t con1 = reg_rd(MIPI_TX_BASE, REG_PLL_CON1);
    uint32_t con2 = reg_rd(MIPI_TX_BASE, REG_PLL_CON2);
    int len;
    (void)start;
    (void)count;
    (void)data;

    if (off > 0) {
        if (eof) *eof = 1;
        return 0;
    }

    len = snprintf(page, 512,
                   "cur:  vsa=%u vbp=%u vfp=%u vact=%u hsa=%u hbp=%u hfp=%u\n"
                   "orig: vsa=%u vbp=%u vfp=%u vact=%u hsa=%u hbp=%u hfp=%u\n"
                   "pll:  con0=0x%08x con1=0x%08x con2=0x%08x (pcw=%u, orig_pcw=%u)\n"
                   "base_hz=%u\n",
                   vsa, vbp, vfp, vact, hsa, hbp, hfp,
                   g_orig_vsa, g_orig_vbp, g_orig_vfp, g_orig_vact,
                   g_orig_hsa, g_orig_hbp, g_orig_hfp,
                   con0, con1, con2, (con2 >> 24) & 0x7FU, (g_orig_pll_con2 >> 24) & 0x7FU,
                   g_base_hz);
    if (eof) *eof = 1;
    return len;
}

static int refresh_proc_write(void *file, const char *buffer,
                              unsigned long count, void *data)
{
    char kbuf[64];
    unsigned long n = (count < sizeof(kbuf) - 1U) ? count : (sizeof(kbuf) - 1U);
    (void)file;
    (void)data;

    if (copy_from_user(kbuf, buffer, n) != 0)
        return -14;
    kbuf[n] = '\0';

    if (str_starts_with(kbuf, "default")) {
        restore_defaults();
    } else if (str_starts_with(kbuf, "vfp ")) {
        set_vfp(parse_u32(kbuf + 4));
    } else if (str_starts_with(kbuf, "hfp ")) {
        set_hfp(parse_u32(kbuf + 4));
    } else if (str_starts_with(kbuf, "pcw ")) {
        set_pcw(parse_u32(kbuf + 4));
    } else if (str_starts_with(kbuf, "hz ")) {
        apply_target_hz(parse_u32(kbuf + 3));
    } else if (str_starts_with(kbuf, "base ")) {
        uint32_t b = parse_u32(kbuf + 5);
        if (b >= 10U && b <= 90U) g_base_hz = b;
    }

    return (int)count;
}

int init_module(void)
{
    g_orig_vsa      = reg_rd(DSI_BASE, REG_DSI_VSA_NL) & 0x7FU;
    g_orig_vbp      = reg_rd(DSI_BASE, REG_DSI_VBP_NL) & 0x7FU;
    g_orig_vfp      = reg_rd(DSI_BASE, REG_DSI_VFP_NL) & 0x7FU;
    g_orig_vact     = reg_rd(DSI_BASE, REG_DSI_VACT_NL) & 0xFFFU;
    g_orig_hsa      = reg_rd(DSI_BASE, REG_DSI_HSA_WC) & 0xFFFU;
    g_orig_hbp      = reg_rd(DSI_BASE, REG_DSI_HBP_WC) & 0xFFFU;
    g_orig_hfp      = reg_rd(DSI_BASE, REG_DSI_HFP_WC) & 0xFFFU;
    g_orig_pll_con0 = reg_rd(MIPI_TX_BASE, REG_PLL_CON0);
    g_orig_pll_con1 = reg_rd(MIPI_TX_BASE, REG_PLL_CON1);
    g_orig_pll_con2 = reg_rd(MIPI_TX_BASE, REG_PLL_CON2);

    g_proc_node = create_proc_entry("y1_refresh", 0666, NULL);
    if (g_proc_node) {
        *(proc_read_cb *)((uint8_t *)g_proc_node + 0x30)  = refresh_proc_read;
        *(proc_write_cb *)((uint8_t *)g_proc_node + 0x34) = refresh_proc_write;
    }

    printk("<6>[nugget_refresh] loaded (vact=%u vfp=%u hfp=%u pcw=%u)\n",
           g_orig_vact, g_orig_vfp, g_orig_hfp, (g_orig_pll_con2 >> 24) & 0x7FU);
    return 0;
}

void cleanup_module(void)
{
    restore_defaults();
    if (g_proc_node) {
        remove_proc_entry("y1_refresh", NULL);
        g_proc_node = NULL;
    }
}

static const char __modinfo_license[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "license=GPL";
static const char __modinfo_depends[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "depends=";
static const char __modinfo_vermagic[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "vermagic=3.4.5 SMP preempt mod_unload ARMv7 ";

struct module_345 {
    uint8_t pad0[0x0c];
    char name[56];
    uint8_t pad1[0xbc - (0x0c + 56)];
    int (*init)(void);
    uint8_t pad2[0x134 - (0xbc + 4)];
    void (*exit)(void);
    uint8_t pad3[0x13c - (0x134 + 4)];
};

struct module_345 __this_module
    __attribute__((used, section(".gnu.linkonce.this_module"), aligned(4))) = {
    .name = "nugget_refresh",
    .init = init_module,
    .exit = cleanup_module,
};
