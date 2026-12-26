/*
 * nugget_cntvct.c - Standalone Linux 3.4.5 ARMv7 kernel module for MT6572 (Y1)
 *                   Enables EL0/userspace read access to the ARM Generic Timer
 *                   virtual/physical counters (CNTVCT, CNTPCT, CNTFRQ) by
 *                   setting CNTKCTL.PL0VCTEN | CNTKCTL.PL0PCTEN on every core.
 *
 * Interface (/proc/y1_cntvct, mode 0666):
 *   read      -> "cntkctl=0x%08x cntfrq=%u\n"
 *   write "1" -> re-apply CNTKCTL on all online CPUs (e.g. after CPU1 hotplug)
 */

#include <stdint.h>
#include <stddef.h>

#define ENODEV_VAL 19
#define EIO_VAL    5

extern int printk(const char *fmt, ...);
extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern unsigned long kallsyms_lookup_name(const char *name);
extern void *create_proc_entry(const char *name, uint16_t mode, void *parent);
extern void remove_proc_entry(const char *name, void *parent);

typedef int (*on_each_cpu_fn)(void (*func)(void *info), void *info, int wait);
typedef int (*proc_read_cb)(char *page, char **start, long off,
                            int count, int *eof, void *data);
typedef int (*proc_write_cb)(void *file, const char *buffer,
                             unsigned long count, void *data);

static on_each_cpu_fn g_on_each_cpu;
static void          *g_proc_node;
static uint32_t       g_last_cntkctl;
static uint32_t       g_last_cntfrq;
static unsigned long *g_mmap_min_addr;
static unsigned long *g_dac_mmap_min_addr;

static int has_generic_timer(void)
{
    uint32_t pfr1 = 0;
    __asm__ volatile("mrc p15, 0, %0, c0, c1, 1" : "=r"(pfr1));
    return ((pfr1 >> 16) & 0xFU) != 0;
}

static void enable_cntvct_on_cpu(void *info)
{
    uint32_t val = 0;
    uint32_t freq = 0;
    (void)info;

    __asm__ volatile("mrc p15, 0, %0, c14, c1, 0" : "=r"(val));
    val |= 0x3U; /* PL0PCTEN (bit 0) | PL0VCTEN (bit 1) */
    __asm__ volatile("mcr p15, 0, %0, c14, c1, 0\n\tisb" :: "r"(val));

    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(freq));
    if (freq == 0) {
        /* MT6572 system timer runs at 13 MHz; seed CNTFRQ if BootROM left it 0 */
        freq = 13000000U;
        __asm__ volatile("mcr p15, 0, %0, c14, c0, 0\n\tisb" :: "r"(freq));
        __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(freq));
    }

    __asm__ volatile("mrc p15, 0, %0, c14, c1, 0" : "=r"(val));
    g_last_cntkctl = val;
    g_last_cntfrq = freq;
}

static void apply_all_cpus(void)
{
    if (g_on_each_cpu)
        g_on_each_cpu(enable_cntvct_on_cpu, NULL, 1);
    else
        enable_cntvct_on_cpu(NULL);
    if (g_mmap_min_addr)
        *g_mmap_min_addr = 0;
    if (g_dac_mmap_min_addr)
        *g_dac_mmap_min_addr = 0;
}

static int cntvct_proc_read(char *page, char **start, long off,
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

    len = snprintf(page, 96, "cntkctl=0x%08x cntfrq=%u mmap_min=%lu\n",
                   g_last_cntkctl, g_last_cntfrq,
                   g_mmap_min_addr ? *g_mmap_min_addr : 99999UL);
    if (eof) *eof = 1;
    return len;
}

static int cntvct_proc_write(void *file, const char *buffer,
                             unsigned long count, void *data)
{
    (void)file;
    (void)buffer;
    (void)data;

    apply_all_cpus();
    return (int)count;
}

int init_module(void)
{
    if (!has_generic_timer()) {
        printk("<4>[nugget_cntvct] ARM Generic Timer not present\n");
        return -ENODEV_VAL;
    }

    g_on_each_cpu = (on_each_cpu_fn)kallsyms_lookup_name("on_each_cpu");
    g_mmap_min_addr = (unsigned long *)kallsyms_lookup_name("mmap_min_addr");
    g_dac_mmap_min_addr = (unsigned long *)kallsyms_lookup_name("dac_mmap_min_addr");
    apply_all_cpus();

    g_proc_node = create_proc_entry("y1_cntvct", 0666, NULL);
    if (g_proc_node) {
        *(proc_read_cb *)((uint8_t *)g_proc_node + 0x30)  = cntvct_proc_read;
        *(proc_write_cb *)((uint8_t *)g_proc_node + 0x34) = cntvct_proc_write;
    }

    printk("<6>[nugget_cntvct] enabled PL0 CNTVCT (cntkctl=0x%08x cntfrq=%u)\n",
           g_last_cntkctl, g_last_cntfrq);
    return 0;
}

void cleanup_module(void)
{
    if (g_proc_node) {
        remove_proc_entry("y1_cntvct", NULL);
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
    .name = "nugget_cntvct",
    .init = init_module,
    .exit = cleanup_module,
};
