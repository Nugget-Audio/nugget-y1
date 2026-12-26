/*
 * nugget_raw_gadget.c - Standalone Linux 3.4.5 ARMv7 backport of USB Raw Gadget
 *                       (/dev/raw-gadget) for MediaTek MT6572 (Innioasis Y1).
 *
 * Unbinds the stock android_usb gadget driver from mtk_musb when userspace
 * issues USB_RAW_IOCTL_RUN, binds directly to mtk_musb via
 * usb_gadget_probe_driver(), and forwards EP0 SETUP/IO and bulk/int endpoint
 * transfers directly between the USB host and userspace (vPod usb_bridge.c).
 *
 * All kernel struct offsets verified against stock MT6572 Linux 3.4.5
 * (kernel_mtk.bin + mtk_fm_drv.ko).
 */

#include <stdint.h>
#include <stddef.h>

/* ---- Linux 3.4.5 errno / GFP / ioctl constants ---- */
#define EPERM        1
#define ENOENT       2
#define EINTR        4
#define EIO          5
#define ENXIO        6
#define ENOMEM      12
#define EFAULT      14
#define EBUSY       16
#define ENODEV      19
#define EINVAL      22
#define ESHUTDOWN  108
#define ECONNRESET 104

#define GFP_KERNEL 0x000000D0U
#define GFP_ATOMIC 0x00000020U
#define MISC_DYNAMIC_MINOR 255
#define TASK_NORMAL 3

/* ---- Verified MT6572 3.4.5 kernel offsets (from usb_gadget_probe_driver @ 0xc0395e00) ---- */
#define MUSB_OFF_LOCK          0x104U        /* &mtk_musb->lock */
#define MUSB_OFF_ENDPOINTS     0x180U        /* mtk_musb->endpoints[0] (stride 0xd0) */
#define MUSB_HW_EP_STRIDE      0xd0U         /* sizeof(struct musb_hw_ep) */
#define MUSB_OFF_SOFTCONNECT   0x8d9U        /* mtk_musb->softconnect (bit 5 = 0x20) */
#define MUSB_OFF_GADGET        0x8e8U        /* &mtk_musb->g */
#define MUSB_OFF_DEV_DRIVER    0x958U        /* mtk_musb->g.dev.driver */
#define MUSB_OFF_GADGET_DRIVER 0x9f8U        /* mtk_musb->gadget_driver */
#define MUSB_EP_OFF_DESC       0x40U         /* musb_ep->desc (checked at musb_gadget_enable+0x6c) */
#define FILE_OFF_PRIVATE_DATA  0x80U         /* file->private_data */

/* ---- Verified Linux 3.4.5 kernel primitives ---- */
struct list_head {
    struct list_head *next;
    struct list_head *prev;
};

/* Verified from __init_waitqueue_head (0xc0064fd4): 8-byte spinlock + list_head */
typedef struct {
    uint32_t raw[2];
} spinlock_345;

typedef struct {
    spinlock_345     lock;
    struct list_head task_list;
} wait_queue_head_345;

/* Verified from complete (0xc006d338): done + 16-byte wait_queue_head */
struct completion_345 {
    unsigned int        done;
    wait_queue_head_345 wait;
};

/* Verified from __mutex_init (0xc006839c): 24 bytes */
struct mutex_345 {
    int              count;
    spinlock_345     wait_lock;
    struct list_head wait_list;
    void            *owner;
};

/* Exported kernel functions */
extern int printk(const char *fmt, ...);
extern unsigned long kallsyms_lookup_name(const char *name);
extern void *__kmalloc(size_t size, unsigned int flags);
extern void kfree(const void *ptr);
extern unsigned long __copy_from_user(void *to, const void *from, unsigned long n);
extern unsigned long __copy_to_user(void *to, const void *from, unsigned long n);
extern void __init_waitqueue_head(wait_queue_head_345 *q, const char *name, void *key);
extern void __mutex_init(struct mutex_345 *lock, const char *name, void *key);
extern void mutex_lock(struct mutex_345 *lock);
extern void mutex_unlock(struct mutex_345 *lock);
extern unsigned long _raw_spin_lock_irqsave(spinlock_345 *lock);
extern void _raw_spin_unlock_irqrestore(spinlock_345 *lock, unsigned long flags);
extern int wait_for_completion_interruptible(struct completion_345 *x);
extern void complete(struct completion_345 *x);
extern int misc_register(void *misc);
extern int misc_deregister(void *misc);
extern int usb_gadget_probe_driver(void *driver, int (*bind)(void *gadget));
extern int usb_gadget_unregister_driver(void *driver);

