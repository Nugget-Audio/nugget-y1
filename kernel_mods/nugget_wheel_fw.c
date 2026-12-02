/*
 * nugget_wheel_fw.c - Standalone Linux 3.4.5 ARMv7 one-shot touch-wheel MCU
 *                     firmware patcher for Innioasis Y1 (SPT511x 8051 MCU)
 *
 * Safely updates the Y1's SPT511x touch-wheel controller using the stock
 * kernel's own flashing helpers (resolved via kallsyms_lookup_name) so the
 * MCU exposes its live 8-pad capacitive bitmask over I2C registers 7 & 8
 * while keeping all standard hardware buttons and step keys intact.
 *
 * Module parameter:
 *   op=check  (default) - Inspect firmware CRC & EEPROM tag; write nothing
 *   op=apply            - Flash patched MCU image and preserve stock tag
 *   op=test             - Flash patched MCU image with erased tag (auto-reverts on reboot)
 *   op=revert           - Restore original stock MCU firmware and tag
 *
 * Always returns -EAGAIN (-11) so the flasher never remains resident in RAM.
 */

#include <stdint.h>
#include <stddef.h>

#define EAGAIN_VAL 11

#define MCU_STOCK_SIZE   0x0f79U
#define MCU_PATCHED_SIZE 0x1000U
#define MCU_STOCK_CRC32  0xa32f5dd4U
#define MCU_TAG_OFFSET   0x1100U
#define MCU_TAG_BYTES    17U
#define MCU_RST_GPIO     134UL
#define MCU_PATCH_SIG    0x5bU

/* Exported Linux 3.4.5 kernel symbols */
extern int printk(const char *fmt, ...);
extern void msleep(unsigned int msecs);
extern unsigned long kallsyms_lookup_name(const char *name);
extern char param_ops_charp[];

static char *op = "check";

struct kparam_345 {
    const char *name;
    const void *ops;
    uint16_t perm;
    int8_t level;
    uint8_t flags;
    void *arg;
};

static const char __kparam_str_op[] __attribute__((section(".rodata"))) = "op";
static const struct kparam_345 __kparam_op
    __attribute__((used, section("__param"), aligned(4))) = {
    .name  = __kparam_str_op,
    .ops   = param_ops_charp,
    .perm  = 0644,
    .level = -1,
    .flags = 0,
    .arg   = &op,
};

typedef int (*mcu_void_fn)(void);
typedef int (*mcu_flash_fn)(uint16_t addr, const uint8_t *buf, uint16_t len);
typedef int (*mcu_eeprom_fn)(uint16_t addr, int flag, uint8_t *buf, int len);
typedef int (*mcu_erase_fn)(uint16_t addr);
typedef int (*gpio_set_fn)(unsigned long pin, unsigned long val);

static uint8_t fw_stage_buf[MCU_PATCHED_SIZE];

static int str_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static uint32_t calc_crc32_le(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xffffffffU;
    uint32_t i;
    for (i = 0; i < len; i++) {
        uint32_t b;
        crc ^= (uint32_t)data[i];
        for (b = 0; b < 8; b++) {
            uint32_t mask = -(crc & 1U);
            crc = (crc >> 1) ^ (0xedb88320U & mask);
        }
    }
    return crc ^ 0xffffffffU;
}

struct mcu_patch_site {
    uint16_t offset;
    uint8_t  count;
    uint8_t  expect[9];
    uint8_t  replace[9];
};

static const struct mcu_patch_site mcu_sites[] = {
    /* Expand I2C register read upper bound from 7 to 18 (regs 0x00..0x11) */
    { 0x0d38, 2, { 0x94, 0x07 }, { 0x94, 0x12 } },
    /* Redirect I2C read dispatch to free flash stub at 0x0f80 */
    { 0x0d3f, 9,
      { 0x74, 0x7b, 0x25, 0x18, 0xf8, 0xe6, 0xf5, 0x1a, 0x22 },
      { 0x02, 0x0f, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22 } },
    /* Keep MCU awake when reg 5 == 2 (raw pad mode) just like reg 5 == 0 */
    { 0x0965, 4, { 0xef, 0x4e, 0x70, 0x04 }, { 0xe4, 0x00, 0x00, 0x00 } },
};

/* 8051 register-read extension placed at 0x0f80..0x0ff1 (114 bytes):
 *   reg 0..6      -> original RAM[0x7b + reg] behavior
 *   reg 7         -> RAM 0x3f (8-pad touch bitmask low byte)
 *   reg 8         -> RAM 0x3e (8-pad touch bitmask high byte)
 *   reg 9         -> 0x5B     (Nugget v2 analog-pad firmware marker)
 *   reg 0x0a..0x11 -> Pad 0..7 analog delta:
 *                     clamp((FILT16[0xc848+i*0x2c+0x18] - BASE16[+0x10]) >> 2, 0, 255) */
