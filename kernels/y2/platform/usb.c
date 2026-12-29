// SPDX-License-Identifier: GPL-2.0-only
#include "usb-pm.h"
/* Y2 peripheral platform driver. Cached legacy observation ABI is read-only. */
#include <linux/cdev.h>
#include <linux/atomic.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include "clocks.h"
#include <linux/sysfs.h>
#include <linux/of.h>
#include "usb/recover.h"
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/pm_runtime.h>
#include <linux/usb/role.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <linux/math64.h>
#include "boot.h"
#include "source.h"
#include "diagnostic/text.h"
#include "diagnostic/usb_wake.h"
#include "usb/live.h"
#include "usb/fault.h"
#include "usb/l1.h"
#include "usb/dma-unmask.h"
#include "pm-journal.h"
static void y2_usb_begin(void);
static ssize_t y2_usb_status(char __user *buf);

static struct cdev y2_cdev;
static DEFINE_MUTEX(y2_frame_lock);
/* Legacy PID1 ABI accepted without touching LK framebuffer or DRM registers. */
static ssize_t y2_text_write(struct file *file, const char __user *buf,
                            size_t count, loff_t *pos)
{
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    return count == sizeof(struct y2_text_frame) ? count : -EINVAL;
}
static struct y2_platform_snapshot y2_power;
static struct device *y2_usb_parent;
static struct clk *y2_usb_bus_clock;
static bool y2_usb_clock_enabled;
static unsigned y2_usb_clock_gates, y2_usb_clock_restores, y2_usb_clock_failures;
static void y2_usb_clock_release(void *unused)
{
    if (y2_usb_clock_enabled) clk_disable(y2_usb_bus_clock);
    clk_unprepare(y2_usb_bus_clock);
}


static void y2_power_delay(void *context) { udelay(10); }
extern int y2_ccf_usb_read(unsigned address, unsigned *value);
extern int y2_pmic_snapshot(struct y2_pwrap_snapshot *snapshot);
static int y2_clock_read(void *context, unsigned address, unsigned *value)
{ return y2_ccf_usb_read(address, value); }
/* Callers own either the childless lifecycle mutex or the MUSB lock and have
 * already quiesced the controller. BC1.1 and first registration must use the
 * same clock owner even before there is a MUSB runtime-PM device. */
static int y2_usb_bus_gate(void)
{
    unsigned mask;
    int ret;
    if (!y2_usb_clock_enabled) return 0;
    clk_disable(y2_usb_bus_clock);
    if (y2_ccf_usb_read(0x10003018, &mask) || !(mask & BIT(10))) {
        ret = clk_enable(y2_usb_bus_clock);
        y2_usb_clock_enabled = !ret;
        y2_usb_clock_failures++;
        return ret ? ret : -EIO;
    }
    y2_usb_clock_enabled = false;
    y2_usb_clock_gates++;
    return 0;
}
static int y2_usb_bus_restore(void)
{
    unsigned mask;
    int ret;
    if (y2_usb_clock_failures) return -EIO;
    if (y2_usb_clock_enabled) return 0;
    ret = clk_enable(y2_usb_bus_clock);
    if (ret) { y2_usb_clock_failures++; return ret; }
    y2_usb_clock_enabled = true;
    if (y2_ccf_usb_read(0x10003018, &mask) || (mask & BIT(10))) {
        y2_usb_clock_failures++; return -EIO;
    }
    y2_usb_clock_restores++;
    return 0;
}
struct y2_usb_mapping { void __iomem *mac, *phy; };
static int y2_usb_recover_write(void *context, unsigned address, unsigned value)
{
    struct y2_usb_mapping *mapping=context;
    switch(address-Y2_USB_MAC_BASE) {
    case 0xa4: writel(value,mapping->mac+0xa4); return readl(mapping->mac+0xa4)==value ? 0 : -EIO;
    case 0x06: case 0x08: writew(value,mapping->mac+address-Y2_USB_MAC_BASE); return 0;
    case 0x0b: case 0x01: case 0x60: writeb(value,mapping->mac+address-Y2_USB_MAC_BASE); return 0;
    }
    switch(address-Y2_USB_PHY_BASE) {
    case 0x1a: case 0x1d: case 0x6d: case 0x68: case 0x69: case 0x6a: case 0x6b: case 0x6e:
        writeb(value,mapping->phy+(address-Y2_USB_PHY_BASE));return 0;
    default:return -EINVAL;
    }
}
static void y2_usb_recover_delay(void *context, unsigned us) { udelay(us); }
static int y2_usb_read(void *context, unsigned address, unsigned width, unsigned *value)
{
    struct y2_usb_mapping *mapping = context;
    void __iomem *reg;
    unsigned i;
    for (i = 0; i < Y2_USB_STATE_COUNT; ++i)
        if (address == y2_usb_registers[i].address &&
            width == y2_usb_registers[i].width) break;
    if (i == Y2_USB_STATE_COUNT) {
        for (i = 0; i < 7; ++i)
            if (width == 1 && address == Y2_USB_PHY_BASE+y2_usb_mode_offsets[i]) break;
        if (i == 7) return -EINVAL;
    }
    reg = address >= Y2_USB_PHY_BASE ? mapping->phy + (address - Y2_USB_PHY_BASE) :
                                     mapping->mac + (address - Y2_USB_MAC_BASE);
    *value = width == 1 ? readb(reg) : readw(reg);
    return 0;
}
static void y2_collect_usb(void)
{
    struct y2_usb_mapping mapping = { 0 };
    struct y2_usb_state_io io = { .context = &mapping, .read = y2_usb_read };
    y2_power.usb.result = -ENODEV;
    if (!y2_usb_state_ready(&y2_power)) return;
    y2_power.usb.result = -EBUSY;
    if (!request_mem_region(Y2_USB_MAC_BASE, Y2_USB_MAC_BYTES, "y2-usb-state")) return;
    if (!request_mem_region(Y2_USB_PHY_BASE, Y2_USB_PHY_BYTES, "y2-usb-state")) goto release_mac;
    mapping.mac = ioremap(Y2_USB_MAC_BASE, Y2_USB_MAC_BYTES);
    mapping.phy = ioremap(Y2_USB_PHY_BASE, Y2_USB_PHY_BYTES);
    y2_power.usb.result = -ENOMEM;
    if (mapping.mac && mapping.phy) {
        y2_usb_state_probe(&io, &y2_power);
        {
            struct y2_recover_io recover={io,y2_usb_recover_write,y2_usb_recover_delay};
            y2_usb_recover(&recover,&y2_power);
            pr_info("Y2USB recover rc=%d written=%u\n",y2_power.wake.result,y2_power.wake.written);
        }
    }
    if (mapping.phy) iounmap(mapping.phy);
    if (mapping.mac) iounmap(mapping.mac);
    release_mem_region(Y2_USB_PHY_BASE, Y2_USB_PHY_BYTES);
release_mac:
    release_mem_region(Y2_USB_MAC_BASE, Y2_USB_MAC_BYTES);
}
static void y2_collect_power(void)
{
    struct y2_usb_clock_io clocks = { .read = y2_clock_read };
    y2_pmic_snapshot(&y2_power.power);
    y2_usb_clock_probe(&clocks, &y2_power.power, &y2_power.clock);
    y2_collect_usb();
}
static ssize_t y2_power_snapshot(struct file *file, char __user *buf,
                                 size_t count, loff_t *pos)
{
    int rc = 0;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (count == sizeof(struct y2_usb_live)) return y2_usb_status(buf);
    if (count != sizeof(y2_power)) return -EINVAL;
    if (mutex_lock_interruptible(&y2_frame_lock)) return -ERESTARTSYS;
    if (copy_to_user(buf, &y2_power, sizeof(y2_power))) rc = -EFAULT;
    mutex_unlock(&y2_frame_lock);
    return rc ? rc : sizeof(y2_power);
}
static const struct file_operations y2_fops = {
    .write = y2_text_write, .read = y2_power_snapshot,
};
#include <linux/platform_device.h>
#include <linux/of_irq.h>
#include <linux/usb/phy.h>
#include "/src/drivers/usb/musb/musb_core.h"
#include "/src/drivers/usb/musb/musb_dma.h"
#include "usb/session.h"
#include "usb/savecurrent.h"
#include "usb/role.h"


static void __iomem *y2_usb_phy;
static struct platform_device *y2_usb_child;
static struct musb *y2_musb;
static struct usb_phy y2_xceiv;
static struct usb_otg y2_otg;
static struct y2_session y2_session;
static struct y2_pwrap_snapshot y2_usb_supply;
static DEFINE_SPINLOCK(y2_usb_failure_lock);
static struct y2_usb_live y2_live = { .magic=Y2_USB_LIVE_MAGIC,.devctl=0x100 };
static bool y2_usb_started, y2_usb_finished;
static bool y2_usb_detached;
static enum usb_role y2_requested_role = USB_ROLE_DEVICE;
static bool y2_usb_pm_held;
static struct power_supply *y2_usb_input;
static unsigned y2_usb_budget_ma;
static DEFINE_MUTEX(y2_usb_lifecycle);
static bool y2_usb_data_source;
static bool y2_usb_dma_disabled;
static bool y2_usb_dma_active;
static unsigned int y2_usb_dma_irqs, y2_usb_dma_errors;
/* Accepted DMA programming or actual PIO FIFO bytes: storm-guard progress. */
static unsigned int y2_usb_progress;
static atomic64_t y2_pio_bytes[2];
/* Called only after actual gadget FIFO movement, under the MUSB lock. Empty
 * interrupts and ZLPs are not invented progress. Other controllers are untouched. */
void y2_musb_pio_progress(struct musb *musb, unsigned bytes, bool transmit);
void y2_musb_pio_progress(struct musb *musb, unsigned bytes, bool transmit)
{
    if (musb != READ_ONCE(y2_musb) || !bytes) return;
    atomic64_add(bytes, &y2_pio_bytes[!!transmit]);
    WRITE_ONCE(y2_usb_progress, y2_usb_progress + 1);
}

/* OUT-endpoint receive diagnostics: counters plus a bounded event ring written
 * by the patched MUSB gadget code (musb_gadget.c). Read-only observation, except
 * rx_late_pio which selects the CPU path for a packet already waiting in the FIFO
 * when its request is queued (default on; harmless when never needed). */
#define Y2_RX_RING 256
static const char *const y2_rx_names[] = { "?", "queue", "rxstate", "late_pio", "dma_prog",
    "pio", "irq_noreq", "dma_busy", "dma_done", "giveback", "nuke", "restart_flush",
    "m1_prog", "m1_end", "m1_kick", "m1_fallback" };
static struct y2_rx_event { u32 us; u16 event, ep, csr; u32 arg; } y2_rx_ring[Y2_RX_RING];
static atomic_t y2_rx_head;
static atomic64_t y2_rx_count[16];
static bool y2_late_pio = true;
/* Receive DMA: 0 off (PIO), 1 Mentor mode 0 (comparison only), 2 multi-packet
 * mode 1 (musb_gadget.c y2_rx_mode1_start); only on endpoints in rx_dma_eps.
 * Default 2 since 1.0 Beta 7.11 (uploads ~10 -> ~30 MB/s, measured 2026-10-17). */