static void *k_memset(void *s, int c, size_t n)
{
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

static void *k_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static size_t k_strlen(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void *kzalloc_local(size_t sz, unsigned int flags)
{
    void *p = __kmalloc(sz, flags);
    if (p)
        k_memset(p, 0, sz);
    return p;
}

static void init_completion_local(struct completion_345 *c)
{
    c->done = 0;
    __init_waitqueue_head(&c->wait, "rg_c", NULL);
}

/* ---- Standard Linux 3.4.5 USB Gadget structs ---- */
struct usb_ctrlrequest_345 {
    uint8_t  bRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

struct usb_endpoint_descriptor_345 {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
    uint8_t  bRefresh;
    uint8_t  bSynchAddress;
} __attribute__((packed));

struct usb_ep_345;
struct usb_request_345;
struct usb_gadget_345;

struct usb_request_345 {
    void             *buf;
    unsigned          length;
    uint32_t          dma;
    void             *sg;
    unsigned          num_sgs;
    unsigned          num_mapped_sgs;
    unsigned          flags; /* stream_id:16, no_interrupt:1, zero:1, short_not_ok:1 */
    void            (*complete)(struct usb_ep_345 *ep, struct usb_request_345 *req);
    void             *context;
    struct list_head  list;
    int               status;
    unsigned          actual;
};

struct usb_ep_ops_345 {
    int                    (*enable)(struct usb_ep_345 *ep, const struct usb_endpoint_descriptor_345 *desc);
    int                    (*disable)(struct usb_ep_345 *ep);
    struct usb_request_345 *(*alloc_request)(struct usb_ep_345 *ep, unsigned int gfp_flags);
    void                   (*free_request)(struct usb_ep_345 *ep, struct usb_request_345 *req);
    int                    (*queue)(struct usb_ep_345 *ep, struct usb_request_345 *req, unsigned int gfp_flags);
    int                    (*dequeue)(struct usb_ep_345 *ep, struct usb_request_345 *req);
    int                    (*set_halt)(struct usb_ep_345 *ep, int value);
    int                    (*set_wedge)(struct usb_ep_345 *ep);
    int                    (*fifo_status)(struct usb_ep_345 *ep);
    void                   (*fifo_flush)(struct usb_ep_345 *ep);
};

struct usb_ep_345 {
    void                              *driver_data;
    const char                        *name;
    const struct usb_ep_ops_345       *ops;
    struct list_head                   ep_list;
    uint32_t                           maxpacket_word; /* maxpacket:16 */
    const struct usb_endpoint_descriptor_345 *desc;
};

struct usb_gadget_ops_345 {
    int (*get_frame)(struct usb_gadget_345 *);
    int (*wakeup)(struct usb_gadget_345 *);
    int (*set_selfpowered)(struct usb_gadget_345 *, int is_selfpowered);
    int (*vbus_session)(struct usb_gadget_345 *, int is_active);
    int (*vbus_draw)(struct usb_gadget_345 *, unsigned mA);
    int (*pullup)(struct usb_gadget_345 *, int is_on);
    int (*ioctl)(struct usb_gadget_345 *, unsigned code, unsigned long param);
};

struct usb_gadget_345 {
    const struct usb_gadget_ops_345 *ops;
    struct usb_ep_345               *ep0;
    struct list_head                 ep_list;
    int                              speed;
    int                              max_speed;
    uint32_t                         flags;
    const char                      *name;
};

/* Verified from usb_gadget_probe_driver (0xc0395e00):
 * +0x00 function, +0x04 max_speed, +0x08 unbind, +0x0c setup,
 * +0x10 disconnect, +0x14 suspend, +0x18 resume, +0x1c device_driver (padded) */
struct usb_gadget_driver_345 {
    char *function;
    int   max_speed;
    void (*unbind)(struct usb_gadget_345 *);
    int  (*setup)(struct usb_gadget_345 *, const struct usb_ctrlrequest_345 *);
    void (*disconnect)(struct usb_gadget_345 *);
    void (*suspend)(struct usb_gadget_345 *);
    void (*resume)(struct usb_gadget_345 *);
    const char *driver_name; /* device_driver.name at +0x1c */
    uint8_t     driver_pad[64];
};

/* ---- UAPI /dev/raw-gadget definitions (matches firmware/runner/raw_gadget.h) ---- */
#define UDC_NAME_LENGTH_MAX 128
#define USB_RAW_EPS_NUM_MAX 30
#define USB_RAW_EP_NAME_MAX 16
#define USB_RAW_EP_ADDR_ANY 0xffU
#define USB_RAW_IO_FLAGS_ZERO 0x0001U

#define USB_RAW_EVENT_CONNECT    1U
#define USB_RAW_EVENT_CONTROL    2U
#define USB_RAW_EVENT_SUSPEND    3U
#define USB_RAW_EVENT_RESUME     4U
#define USB_RAW_EVENT_RESET      5U
#define USB_RAW_EVENT_DISCONNECT 6U

struct usb_raw_init {
    uint8_t driver_name[UDC_NAME_LENGTH_MAX];
    uint8_t device_name[UDC_NAME_LENGTH_MAX];
    uint8_t speed;
};

struct usb_raw_event_hdr {
    uint32_t type;
    uint32_t length;
};

struct usb_raw_ep_io_hdr {
    uint16_t ep;
    uint16_t flags;
    uint32_t length;
};

struct usb_raw_ep_caps {
    uint32_t bits; /* type_control:1, iso:1, bulk:1, int:1, dir_in:1, dir_out:1 */
};

struct usb_raw_ep_limits {
    uint16_t maxpacket_limit;
    uint16_t max_streams;
    uint32_t reserved;
};

struct usb_raw_ep_info {
    uint8_t                  name[USB_RAW_EP_NAME_MAX];
    uint32_t                 addr;
    struct usb_raw_ep_caps   caps;
    struct usb_raw_ep_limits limits;
};

struct usb_raw_eps_info {
    struct usb_raw_ep_info eps[USB_RAW_EPS_NUM_MAX];
};

/* Linux ARM _IO/_IOR/_IOW/_IOWR encoding */
#define IOC_NR(cmd)   ((cmd) & 0xFFU)
#define IOC_TYPE(cmd) (((cmd) >> 8) & 0xFFU)

/* ---- Raw Gadget device state ---- */
#define MAX_EVENTS 64
#define MAX_IO_LEN (64U * 1024U)

struct raw_event_slot {
    uint32_t type;
    uint32_t length;
    uint8_t  data[8];
};

struct raw_ep {
    struct usb_ep_345                 *ep;
    struct usb_request_345            *req;
    struct usb_endpoint_descriptor_345 desc;
    struct usb_raw_ep_info             info;
    struct completion_345              done;
    int                                enabled;
    int                                busy;
    int                                status;
    unsigned                           actual;
};

struct raw_dev {
    spinlock_345                 lock;
    struct mutex_345             io_lock;
    int                          state; /* 0=open, 1=init, 2=bound, 3=closed */
    uint8_t                      speed;
    struct usb_gadget_345       *gadget;
    struct usb_request_345      *ep0_req;
    struct completion_345        ep0_done;
    int                          ep0_status;
    unsigned                     ep0_actual;
    int                          ep0_pending;
    int                          reset_sent;

    struct raw_event_slot        ev_ring[MAX_EVENTS];
    unsigned                     ev_head;
    unsigned                     ev_tail;
    struct completion_345        ev_ready;

    struct raw_ep                eps[USB_RAW_EPS_NUM_MAX];
    int                          eps_num;

    struct usb_gadget_driver_345 drv;
};

static struct raw_dev *g_active_dev;
static void **g_mtk_musb_ptr;
static void **g_ep_in_list;
static void **g_ep_out_list;
static void  *g_saved_ep_in[9];
static void  *g_saved_ep_out[9];
static int    g_ep_lists_saved;
static struct usb_gadget_driver_345 *g_saved_drv;
static void *g_saved_dev_drv;

/* Dynamically resolve MT6572's ep_in_list[9] (+0x00) and ep_out_list[9] (+0x24)
 * from map_hw_log_ep()'s movw r2 / movt r2 pair (zero hardcoded VAs). */
static void resolve_mtk_ep_lists(void)
{
    if (g_ep_in_list)
        return;
    unsigned long va = kallsyms_lookup_name("map_hw_log_ep");
    if (!va)
        return;
    const uint32_t *insns = (const uint32_t *)va;
    for (int i = 0; i < 128; i++) {
        uint32_t w0 = insns[i];
        uint32_t w1 = insns[i + 1];
        /* Match ARM: movw r2, #imm16 (0xe30x2xxx) + movt r2, #imm16 (0xe34x2xxx) */
        if ((w0 & 0xFFF0F000U) == 0xE3002000U && (w1 & 0xFFF0F000U) == 0xE3402000U) {
            uint32_t lo = ((w0 >> 4) & 0xF000U) | (w0 & 0x0FFFU);
            uint32_t hi = ((w1 >> 4) & 0xF000U) | (w1 & 0x0FFFU);
            unsigned long base = ((unsigned long)hi << 16) | (unsigned long)lo;
            if (base >= 0xC0000000UL) {
                g_ep_in_list = (void **)base;
                g_ep_out_list = (void **)(base + 0x24U);
                printk("<6>[nugget_raw_gadget] resolved ep_in_list=%p ep_out_list=%p\n",
                       g_ep_in_list, g_ep_out_list);
                return;
            }
        }
    }
}

/* Dynamically resolve &mtk_musb from usb_gadget_probe_driver()'s literal pool
 * (ldr r3, [pc, #imm12] near entry) so no kernel VA is hardcoded. */
static void **resolve_mtk_musb_ptr(void)
{
    unsigned long probe_va = kallsyms_lookup_name("usb_gadget_probe_driver");
    if (!probe_va)
        return NULL;
    const uint32_t *insns = (const uint32_t *)probe_va;
    for (int i = 0; i < 16; i++) {
        uint32_t w = insns[i];
        /* Match ARM: ldr r3, [pc, #imm12] (0xe59f3xxx) */
        if ((w & 0xFFFFF000U) == 0xE59F3000U) {
            uint32_t imm = w & 0xFFFU;
            unsigned long lit_addr = probe_va + (unsigned long)i * 4UL + 8UL + (unsigned long)imm;
            unsigned long target = *(const unsigned long *)lit_addr;
            if (target >= 0xC0000000UL)
                return (void **)target;
        }
    }
    return NULL;
}

static void raw_queue_event(struct raw_dev *dev, uint32_t type,
                            const void *data, uint32_t len)
{
    unsigned long flags = _raw_spin_lock_irqsave(&dev->lock);
    unsigned next = (dev->ev_head + 1U) % MAX_EVENTS;
    if (next != dev->ev_tail) {
        struct raw_event_slot *s = &dev->ev_ring[dev->ev_head];
        s->type = type;
        s->length = len > 8U ? 8U : len;
        if (data && s->length)
            k_memcpy(s->data, data, s->length);
        dev->ev_head = next;
        complete(&dev->ev_ready);
    }
    _raw_spin_unlock_irqrestore(&dev->lock, flags);
}

static void parse_ep_info(struct usb_ep_345 *ep, struct usb_raw_ep_info *info)
{
    const char *n = ep->name ? ep->name : "";
    size_t len = k_strlen(n);
    if (len >= USB_RAW_EP_NAME_MAX)
        len = USB_RAW_EP_NAME_MAX - 1;
    k_memset(info, 0, sizeof(*info));
    k_memcpy(info->name, n, len);

    /* Parse MUSB endpoint name: "ep1in", "ep2out", "ep3", etc. */
    uint32_t addr = USB_RAW_EP_ADDR_ANY;
    uint32_t caps = (1U << 1) | (1U << 2) | (1U << 3); /* iso | bulk | int */
    int has_in = 0, has_out = 0;

    if (len >= 3 && n[0] == 'e' && n[1] == 'p' && n[2] >= '1' && n[2] <= '9') {
        uint32_t num = (uint32_t)(n[2] - '0');
        size_t pos = 3;
        if (pos < len && n[pos] >= '0' && n[pos] <= '9') {
            num = num * 10U + (uint32_t)(n[pos] - '0');
            pos++;
        }
        addr = num;
        for (size_t i = pos; i + 1 < len; i++) {
            if (n[i] == 'i' && n[i + 1] == 'n' &&
                (i + 2 == len || n[i + 2] == '-'))
                has_in = 1;
            if (i + 2 < len && n[i] == 'o' && n[i + 1] == 'u' && n[i + 2] == 't')
                has_out = 1;
        }
    }
    if (has_in)       caps |= (1U << 4);
    if (has_out)      caps |= (1U << 5);
    if (!has_in && !has_out) caps |= (1U << 4) | (1U << 5);

    info->addr = addr;
    info->caps.bits = caps;
    info->limits.maxpacket_limit = (uint16_t)(ep->maxpacket_word & 0xFFFFU);
    if (info->limits.maxpacket_limit == 0)
        info->limits.maxpacket_limit = 512;
}

/* ---- USB Gadget Driver callbacks ---- */
static void raw_ep0_complete(struct usb_ep_345 *ep, struct usb_request_345 *req)
{
    struct raw_dev *dev = (struct raw_dev *)req->context;
    (void)ep;
    if (!dev)
        return;
    dev->ep0_status = req->status;
    dev->ep0_actual = req->actual;
    complete(&dev->ep0_done);
}

static void raw_ep_complete(struct usb_ep_345 *ep, struct usb_request_345 *req)
{
    struct raw_ep *rep = (struct raw_ep *)req->context;
    (void)ep;
    if (!rep)
        return;
    rep->status = req->status;
    rep->actual = req->actual;
    complete(&rep->done);
}

static int raw_gadget_bind(void *gadget_ptr)
{
    struct usb_gadget_345 *gadget = (struct usb_gadget_345 *)gadget_ptr;
    struct raw_dev *dev = g_active_dev;
    if (!dev || !gadget || !gadget->ep0 || !gadget->ep0->ops)
        return -EINVAL;

    dev->gadget = gadget;
    dev->ep0_req = gadget->ep0->ops->alloc_request(gadget->ep0, GFP_KERNEL);
    if (!dev->ep0_req)
        return -ENOMEM;

    /* Enumerate hardware endpoints on gadget->ep_list */
    dev->eps_num = 0;
    struct list_head *head = &gadget->ep_list;
    struct list_head *pos = head->next;
    while (pos && pos != head && dev->eps_num < USB_RAW_EPS_NUM_MAX) {
        struct usb_ep_345 *ep = (struct usb_ep_345 *)((uint8_t *)pos - offsetof(struct usb_ep_345, ep_list));
        struct raw_ep *rep = &dev->eps[dev->eps_num];
        k_memset(rep, 0, sizeof(*rep));
        rep->ep = ep;
        init_completion_local(&rep->done);
        parse_ep_info(ep, &rep->info);
        dev->eps_num++;
        pos = pos->next;
    }

    dev->state = 2;
    dev->reset_sent = 0;
    raw_queue_event(dev, USB_RAW_EVENT_CONNECT, NULL, 0);
    if (gadget->ops && gadget->ops->pullup)
        gadget->ops->pullup(gadget, 1);

    printk("<6>[nugget_raw_gadget] bound to %s (%d endpoints)\n",
           gadget->name ? gadget->name : "musb", dev->eps_num);
    return 0;
}

static void raw_gadget_unbind(struct usb_gadget_345 *gadget)
{
    struct raw_dev *dev = g_active_dev;
    if (!dev)
        return;
    for (int i = 0; i < dev->eps_num; i++) {
        if (dev->eps[i].enabled && dev->eps[i].ep && dev->eps[i].ep->ops) {
            dev->eps[i].ep->ops->disable(dev->eps[i].ep);
            *(void **)((uint8_t *)dev->eps[i].ep + MUSB_EP_OFF_DESC) = NULL;
            if (dev->eps[i].req)
                dev->eps[i].ep->ops->free_request(dev->eps[i].ep, dev->eps[i].req);
            dev->eps[i].req = NULL;
            dev->eps[i].enabled = 0;
        }
    }
    if (dev->ep0_req && gadget && gadget->ep0 && gadget->ep0->ops) {
        gadget->ep0->ops->free_request(gadget->ep0, dev->ep0_req);
        dev->ep0_req = NULL;
    }
    dev->gadget = NULL;
}

static int raw_gadget_setup(struct usb_gadget_345 *gadget,
                            const struct usb_ctrlrequest_345 *ctrl)
{
    struct raw_dev *dev = g_active_dev;
    (void)gadget;
    if (!dev || !ctrl)
        return -ESHUTDOWN;
    /* Linux 3.4.5 usb_gadget_driver has no .reset callback, and musb_g_reset()
     * does not call .disconnect() on the initial bus reset (speed == UNKNOWN).
     * Emit USB_RAW_EVENT_RESET before the first SETUP so usb_bridge sends
     * EV_RESET + local SET_ADDRESS(1) to the iPod guest. */
    if (!dev->reset_sent) {
        dev->reset_sent = 1;
        raw_queue_event(dev, USB_RAW_EVENT_RESET, NULL, 0);
    }
    dev->ep0_pending = 1;
    raw_queue_event(dev, USB_RAW_EVENT_CONTROL, ctrl, sizeof(*ctrl));
    return 0;
}

static void raw_gadget_disconnect(struct usb_gadget_345 *gadget)
{
    struct raw_dev *dev = g_active_dev;
    (void)gadget;
    if (!dev)
        return;
    /* On Linux 3.4.5 MUSB, bus resets invoke driver->disconnect(). Map this to
     * USB_RAW_EVENT_RESET (real cable unplugs are handled via power_supply). */
    dev->reset_sent = 1;
    raw_queue_event(dev, USB_RAW_EVENT_RESET, NULL, 0);
    complete(&dev->ep0_done);
    for (int i = 0; i < dev->eps_num; i++) {
        if (dev->eps[i].busy)
            complete(&dev->eps[i].done);
    }
}

static void raw_gadget_suspend(struct usb_gadget_345 *gadget)
{
    struct raw_dev *dev = g_active_dev;
    (void)gadget;
    if (dev)
        raw_queue_event(dev, USB_RAW_EVENT_SUSPEND, NULL, 0);
}

static void raw_gadget_resume(struct usb_gadget_345 *gadget)
{
    struct raw_dev *dev = g_active_dev;
    (void)gadget;
    if (dev)
        raw_queue_event(dev, USB_RAW_EVENT_RESUME, NULL, 0);
}

/* ---- File operations ---- */
static int raw_open(void *inode, void *file)
{
    (void)inode;
    struct raw_dev *dev = kzalloc_local(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    __mutex_init(&dev->io_lock, "rg_io", NULL);
    init_completion_local(&dev->ep0_done);
    init_completion_local(&dev->ev_ready);
    dev->state = 0;
    *(void **)((uint8_t *)file + FILE_OFF_PRIVATE_DATA) = dev;
    return 0;
}

static int raw_release(void *inode, void *file)
{
    (void)inode;
    struct raw_dev *dev = *(struct raw_dev **)((uint8_t *)file + FILE_OFF_PRIVATE_DATA);
    if (!dev)
        return 0;
    *(void **)((uint8_t *)file + FILE_OFF_PRIVATE_DATA) = NULL;

    if (g_active_dev == dev) {
        if (dev->state == 2) {
            struct usb_gadget_345 *gadget = dev->gadget;
            uint8_t *musb = g_mtk_musb_ptr ? (uint8_t *)(*g_mtk_musb_ptr) : NULL;
            /* Disable active endpoints BEFORE pullup(0) while musb->is_active == 1 */
            raw_gadget_unbind(gadget);
            if (gadget && gadget->ops && gadget->ops->pullup)
                gadget->ops->pullup(gadget, 0);
            /* Restore stock android_usb gadget driver directly under musb->lock,
             * avoiding MT6572's broken usb_gadget_unregister_driver() spinlock deadlock. */
            if (musb) {
                spinlock_345 *musb_lock = (spinlock_345 *)(musb + MUSB_OFF_LOCK);
                unsigned long flags = _raw_spin_lock_irqsave(musb_lock);
                if (g_ep_lists_saved && g_ep_in_list && g_ep_out_list) {
                    for (int n = 1; n <= 8; n++) {
                        g_ep_in_list[n] = g_saved_ep_in[n];
                        g_ep_out_list[n] = g_saved_ep_out[n];
                    }
                    g_ep_lists_saved = 0;
                }
                *(void **)(musb + MUSB_OFF_GADGET_DRIVER) = g_saved_drv;
                *(void **)(musb + MUSB_OFF_DEV_DRIVER) = g_saved_dev_drv;
                _raw_spin_unlock_irqrestore(musb_lock, flags);
                if (g_saved_drv && gadget && gadget->ops && gadget->ops->pullup)
                    gadget->ops->pullup(gadget, 1);
            }
        }
        g_active_dev = NULL;
    }
    kfree(dev);
    return 0;
}

static long do_ep0_io(struct raw_dev *dev, unsigned long arg, int is_in)
{
    struct usb_raw_ep_io_hdr hdr;
    if (__copy_from_user(&hdr, (void *)arg, sizeof(hdr)) != 0)
        return -EFAULT;
    if (hdr.length > MAX_IO_LEN)
        return -EINVAL;
    if (!dev->gadget || !dev->gadget->ep0 || !dev->ep0_req)
        return -ENODEV;
    /* Second ZLP status call after an OUT data stage is handled automatically
     * by MUSB EP0 hardware; return 0 immediately so we don't stall waiting. */
    if (!dev->ep0_pending && hdr.length == 0)
        return 0;
    dev->ep0_pending = 0;

    void *kbuf = NULL;
    if (hdr.length > 0) {
        kbuf = __kmalloc(hdr.length, GFP_KERNEL);
        if (!kbuf)
            return -ENOMEM;
        if (is_in && __copy_from_user(kbuf, (uint8_t *)arg + sizeof(hdr), hdr.length) != 0) {
            kfree(kbuf);
            return -EFAULT;
        }
    }

    mutex_lock(&dev->io_lock);
    dev->ep0_done.done = 0;
    dev->ep0_req->buf = kbuf ? kbuf : (void *)dev; /* non-NULL dummy for 0-len ZLP */
    dev->ep0_req->length = hdr.length;
    dev->ep0_req->flags = (hdr.flags & USB_RAW_IO_FLAGS_ZERO) ? (1U << 17) : 0U;
    dev->ep0_req->complete = raw_ep0_complete;
    dev->ep0_req->context = dev;

    int rc = dev->gadget->ep0->ops->queue(dev->gadget->ep0, dev->ep0_req, GFP_KERNEL);
    if (rc == 0) {
        rc = wait_for_completion_interruptible(&dev->ep0_done);
        if (rc == 0)
            rc = dev->ep0_status < 0 ? dev->ep0_status : (int)dev->ep0_actual;
    }
    mutex_unlock(&dev->io_lock);

    if (rc > 0 && !is_in && kbuf) {
        if (__copy_to_user((uint8_t *)arg + sizeof(hdr), kbuf, (unsigned long)rc) != 0)
            rc = -EFAULT;
    }
    if (kbuf)
        kfree(kbuf);
    return rc;
}

static long do_ep_io(struct raw_dev *dev, unsigned long arg, int is_in)
{
    struct usb_raw_ep_io_hdr hdr;
    if (__copy_from_user(&hdr, (void *)arg, sizeof(hdr)) != 0)
        return -EFAULT;
    if (hdr.ep >= (uint16_t)dev->eps_num || hdr.length > MAX_IO_LEN)
        return -EINVAL;

    struct raw_ep *rep = &dev->eps[hdr.ep];
    if (!rep->enabled || !rep->ep || !rep->req)
        return -EINVAL;

    /* MT6572 MUSB RX DMA Mode 1 (length > maxpacket) can stall on 31-byte
     * short CBW packets. Clamp OUT reads to one maxpacket (512 B) so MUSB
     * uses Mode 0 (like f_mass_storage/f_adb); userspace loops for multi-packet OUT. */
    uint32_t xfer_len = hdr.length;
    if (!is_in && rep->desc.wMaxPacketSize > 0 && xfer_len > rep->desc.wMaxPacketSize)
        xfer_len = rep->desc.wMaxPacketSize;

    void *kbuf = NULL;
    if (xfer_len > 0) {
        kbuf = __kmalloc(xfer_len, GFP_KERNEL);
        if (!kbuf)
            return -ENOMEM;
        if (is_in && __copy_from_user(kbuf, (uint8_t *)arg + sizeof(hdr), xfer_len) != 0) {
            kfree(kbuf);
            return -EFAULT;
        }
    }

    rep->done.done = 0;
    rep->busy = 1;
    rep->status = 0;
    rep->actual = 0;
    rep->req->buf = kbuf ? kbuf : (void *)rep;
    rep->req->length = xfer_len;
    rep->req->dma = ~0U; /* DMA_ADDR_INVALID */
    rep->req->actual = 0;
    rep->req->status = 0;
    rep->req->flags = (hdr.flags & USB_RAW_IO_FLAGS_ZERO) ? (1U << 17) : 0U;
    rep->req->complete = raw_ep_complete;
    rep->req->context = rep;

    int rc = rep->ep->ops->queue(rep->ep, rep->req, GFP_KERNEL);
    if (rc == 0) {
        rc = wait_for_completion_interruptible(&rep->done);
        if (rc != 0) {
            if (rep->ep->ops->dequeue)
                rep->ep->ops->dequeue(rep->ep, rep->req);
            rc = -EINTR;
        } else {
            rc = rep->status < 0 ? rep->status : (int)rep->actual;
        }
    }
    rep->busy = 0;

    if (rc > 0 && !is_in && kbuf) {
        if (__copy_to_user((uint8_t *)arg + sizeof(hdr), kbuf, (unsigned long)rc) != 0)
            rc = -EFAULT;
    }
    if (kbuf)
        kfree(kbuf);
    return rc;
}

static long raw_ioctl(void *file, unsigned int cmd, unsigned long arg)
{
    struct raw_dev *dev = *(struct raw_dev **)((uint8_t *)file + FILE_OFF_PRIVATE_DATA);
    if (!dev || IOC_TYPE(cmd) != 'U')
        return -EINVAL;

    switch (IOC_NR(cmd)) {
    case 0: { /* USB_RAW_IOCTL_INIT */
        struct usb_raw_init init;
        if (__copy_from_user(&init, (void *)arg, sizeof(init)) != 0)
            return -EFAULT;
        dev->speed = init.speed ? init.speed : 3; /* USB_SPEED_HIGH */
        dev->state = 1;
        return 0;
    }
    case 1: { /* USB_RAW_IOCTL_RUN */
        if (dev->state != 1)
            return -EINVAL;
        if (g_active_dev && g_active_dev != dev)
            return -EBUSY;

        /* Swap out the stock android_usb gadget driver directly without calling
         * MT6572's usb_gadget_unregister_driver() (which acquires musb->lock and
         * then calls musb_stop -> musb_gadget_stop -> musb_gadget_fifo_flush ->
         * spin_lock_irqsave(&musb->lock), causing an instant self-deadlock). */
        if (!g_mtk_musb_ptr)
            g_mtk_musb_ptr = resolve_mtk_musb_ptr();
        uint8_t *musb = g_mtk_musb_ptr ? (uint8_t *)(*g_mtk_musb_ptr) : NULL;
        if (!musb)
            return -ENODEV;

        struct usb_gadget_345 *gadget = (struct usb_gadget_345 *)(musb + MUSB_OFF_GADGET);
        spinlock_345 *musb_lock = (spinlock_345 *)(musb + MUSB_OFF_LOCK);
        struct usb_gadget_driver_345 *cur_drv =
            *(struct usb_gadget_driver_345 **)(musb + MUSB_OFF_GADGET_DRIVER);

        if (cur_drv && cur_drv != &dev->drv) {
            if (!g_saved_drv) {
                g_saved_drv = cur_drv;
                g_saved_dev_drv = *(void **)(musb + MUSB_OFF_DEV_DRIVER);
            }
            printk("<6>[nugget_raw_gadget] detaching stock gadget driver %p\n", cur_drv);
            if (gadget->ops && gadget->ops->pullup)
                gadget->ops->pullup(gadget, 0);
            if (cur_drv->disconnect)
                cur_drv->disconnect(gadget);
        }

        k_memset(&dev->drv, 0, sizeof(dev->drv));
        dev->drv.function = "raw-gadget";
        dev->drv.max_speed = dev->speed ? (int)dev->speed : 3;
        dev->drv.unbind = raw_gadget_unbind;
        dev->drv.setup = raw_gadget_setup;
        dev->drv.disconnect = raw_gadget_disconnect;
        dev->drv.suspend = raw_gadget_suspend;
        dev->drv.resume = raw_gadget_resume;
        dev->drv.driver_name = "raw-gadget";

        resolve_mtk_ep_lists();
        g_active_dev = dev;
        {
            unsigned long flags = _raw_spin_lock_irqsave(musb_lock);
            /* Populate 1:1 logical->hw_ep mapping in MT6572's ep_in_list / ep_out_list
             * so rxstate(), txstate(), and musb_gadget_disable() find all EPs 1..8. */
            if (g_ep_in_list && g_ep_out_list) {
                if (!g_ep_lists_saved) {
                    for (int n = 1; n <= 8; n++) {
                        g_saved_ep_in[n] = g_ep_in_list[n];
                        g_saved_ep_out[n] = g_ep_out_list[n];
                    }
                    g_ep_lists_saved = 1;
                }
                for (int n = 1; n <= 8; n++) {
                    void *hw_ep = (void *)(musb + MUSB_OFF_ENDPOINTS + (unsigned)n * MUSB_HW_EP_STRIDE);
                    g_ep_in_list[n] = hw_ep;
                    g_ep_out_list[n] = hw_ep;
                }
            }
            *(void **)(musb + MUSB_OFF_GADGET_DRIVER) = &dev->drv;
            *(void **)(musb + MUSB_OFF_DEV_DRIVER) = (void *)&dev->drv.driver_name;
            /* Leave MUSB_OFF_SOFTCONNECT cleared (0) so raw_gadget_bind()'s
             * gadget->ops->pullup(gadget, 1) sees 0 -> 1 and actually calls
             * musb_start() to pull D+ high! */
            *(uint8_t *)(musb + MUSB_OFF_SOFTCONNECT) &= (uint8_t)~0x20U;
            _raw_spin_unlock_irqrestore(musb_lock, flags);
        }

        int rc = raw_gadget_bind(gadget);
        if (rc != 0) {
            unsigned long flags = _raw_spin_lock_irqsave(musb_lock);
            *(void **)(musb + MUSB_OFF_GADGET_DRIVER) = g_saved_drv;
            *(void **)(musb + MUSB_OFF_DEV_DRIVER) = g_saved_dev_drv;
            _raw_spin_unlock_irqrestore(musb_lock, flags);
            g_active_dev = NULL;
            return rc;
        }
        return 0;
    }
    case 2: { /* USB_RAW_IOCTL_EVENT_FETCH */
        struct usb_raw_event_hdr uhdr;
        if (__copy_from_user(&uhdr, (void *)arg, sizeof(uhdr)) != 0)
            return -EFAULT;
        for (;;) {
            unsigned long flags = _raw_spin_lock_irqsave(&dev->lock);
            if (dev->ev_tail != dev->ev_head) {
                struct raw_event_slot s = dev->ev_ring[dev->ev_tail];
                dev->ev_tail = (dev->ev_tail + 1U) % MAX_EVENTS;
                _raw_spin_unlock_irqrestore(&dev->lock, flags);
                uint32_t copy_len = s.length < uhdr.length ? s.length : uhdr.length;
                uhdr.type = s.type;
                uhdr.length = copy_len;
                if (__copy_to_user((void *)arg, &uhdr, sizeof(uhdr)) != 0)
                    return -EFAULT;
                if (copy_len > 0 &&
                    __copy_to_user((uint8_t *)arg + sizeof(uhdr), s.data, copy_len) != 0)
                    return -EFAULT;
                return 0;
            }
            _raw_spin_unlock_irqrestore(&dev->lock, flags);
            int rc = wait_for_completion_interruptible(&dev->ev_ready);
            if (rc != 0)
                return -EINTR;
        }
    }
    case 3: /* USB_RAW_IOCTL_EP0_WRITE */
        return do_ep0_io(dev, arg, 1);
    case 4: /* USB_RAW_IOCTL_EP0_READ */
        return do_ep0_io(dev, arg, 0);
    case 5: { /* USB_RAW_IOCTL_EP_ENABLE */
        struct usb_endpoint_descriptor_345 desc;
        if (__copy_from_user(&desc, (void *)arg, 7) != 0)
            return -EFAULT;
        uint32_t want_num = desc.bEndpointAddress & 0x0FU;
        int want_in = (desc.bEndpointAddress & 0x80U) != 0;
        for (int i = 0; i < dev->eps_num; i++) {
            struct raw_ep *rep = &dev->eps[i];
            if (rep->enabled)
                continue;
            if (rep->info.addr != USB_RAW_EP_ADDR_ANY && rep->info.addr != want_num)
                continue;
            if (want_in && !(rep->info.caps.bits & (1U << 4)))
                continue;
            if (!want_in && !(rep->info.caps.bits & (1U << 5)))
                continue;
            rep->desc = desc;
            int rc = rep->ep->ops->enable(rep->ep, &rep->desc);
            if (rc == -EBUSY) {
                /* Clear stale musb_ep->desc (+0x40) left from a prior driver/session */
                if (rep->ep->ops->disable)
                    rep->ep->ops->disable(rep->ep);
                *(void **)((uint8_t *)rep->ep + MUSB_EP_OFF_DESC) = NULL;
                rc = rep->ep->ops->enable(rep->ep, &rep->desc);
            }
            if (rc != 0)
                return rc;
            rep->req = rep->ep->ops->alloc_request(rep->ep, GFP_KERNEL);
            if (!rep->req) {
                rep->ep->ops->disable(rep->ep);
                return -ENOMEM;
            }
            rep->enabled = 1;
            return i;
        }
        return -EBUSY;
    }
    case 6: { /* USB_RAW_IOCTL_EP_DISABLE */
        uint32_t h = (uint32_t)arg;
        if (h >= (uint32_t)dev->eps_num || !dev->eps[h].enabled)
            return -EINVAL;
        struct raw_ep *rep = &dev->eps[h];
        rep->ep->ops->disable(rep->ep);
        *(void **)((uint8_t *)rep->ep + MUSB_EP_OFF_DESC) = NULL;
        if (rep->req) {
            rep->ep->ops->free_request(rep->ep, rep->req);
            rep->req = NULL;
        }
        rep->enabled = 0;
        return 0;
    }
    case 7: /* USB_RAW_IOCTL_EP_WRITE */
        return do_ep_io(dev, arg, 1);
    case 8: /* USB_RAW_IOCTL_EP_READ */
        return do_ep_io(dev, arg, 0);
    case 9: /* USB_RAW_IOCTL_CONFIGURE */
        return 0;
    case 10: { /* USB_RAW_IOCTL_VBUS_DRAW */
        if (dev->gadget && dev->gadget->ops && dev->gadget->ops->vbus_draw)
            dev->gadget->ops->vbus_draw(dev->gadget, (unsigned)(arg * 2UL));
        return 0;
    }
    case 11: { /* USB_RAW_IOCTL_EPS_INFO */
        struct usb_raw_eps_info *info = kzalloc_local(sizeof(*info), GFP_KERNEL);
        if (!info)
            return -ENOMEM;
        for (int i = 0; i < dev->eps_num; i++)
            info->eps[i] = dev->eps[i].info;
        int rc = __copy_to_user((void *)arg, info, sizeof(*info)) ? -EFAULT : dev->eps_num;
        kfree(info);
        return rc;
    }
    case 12: { /* USB_RAW_IOCTL_EP0_STALL */
        if (!dev->gadget || !dev->gadget->ep0)
            return -ENODEV;
        return dev->gadget->ep0->ops->set_halt(dev->gadget->ep0, 1);
    }
    case 13: { /* USB_RAW_IOCTL_EP_SET_HALT */
        uint32_t h = (uint32_t)arg;
        if (h >= (uint32_t)dev->eps_num || !dev->eps[h].enabled)
            return -EINVAL;
        return dev->eps[h].ep->ops->set_halt(dev->eps[h].ep, 1);
    }
    case 14: { /* USB_RAW_IOCTL_EP_CLEAR_HALT */
        uint32_t h = (uint32_t)arg;
        if (h >= (uint32_t)dev->eps_num || !dev->eps[h].enabled)
            return -EINVAL;
        return dev->eps[h].ep->ops->set_halt(dev->eps[h].ep, 0);
    }
    case 15: { /* USB_RAW_IOCTL_EP_SET_WEDGE */
        uint32_t h = (uint32_t)arg;
        if (h >= (uint32_t)dev->eps_num || !dev->eps[h].enabled)
            return -EINVAL;
        return dev->eps[h].ep->ops->set_wedge
            ? dev->eps[h].ep->ops->set_wedge(dev->eps[h].ep)
            : dev->eps[h].ep->ops->set_halt(dev->eps[h].ep, 1);
    }
    default:
        return -EINVAL;
    }
}

/* Verified from mtk_fm_drv.ko (fm_ops, 104 bytes = 0x68):
 * +0x00 owner, +0x20 unlocked_ioctl, +0x2c open, +0x34 release */
struct file_operations_345 {
    void    *owner;
    uint8_t  pad1[0x1c];
    long   (*unlocked_ioctl)(void *file, unsigned int cmd, unsigned long arg);
    uint8_t  pad2[0x08];
    int    (*open)(void *inode, void *file);
    void    *flush;
    int    (*release)(void *inode, void *file);
    uint8_t  pad3[0x30];
};

struct miscdevice_345 {
    int                         minor;
    const char                 *name;
    const struct file_operations_345 *fops;
    struct list_head            list;
    void                       *parent;
    void                       *this_device;
    const char                 *nodename;
    uint16_t                    mode;
    uint16_t                    pad;
};

struct module_345 {
    uint8_t pad0[0x0c];
    char name[56];
    uint8_t pad1[0xbc - (0x0c + 56)];
    int (*init)(void);
    uint8_t pad2[0x134 - (0xbc + 4)];
    void (*exit)(void);
    uint8_t pad3[0x13c - (0x134 + 4)];
};

extern struct module_345 __this_module;

static const struct file_operations_345 raw_fops = {
    .owner          = &__this_module,
    .unlocked_ioctl = raw_ioctl,
    .open           = raw_open,
    .release        = raw_release,
};

static struct miscdevice_345 raw_miscdev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "raw-gadget",
    .fops  = &raw_fops,
    .mode  = 0666,
};

int init_module(void)
{
    int rc = misc_register(&raw_miscdev);
    if (rc != 0) {
        printk("<3>[nugget_raw_gadget] misc_register failed: %d\n", rc);
        return rc;
    }
    printk("<6>[nugget_raw_gadget] /dev/raw-gadget ready for MT6572 musb\n");
    return 0;
}

void cleanup_module(void)
{
    misc_deregister(&raw_miscdev);
}

static const char __modinfo_license[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "license=GPL";
static const char __modinfo_depends[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "depends=";
static const char __modinfo_vermagic[] __attribute__((used, section(".modinfo"), aligned(1))) =
    "vermagic=3.4.5 SMP preempt mod_unload ARMv7 ";

struct module_345 __this_module
    __attribute__((used, section(".gnu.linkonce.this_module"), aligned(4))) = {
    .name = "nugget_raw_gadget",
    .init = init_module,
    .exit = cleanup_module,
};
