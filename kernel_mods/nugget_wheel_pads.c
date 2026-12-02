/*
 * nugget_wheel_pads.c - Standalone Linux 3.4.5 ARMv7 procfs driver for Y1
 *                       8-pad capacitive wheel sensing (/proc/y1_wheel_pads)
 *
 * Uses the stock touch-wheel I2C helpers (tpd_read_byte / tpd_write_byte)
 * resolved via kallsyms_lookup_name. Loads only if the wheel MCU reports a
 * patched firmware signature (reg 9 == 0x5A or 0xA5), otherwise returns
 * -ENODEV so unpatched devices keep standard step-key behavior untouched.
 *
 * Interface (/proc/y1_wheel_pads, mode 0666):
 *   write "1" -> enable live pad-mask mode (reg 5 <- 2)
 *   write "0" -> disable live pad-mask mode and put the MCU to sleep (reg 5 <- 1)
 *   read      -> "0x%04x\n" (8-pad bitmask from regs 8:7) or "off\n"
 */

#include <stdint.h>
#include <stddef.h>

#define ENODEV_VAL 19
#define EFAULT_VAL 14
#define EIO_VAL    5

#define MCU_REG_MODE     5
#define MCU_REG_MASK_LO  7
#define MCU_REG_MASK_HI  8
#define MCU_REG_SIG      9
#define MCU_REG_ANA_BASE 10
#define MCU_MODE_SLEEP   1U
#define MCU_MODE_PADS    2U
#define MCU_SIG_NUGGET   0x5aU
#define MCU_SIG_NUGGET2  0x5bU
#define MCU_SIG_ALT      0xa5U

/* Exported Linux 3.4.5 kernel symbols */
extern int printk(const char *fmt, ...);
extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern unsigned long kallsyms_lookup_name(const char *name);
extern unsigned long __copy_from_user(void *to, const void *from, unsigned long n);
extern void *create_proc_entry(const char *name, uint16_t mode, void *parent);
extern void remove_proc_entry(const char *name, void *parent);

typedef int (*i2c_wr_fn)(uint8_t reg, uint8_t val);
typedef uint8_t (*i2c_rd_fn)(uint8_t reg);

/* Linux 3.4.5 proc_dir_entry read_proc / write_proc callbacks */
typedef int (*proc_read_cb)(char *page, char **start, long off,
                            int count, int *eof, void *data);
typedef int (*proc_write_cb)(void *file, const char *buffer,
                             unsigned long count, void *data);

static i2c_rd_fn g_i2c_read;
static i2c_wr_fn g_i2c_write;
static int       g_pad_mode_on;
static int       g_has_analog;
static void     *g_proc_node;

static int wheel_sig_valid(uint8_t sig)
{
    return (sig == MCU_SIG_NUGGET || sig == MCU_SIG_NUGGET2 || sig == MCU_SIG_ALT);
}

static int pads_proc_read(char *page, char **start, long off,
                          int count, int *eof, void *data)
{
    int len;
    (void)start;
    (void)count;
    (void)data;

    if (off > 0) {
        if (eof) *eof = 1;
        return 0;
    }

    if (!g_pad_mode_on) {
        len = snprintf(page, 16, "off\n");
    } else {
        uint8_t lo = g_i2c_read(MCU_REG_MASK_LO);
        uint8_t hi = g_i2c_read(MCU_REG_MASK_HI);
        unsigned int mask = ((((unsigned int)hi) << 8) | (unsigned int)lo) & 0x00ffU;
        len = snprintf(page, 16, "0x%04x\n", mask);
    }

    if (eof) *eof = 1;
    return len;
}

static int pads_proc_write(void *file, const char *buffer,
                           unsigned long count, void *data)
{
    char kbuf[8];
    unsigned long n = count;
    int want_on;
    int wr;
    (void)file;
    (void)data;

    if (n == 0)
        return 0;
    if (n >= sizeof(kbuf))
        n = sizeof(kbuf) - 1;
    if (__copy_from_user(kbuf, buffer, n) != 0)
        return -EFAULT_VAL;
    kbuf[n] = '\0';

    want_on = (kbuf[0] == '1') ? 1 : 0;
    if (want_on) {
        uint8_t sig = g_i2c_read(MCU_REG_SIG);
        if (!wheel_sig_valid(sig))
            return -ENODEV_VAL;
        g_has_analog = (sig == MCU_SIG_NUGGET2);
    }

    wr = g_i2c_write(MCU_REG_MODE, want_on ? MCU_MODE_PADS : MCU_MODE_SLEEP);
    if (wr != 2)
        return -EIO_VAL;

    g_pad_mode_on = want_on;
    return (int)count;
}

int init_module(void)
{
    g_i2c_read  = (i2c_rd_fn)kallsyms_lookup_name("tpd_read_byte");
    g_i2c_write = (i2c_wr_fn)kallsyms_lookup_name("tpd_write_byte");
    if (!g_i2c_read || !g_i2c_write) {
        printk("<3>[nugget_wheel_pads] tpd I2C symbols unavailable\n");
        return -ENODEV_VAL;
    }

    uint8_t sig = g_i2c_read(MCU_REG_SIG);
    if (!wheel_sig_valid(sig)) {
        printk("<6>[nugget_wheel_pads] stock MCU firmware detected (reg9=0x%02x); inactive\n", sig);
        return -ENODEV_VAL;
    }

    g_proc_node = create_proc_entry("y1_wheel_pads", 0666, NULL);
    if (!g_proc_node)
        return -EIO_VAL;

    /* Verified Linux 3.4.5 struct proc_dir_entry offsets from mtk_stp_wmt.ko:
     * +0x30 = read_proc, +0x34 = write_proc */
    *(proc_read_cb *)((uint8_t *)g_proc_node + 0x30)  = pads_proc_read;
    *(proc_write_cb *)((uint8_t *)g_proc_node + 0x34) = pads_proc_write;
    g_pad_mode_on = 0;
    g_has_analog = (sig == MCU_SIG_NUGGET2);

    printk("<6>[nugget_wheel_pads] /proc/y1_wheel_pads ready (sig=0x%02x analog=%d)\n",
           sig, g_has_analog);
    return 0;
}

void cleanup_module(void)
{
    if (g_i2c_write)
        g_i2c_write(MCU_REG_MODE, MCU_MODE_SLEEP);
    g_pad_mode_on = 0;
    if (g_proc_node) {
        remove_proc_entry("y1_wheel_pads", NULL);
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
    .name = "nugget_wheel_pads",
    .init = init_module,
    .exit = cleanup_module,
};