static unsigned y2_rx_dma = 2;
static unsigned y2_rx_dma_eps = 0xfffe;
void y2_musb_rx_event(unsigned event, unsigned ep, unsigned csr, unsigned arg);
void y2_musb_rx_event(unsigned event, unsigned ep, unsigned csr, unsigned arg)
{
    unsigned i = (unsigned)atomic_inc_return(&y2_rx_head) & (Y2_RX_RING - 1);
    y2_rx_ring[i] = (struct y2_rx_event){ .us = (u32)div_u64(ktime_get_ns(), 1000), .event = event,
        .ep = ep, .csr = csr, .arg = arg };
    atomic64_inc(&y2_rx_count[event & 15]);
}
bool y2_musb_late_pio(void);
bool y2_musb_late_pio(void) { return READ_ONCE(y2_late_pio); }
unsigned y2_musb_rx_mode(unsigned ep);
unsigned y2_musb_rx_mode(unsigned ep)
{
    return (READ_ONCE(y2_rx_dma_eps) & BIT(ep)) ? READ_ONCE(y2_rx_dma) : 0;
}

static int __init y2_usb_dma_option(char *value)
{
    /* Boot-time choice only: never change DMA ownership under live requests. */
    y2_usb_dma_disabled = strcmp(value, "on") != 0;
    return 1;
}
__setup("y2.usb_dma=", y2_usb_dma_option);

#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
/* Bulk-OUT DMA selector. Mentor mode-0 receive needs two interrupts per packet
 * and, on this controller, lost a packet that the host had already ACKed when
 * the next host packet followed an IN completion within microseconds. The CPU
 * read of the FIFO has the same one-interrupt-per-packet cost and no such
 * race, so mode 0 is only a run-time comparison (rx_dma=1). The default is
 * rx_dma=2, multi-packet mode 1: one DMA program and completion per request,
 * the CPU only reads the closing short packet. rx_dma=0 maps no OUT request
 * (PIO). IN (device-to-host) transfers keep DMA either way. */
static int y2_dma_is_compatible(struct dma_channel *channel, u16 packet, void *buffer, u32 length);
/* Observe the upstream allocator/programmer without changing its decisions.
 * Bytes below are accepted DMA programming, NOT USB delivery or TCP goodput.
 * Atomic counters keep 64-bit snapshots coherent on this 32-bit platform.
 * Channel ownership follows the existing MUSB lock/lifecycle serialization. */
static struct dma_controller y2_dma_original;
static struct {
    struct dma_channel *channel;
    bool transmit;
    u8 epnum;
} y2_dma_channels[8];
static atomic64_t y2_dma_allocations, y2_dma_alloc_failures, y2_dma_releases;
static atomic64_t y2_dma_programs[2], y2_dma_programmed_bytes[2];
static atomic64_t y2_dma_program_failures, y2_dma_aborts, y2_dma_abort_failures;
static atomic64_t y2_dma_alignment_rejects;
static atomic_t y2_dma_allocated;
static struct dma_channel *y2_dma_alloc(struct dma_controller *controller,
                                      struct musb_hw_ep *ep, u8 transmit)
{
    struct dma_channel *channel = y2_dma_original.channel_alloc(controller, ep, transmit);
    unsigned int i;
    if (!channel) {
        atomic64_inc(&y2_dma_alloc_failures);
        return NULL;
    }
    for (i = 0; i < ARRAY_SIZE(y2_dma_channels); i++) {
        if (!y2_dma_channels[i].channel) {
            y2_dma_channels[i].channel = channel;
            y2_dma_channels[i].transmit = !!transmit;
            y2_dma_channels[i].epnum = ep->epnum;
            break;
        }
    }
    atomic64_inc(&y2_dma_allocations);
    atomic_inc(&y2_dma_allocated);
    return channel;
}

static void y2_dma_release(struct dma_channel *channel)
{
    unsigned int i;
    y2_dma_original.channel_release(channel);
    for (i = 0; i < ARRAY_SIZE(y2_dma_channels); i++) {
        if (y2_dma_channels[i].channel == channel) {
            y2_dma_channels[i].channel = NULL;
            atomic_dec(&y2_dma_allocated);
            break;
        }
    }
    atomic64_inc(&y2_dma_releases);
}

static int y2_dma_program(struct dma_channel *channel, u16 packet, u8 mode,
                         dma_addr_t address, u32 length)
{
    int ret = y2_dma_original.channel_program(channel, packet, mode, address, length);
    unsigned int i;
    if (!ret) {
        atomic64_inc(&y2_dma_program_failures);
        if (address & 3) atomic64_inc(&y2_dma_alignment_rejects);
        return ret;
    }
    WRITE_ONCE(y2_usb_progress, y2_usb_progress + 1);
    for (i = 0; i < ARRAY_SIZE(y2_dma_channels); i++) {
        if (y2_dma_channels[i].channel == channel) {
            unsigned int direction = y2_dma_channels[i].transmit;
            atomic64_inc(&y2_dma_programs[direction]);
            atomic64_add(length, &y2_dma_programmed_bytes[direction]);
            break;
        }
    }
    return ret;
}

static int y2_dma_abort(struct dma_channel *channel)
{
    int ret = y2_dma_original.channel_abort(channel);
    atomic64_inc(&y2_dma_aborts);
    if (ret) atomic64_inc(&y2_dma_abort_failures);
    return ret;
}

static struct dma_controller *y2_musb_dma_init(struct musb *musb, void __iomem *base)
{
    struct dma_controller *dma;
    if (y2_usb_dma_disabled) return NULL;
    dma = musbhs_dma_controller_create_noirq(musb, base);
    if (IS_ERR_OR_NULL(dma)) {
        pr_warn("Y2USB: DMA allocation failed, retaining PIO\n");
        return NULL;
    }
    /* Exact MT6582 stock DMA unmask/ack; status is sampled byte W1C later.
     * Channel enable preflight already ran in y2_musb_init. */
    y2_dma_original = *dma;
    memset(y2_dma_channels, 0, sizeof(y2_dma_channels));
    atomic_set(&y2_dma_allocated, 0);
    dma->channel_alloc = y2_dma_alloc;
    dma->channel_release = y2_dma_release;
    dma->channel_program = y2_dma_program;
    dma->channel_abort = y2_dma_abort;
    dma->is_compatible = y2_dma_is_compatible;
    /* Same gadget quirk as MUSB_G_NO_SKB_RESERVE, selected only after DMA
     * allocation. u_ether's NET_IP_ALIGN=2 otherwise makes every RX buffer
     * fail Inventra's four-byte address check. ARMv7 permits unaligned IP
     * access; its partial checksum routine explicitly aligns the input.
     * y2.usb_dma=off/allocation failure retain the original PIO skb layout. */
    musb->g.quirk_avoids_skb_reserve = 1;
    writel(0xff0000ff, base + 0x200);
    WRITE_ONCE(y2_usb_dma_active, true);
    return dma;
}
static void y2_musb_dma_exit(struct dma_controller *dma)
{
    musbhs_dma_controller_destroy(dma);
    /* Upstream stop may release leftover channels directly. */
    memset(y2_dma_channels, 0, sizeof(y2_dma_channels));
    atomic_set(&y2_dma_allocated, 0);
    WRITE_ONCE(y2_usb_dma_active, false);
}

static int y2_dma_is_compatible(struct dma_channel *channel, u16 packet, void *buffer, u32 length)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(y2_dma_channels); i++)
        if (y2_dma_channels[i].channel == channel)
            return y2_dma_channels[i].transmit || (READ_ONCE(y2_rx_dma) &&
                (READ_ONCE(y2_rx_dma_eps) & BIT(y2_dma_channels[i].epnum)));
    return true;
}
#endif

static void y2_bc11_pm_release(void);
static bool y2_usb_data_permitted(void)
{
#ifdef CONFIG_Y2_POWER
    /* The offline gadget has ACM only, no userspace listener and no ECM.
     * It requests an SDP budget; PMIC charging already works without it. */
    return READ_ONCE(y2_usb_data_source);
#else
    return true;
#endif
}

int y2_usb_charge_allocation(void)
{
    if (READ_ONCE(y2_live.result) || READ_ONCE(y2_usb_finished)) return 0;
    if (!READ_ONCE(y2_usb_child) || READ_ONCE(y2_usb_detached)) return -1;
    return READ_ONCE(y2_usb_budget_ma) * 1000;
}

void y2_usb_source_invalidate(void)
{
    WRITE_ONCE(y2_usb_data_source, false);
}

/* The PHY registers used by BC1.1 sit behind the controller's bus clock. After a
 * cable removal the detached controller autosuspends and gates that clock, so the
 * second and later classifications read back garbage: -EIO, a latched charger
 * SOURCE fault and no reconnect until reboot. Hold a runtime-PM reference of the
 * controller (which restores the clock) across the whole transaction. */
static bool y2_bc11_pm_held;
static void y2_bc11_pm_release(void)
{
    if (!y2_bc11_pm_held) return;
    y2_bc11_pm_held = false;
    if (y2_usb_child) {
        pm_runtime_mark_last_busy(&y2_usb_child->dev);
        pm_runtime_put_autosuspend(&y2_usb_child->dev);
    }
}
int y2_usb_bc11_begin(void)
{
    unsigned value;
    int ret = 0;
    mutex_lock(&y2_usb_lifecycle);
    if (!y2_usb_phy || y2_usb_finished || READ_ONCE(y2_live.result)) ret = -ENODEV;
    else if (y2_musb && !y2_usb_detached) ret = -EAGAIN;
    if (ret) { mutex_unlock(&y2_usb_lifecycle); return ret; }
    if (y2_usb_child) {
        ret = pm_runtime_resume_and_get(&y2_usb_child->dev);
        if (ret < 0) { mutex_unlock(&y2_usb_lifecycle); return ret; }
        y2_bc11_pm_held = true;
    } else {
        ret = y2_usb_bus_restore();
        if (ret) { mutex_unlock(&y2_usb_lifecycle); return ret; }
    }
    /* Actual Y2 Charger_Detect_Init: USBPHYACR6 BC1.1 switch, bit 7. */
    value = readb(y2_usb_phy + 0x1a);
    writeb(value | 0x80, y2_usb_phy + 0x1a);
    if (readb(y2_usb_phy + 0x1a) != (value | 0x80)) {
        writeb(value, y2_usb_phy + 0x1a);
        y2_bc11_pm_release();
        mutex_unlock(&y2_usb_lifecycle);
        return -EIO;
    }
    udelay(50);
    return 0;
}

int y2_usb_bc11_end(bool data_source)
{
    unsigned value = readb(y2_usb_phy + 0x1a) & ~0x80;
    int ret;
    writeb(value, y2_usb_phy + 0x1a);
    udelay(1);
    ret = readb(y2_usb_phy + 0x1a) == value ? 0 : -EIO;
    WRITE_ONCE(y2_usb_data_source, data_source && !ret);
    y2_bc11_pm_release();
    mutex_unlock(&y2_usb_lifecycle);
    return ret;
}
/* USB core calls set_power for configuration, reset, disconnect and bus
 * suspend/resume, sometimes under the MUSB spinlock. Publish only the budget;
 * power_supply's notifier schedules the sleeping charger/regmap owner. */