static const uint8_t mcu_read_stub[] = {
    0xe5, 0x18, 0xb4, 0x07, 0x04, 0x85, 0x3f, 0x1a, 0x22, 0xb4, 0x08, 0x04,
    0x85, 0x3e, 0x1a, 0x22, 0xb4, 0x09, 0x04, 0x75, 0x1a, MCU_PATCH_SIG, 0x22, 0xc3,
    0x94, 0x0a, 0x40, 0x4d, 0xc0, 0x83, 0xc0, 0x82, 0xc0, 0xf0, 0x75, 0xf0,
    0x2c, 0xa4, 0x24, 0x58, 0xf5, 0x82, 0xe5, 0xf0, 0x34, 0xc8, 0xf5, 0x83,
    0xe0, 0xf9, 0xa3, 0xe0, 0xfa, 0xe5, 0x82, 0x24, 0x07, 0xf5, 0x82, 0x50,
    0x02, 0x05, 0x83, 0xe0, 0xc3, 0x99, 0xf9, 0xa3, 0xe0, 0x9a, 0x20, 0xe7,
    0x12, 0xfa, 0xc3, 0x94, 0x04, 0x50, 0x0f, 0xea, 0xc3, 0x13, 0xc9, 0x13,
    0xc9, 0xc3, 0x13, 0xc9, 0x13, 0x80, 0x05, 0xe4, 0x80, 0x02, 0x74, 0xff,
    0xf5, 0x1a, 0xd0, 0xf0, 0xd0, 0x82, 0xd0, 0x83, 0x22, 0x74, 0x7b, 0x25,
    0x18, 0xf8, 0xe6, 0xf5, 0x1a, 0x22
};

static unsigned long resolve_sym(const char *sym, int *err_cnt)
{
    unsigned long addr = kallsyms_lookup_name(sym);
    if (!addr) {
        printk("<3>[nugget_wheel_fw] missing kernel symbol: %s\n", sym);
        (*err_cnt)++;
    }
    return addr;
}

static int prepare_patched_image(const uint8_t *orig_fw)
{
    uint32_t i, s;
    for (i = 0; i < MCU_STOCK_SIZE; i++)
        fw_stage_buf[i] = orig_fw[i];
    for (; i < MCU_PATCHED_SIZE; i++)
        fw_stage_buf[i] = 0xffU;

    for (s = 0; s < sizeof(mcu_sites) / sizeof(mcu_sites[0]); s++) {
        const struct mcu_patch_site *p = &mcu_sites[s];
        for (i = 0; i < p->count; i++) {
            if (fw_stage_buf[p->offset + i] != p->expect[i]) {
                printk("<3>[nugget_wheel_fw] mismatch at 0x%04x (got 0x%02x exp 0x%02x)\n",
                       p->offset + i, fw_stage_buf[p->offset + i], p->expect[i]);
                return -1;
            }
        }
        for (i = 0; i < p->count; i++)
            fw_stage_buf[p->offset + i] = p->replace[i];
    }

    for (i = 0; i < sizeof(mcu_read_stub); i++)
        fw_stage_buf[0x0f80U + i] = mcu_read_stub[i];

    return 0;
}