static int y2_usb_set_power(struct usb_phy *phy, unsigned ma)
{
    WRITE_ONCE(y2_usb_budget_ma, min(ma, 500U));
    if (y2_usb_input) power_supply_changed(y2_usb_input);
    return 0;
}
static enum power_supply_property y2_usb_input_props[] = {
    POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_CURRENT_MAX,
};
static int y2_usb_input_get(struct power_supply *psy, enum power_supply_property p,
                            union power_supply_propval *v)
{
    bool available = !READ_ONCE(y2_live.result) && !READ_ONCE(y2_usb_finished) &&
        !READ_ONCE(y2_usb_detached);
    if (p == POWER_SUPPLY_PROP_CURRENT_MAX)
        v->intval = available ? READ_ONCE(y2_usb_budget_ma) * 1000 : 0;
    else if (p == POWER_SUPPLY_PROP_ONLINE)
        v->intval = available && !!(READ_ONCE(y2_live.chrdet) & 0x20);
    else return -EINVAL;
    return 0;
}
static const struct power_supply_desc y2_usb_input_desc = {
    .name = "y2-usb-input", .type = POWER_SUPPLY_TYPE_USB,
    .properties = y2_usb_input_props, .num_properties = ARRAY_SIZE(y2_usb_input_props),
    .get_property = y2_usb_input_get,
};
static struct y2_usb_irq_guard y2_irq_guard;
static unsigned y2_irq_unexplained, y2_irq_unowned_masked;
static unsigned y2_dma_bus_errors[8];
static DEFINE_RAW_SPINLOCK(y2_fault_lock);
static struct y2_usb_fault y2_fault;
static struct y2_usb_tolerance y2_tolerance;
/* Preserve the first overflow's sampled status before terminal teardown.
 * MT6582 status is W1C; these reads neither acknowledge nor reset it. */
static struct {
    u32 l1_status, l1_mask;
    u16 tx, tx_mask, rx, rx_mask;
    u8 usb, usb_mask, power, devctl;
} y2_irq_fault;
static bool y2_irq_fault_valid;
static void y2_usb_worker(struct work_struct *work);
static DECLARE_DELAYED_WORK(y2_usb_work,y2_usb_worker);
static bool y2_usb_sleeping, y2_usb_monitor_parked;

static void y2_usb_kick(void)
{
    if (READ_ONCE(y2_usb_started) && !READ_ONCE(y2_usb_finished) &&
        !READ_ONCE(y2_usb_sleeping))
        mod_delayed_work(system_freezable_wq, &y2_usb_work, 0);
}
static int y2_usb_presence_changed(struct notifier_block *nb, unsigned long event, void *data)
{
    struct power_supply *supply = data;
    /* The charger owns CHRDET/BC1.1 and publishes only source transitions.
     * Battery sample and gadget-budget notifications are not cable events. */
    if (event == PSY_EVENT_PROP_CHANGED &&
        !strcmp(supply->desc->name, "y2-usb-presence"))
        y2_usb_kick();
    return NOTIFY_OK;
}
static struct notifier_block y2_usb_presence_notifier = { .notifier_call = y2_usb_presence_changed };
static void y2_usb_presence_release(void *unused)
{
    power_supply_unreg_notifier(&y2_usb_presence_notifier);
}

static void y2_usb_phase(unsigned stage)
{
    WRITE_ONCE(y2_live.stage,stage);
    pr_info("Y2USB stage=%u result=%d\n",stage,READ_ONCE(y2_live.result));
}
static void y2_usb_fail(int rc)
{
    if(!READ_ONCE(y2_live.result)) WRITE_ONCE(y2_live.result,rc);
}
/* Freeze the first terminal fault. With registers, the caller holds
 * musb->lock and the controller is runtime-active. Reads only: sampled W1C
 * status is not acknowledged; INDEX is restored after endpoint reads. */
static void y2_usb_fail_at(struct musb *musb,unsigned reason,int rc,bool registers)
{
    struct y2_usb_fault f={.valid=1,.reason=reason,.rc=rc,.ms=jiffies_to_msecs(jiffies),
        .irqs=READ_ONCE(y2_live.irqs),.dma_irqs=READ_ONCE(y2_usb_dma_irqs),
        .max_burst=READ_ONCE(y2_irq_guard.max_burst)};
    bool first=!READ_ONCE(y2_live.result);
    unsigned long flags;
    unsigned i;
    if(musb) f.gadget_state=READ_ONCE(musb->g.state);
    if(musb && registers && first) {
        void __iomem *b=musb->mregs;
        f.l1_status=readl(b+0xa0);f.l1_mask=readl(b+0xa4);
        f.usb=readb(b+MUSB_INTRUSB);f.usb_mask=readb(b+MUSB_INTRUSBE);
        f.tx=readw(b+MUSB_INTRTX);f.tx_mask=readw(b+MUSB_INTRTXE);
        f.rx=readw(b+MUSB_INTRRX);f.rx_mask=readw(b+MUSB_INTRRXE);
        f.power=readb(b+MUSB_POWER);f.devctl=readb(b+MUSB_DEVCTL);
        f.faddr=readb(b+MUSB_FADDR);f.index=readb(b+MUSB_INDEX);
        for(i=0;i<5;i++) {
            writeb(i,b+MUSB_INDEX);
            f.txcsr[i]=readw(b+0x10+MUSB_TXCSR);
            f.rxcsr[i]=readw(b+0x10+MUSB_RXCSR);
            f.rxcount[i]=readw(b+0x10+MUSB_RXCOUNT);
        }
        writeb(f.index,b+MUSB_INDEX);
        f.endpoints=1;
        f.dma_intr=readl(b+0x200);
        for(i=0;i<8;i++) {
            f.dma_cntl[i]=readw(b+0x204+16*i);
            f.dma_addr[i]=readl(b+0x208+16*i);
            f.dma_count[i]=readl(b+0x20c+16*i);
        }
    }
    raw_spin_lock_irqsave(&y2_fault_lock,flags);
    if(!y2_fault.valid) y2_fault=f;
    raw_spin_unlock_irqrestore(&y2_fault_lock,flags);
    if(first) {
        char note[24];
        snprintf(note,sizeof(note),"usb:%s",y2_usb_reason_names[reason]);
        y2_pm_note(note,rc);
    }
    y2_usb_fail(rc);
}
static unsigned y2_session_read(void *context,unsigned offset)
{
    struct musb *musb=context;
    return offset==0x100 ? readb(musb->mregs+MUSB_DEVCTL) : readb(y2_usb_phy+offset);
}
static void y2_session_write(void *context,unsigned offset,unsigned value)
{
    if(WARN_ON_ONCE(offset!=0x6c && offset!=0x6d)) return;
    writeb(value,y2_usb_phy+offset);
}
static struct y2_session_io y2_session_io(struct musb *musb)
{
    return (struct y2_session_io){musb,y2_session_read,y2_session_write,y2_power_delay};
}
static u8 y2_musb_readb(void __iomem *base,u32 offset)
{ return readb(base+offset); }
static u16 y2_musb_readw(void __iomem *base,u32 offset)
{ return readw(base+offset); }
static void y2_musb_writeb(void __iomem *base,u32 offset,u8 value)
{
    /* No SRP/host request, even if the generic state machine requests one. */
    if(offset==MUSB_DEVCTL) value &= ~(MUSB_DEVCTL_SESSION|MUSB_DEVCTL_HR);
    if(offset==MUSB_POWER && (READ_ONCE(y2_live.result) || READ_ONCE(y2_usb_detached)))
        value &= ~MUSB_POWER_SOFTCONN;
    writeb(value,base+offset);
}
static void y2_musb_writew(void __iomem *base,u32 offset,u16 value)
{ writew(value,base+offset); }
static u8 y2_musb_clearb(void __iomem *base,u32 offset)
{
    u8 v=readb(base+offset);
    writeb(v,base+offset); /* FM: sampled W1C, not read-to-clear. */
    return v;
}
static u16 y2_musb_clearw(void __iomem *base,u32 offset)
{
    u16 v=readw(base+offset);
    writew(v,base+offset);
    return v;
}
static void y2_musb_disable(struct musb *musb)
{ writel(0,musb->mregs+0xa4); }

#define Y2_FIFO_ENTRIES 8
static const struct musb_fifo_cfg y2_fifo[Y2_FIFO_ENTRIES];
/* The FIFO layout is the platform's validated table (y2_fifo below, declared
 * after this function): ECM plus ACM or MTP, two bulk pairs and two 16-byte
 * notification endpoints, and a third bulk pair for the SD card's drive. The registers must still hold exactly what the table
 * describes before the pull-up is raised; anything else is a terminal fault. */
static int y2_musb_fifos(struct musb *musb)
{
    void __iomem *b=musb->mregs;
    u8 index=readb(b+MUSB_INDEX);
    unsigned offset=64, i;
    int ok=1;
    for(i=0; i<Y2_FIFO_ENTRIES; i++) {
        const struct musb_fifo_cfg *cfg=&y2_fifo[i];
        unsigned size=cfg->maxpacket, code=0, dpb=cfg->mode==BUF_DOUBLE;
        while((8U<<code)<size) code++;
        writeb(cfg->hw_ep_num,b+MUSB_INDEX);
        if(cfg->style==FIFO_TX)
            ok=ok && readb(b+MUSB_TXFIFOSZ)==(code|(dpb?MUSB_FIFOSZ_DPB:0)) &&
                readw(b+MUSB_TXFIFOADD)==(offset>>3);
        else
            ok=ok && readb(b+MUSB_RXFIFOSZ)==(code|(dpb?MUSB_FIFOSZ_DPB:0)) &&
                readw(b+MUSB_RXFIFOADD)==(offset>>3);
        offset+=size<<dpb;
    }
    writeb(index,b+MUSB_INDEX);
    return ok;
}
static unsigned y2_dma_rearms, y2_dma_unmask_lost;
static u32 y2_dma_intr_before, y2_dma_intr_after;
/* Defect B: re-arm the DMA completion unmask whenever the gate opens again.
 * Called only where the MAC is clocked (enable, restore); see dma-unmask.h. */
static void y2_musb_dma_rearm(struct musb *musb)
{
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
    void __iomem *intr=musb->mregs+Y2_USB_DMA_INTR;
    u32 before;
    if(!musb->dma_controller) return;
    before=readl(intr);
    writel(Y2_USB_DMA_UNMASK_SET,intr);
    WRITE_ONCE(y2_dma_intr_before,before);
    WRITE_ONCE(y2_dma_intr_after,readl(intr));
    if(y2_usb_dma_unmask_lost(before)) WRITE_ONCE(y2_dma_unmask_lost,y2_dma_unmask_lost+1);
    WRITE_ONCE(y2_dma_rearms,y2_dma_rearms+1);
#endif
}
static void y2_musb_enable(struct musb *musb)
{
    if(!y2_musb_fifos(musb)) y2_usb_fail_at(musb,Y2_USB_REASON_FIFO_LAYOUT,-EIO,false);
    if(!READ_ONCE(y2_live.result)) y2_musb_dma_rearm(musb);
    /* Gate before SOFTCONN; ID/role interrupts remain masked. */
    writel(READ_ONCE(y2_live.result) ? 0 :
        (musb->dma_controller ? 15 : 7),musb->mregs+0xa4);
}
static irqreturn_t y2_musb_interrupt(int irq,void *context)
{
    struct musb *musb=context;
    unsigned long flags;
    u32 pending;
    irqreturn_t rc=IRQ_NONE;
    /* Bound a stuck interrupt even when no core status bit explains it:
     * only interrupts without new DMA programming count as a storm. */
    ++y2_live.irqs;
    if(y2_usb_irq_storm(&y2_irq_guard,jiffies,READ_ONCE(y2_usb_progress))) {
        y2_irq_fault.l1_status = readl(musb->mregs + 0xa0);
        y2_irq_fault.l1_mask = readl(musb->mregs + 0xa4);
        y2_irq_fault.tx = readw(musb->mregs + MUSB_INTRTX);
        y2_irq_fault.tx_mask = readw(musb->mregs + MUSB_INTRTXE);
        y2_irq_fault.rx = readw(musb->mregs + MUSB_INTRRX);
        y2_irq_fault.rx_mask = readw(musb->mregs + MUSB_INTRRXE);
        y2_irq_fault.usb = readb(musb->mregs + MUSB_INTRUSB);
        y2_irq_fault.usb_mask = readb(musb->mregs + MUSB_INTRUSBE);
        y2_irq_fault.power = readb(musb->mregs + MUSB_POWER);
        y2_irq_fault.devctl = readb(musb->mregs + MUSB_DEVCTL);
        smp_store_release(&y2_irq_fault_valid, true);
        spin_lock_irqsave(&musb->lock,flags);
        y2_usb_fail_at(musb,Y2_USB_REASON_IRQ_OVERFLOW,-EOVERFLOW,true);
        writel(0,musb->mregs+0xa4);
        spin_unlock_irqrestore(&musb->lock,flags);
        disable_irq_nosync(irq);
        dev_err(musb->controller,
            "Y2USB IRQ overflow: l1=%x/%x usb=%x/%x tx=%x/%x rx=%x/%x power=%x devctl=%x\n",
            y2_irq_fault.l1_status, y2_irq_fault.l1_mask,
            y2_irq_fault.usb, y2_irq_fault.usb_mask,
            y2_irq_fault.tx, y2_irq_fault.tx_mask,
            y2_irq_fault.rx, y2_irq_fault.rx_mask,
            y2_irq_fault.power, y2_irq_fault.devctl);
        return IRQ_HANDLED;
    }
    spin_lock_irqsave(&musb->lock,flags);
    {
        unsigned status=readl(musb->mregs+0xa0), mask=readl(musb->mregs+0xa4);
        unsigned unowned=y2_usb_l1_unowned_pending(status,mask);
        /* A PHY level condition we do not service (see l1.h): mask it at the
         * source instead of letting it repeat until the storm guard latches. */
        if(unowned) {
            writel(y2_usb_l1_mask_after(mask,unowned),musb->mregs+0xa4);
            if(!y2_irq_unowned_masked++)
                dev_warn(musb->controller,"Y2USB masked unowned L1 interrupt %x (status=%x mask=%x)\n",
                    unowned,status,mask);
            mask=y2_usb_l1_mask_after(mask,unowned);
            rc=IRQ_HANDLED;
        }
        pending=status&mask;
    }
    if(!(pending & 15)) ++y2_irq_unexplained;
    if(pending & 7) {
        musb->int_usb=y2_musb_clearb(musb->mregs,MUSB_INTRUSB) &
            readb(musb->mregs+MUSB_INTRUSBE);
        musb->int_tx=y2_musb_clearw(musb->mregs,MUSB_INTRTX) &
            readw(musb->mregs+MUSB_INTRTXE);
        musb->int_rx=y2_musb_clearw(musb->mregs,MUSB_INTRRX) &
            readw(musb->mregs+MUSB_INTRRXE);
        y2_live.events |= musb->int_usb;
        /* No host/SRP/OTG handling in this peripheral-only board. */
        musb->int_usb &= MUSB_INTR_SUSPEND|MUSB_INTR_RESUME|MUSB_INTR_RESET|MUSB_INTR_DISCONNECT;
        if(musb->int_usb & MUSB_INTR_RESET) {
            writeb(0,musb->mregs+MUSB_INDEX);
            writeb(0,musb->mregs+MUSB_FADDR);
        }
        if(musb->int_usb || musb->int_tx || musb->int_rx) rc=musb_interrupt(musb);
        else rc=IRQ_HANDLED; /* owned sampled status was acknowledged */
    }
    spin_unlock_irqrestore(&musb->lock,flags);
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
    /* The upstream DMA handler takes musb->lock itself. */
    if ((pending & BIT(3)) && musb->dma_controller) {
        unsigned int channel;
        ++y2_usb_dma_irqs;
        if (dma_controller_irq(irq, musb->dma_controller) == IRQ_HANDLED)
            rc = IRQ_HANDLED;
        spin_lock_irqsave(&musb->lock, flags);
        for (channel = 0; channel < 8; channel++) {
            if (readw(musb->mregs + 0x204 + 16 * channel) & BIT(8)) {
                ++y2_usb_dma_errors;
                ++y2_dma_bus_errors[channel];
                y2_usb_fail_at(musb, Y2_USB_REASON_DMA_BUS_ERROR, -EIO, true);
                writel(0, musb->mregs + 0xa4);
                /* Existing worker performs orderly gadget/DMA teardown.
                 * PIO is available on the next boot, never halfway through
                 * a request whose transfer outcome is now uncertain. */
                break;
            }
        }
        spin_unlock_irqrestore(&musb->lock, flags);
    }
#endif
    return rc;
}
static int y2_set_peripheral(struct usb_otg *otg,struct usb_gadget *gadget)
{ otg->gadget=gadget;return 0; }
static int y2_phy_init(struct usb_phy *phy)
{ return READ_ONCE(y2_live.result); }
static int y2_musb_mode(struct musb *musb,u8 mode)
{ return mode==MUSB_PERIPHERAL ? 0 : -EOPNOTSUPP; }

static int y2_musb_init(struct musb *musb)
{
    struct y2_usb_mapping mapping={musb->mregs,y2_usb_phy};
    struct y2_usb_state_io io={&mapping,y2_usb_read};
    struct y2_platform_snapshot fresh=y2_power;
    struct y2_usb_clock_io clocks={.read=y2_clock_read};
    struct y2_session_io session=y2_session_io(musb);
    unsigned i,value;
    int rc=-ENODEV;
    y2_usb_phase(Y2_USB_PREFLIGHT);
    fresh.power=y2_usb_supply;
    y2_usb_clock_probe(&clocks,&fresh.power,&fresh.clock);
    y2_usb_state_probe(&io,&fresh);
    pr_info("Y2USB fresh power=%d/%x CHR=%04x clock=%d/%x USB=%d/%x\n",
        fresh.power.result,fresh.power.valid,fresh.power.chrdet,
        fresh.clock.result,fresh.clock.valid,fresh.usb.result,fresh.usb.valid);
    /* Re-normalize digital device state at registration as the cable may have
     * changed since probe. Same driver and recovery sequence for every boot. */
    { struct y2_recover_io recover={io,y2_usb_recover_write,y2_usb_recover_delay};
      y2_usb_recover(&recover,&fresh);
      if(fresh.wake.result) {rc=fresh.wake.result;goto fail;}
      y2_power.wake=fresh.wake; }
    for(i=0;i<7;++i) {
        value=readb(y2_usb_phy+y2_usb_mode_offsets[i]);
        if(value!=y2_power.wake.controls[i]) goto fail;
    }
    /* Claim the idle controller. No active inherited DMA is reset or reused. */
    writel(0,musb->mregs+0xa4);
    writeb(0,musb->mregs+MUSB_INTRUSBE);
    writew(0,musb->mregs+MUSB_INTRTXE);
    writew(0,musb->mregs+MUSB_INTRRXE);
    writeb(0,musb->mregs+MUSB_POWER);
    writeb(0,musb->mregs+MUSB_DEVCTL);
    for(i=0;i<8;++i) if(readw(musb->mregs+0x204+16*i)&1) goto fail;
    writeb(0,musb->mregs+MUSB_INDEX);
    if(!(readb(musb->mregs+0x1f)&MUSB_CONFIGDATA_DYNFIFO)) goto fail;
    y2_usb_phase(Y2_USB_SESSION);
    rc=y2_session_start(&session,&y2_session);
    WRITE_ONCE(y2_live.devctl,y2_session.devctl);
    if(rc) goto fail;
    for(i=0;i<7;++i) {
        value=readb(y2_usb_phy+y2_usb_mode_offsets[i]);
        pr_info("Y2USB PHY%02x saved=%02x session=%02x\n",
            y2_usb_mode_offsets[i],y2_power.wake.controls[i],value);
        if(value!=y2_power.wake.controls[i]) {rc=-EIO;goto fail;}
    }
    y2_xceiv=(struct usb_phy){.dev=musb->controller,.label="Y2 integrated USB2 PHY",
        .type=USB_PHY_TYPE_USB2,.otg=&y2_otg,.init=y2_phy_init,.last_event=USB_EVENT_VBUS,
        .set_power=y2_usb_set_power};
    y2_otg=(struct usb_otg){.usb_phy=&y2_xceiv,.set_peripheral=y2_set_peripheral};
    ATOMIC_INIT_NOTIFIER_HEAD(&y2_xceiv.notifier);
    musb->xceiv=&y2_xceiv;musb->is_host=false;musb->isr=y2_musb_interrupt;
    rc = y2_ccf_usb_claim();
    if (rc) goto fail;
    y2_musb=musb;
    y2_usb_phase(Y2_USB_REGISTER);
    return 0;
fail:
    y2_usb_fail_at(musb,Y2_USB_REASON_INIT,rc,false);
    y2_session_end(&session,&y2_session);
    return rc;
}
static int y2_musb_exit(struct musb *musb)
{
    struct y2_session_io session=y2_session_io(musb);
    writel(0,musb->mregs+0xa4);
    writeb(readb(musb->mregs+MUSB_POWER)&~MUSB_POWER_SOFTCONN,musb->mregs+MUSB_POWER);
    y2_session_end(&session,&y2_session);
    y2_musb=NULL;
    return 0;
}
/* System sleep deliberately disconnects this recovery gadget. Completing
 * endpoint requests through the gadget owner aborts DMA before context save;
 * resume re-enumerates ECM/ACM instead of reviving stale endpoint transfers. */
static bool y2_pm_disconnect;
static bool y2_pm_system_saved;
bool y2_usb_idle_ok(void)
{
    return !READ_ONCE(y2_usb_clock_failures) && !READ_ONCE(y2_live.result);
}
/* Called by generic runtime PM after its complete endpoint context save.
 * Explicit role-none/cable detach has drained requests through the gadget
 * owner. Any DMA, FIFO, session or IRQ activity remains a genuine blocker. */