int init_module(void)
{
    int missing = 0;
    mcu_void_fn   fn_connect = (mcu_void_fn)resolve_sym("spt511x_asu_connect", &missing);
    mcu_void_fn   fn_unlock  = (mcu_void_fn)resolve_sym("spt511x_unlock", &missing);
    mcu_void_fn   fn_erase   = (mcu_void_fn)resolve_sym("spt511x_chip_erase", &missing);
    mcu_void_fn   fn_reboot  = (mcu_void_fn)resolve_sym("spt511x_reboot_soft", &missing);
    mcu_flash_fn  fn_wflash  = (mcu_flash_fn)resolve_sym("spt511x_write_flash", &missing);
    mcu_flash_fn  fn_verify  = (mcu_flash_fn)resolve_sym("spt511x_flash_verify", &missing);
    mcu_eeprom_fn fn_eeread  = (mcu_eeprom_fn)resolve_sym("spt511x_eeprom_read", &missing);
    mcu_eeprom_fn fn_eewrite = (mcu_eeprom_fn)resolve_sym("spt511x_eeprom_write", &missing);
    mcu_erase_fn  fn_eeerase = (mcu_erase_fn)resolve_sym("spt511x_eeprom_erase", &missing);
    gpio_set_fn   fn_gpio    = (gpio_set_fn)resolve_sym("mt_set_gpio_out", &missing);
    const uint8_t *orig_fw   = (const uint8_t *)resolve_sym("spt511x_firmware", &missing);

    if (missing) {
        printk("<3>[nugget_wheel_fw] aborting: %d missing symbols\n", missing);
        return -EAGAIN_VAL;
    }

    uint32_t crc = calc_crc32_le(orig_fw, MCU_STOCK_SIZE);
    if (crc != MCU_STOCK_CRC32) {
        printk("<3>[nugget_wheel_fw] unexpected stock firmware CRC 0x%08x (want 0x%08x)\n",
               crc, MCU_STOCK_CRC32);
        return -EAGAIN_VAL;
    }

    int want_apply  = str_eq(op, "apply");
    int want_test   = str_eq(op, "test");
    int want_revert = str_eq(op, "revert");

    if (!want_apply && !want_test && !want_revert) {
        printk("<6>[nugget_wheel_fw] check OK: stock CRC=0x%08x (use op=apply|test|revert)\n", crc);
        return -EAGAIN_VAL;
    }

    if ((want_apply || want_test) && prepare_patched_image(orig_fw) != 0)
        return -EAGAIN_VAL;

    /* Reset MCU into ASU programming mode and hit bootloader window immediately */
    int r = -1;
    for (int wait = 0; wait <= 4; wait++) {
        fn_gpio(MCU_RST_GPIO, 1);
        msleep(10);
        fn_gpio(MCU_RST_GPIO, 0);
        msleep(10);
        fn_gpio(MCU_RST_GPIO, 1);
        if (wait > 0)
            msleep((unsigned int)wait);
        r = fn_connect();
        if (r == 0)
            break;
    }
    printk("<6>[nugget_wheel_fw] ASU connect rc=%d\n", r);
    if (r != 0)
        goto out_reset;

    /* Read existing EEPROM version tag before erasing */
    uint8_t saved_tag[MCU_TAG_BYTES + 1];
    uint32_t i;
    for (i = 0; i <= MCU_TAG_BYTES; i++) saved_tag[i] = 0;
    int tr = fn_eeread(MCU_TAG_OFFSET, 0, saved_tag, (int)MCU_TAG_BYTES);
    int tag_ok = (tr == 0 && saved_tag[0] >= 0x20 && saved_tag[0] < 0x7f);
    printk("<6>[nugget_wheel_fw] tag read rc=%d '%s'\n", tr, tag_ok ? (char *)saved_tag : "-");

    int ur = fn_unlock();
    if (ur != 0) {
        printk("<3>[nugget_wheel_fw] unlock failed rc=%d\n", ur);
        goto out_reset;
    }

    /* Erase EEPROM tag first so any interrupted flash auto-recovers on next boot */
    int er = fn_eeerase(MCU_TAG_OFFSET);
    printk("<6>[nugget_wheel_fw] tag erase rc=%d\n", er);
    if (er != 0)
        goto out_reset;
    msleep(10);

    const uint8_t *img = want_revert ? orig_fw : fw_stage_buf;
    uint16_t img_len   = want_revert ? (uint16_t)MCU_STOCK_SIZE : (uint16_t)MCU_PATCHED_SIZE;

    int flash_rc = -1;
    for (int tries = 0; tries < 3; tries++) {
        int ce = fn_erase();
        int wr = (ce == 0) ? fn_wflash(0, img, img_len) : -1;
        int vr = (wr == 0) ? fn_verify(0, img, img_len) : -1;
        printk("<6>[nugget_wheel_fw] try=%d erase=%d write=%d verify=%d\n", tries, ce, wr, vr);
        if (ce == 0 && wr == 0 && vr == 0) {
            flash_rc = 0;
            break;
        }
    }
    if (flash_rc != 0) {
        printk("<3>[nugget_wheel_fw] flash/verify failed; tag stays erased for safe boot recovery\n");
        goto out_reset;
    }

    if ((want_apply || want_revert) && tag_ok) {
        int tw = fn_eewrite(MCU_TAG_OFFSET, 0, saved_tag, (int)MCU_TAG_BYTES);
        printk("<6>[nugget_wheel_fw] tag write rc=%d\n", tw);
        msleep(10);
    }

    printk("<6>[nugget_wheel_fw] op=%s succeeded (%u bytes verified)\n", op, (unsigned)img_len);

out_reset:
    fn_reboot();
    msleep(120);
    return -EAGAIN_VAL;
}

void cleanup_module(void) {}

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
    .name = "nugget_wheel_fw",
    .init = init_module,
    .exit = cleanup_module,
};