int y2_musb_runtime_gate(struct musb *musb)
{
    unsigned i;
    unsigned long flags;
    int ret = 0;
    if (musb != READ_ONCE(y2_musb)) return 0;
    spin_lock_irqsave(&musb->lock, flags);
    if (!READ_ONCE(y2_usb_detached) || readl(musb->mregs + 0xa4) ||
        (readb(musb->mregs + MUSB_POWER) & MUSB_POWER_SOFTCONN) ||
        (readb(musb->mregs + MUSB_DEVCTL) & MUSB_DEVCTL_SESSION)) {
        ret = -EBUSY; goto out;
    }
    for (i = 0; i < 8; i++)
        if (readw(musb->mregs + 0x204 + i * 16) & 1) { ret = -EBUSY; goto out; }
    for (i = 0; i < musb->config->num_eps; i++)
        if ((musb->context.index_regs[i].txcsr & (MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY)) ||
            (musb->context.index_regs[i].rxcsr & (MUSB_RXCSR_RXPKTRDY | MUSB_RXCSR_FIFOFULL))) {
            ret = -EBUSY; goto out;
        }
    ret = y2_usb_bus_gate();
out:
    spin_unlock_irqrestore(&musb->lock, flags);
    return ret;
}
int y2_musb_runtime_clock(struct musb *musb)
{
    if (musb != READ_ONCE(y2_musb)) return 0;
    return y2_usb_bus_restore();
}
static unsigned y2_pm_suspends, y2_pm_restores, y2_pm_stale;
static unsigned y2_pm_l1_mask;
static void y2_musb_clear_stale(struct musb *musb)
{
	void __iomem *base = musb->mregs;
	u8 usb = readb(base + MUSB_INTRUSB);
	u16 tx = readw(base + MUSB_INTRTX), rx = readw(base + MUSB_INTRRX);
	/* Exact Y2 sampled W1C; never write an invented all-ones clear mask. */
	writeb(usb, base + MUSB_INTRUSB);
	writew(tx, base + MUSB_INTRTX);
	writew(rx, base + MUSB_INTRRX);
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
	if (musb->dma_controller) {
		u8 pending = readb(base + 0x200);
		writeb(pending, base + 0x200);
		if (pending) y2_pm_stale++;
	}
#endif
	if (usb || tx || rx) y2_pm_stale++;
	y2_irq_guard.tick = jiffies;
	y2_irq_guard.burst = 0;
	y2_irq_guard.jiffy = 0;
	dsb(sy);
}
int y2_musb_system_quiesce(struct musb *musb)
{
	unsigned long flags;
	unsigned i;
	int ret = 0;
	if (musb != READ_ONCE(y2_musb)) return 0;
	spin_lock_irqsave(&musb->lock, flags);
	y2_pm_disconnect = !!(readb(musb->mregs + MUSB_POWER) & MUSB_POWER_SOFTCONN);
	writeb(readb(musb->mregs + MUSB_POWER) & ~MUSB_POWER_SOFTCONN, musb->mregs + MUSB_POWER);
	y2_musb_disconnect(musb);
	for (i = 0; i < 8; i++) {
		/* Gadget disconnect must have retired every channel. Refuse sleep
		 * while a DMA enable remains; do not reset a live DMA buffer. */
		if (readw(musb->mregs + 0x204 + i * 16) & BIT(0)) ret = -EBUSY;
	}
	if (!ret) { y2_musb_clear_stale(musb); y2_pm_suspends++; }
	else if (y2_pm_disconnect) writeb(readb(musb->mregs + MUSB_POWER) |
		MUSB_POWER_SOFTCONN, musb->mregs + MUSB_POWER);
	spin_unlock_irqrestore(&musb->lock, flags);
	return ret;
}
void y2_musb_system_saved(struct musb *musb)
{
	if (musb != READ_ONCE(y2_musb)) return;
	/* Status/FADDR/DMA are intentionally not resurrected by context restore. */
	y2_pm_system_saved = true;
	if (y2_pm_disconnect) musb->context.power |= MUSB_POWER_SOFTCONN;
}
void y2_musb_before_restore(struct musb *musb)
{
	unsigned long flags;
	if (musb != READ_ONCE(y2_musb)) return;
	spin_lock_irqsave(&musb->lock, flags);
	y2_pm_l1_mask = y2_usb_l1_restore_mask(readl(musb->mregs + 0xa4));
	writel(0, musb->mregs + 0xa4);
	writeb(0, musb->mregs + MUSB_INTRUSBE);
	writew(0, musb->mregs + MUSB_INTRTXE);
	writew(0, musb->mregs + MUSB_INTRRXE);
	/* Runtime resume can carry a valid endpoint/DMA completion. Only a
	 * completed system disconnect proves that sampled status is stale. */
	if (y2_pm_system_saved) y2_musb_clear_stale(musb);
	y2_pm_restores++;
	spin_unlock_irqrestore(&musb->lock, flags);
}
void y2_musb_after_restore(struct musb *musb)
{
	unsigned long flags;
	if (musb != READ_ONCE(y2_musb)) return;
	spin_lock_irqsave(&musb->lock, flags);
	/* Runtime resume has no platform_enable callback. Return its exact gate
	 * only after endpoint/IRQ context is valid; never revive a terminal fault.
	 * System suspend saved a zero gate and enables it through its own hook. */
	if (!READ_ONCE(y2_live.result)) y2_musb_dma_rearm(musb);
	writel(READ_ONCE(y2_live.result) ? 0 : y2_pm_l1_mask, musb->mregs + 0xa4);
	y2_pm_system_saved = false;
	dsb(sy);
	spin_unlock_irqrestore(&musb->lock, flags);
}

static const struct musb_platform_ops y2_musb_ops={
    .quirks=MUSB_INDEXED_EP | MUSB_PRESERVE_SESSION |
        (IS_ENABLED(CONFIG_USB_INVENTRA_DMA) ? MUSB_DMA_INVENTRA : 0),
    .init=y2_musb_init,.exit=y2_musb_exit,
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
    .dma_init=y2_musb_dma_init,.dma_exit=y2_musb_dma_exit,
#endif
    .enable=y2_musb_enable,.disable=y2_musb_disable,.set_mode=y2_musb_mode,
    .readb=y2_musb_readb,.writeb=y2_musb_writeb,.clearb=y2_musb_clearb,
    .readw=y2_musb_readw,.writew=y2_musb_writew,.clearw=y2_musb_clearw,
};
/* Bulk FIFOs are double buffered: with a single 512-byte buffer a host OUT packet
 * is NAKed until the previous one has been read, and the host's retry cadence
 * (not the CPU) limited device receive to about 7 MB/s while the CPU idled.
 * Endpoint 5 is the SD card's drive (mass storage next to MTP and ECM; test
 * build 289 had no endpoint for it and the gadget never bound).
 * Every IN FIFO can carry bulk (test build 291): f_ecm's and f_mass_storage's
 * full-speed bulk descriptors leave wMaxPacketSize 0, so epautoconf takes the
 * first free IN endpoint whatever its FIFO and keeps that limit in the static
 * descriptor for the rest of the boot. Booting with the drive on, ECM's bulk IN
 * landed on endpoint 4's 16-byte FIFO, its alt setting could not be enabled and
 * the host's cdc_ether failed with -32 (EPIPE) until the next boot. The vendor
 * declares 16 endpoints; 7744 of the controller's 8192 bytes of FIFO RAM are
 * used. */
static const struct musb_fifo_cfg y2_fifo[Y2_FIFO_ENTRIES]={
    MUSB_EP_FIFO_DOUBLE(1,FIFO_TX,512),MUSB_EP_FIFO_DOUBLE(1,FIFO_RX,512),
    MUSB_EP_FIFO_SINGLE(2,FIFO_TX,512),
    MUSB_EP_FIFO_DOUBLE(3,FIFO_TX,512),MUSB_EP_FIFO_DOUBLE(3,FIFO_RX,512),
    MUSB_EP_FIFO_DOUBLE(4,FIFO_TX,512),
    MUSB_EP_FIFO_DOUBLE(5,FIFO_TX,512),MUSB_EP_FIFO_DOUBLE(5,FIFO_RX,512),
};
static const struct musb_hdrc_config y2_musb_config={
    .fifo_cfg=y2_fifo,.fifo_cfg_size=ARRAY_SIZE(y2_fifo),.multipoint=true,
    .num_eps=6,.ram_bits=11,.maximum_speed=USB_SPEED_HIGH,
};
static const struct musb_hdrc_platform_data y2_musb_data={
    .mode=MUSB_PERIPHERAL,.config=&y2_musb_config,.platform_ops=&y2_musb_ops,
};
/* One reference spans a live USB session. The polling worker and PHY session
 * transitions must not race MUSB's runtime save/restore of endpoint state.
 * Release after detach so absence can idle; system suspend still uses the
 * ordinary MUSB PM callbacks. This replaces the POWER-02 userspace `on` pin. */
static int y2_usb_runtime_get(void)
{
    int ret;
    if (READ_ONCE(y2_usb_clock_failures)) return -EIO;
    if (y2_usb_pm_held) return 0;
    ret = pm_runtime_resume_and_get(&y2_usb_child->dev);
    if (ret < 0) return ret;
    y2_usb_pm_held = true;
    return 0;
}
static void y2_usb_runtime_put(void)
{
    if (!y2_usb_pm_held) return;
    y2_usb_pm_held = false;
    pm_runtime_mark_last_busy(&y2_usb_child->dev);
    pm_runtime_put_autosuspend(&y2_usb_child->dev);
}
static int y2_usb_register(void)
{
    struct device_node *np=of_find_compatible_node(NULL,NULL,"innioasis,y2-usb");
    struct resource resources[2]={
        {.start=Y2_USB_MAC_BASE,.end=Y2_USB_MAC_BASE+Y2_USB_MAC_BYTES-1,.flags=IORESOURCE_MEM},
        {.name="mc",.flags=IORESOURCE_IRQ},
    };
    struct platform_device_info info={.name="musb-hdrc",.id=PLATFORM_DEVID_AUTO,
        .parent=y2_usb_parent,
        .dma_mask=DMA_BIT_MASK(32),
        .res=resources,.num_res=2,.data=&y2_musb_data,.size_data=sizeof(y2_musb_data)};
    int irq, ret;
    if(!np) return -ENODEV;
    irq=of_irq_get(np,0);
    of_node_put(np);
    if(irq<=0) return irq ? irq : -ENODEV;
    resources[1].start=resources[1].end=irq;
    ret = y2_usb_bus_restore();
    if (ret) return ret;
    y2_usb_child=platform_device_register_full(&info);
    if(IS_ERR(y2_usb_child)) {int rc=PTR_ERR(y2_usb_child);y2_usb_child=NULL;return rc;}
    if(!y2_usb_child->dev.driver || !y2_musb) return -ENODEV;
    if (READ_ONCE(y2_live.result)) return READ_ONCE(y2_live.result);
    return y2_usb_runtime_get();
}
static void y2_usb_finish(void)
{
    unsigned long flags;
    y2_usb_finished=true;
    y2_usb_set_power(NULL,0);
    if(y2_musb && !y2_usb_runtime_get()) {
        spin_lock_irqsave(&y2_musb->lock,flags);
        writel(0,y2_musb->mregs+0xa4);
        writeb(readb(y2_musb->mregs+MUSB_POWER)&~MUSB_POWER_SOFTCONN,y2_musb->mregs+MUSB_POWER);
        if(!y2_usb_detached) {
            /* Return every queued gadget request and stop the controller,
             * exactly like a cable removal (see y2_usb_detach()). */
            WRITE_ONCE(y2_usb_detached,true);
            y2_musb_disconnect(y2_musb);
            musb_stop(y2_musb);
        }
        spin_unlock_irqrestore(&y2_musb->lock,flags);
    }
    WRITE_ONCE(y2_live.configured,0);
    /* Tell PID1 to close ttyGS0 before the controller is parked. */
    if(!READ_ONCE(y2_live.result)) y2_usb_phase(Y2_USB_STOPPED);
    /* A stopped controller is parked, never unregistered. Unregistering frees
     * struct musb and with it the gadget device that the configfs ECM netdev
     * (usb0) keeps as dev.parent without a reference; the next netlink query of
     * usb0 then reads freed memory (POWER-FINAL-05 overnight: strlen(NULL) in
     * rtnl_fill_ifinfo on the first `ip` run after the 01:34 USB stop). A parked
     * controller is in the proven cable-removed state: detached, IRQs masked,
     * SOFTCONN off, bus clock gated by runtime PM. */
    if(y2_usb_child)
        y2_usb_runtime_put();
    else if(y2_usb_phy) {iounmap(y2_usb_phy);y2_usb_phy=NULL;
        release_mem_region(Y2_USB_PHY_BASE,Y2_USB_PHY_BYTES);}
    pr_info("Y2USB stopped stage=%u result=%d IRQ=%u events=%02x\n",
        y2_live.stage,y2_live.result,y2_live.irqs,y2_live.events);
}
/* The controller remains registered: no gadget-unregister wait on PID1's tty.
 * Upstream musb_g_disconnect requires the lock and invokes endpoint teardown.
 * The write callback blocks delayed gadget_work from restoring the pullup. */
static void y2_usb_detach(void)
{
    struct y2_session_io session=y2_session_io(y2_musb);
    unsigned long flags;
    WRITE_ONCE(y2_usb_detached,true);
    WRITE_ONCE(y2_live.configured,0);
    y2_usb_phase(Y2_USB_DETACHED);
    spin_lock_irqsave(&y2_musb->lock,flags);
    writel(0,y2_musb->mregs+0xa4);
    writeb(readb(y2_musb->mregs+MUSB_POWER)&~MUSB_POWER_SOFTCONN,y2_musb->mregs+MUSB_POWER);
    y2_musb_disconnect(y2_musb);
    musb_stop(y2_musb);
    spin_unlock_irqrestore(&y2_musb->lock,flags);
    y2_session_end(&session,&y2_session);
    WRITE_ONCE(y2_live.devctl,readb(y2_musb->mregs+MUSB_DEVCTL));
    y2_usb_runtime_put();
    pr_info("Y2USB detached; PID1 continues; persistent reconnect enabled\n");
}
static int y2_usb_reconnect(bool *wrote)
{
    struct y2_usb_clock_io clocks={.read=y2_clock_read};
    struct y2_platform_snapshot fresh=y2_power;
    struct y2_session_io session=y2_session_io(y2_musb);
    unsigned long flags;
    unsigned i;
    int rc;
    rc = y2_usb_runtime_get();
    if (rc) return rc;
    fresh.power=y2_usb_supply;
    y2_usb_clock_probe(&clocks,&fresh.power,&fresh.clock);
    if(!y2_usb_state_ready(&fresh) || !(fresh.power.chrdet&0x20)) return -ENODEV;
    if(readb(y2_usb_phy+0x6c)!=y2_session.before_c ||
       readb(y2_usb_phy+0x6d)!=y2_session.before_d ||
       (readb(y2_musb->mregs+MUSB_DEVCTL)&0x87)!=0x80) return -ENODEV;
    for(i=0;i<7;++i)
        if(readb(y2_usb_phy+y2_usb_mode_offsets[i])!=y2_power.wake.controls[i]) return -EIO;
    for(i=0;i<7;++i)
        if(i!=4 && i!=5 && readb(y2_usb_phy+0x68+i)!=y2_power.wake.after[i]) return -EIO;
    for(i=0;i<8;++i) if(readw(y2_musb->mregs+0x204+16*i)&1) return -ENODEV;
    *wrote=true; /* every earlier refusal is write-free and may be retried */
    rc=y2_session_start(&session,&y2_session);
    if(rc) return rc; /* terminal teardown restores any partially forced inputs */
    spin_lock_irqsave(&y2_musb->lock,flags);
    /* Start rechecks the retained FIFO layout; stale status is sampled W1C. */
    y2_musb_clearb(y2_musb->mregs,MUSB_INTRUSB);
    y2_musb_clearw(y2_musb->mregs,MUSB_INTRTX);
    y2_musb_clearw(y2_musb->mregs,MUSB_INTRRX);
    y2_musb_peripheral(y2_musb); /* never a host after any earlier disconnect (role.h) */
    musb_start(y2_musb);
    if(!READ_ONCE(y2_live.result)) {
        WRITE_ONCE(y2_usb_detached,false);
        if(y2_musb->softconnect)
            y2_musb_writeb(y2_musb->mregs,MUSB_POWER,
                readb(y2_musb->mregs+MUSB_POWER)|MUSB_POWER_SOFTCONN);
    }
    spin_unlock_irqrestore(&y2_musb->lock,flags);
    if(READ_ONCE(y2_live.result)) return READ_ONCE(y2_live.result);
    y2_usb_phase(Y2_USB_READY);
    pr_info("Y2USB reconnect armed; host reset/configuration required\n");
    return 0;
}
static void y2_usb_worker(struct work_struct *work)
{
    struct y2_pwrap_snapshot power;
    unsigned long flags;
    bool wrote=false, poll=true;
    int rc;
    mutex_lock(&y2_usb_lifecycle);
    WRITE_ONCE(y2_usb_monitor_parked, false);
    if(y2_usb_finished) goto out;
    if(READ_ONCE(y2_live.result)) goto done;
    y2_pmic_snapshot(&power);
    ++y2_live.polls;
    if(power.result || power.valid!=7 || !(power.vusb&0x8000)) {
        spin_lock(&y2_usb_failure_lock);
        y2_live.power_failure=power;
        spin_unlock(&y2_usb_failure_lock);
        /* One failed PMIC/PWRAP observation is not a lost supply: keep the
         * session and resample; only a persistent failure is terminal. */
        if(!y2_usb_monitor_terminal(&y2_tolerance,0)) goto again;
        y2_live.chrdet=0x10000; /* visibly invalid, not cached absence */
        if(y2_musb && y2_usb_pm_held && !y2_usb_detached) {
            spin_lock_irqsave(&y2_musb->lock,flags);
            y2_usb_fail_at(y2_musb,Y2_USB_REASON_SUPPLY_MONITOR,power.result ? power.result : -ENODEV,true);
            spin_unlock_irqrestore(&y2_musb->lock,flags);
        } else
            y2_usb_fail_at(y2_musb,Y2_USB_REASON_SUPPLY_MONITOR,power.result ? power.result : -ENODEV,false);
        goto done;
    }
    y2_usb_monitor_terminal(&y2_tolerance,1);
    WRITE_ONCE(y2_live.chrdet,power.chrdet);
    y2_usb_supply=power;
    /* A verified absent cable needs no private 250 ms timer. CHRDET and
     * completed BC1.1 classification wake this worker through the charger.
     * Unknown/fault samples and every attached session keep bounded polling. */
    poll = !!(power.chrdet & 0x20);
    if (!(power.chrdet & 0x20)) y2_usb_source_invalidate();
    if(!y2_usb_child && y2_requested_role == USB_ROLE_DEVICE && (power.chrdet&0x20) && y2_usb_data_permitted()) {
        y2_usb_phase(Y2_USB_PREFLIGHT);
        rc=y2_usb_register();
        if(rc) {y2_usb_fail_at(NULL,Y2_USB_REASON_REGISTER,rc,false);goto done;}
        y2_usb_phase(Y2_USB_READY);
    }
    if(y2_musb) {
        if(y2_requested_role != USB_ROLE_DEVICE || !(power.chrdet&0x20) || !y2_usb_data_permitted()) {
            if(!y2_usb_detached) {
                y2_usb_detach();
            }
            goto again;
        }
        if(y2_usb_detached) {
            rc=y2_usb_reconnect(&wrote);
            /* A write-free preflight refusal (VBUS/PHY still settling after a
             * droop) is retried for a bounded time; a session failure is not. */
            if(y2_usb_reconnect_terminal(&y2_tolerance,rc,wrote)) {
                y2_usb_fail_at(y2_musb,Y2_USB_REASON_RECONNECT,rc,false);
                goto done;
            }
            if(rc) goto again;
        }
        WRITE_ONCE(y2_live.devctl,readb(y2_musb->mregs+MUSB_DEVCTL));
        WRITE_ONCE(y2_live.configured,READ_ONCE(y2_musb->g.state)==USB_STATE_CONFIGURED);
        if(y2_live.configured && y2_live.stage!=Y2_USB_CONFIGURED) y2_usb_phase(Y2_USB_CONFIGURED);
    }
again:
    /* Recovery at probe checked DMA idle, masked interrupts and disconnected
     * the inherited session. Until first registration, only BC1.1 can touch
     * this hardware, under this same mutex. No child exists to autosuspend it.
     * Gate after observation/classification even on a battery-only cold boot;
     * BC1.1/registration restore the clock before their first register access. */
    if (!y2_usb_child && y2_usb_phy && y2_usb_clock_enabled) {
        rc = y2_usb_bus_gate();
        if (rc) {
            y2_usb_fail_at(NULL,Y2_USB_REASON_PREFLIGHT,rc,false);
            goto done;
        }
    }
    WRITE_ONCE(y2_usb_monitor_parked, !poll);
    if (poll && !READ_ONCE(y2_usb_sleeping))
        queue_delayed_work(system_freezable_wq,&y2_usb_work,msecs_to_jiffies(250));
    goto out;
done:
    y2_usb_finish();
out:
    mutex_unlock(&y2_usb_lifecycle);
}
static void y2_usb_begin(void)
{
    int ret;
    if(y2_usb_started) return;
    y2_usb_started=true;
    y2_usb_phase(Y2_USB_PREFLIGHT);
    if(!y2_usb_state_ready(&y2_power) || y2_power.wake.result || !y2_power.wake.written ||
       y2_power.wake.after_valid!=0xfff) {
        y2_usb_fail_at(NULL,Y2_USB_REASON_PREFLIGHT,-ENODEV,false);return;
    }
    if(!request_mem_region(Y2_USB_PHY_BASE,Y2_USB_PHY_BYTES,"y2-usb-phy")) {
        y2_usb_fail_at(NULL,Y2_USB_REASON_PHY_REGION,-EBUSY,false);y2_usb_finish();return;
    }
    y2_usb_phy=ioremap(Y2_USB_PHY_BASE,Y2_USB_PHY_BYTES);
    if(!y2_usb_phy) {release_mem_region(Y2_USB_PHY_BASE,Y2_USB_PHY_BYTES);
        y2_usb_fail_at(NULL,Y2_USB_REASON_PHY_REGION,-ENOMEM,false);y2_usb_finish();return;}
    /* Recovery above proved idle DMA, masked IRQs and disconnected the loader.
     * Transfer its protected CCF ownership before a childless worker can gate
     * the clock. Waiting for MUSB init leaves inherited=true, so clk_disable
     * intentionally does nothing and gate readback terminally fails USB/BC1.1. */
    ret = y2_ccf_usb_claim();
    if (ret) {y2_usb_fail_at(NULL,Y2_USB_REASON_PREFLIGHT,ret,false);y2_usb_finish();return;}
    y2_usb_phase(Y2_USB_ATTACH);
    queue_delayed_work(system_freezable_wq,&y2_usb_work,msecs_to_jiffies(250));
}
static ssize_t y2_usb_status(char __user *buf)
{
    struct y2_usb_live s={.magic=Y2_USB_LIVE_MAGIC,
        .result=READ_ONCE(y2_live.result),.stage=READ_ONCE(y2_live.stage),
        .polls=READ_ONCE(y2_live.polls),.chrdet=READ_ONCE(y2_live.chrdet),
        .devctl=READ_ONCE(y2_live.devctl),.irqs=READ_ONCE(y2_live.irqs),
        .events=READ_ONCE(y2_live.events),.configured=READ_ONCE(y2_live.configured)};
    spin_lock(&y2_usb_failure_lock);
    s.power_failure=y2_live.power_failure;
    spin_unlock(&y2_usb_failure_lock);
    return copy_to_user(buf,&s,sizeof(s)) ? -EFAULT : sizeof(s);
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    unsigned i; ssize_t n;
    n = sysfs_emit(buf, "stage=%u error=%d configured=%u polls=%u chrdet=%x irqs=%u events=%x\n",
        READ_ONCE(y2_live.stage), READ_ONCE(y2_live.result), READ_ONCE(y2_live.configured),
        READ_ONCE(y2_live.polls), READ_ONCE(y2_live.chrdet), READ_ONCE(y2_live.irqs), READ_ONCE(y2_live.events));
    n += sysfs_emit_at(buf, n, "pm_suspends=%u pm_restores=%u pm_stale=%u\n", y2_pm_suspends, y2_pm_restores, y2_pm_stale);
    n += sysfs_emit_at(buf, n, "monitor_parked=%u cable_events=charger_presence\n",
        READ_ONCE(y2_usb_monitor_parked));
    n += sysfs_emit_at(buf, n, "bus_clock_enabled=%u bus_clock_gates=%u bus_clock_restores=%u bus_clock_failures=%u\n",
        READ_ONCE(y2_usb_clock_enabled), y2_usb_clock_gates, y2_usb_clock_restores, y2_usb_clock_failures);
    n += sysfs_emit_at(buf, n, "recovery=%d writes=%u power=%d clock=%d\n",
        y2_power.wake.result, y2_power.wake.written, y2_power.power.result, y2_power.clock.result);
    n += sysfs_emit_at(buf, n, "transfer=%s dma_irqs=%u dma_errors=%u dma_boot_disabled=%u\n",
        READ_ONCE(y2_usb_dma_active) ? "inventra_dma" : "pio",
        READ_ONCE(y2_usb_dma_irqs), READ_ONCE(y2_usb_dma_errors), y2_usb_dma_disabled);
    n += sysfs_emit_at(buf, n, "pio_rx_bytes=%lld pio_tx_bytes=%lld\n",
        atomic64_read(&y2_pio_bytes[0]), atomic64_read(&y2_pio_bytes[1]));
#if IS_ENABLED(CONFIG_USB_INVENTRA_DMA)
    n += sysfs_emit_at(buf, n,
        "dma_allocations=%lld dma_alloc_failures=%lld dma_releases=%lld dma_allocated=%d\n",
        atomic64_read(&y2_dma_allocations), atomic64_read(&y2_dma_alloc_failures),
        atomic64_read(&y2_dma_releases), atomic_read(&y2_dma_allocated));
    n += sysfs_emit_at(buf, n,
        "dma_rx_programs=%lld dma_rx_programmed_bytes=%lld dma_tx_programs=%lld dma_tx_programmed_bytes=%lld\n",
        atomic64_read(&y2_dma_programs[0]), atomic64_read(&y2_dma_programmed_bytes[0]),
        atomic64_read(&y2_dma_programs[1]), atomic64_read(&y2_dma_programmed_bytes[1]));
    n += sysfs_emit_at(buf, n,
        "dma_program_failures=%lld dma_aborts=%lld dma_abort_failures=%lld\n",
        atomic64_read(&y2_dma_program_failures), atomic64_read(&y2_dma_aborts),
        atomic64_read(&y2_dma_abort_failures));
    n += sysfs_emit_at(buf, n, "dma_alignment_rejects=%lld\n",
        atomic64_read(&y2_dma_alignment_rejects));
    n += sysfs_emit_at(buf, n, "dma_unmask_rearms=%u dma_unmask_lost=%u dma_intr_before=%08x dma_intr_after=%08x\n",
        READ_ONCE(y2_dma_rearms), READ_ONCE(y2_dma_unmask_lost),
        READ_ONCE(y2_dma_intr_before), READ_ONCE(y2_dma_intr_after));
#endif
    n += sysfs_emit_at(buf, n,
        "irq_max_burst=%u irq_burst_limit=%u irq_unexplained=%u irq_unowned_masked=%u dma_bus_errors=%u,%u,%u,%u,%u,%u,%u,%u\n",
        READ_ONCE(y2_irq_guard.max_burst), Y2_USB_IRQ_BURST_LIMIT, READ_ONCE(y2_irq_unexplained), READ_ONCE(y2_irq_unowned_masked),
        y2_dma_bus_errors[0], y2_dma_bus_errors[1], y2_dma_bus_errors[2], y2_dma_bus_errors[3],
        y2_dma_bus_errors[4], y2_dma_bus_errors[5], y2_dma_bus_errors[6], y2_dma_bus_errors[7]);
    n += sysfs_emit_at(buf, n, "irq_max_jiffy=%u irq_jiffy_limit=%u irq_progress=%u\n",
        READ_ONCE(y2_irq_guard.max_jiffy), Y2_USB_IRQ_JIFFY_LIMIT, READ_ONCE(y2_usb_progress));
    n += sysfs_emit_at(buf, n,
        "monitor_transients=%u monitor_failures=%u reconnect_retries=%u reconnect_failures=%u detached=%u runtime_held=%u runtime_status=%d\n",
        y2_tolerance.monitor_transients, y2_tolerance.monitor_failures,
        y2_tolerance.reconnect_retries, y2_tolerance.reconnect_failures,
        READ_ONCE(y2_usb_detached), y2_usb_pm_held,
        y2_usb_child ? (int)y2_usb_child->dev.power.runtime_status : -1);
    {
        struct y2_usb_fault f;
        unsigned long flags;
        raw_spin_lock_irqsave(&y2_fault_lock, flags);
        f = y2_fault;
        raw_spin_unlock_irqrestore(&y2_fault_lock, flags);
        if (f.valid) {
            n += sysfs_emit_at(buf, n,
                "fault_reason=%s fault_rc=%d fault_ms=%u gadget_state=%u irqs=%u dma_irqs=%u max_burst=%u registers=%u\n",
                y2_usb_reason_names[f.reason < Y2_USB_REASON_COUNT ? f.reason : 0], f.rc, f.ms,
                f.gadget_state, f.irqs, f.dma_irqs, f.max_burst, f.endpoints);
            if (f.endpoints) {
                n += sysfs_emit_at(buf, n,
                    "fault_l1=%x/%x usb=%x/%x tx=%x/%x rx=%x/%x power=%x devctl=%x faddr=%x index=%x dma_intr=%08x\n",
                    f.l1_status, f.l1_mask, f.usb, f.usb_mask, f.tx, f.tx_mask,
                    f.rx, f.rx_mask, f.power, f.devctl, f.faddr, f.index, f.dma_intr);
                for (i = 0; i < 5; i++)
                    n += sysfs_emit_at(buf, n, "fault_ep%u txcsr=%x rxcsr=%x rxcount=%u\n",
                        i, f.txcsr[i], f.rxcsr[i], f.rxcount[i]);
                for (i = 0; i < 8; i++)
                    n += sysfs_emit_at(buf, n, "fault_dma%u cntl=%x addr=%x count=%x\n",
                        i, f.dma_cntl[i], f.dma_addr[i], f.dma_count[i]);
            }
        }
    }
    if (smp_load_acquire(&y2_irq_fault_valid))
        n += sysfs_emit_at(buf, n,
            "irq_overflow_l1=%x/%x usb=%x/%x tx=%x/%x rx=%x/%x power=%x devctl=%x\n",
            y2_irq_fault.l1_status, y2_irq_fault.l1_mask,
            y2_irq_fault.usb, y2_irq_fault.usb_mask,
            y2_irq_fault.tx, y2_irq_fault.tx_mask,
            y2_irq_fault.rx, y2_irq_fault.rx_mask,
            y2_irq_fault.power, y2_irq_fault.devctl);
    for (i=0; i<Y2_USB_STATE_COUNT; i++)
        n += sysfs_emit_at(buf,n,"initial_%08x=%x valid=%u\n",y2_usb_registers[i].address,
            y2_power.usb.values[i],!!(y2_power.usb.valid & (1U<<i)));
    return n;
}
static DEVICE_ATTR_RO(status);
static ssize_t rxdiag_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    unsigned i, head = (unsigned)atomic_read(&y2_rx_head);
    ssize_t n = 0;
    n += sysfs_emit_at(buf, n, "late_pio=%u rx_dma=%u rx_dma_eps=%x", READ_ONCE(y2_late_pio),
        READ_ONCE(y2_rx_dma), READ_ONCE(y2_rx_dma_eps));
    for (i = 1; i < ARRAY_SIZE(y2_rx_names); i++)
        n += sysfs_emit_at(buf, n, " %s=%lld", y2_rx_names[i], atomic64_read(&y2_rx_count[i]));
    n += sysfs_emit_at(buf, n, "\n");
    /* Newest events last; us is a wrapping 32-bit microsecond clock. */
    for (i = 0; i < 40; i++) {
        struct y2_rx_event e = y2_rx_ring[(head - 39 + i) & (Y2_RX_RING - 1)];
        if (!e.event) continue;
        n += sysfs_emit_at(buf, n, "%u %s ep%u csr=%04x arg=%x\n", e.us,
            e.event < ARRAY_SIZE(y2_rx_names) ? y2_rx_names[e.event] : "?", e.ep, e.csr, e.arg);
    }
    return n;
}
static DEVICE_ATTR_RO(rxdiag);
static ssize_t rx_late_pio_show(struct device *dev, struct device_attribute *attr, char *buf)
{ return sysfs_emit(buf, "%u\n", READ_ONCE(y2_late_pio)); }
static ssize_t rx_late_pio_store(struct device *dev, struct device_attribute *attr,
                                 const char *buf, size_t count)
{
    bool value;
    if (kstrtobool(buf, &value)) return -EINVAL;
    WRITE_ONCE(y2_late_pio, value);
    return count;
}
static DEVICE_ATTR_RW(rx_late_pio);
static ssize_t rx_dma_show(struct device *dev, struct device_attribute *attr, char *buf)
{ return sysfs_emit(buf, "%u\n", READ_ONCE(y2_rx_dma)); }
static ssize_t rx_dma_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    unsigned value;
    if (kstrtouint(buf, 0, &value) || value > 2) return -EINVAL;
    /* Applies to requests queued afterwards; a request already mapped finishes as is. */
    WRITE_ONCE(y2_rx_dma, value);
    return count;
}
static DEVICE_ATTR_RW(rx_dma);
static ssize_t rx_dma_eps_show(struct device *dev, struct device_attribute *attr, char *buf)
{ return sysfs_emit(buf, "%#x\n", READ_ONCE(y2_rx_dma_eps)); }
static ssize_t rx_dma_eps_store(struct device *dev, struct device_attribute *attr,
                                const char *buf, size_t count)
{
    unsigned value;
    if (kstrtouint(buf, 0, &value) || value > 0xffff) return -EINVAL;
    WRITE_ONCE(y2_rx_dma_eps, value);
    return count;
}
static DEVICE_ATTR_RW(rx_dma_eps);
/* POWER-FINAL-13 PHY save-current switch and counters (callbacks below). */
static bool y2_phy_savecurrent_enabled = true;
static unsigned y2_phy_saves, y2_phy_restores, y2_phy_mismatches, y2_phy_skips;
static const char *y2_phy_skip = "none";
static ssize_t phy_savecurrent_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sysfs_emit(buf, "enabled=%u saves=%u restores=%u mismatches=%u skips=%u last_skip=%s\n",
        READ_ONCE(y2_phy_savecurrent_enabled), y2_phy_saves, y2_phy_restores,
        y2_phy_mismatches, y2_phy_skips, y2_phy_skip);
}
static ssize_t phy_savecurrent_store(struct device *dev, struct device_attribute *attr,
                                     const char *buf, size_t count)
{
    bool value;
    if (kstrtobool(buf, &value)) return -EINVAL;
    WRITE_ONCE(y2_phy_savecurrent_enabled, value);
    return count;
}
static DEVICE_ATTR_RW(phy_savecurrent);
static struct attribute *y2_usb_attrs[] = { &dev_attr_status.attr, &dev_attr_rxdiag.attr,
    &dev_attr_rx_late_pio.attr, &dev_attr_rx_dma.attr, &dev_attr_rx_dma_eps.attr,
    &dev_attr_phy_savecurrent.attr, NULL };
ATTRIBUTE_GROUPS(y2_usb);
static int y2_role_set(struct usb_role_switch *sw, enum usb_role role)
{
    /* Host core/classes are compiled. This is the electrical boundary:
     * there is no verified board VBUS provider or connector ID routing.
     * No host session or VBUS register is written on a rejected request. */
    if (role == USB_ROLE_HOST) return -EACCES;
    if (role != USB_ROLE_DEVICE && role != USB_ROLE_NONE) return -EINVAL;
    mutex_lock(&y2_usb_lifecycle);
    if (READ_ONCE(y2_live.result)) {
        mutex_unlock(&y2_usb_lifecycle);
        return -EIO;
    }
    WRITE_ONCE(y2_requested_role, role);
    if (role == USB_ROLE_NONE && y2_musb && !y2_usb_detached)
        y2_usb_detach();
    mutex_unlock(&y2_usb_lifecycle);
    y2_usb_kick();
    return 0;
}
static enum usb_role y2_role_get(struct usb_role_switch *sw)
{
    return READ_ONCE(y2_requested_role);
}
static void y2_role_release(void *sw) { usb_role_switch_unregister(sw); }
static int y2_usb_probe(struct platform_device *pdev)
{
    int ret;
    struct power_supply_config input_cfg = {
        .fwnode = dev_fwnode(&pdev->dev),
        /* This is the gadget's software current-budget publisher. MUSB calls
         * set_power during system suspend, so its notification must not abort
         * the wakeup_count handshake. Physical cable wake belongs to the
         * charger CHRDET IRQ and y2-usb-presence, not this synthetic supply.
         * All budget notifications and charger safety checks remain active. */
        .no_wakeup_source = true,
    };
    dev_t dev=MKDEV(Y2_TEXT_MAJOR,0);
    /* Providers may bind later. A missing provider is not a permanent boot failure. */
    y2_pmic_snapshot(&y2_power.power);
    if (y2_power.power.result) return y2_power.power.result;
    if (y2_power.power.valid != 7) return -EIO;
    y2_usb_bus_clock = devm_clk_get(&pdev->dev, "usb");
    if (IS_ERR(y2_usb_bus_clock)) return PTR_ERR(y2_usb_bus_clock);
    ret = clk_prepare_enable(y2_usb_bus_clock);
    if (ret) return ret;
    y2_usb_clock_enabled = true;
    ret = devm_add_action_or_reset(&pdev->dev, y2_usb_clock_release, NULL);
    if (ret) return ret;
    y2_usb_input=devm_power_supply_register(&pdev->dev,&y2_usb_input_desc,&input_cfg);
    if(IS_ERR(y2_usb_input)) {ret=PTR_ERR(y2_usb_input);y2_usb_input=NULL;return ret;}
    ret = power_supply_reg_notifier(&y2_usb_presence_notifier);
    if (ret) return ret;
    ret = devm_add_action_or_reset(&pdev->dev, y2_usb_presence_release, NULL);
    if (ret) return ret;
    ret=register_chrdev_region(dev,1,"y2diag");
    if(ret) return ret;
    cdev_init(&y2_cdev,&y2_fops);
    ret=cdev_add(&y2_cdev,dev,1);
    if(ret) { unregister_chrdev_region(dev,1); return ret; }
    y2_collect_power();
    y2_usb_parent = &pdev->dev;
    y2_usb_begin();
    if (IS_ENABLED(CONFIG_USB_ROLE_SWITCH)) {
        struct usb_role_switch_desc role = {
            .name = "y2-usb", .set = y2_role_set, .get = y2_role_get,
            .allow_userspace_control = true,
        };
        struct usb_role_switch *sw = usb_role_switch_register(&pdev->dev, &role);
        /* Loss of the optional role interface must not lose recovery USB. */
        if (IS_ERR(sw)) dev_warn(&pdev->dev, "role interface unavailable: %ld\n", PTR_ERR(sw));
        else devm_add_action_or_reset(&pdev->dev, y2_role_release, sw);
    }
    dev_info(&pdev->dev,"peripheral USB platform initialized; status is observational\n");
    return 0;
}
static const struct of_device_id y2_usb_match[] = {
    { .compatible = "innioasis,y2-usb" }, { }
};
static int y2_usb_prepare(struct device *dev)
{
    int ret = 0;
    /* Stop PHY/register polling before the MUSB child starts saving state. */
    WRITE_ONCE(y2_usb_sleeping, true);
    cancel_delayed_work_sync(&y2_usb_work);
    mutex_lock(&y2_usb_lifecycle);
    if (!y2_usb_child && y2_usb_phy && !y2_usb_finished && !y2_live.result)
        ret = y2_usb_bus_gate();
    mutex_unlock(&y2_usb_lifecycle);
    if (ret) {
        WRITE_ONCE(y2_usb_sleeping, false);
        y2_usb_kick();
    }
    return ret;
}
static void y2_usb_complete(struct device *dev)
{
    WRITE_ONCE(y2_usb_sleeping, false);
    y2_usb_kick();
}
/* POWER-FINAL-13: stock usb_phy_savecurrent() across system sleep
 * (kernel/usb/savecurrent.h). Parent noirq callbacks run after the MUSB child
 * has finished its system suspend and before it resumes. Only with no cable
 * and no live session; every touched PHY byte is restored exactly on wake. */
static bool y2_phy_saved_valid, y2_phy_gate_after;
static unsigned char y2_phy_saved[Y2_PHY_SAVE_REGS];
static unsigned y2_phy_io_read(void *context, unsigned offset) { return readb(y2_usb_phy + offset); }
static void y2_phy_io_write(void *context, unsigned offset, unsigned value) { writeb(value, y2_usb_phy + offset); }
static void y2_phy_io_delay(void *context, unsigned us) { udelay(us); }
static const struct y2_phy_io y2_phy_io = {
    .read = y2_phy_io_read, .write = y2_phy_io_write, .delay = y2_phy_io_delay,
};
static int y2_usb_suspend_noirq(struct device *dev)
{
    struct y2_pwrap_snapshot power;
    y2_phy_saved_valid = false;
    if (!READ_ONCE(y2_phy_savecurrent_enabled)) { y2_phy_skip = "disabled"; goto skip; }
    if (!y2_usb_phy || y2_usb_finished || READ_ONCE(y2_live.result)) { y2_phy_skip = "usb_stopped"; goto skip; }
    if (y2_usb_child && !READ_ONCE(y2_usb_detached)) { y2_phy_skip = "session"; goto skip; }
    y2_pmic_snapshot(&power);
    if (power.result || power.valid != 7 || (power.chrdet & 0x20)) { y2_phy_skip = "cable_or_unknown"; goto skip; }
    y2_phy_gate_after = !y2_usb_clock_enabled;
    if (y2_usb_bus_restore()) { y2_phy_skip = "bus_clock"; goto skip; }
    y2_phy_save(&y2_phy_io, y2_phy_saved);
    y2_phy_savecurrent(&y2_phy_io);
    y2_phy_saved_valid = true;
    y2_phy_saves++;
    if (y2_phy_gate_after) y2_usb_bus_gate();
    return 0;
skip:
    y2_phy_skips++;
    return 0;
}
static int y2_usb_resume_noirq(struct device *dev)
{
    unsigned bad;
    if (!y2_phy_saved_valid) return 0;
    y2_phy_saved_valid = false;
    if (y2_usb_bus_restore()) { y2_phy_mismatches++; return 0; }
    bad = y2_phy_restore(&y2_phy_io, y2_phy_saved);
    if (bad) bad = y2_phy_restore(&y2_phy_io, y2_phy_saved);
    if (bad) {
        y2_phy_mismatches++;
        pr_err("Y2USB PHY savecurrent restore: %u byte(s) differ\n", bad);
    } else
        y2_phy_restores++;
    if (y2_phy_gate_after) y2_usb_bus_gate();
    return 0;
}
static const struct dev_pm_ops y2_usb_pm = {
    .prepare = y2_usb_prepare, .complete = y2_usb_complete,
    .suspend_noirq = y2_usb_suspend_noirq, .resume_noirq = y2_usb_resume_noirq,
};
static struct platform_driver y2_usb_driver = {
    .probe = y2_usb_probe,
    .driver = { .name = "y2-usb", .of_match_table = y2_usb_match,
                .dev_groups = y2_usb_groups, .pm = pm_sleep_ptr(&y2_usb_pm), .suppress_bind_attrs = true },
};
builtin_platform_driver(y2_usb_driver);
