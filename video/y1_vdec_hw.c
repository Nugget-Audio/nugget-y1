/***************************************************************************
 * y1_vdec_hw.c - Standalone Bionic MT6572 Hardware Video Decoder Helper
 *
 * Linked directly against Android Bionic libc.so + libdl.so from stock_rom
 * (PT_INTERP = /mnt/sdcard/.system/mtk_bionic/bin/linker) so it can load
 * MediaTek's native MT6572 VDEC stack:
 *   libvcodecdrv.so -> libvcodec_utility.so + libvcodec_oal.so + libm4u.so
 *                   -> libh264dec_xa.ca7.so + /dev/Vcodec + /dev/M4U_device
 *
 * Communicates with glibc liby1video.so via stdin/stdout binary IPC +
 * a shared mmap file (/tmp/y1_vdec_shm_<pid>.bin) for zero-copy YUV frames.
 ****************************************************************************/
/* Standalone fixed-width typedefs (zero glibc headers - compiles with -nostdinc!) */
typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef signed short       int16_t;
typedef unsigned short     uint16_t;
typedef signed int         int32_t;
typedef unsigned int       uint32_t;
typedef signed long long   int64_t;
typedef unsigned long long uint64_t;
typedef unsigned int       size_t;
typedef unsigned int       uintptr_t;
#define NULL ((void *)0)

/* Minimal Bionic libc / POSIX declarations (avoid glibc header ABI mismatches!) */
struct b_structors {
    void (*preinit_array)(void);
    void (*init_array)(void);
    void (*fini_array)(void);
};
extern void  __libc_init(void *raw_args, void (*onexit)(void),
                         int (*slingshot)(int, char **, char **),
                         const struct b_structors *structors);
extern void *malloc(size_t size);
extern void *calloc(size_t nmemb, size_t size);
extern void  free(void *ptr);
extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *dest, const void *src, size_t n);
extern int   open(const char *pathname, int flags, ...);
extern int   close(int fd);
extern long  read(int fd, void *buf, size_t count);
extern long  write(int fd, const void *buf, size_t count);
extern int   ftruncate(int fd, long length);
extern void *mmap(void *addr, size_t length, int prot, int flags, int fd, long offset);
extern int   munmap(void *addr, size_t length);
extern int   ioctl(int fd, unsigned long request, ...);
extern void  _exit(int status);
extern void *dlopen(const char *filename, int flag);
extern void *dlsym(void *handle, const char *symbol);
extern char *dlerror(void);
extern int   dlclose(void *handle);
extern int   mkdir(const char *pathname, unsigned int mode);
extern int   symlink(const char *target, const char *linkpath);

#define O_WRONLY   1
#define O_RDWR     2
#define O_CREAT    0100
#define O_APPEND   02000
#define O_TRUNC    01000
#define PROT_READ  1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)
#define RTLD_LAZY  1
#define RTLD_NOW   2

static void klog_str(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    int fd = open("/dev/kmsg", O_WRONLY, 0);
    if (fd >= 0) {
        write(fd, s, n);
        close(fd);
    }
    int lfd = open("/mnt/sdcard/.system/y1_vdec.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (lfd >= 0) {
        write(lfd, s, n);
        close(lfd);
    }
}

static void klog_str_int(const char *prefix, int val)
{
    char buf[128];
    size_t p = 0;
    while (prefix[p] && p < 96) { buf[p] = prefix[p]; p++; }
    if (val < 0) { buf[p++] = '-'; val = -val; }
    char tmp[16];
    int tp = 0;
    if (val == 0) tmp[tp++] = '0';
    else { while (val > 0 && tp < 15) { tmp[tp++] = (char)('0' + (val % 10)); val /= 10; } }
    while (tp > 0) buf[p++] = tmp[--tp];
    buf[p++] = '\n';
    buf[p] = '\0';
    klog_str(buf);
}

static void klog_str_hex(const char *prefix, unsigned int val)
{
    char buf[96];
    size_t p = 0;
    const char *hex = "0123456789abcdef";
    while (prefix[p] && p < 64) { buf[p] = prefix[p]; p++; }
    buf[p++] = '0'; buf[p++] = 'x';
    for (int i = 7; i >= 0; i--) buf[p++] = hex[(val >> (i * 4)) & 0xf];
    buf[p++] = '\n'; buf[p] = '\0';
    klog_str(buf);
}

static void dump_maps(void)
{
    int fd = open("/proc/self/maps", 0 /* O_RDONLY */, 0);
    int lfd = open("/mnt/sdcard/.system/y1_vdec_maps.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    char buf[1024];
    long r;
    if (fd >= 0 && lfd >= 0) {
        while ((r = read(fd, buf, sizeof(buf))) > 0)
            write(lfd, buf, (size_t)r);
    }
    if (fd >= 0) close(fd);
    if (lfd >= 0) close(lfd);
}

struct y1_k_sigaction {
    void (*handler)(int, void *, void *);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask[2];
};

__attribute__((naked)) static void y1_sig_restorer(void)
{
    __asm__ volatile("mov r7, #173\n" "svc #0\n");
}

static void dump_maps(void);

static void y1_sig_handler(int sig, void *info, void *uc)
{
    volatile unsigned long *u = (volatile unsigned long *)uc;
    unsigned long sp = u[21];
    unsigned long lr = u[22];
    unsigned long pc = u[23];
    unsigned long fault = u[25];
    dump_maps();
    klog_str_int("[y1_vdec_hw] fatal signal=", sig);
    if (info) {
        /* siginfo_t si_addr is at offset 12 on ARM */
        unsigned long addr = ((volatile unsigned long *)info)[3];
        klog_str_hex("[y1_vdec_hw] si_addr=", (unsigned int)addr);
    }
    klog_str_hex("[y1_vdec_hw] fault=", (unsigned int)fault);
    klog_str_hex("[y1_vdec_hw] pc=", (unsigned int)pc);
    klog_str_hex("[y1_vdec_hw] lr=", (unsigned int)lr);
    klog_str_hex("[y1_vdec_hw] sp=", (unsigned int)sp);
    if (sp >= 0x1000) {
        volatile unsigned long *st = (volatile unsigned long *)sp;
        for (int i = 0; i < 12; i++)
            klog_str_hex("[y1_vdec_hw] stack=", (unsigned int)st[i]);
    }
    _exit(99);
}

static void install_sig_handlers(void)
{
    static struct y1_k_sigaction sa;
    static const int sigs[] = { 11, 7, 4, 8, 6 };
    sa.handler = y1_sig_handler;
    sa.flags = 4; /* SA_SIGINFO */
    sa.restorer = y1_sig_restorer;
    sa.mask[0] = 0; sa.mask[1] = 0;
    for (unsigned int i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        register long r0 __asm__("r0") = sigs[i];
        register long r1 __asm__("r1") = (long)&sa;
        register long r2 __asm__("r2") = 0;
        register long r3 __asm__("r3") = 8;
        register long r7 __asm__("r7") = 174; /* __NR_rt_sigaction */
        __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r7) : "memory");
    }
}

/* Capture MediaTek xlog messages from the stock Bionic libraries. */
int __xlog_buf_printf(int level, const char *fmt, ...);
int __xlog_buf_printf(int level, const char *fmt, ...)
{
    __builtin_va_list ap;
    char buf[640];
    size_t p = 0;
    const char *s = fmt ? fmt : "(null)";
    const char *pfx = "[xlog] ";
    (void)level;

    while (*pfx && p < 600) buf[p++] = *pfx++;
    __builtin_va_start(ap, fmt);
    while (*s && p < 600) {
        if (*s != '%') { buf[p++] = *s++; continue; }
        s++;
        if (*s == '%') { buf[p++] = '%'; s++; continue; }
        while (*s && (*s == '-' || *s == '+' || *s == ' ' || *s == '#' ||
                      *s == '0' || (*s >= '1' && *s <= '9') || *s == '.' ||
                      *s == 'l' || *s == 'z')) s++;
        if (!*s) break;
        if (*s == 's') {
            const char *a = __builtin_va_arg(ap, const char *);
            if (!a) a = "(null)";
            while (*a && p < 600) buf[p++] = *a++;
        } else if (*s == 'c') {
            buf[p++] = (char)__builtin_va_arg(ap, int);
        } else if (*s == 'd' || *s == 'i') {
            int v = __builtin_va_arg(ap, int);
            unsigned int u;
            char tmp[16];
            int tp = 0;
            if (v < 0) { buf[p++] = '-'; u = (unsigned int)(-(long long)v); }
            else u = (unsigned int)v;
            if (!u) tmp[tp++] = '0';
            while (u && tp < 15) { tmp[tp++] = (char)('0' + (u % 10)); u /= 10; }
            while (tp > 0 && p < 600) buf[p++] = tmp[--tp];
        } else if (*s == 'u' || *s == 'x' || *s == 'X' || *s == 'p') {
            unsigned int u = (unsigned int)__builtin_va_arg(ap, unsigned int);
            char tmp[16];
            int tp = 0;
            const char *hex = (*s == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            if (*s == 'p') { buf[p++] = '0'; buf[p++] = 'x'; }
            if (!u) tmp[tp++] = '0';
            while (u && tp < 15) { tmp[tp++] = hex[u & 0xf]; u >>= 4; }
            while (tp > 0 && p < 600) buf[p++] = tmp[--tp];
        } else {
            buf[p++] = '%'; if (p < 600) buf[p++] = *s;
        }
        s++;
    }
    __builtin_va_end(ap);
    if (p < 600) buf[p++] = '\n';
    buf[p] = '\0';
    klog_str(buf);
    return 0;
}

/* =========================================================================
 * MT6572 MediaTek VDEC Driver ABI (disassembled & verified from libvcodecdrv.so
 * and libvcodec_utility.so)
 * ========================================================================= */
typedef int      VAL_RESULT_T;
typedef uint32_t VAL_UINT32_T;
typedef int32_t  VAL_INT32_T;
typedef void    *VAL_HANDLE_T;

#define VAL_RESULT_NO_ERROR 0

#define VAL_MEM_TYPE_FOR_SW           1
#define VAL_MEM_TYPE_FOR_HW_CACHEABLE 2

#define VDEC_DRV_VIDEO_FORMAT_MPEG4 0x00000004U
#define VDEC_DRV_VIDEO_FORMAT_H264  0x00000100U

#define VDEC_DRV_GET_TYPE_GET_DISP_FRAME_BUFFER 2
#define VDEC_DRV_GET_TYPE_GET_FREE_FRAME_BUFFER 3

#define VDEC_DRV_MRESULT_OK    0
#define VDEC_DRV_MRESULT_FATAL 1

/* Verified from eVideoMemAlloc (libvcodec_utility.so @ 0x3808): size == 40 (0x28) */
typedef struct {
    uint32_t u4MemType;      /* +0x00: 2 = VAL_MEM_TYPE_FOR_HW_CACHEABLE (M4U) */
    uint32_t u4MemSize;      /* +0x04 */
    uint32_t pvMemVa;        /* +0x08 */
    uint32_t pvMemPa;        /* +0x0C: M4U MVA */
    uint32_t u4Alignment;    /* +0x10 */
    uint32_t pvAlignMemVa;   /* +0x14 */
    uint32_t pvAlignMemPa;   /* +0x18: Aligned M4U MVA */
    uint32_t u4MemCodec;     /* +0x1C */
    uint32_t pvReserved;     /* +0x20: VcodecM4u handle */
    uint32_t u4ReservedSize; /* +0x24 */
} VAL_MEMORY_T;

/* Custom /dev/Vcodec CMA allocator ioctls (see kernels/y1/platform/y1_vdec.c).
 * Exported with -Wl,--export-dynamic so these override the M4U-based
 * eVideoMemAlloc/eVideoMemFree from libvcodec_utility.so for libvcodecdrv. */
#define Y1_VDEC_IOC_ALLOC 0xC0105901UL
#define Y1_VDEC_IOC_FREE  0xC0105902UL

struct y1_vdec_alloc_req {
    uint32_t size;
    uint32_t align;
    uint32_t pa;
    uint32_t size_out;
};

static int g_y1_mem_fd = -1;

static int y1_mem_alloc(uint32_t size, uint32_t align, uint32_t *pa_out,
                        uint32_t *va_out, uint32_t *size_out)
{
    struct y1_vdec_alloc_req req;
    void *va;
    uint32_t len;

    if (align > 4096)
        return -1;
    if (align == 0)
        align = 1;
    if (g_y1_mem_fd < 0)
        g_y1_mem_fd = open("/dev/Vcodec", O_RDWR, 0);
    if (g_y1_mem_fd < 0) {
        klog_str_int("[y1_vdec_hw] open /dev/Vcodec failed fd=", g_y1_mem_fd);
        return -1;
    }

    memset(&req, 0, sizeof(req));
    req.size = size;
    req.align = align;
    {
        int irc = ioctl(g_y1_mem_fd, Y1_VDEC_IOC_ALLOC, &req);
        if (irc != 0 || !req.pa) {
            klog_str_int("[y1_vdec_hw] alloc ioctl rc=", irc);
            klog_str_int("[y1_vdec_hw] alloc size=", (int)size);
            klog_str_int("[y1_vdec_hw] alloc pa=", (int)req.pa);
            klog_str_int("[y1_vdec_hw] alloc size_out=", (int)req.size_out);
            return -1;
        }
    }
    len = req.size_out ? req.size_out : ((size + 4095U) & ~4095U);
    va = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_y1_mem_fd, (long)req.pa);
    if (va == MAP_FAILED) {
        klog_str_int("[y1_vdec_hw] alloc mmap failed pa=", (int)req.pa);
        struct y1_vdec_alloc_req free_req;
        memset(&free_req, 0, sizeof(free_req));
        free_req.pa = req.pa;
        ioctl(g_y1_mem_fd, Y1_VDEC_IOC_FREE, &free_req);
        return -1;
    }
    *pa_out = req.pa;
    *va_out = (uint32_t)(uintptr_t)va;
    *size_out = len;
    return 0;
}

int eVideoMemAlloc(VAL_MEMORY_T *prParam, uint32_t u4ParamSize)
{
    uint32_t pa = 0, va = 0, sz = 0;

    (void)u4ParamSize;
    if (!prParam || !prParam->u4MemSize)
        return 1;
    if (y1_mem_alloc(prParam->u4MemSize, prParam->u4Alignment,
                     &pa, &va, &sz) != 0) {
        klog_str("[y1_vdec_hw] eVideoMemAlloc failed\n");
        return 1;
    }
    prParam->pvMemVa = va;
    prParam->pvMemPa = pa;
    prParam->pvAlignMemVa = va;
    prParam->pvAlignMemPa = pa;
    prParam->u4MemSize = sz;
    prParam->pvReserved = 0;
    prParam->u4ReservedSize = 0;
    klog_str_int("[y1_vdec_hw] alloc ok size=", (int)sz);
    klog_str_int("[y1_vdec_hw] alloc ok pa=", (int)pa);
    return VAL_RESULT_NO_ERROR;
}

int eVideoMemFree(VAL_MEMORY_T *prParam, uint32_t u4ParamSize)
{
    uint32_t pa, va, len;

    (void)u4ParamSize;
    if (!prParam)
        return VAL_RESULT_NO_ERROR;
    pa = prParam->pvAlignMemPa ? prParam->pvAlignMemPa : prParam->pvMemPa;
    va = prParam->pvAlignMemVa ? prParam->pvAlignMemVa : prParam->pvMemVa;
    len = (prParam->u4MemSize + 4095U) & ~4095U;
    if (va && len)
        munmap((void *)(uintptr_t)va, len);
    if (g_y1_mem_fd >= 0 && pa) {
        struct y1_vdec_alloc_req req;
        memset(&req, 0, sizeof(req));
        req.pa = pa;
        ioctl(g_y1_mem_fd, Y1_VDEC_IOC_FREE, &req);
    }
    memset(prParam, 0, sizeof(*prParam));
    return VAL_RESULT_NO_ERROR;
}

/* Verified from eVDecDrvDecode (libvcodecdrv.so @ 0x47b2):
 * rBase.u4VA (+0), rBase.u4PA (+4), rBase.u4Size (+8), u4Read (+12), u4Write (+16) */
typedef struct {
    uint32_t u4VA;
    uint32_t u4PA;
    uint32_t u4Size;
} VDEC_DRV_MEM_T;

typedef struct {
    VDEC_DRV_MEM_T rBase;
    uint32_t       u4Read;
    uint32_t       u4Write;
    uint32_t       u4Timestamp;
    uint32_t       u4Flags;
    uint32_t       u4Reserve[4];
} VDEC_DRV_RINGBUF_T;

/* Verified from eVDecDrvInit (libvcodecdrv.so @ 0x452a):
 * +0 PicWidth, +4 PicHeight, +8 DispWidth, +12 DispHeight, +16 BitDepthL, +20 BitDepthC */
typedef struct {
    uint32_t u4PicWidth;
    uint32_t u4PicHeight;
    uint32_t u4DispWidth;
    uint32_t u4DispHeight;
    uint32_t u4BitDepthLuma;
    uint32_t u4BitDepthChroma;
    uint32_t u4Reserve[10];
} VDEC_DRV_SEQINFO_T;

/* Verified from FindFreeFrameBuffer (@ 0x34f0), GetDispFrameBuffer (@ 0x351a),
 * and eVDecDrvDecode (@ 0x48c0..0x48e4):
 * +0x00 u4VA, +0x04 u4PA, +0x08 u4Size, +0x2C u4Timestamp, +0x40 u4FrameStatus */
typedef struct {
    uint32_t u4VA;            /* +0x00 */
    uint32_t u4PA;            /* +0x04 */
    uint32_t u4Size;          /* +0x08 */
    uint32_t u4FrameBufferType; /* +0x0C */
    uint32_t u4Status;        /* +0x10 */
    uint32_t u4Width;         /* +0x14 */
    uint32_t u4Height;        /* +0x18 */
    uint32_t u4BufWidth;      /* +0x1C */
    uint32_t u4BufHeight;     /* +0x20 */
    uint32_t u4Reserve0;      /* +0x24 */
    uint32_t u4Reserve1;      /* +0x28 */
    uint32_t u4Timestamp;     /* +0x2C */
    uint32_t u4Reserve2[4];   /* +0x30..+0x3C */
    uint32_t u4FrameStatus;   /* +0x40 */
    uint32_t u4Reserve3[4];   /* +0x44..+0x50 */
} VDEC_DRV_FRAMEBUF_T;

typedef VAL_RESULT_T (*fn_eVDecDrvCreate)(VAL_HANDLE_T *phHandle, uint32_t eVideoFormat);
typedef VAL_RESULT_T (*fn_eVDecDrvInit)(VAL_HANDLE_T hHandle, VDEC_DRV_RINGBUF_T *pBitstream, VDEC_DRV_SEQINFO_T *pSeqinfo);
typedef VAL_RESULT_T (*fn_eVDecDrvDecode)(VAL_HANDLE_T hHandle, VDEC_DRV_RINGBUF_T *pBitstream, VDEC_DRV_FRAMEBUF_T *pFrame);
typedef VAL_RESULT_T (*fn_eVDecDrvGetParam)(VAL_HANDLE_T hHandle, uint32_t eType, void *pvIn, void *pvOut);
typedef VAL_RESULT_T (*fn_eVDecDrvDeInit)(VAL_HANDLE_T hHandle);
typedef VAL_RESULT_T (*fn_eVDecDrvRelease)(VAL_HANDLE_T hHandle);

typedef VAL_RESULT_T (*fn_eVideoMemAlloc)(VAL_MEMORY_T *prParam, uint32_t u4ParamSize);
typedef VAL_RESULT_T (*fn_eVideoMemFree)(VAL_MEMORY_T *prParam, uint32_t u4ParamSize);

/* =========================================================================
 * IPC Protocol (matches liby1video.c)
 * ========================================================================= */
#define VDEC_IPC_MAGIC  0x59315648U /* "Y1VH" */
#define VDEC_CMD_INIT   1
#define VDEC_CMD_DECODE 2
#define VDEC_CMD_FLUSH  3
#define VDEC_CMD_CLOSE  4

#define VDEC_SHM_MAX_PKT   (512 * 1024)
#define VDEC_SHM_MAX_YUV   (1280 * 736 * 3 / 2) /* 720p aligned YUV420P (~1.4 MB) */
#define VDEC_SHM_TOTAL_SZ  (VDEC_SHM_MAX_PKT + VDEC_SHM_MAX_YUV)

struct vdec_ipc_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t pkt_size;
    int64_t  pts_ms;
};

struct vdec_ipc_rsp {
    uint32_t magic;
    int32_t  status;    /* 0 = ok/no frame, 1 = frame ready, <0 = error */
    uint32_t width;
    uint32_t height;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t buf_height;
    int64_t  pts_ms;
};

static int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        long r = read(fd, p + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        long w = write(fd, p + sent, n - sent);
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

#define MAX_DPB_BUFS 16

int main(int argc, char **argv)
{
    klog_str("[y1_vdec_hw] main entered\n");
    install_sig_handlers();
    if (argc < 2)
        _exit(2);

    int shm_fd = open(argv[1], O_RDWR, 0);
    if (shm_fd < 0)
        _exit(3);

    uint8_t *shm = (uint8_t *)mmap(NULL, VDEC_SHM_TOTAL_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (shm == MAP_FAILED)
        _exit(4);

    uint8_t *shm_pkt = shm;
    uint8_t *shm_yuv = shm + VDEC_SHM_MAX_PKT;

    /* libvcodecdrv.so hardcodes dlopen("/system/lib/libh264dec_xa.ca7.so").
     * Ensure /system/lib symlink points to our staged Bionic MTK VDEC libs. */
    mkdir("/system", 0755);
    symlink("/mnt/sdcard/.system/mtk_bionic/lib", "/system/lib");

    klog_str("[y1_vdec_hw] started\n");
    void *h_drv = dlopen("libvcodecdrv.so", RTLD_NOW);
    if (!h_drv) {
        const char *err = dlerror();
        klog_str("[y1_vdec_hw] dlopen(libvcodecdrv.so) failed: ");
        klog_str(err ? err : "unknown");
        klog_str("\n");
        _exit(5);
    }

    fn_eVDecDrvCreate   pCreate   = (fn_eVDecDrvCreate)dlsym(h_drv, "eVDecDrvCreate");
    fn_eVDecDrvInit     pInit     = (fn_eVDecDrvInit)dlsym(h_drv, "eVDecDrvInit");
    fn_eVDecDrvDecode   pDecode   = (fn_eVDecDrvDecode)dlsym(h_drv, "eVDecDrvDecode");
    fn_eVDecDrvGetParam pGetParam = (fn_eVDecDrvGetParam)dlsym(h_drv, "eVDecDrvGetParam");
    fn_eVDecDrvDeInit   pDeInit   = (fn_eVDecDrvDeInit)dlsym(h_drv, "eVDecDrvDeInit");
    fn_eVDecDrvRelease  pRelease  = (fn_eVDecDrvRelease)dlsym(h_drv, "eVDecDrvRelease");

    /* Open /dev/Vcodec early through the stock utility so its allocator can
     * use the VCODEC_ALLOC_NON_CACHE_BUFFER ioctl for all buffers. */
    {
        void *h_util = dlopen("libvcodec_utility.so", RTLD_NOW);
        int (*pValInit)(void *) = h_util ? (int (*)(void *))dlsym(h_util, "eValInit") : NULL;
        if (pValInit) {
            uint8_t vp[32];
            memset(vp, 0, sizeof(vp));
            int vr = pValInit(vp);
            klog_str_int("[y1_vdec_hw] early eValInit rc=", vr);
        } else {
            klog_str("[y1_vdec_hw] early eValInit missing\n");
        }
    }

    if (!pCreate || !pInit || !pDecode || !pGetParam || !pDeInit || !pRelease) {
        klog_str("[y1_vdec_hw] missing eVDecDrv symbols\n");
        dlclose(h_drv);
        _exit(6);
    }

    VAL_HANDLE_T h_dec = NULL;
    VAL_RESULT_T cr = pCreate(&h_dec, VDEC_DRV_VIDEO_FORMAT_H264);
    if (cr != VAL_RESULT_NO_ERROR || !h_dec) {
        klog_str_int("[y1_vdec_hw] eVDecDrvCreate(H264) failed rc=", cr);
        dlclose(h_drv);
        _exit(7);
    }

    /* Bitstream & DPB M4U-mapped DMA allocations (populated after eVDecDrvInit -> eValInit) */
    uint8_t *bs_init_buf = (uint8_t *)malloc(VDEC_SHM_MAX_PKT);
    VAL_MEMORY_T bs_mem;
    memset(&bs_mem, 0, sizeof(bs_mem));
    int bs_mem_m4u = 0;

    VDEC_DRV_FRAMEBUF_T dpb[MAX_DPB_BUFS];
    VAL_MEMORY_T dpb_mem[MAX_DPB_BUFS];
    uint8_t  dpb_m4u[MAX_DPB_BUFS];
    uint8_t  dpb_in_use[MAX_DPB_BUFS];
    memset(dpb, 0, sizeof(dpb));
    memset(dpb_mem, 0, sizeof(dpb_mem));
    memset(dpb_m4u, 0, sizeof(dpb_m4u));
    memset(dpb_in_use, 0, sizeof(dpb_in_use));

    VDEC_DRV_SEQINFO_T seq;
    memset(&seq, 0, sizeof(seq));
    int inited = 0;
    uint32_t cur_w = 0, cur_h = 0, cur_bw = 0, cur_bh = 0;
    size_t dpb_frame_sz = 0;

    struct vdec_ipc_req req;
    struct vdec_ipc_rsp rsp;

    while (read_full(0, &req, sizeof(req)) == 0) {
        if (req.magic != VDEC_IPC_MAGIC)
            break;

        memset(&rsp, 0, sizeof(rsp));
        rsp.magic = VDEC_IPC_MAGIC;

        if (req.cmd == VDEC_CMD_CLOSE) {
            rsp.status = 0;
            write_full(1, &rsp, sizeof(rsp));
            break;
        }

        if (req.cmd == VDEC_CMD_FLUSH) {
            if (inited) {
                pDecode(h_dec, NULL, NULL);
                for (int i = 0; i < MAX_DPB_BUFS; i++) {
                    VDEC_DRV_FRAMEBUF_T *f = NULL;
                    pGetParam(h_dec, VDEC_DRV_GET_TYPE_GET_DISP_FRAME_BUFFER, NULL, &f);
                    pGetParam(h_dec, VDEC_DRV_GET_TYPE_GET_FREE_FRAME_BUFFER, NULL, &f);
                    dpb_in_use[i] = 0;
                }
            }
            rsp.status = 0;
            write_full(1, &rsp, sizeof(rsp));
            continue;
        }

        if (req.cmd == VDEC_CMD_INIT) {
            uint32_t sz = req.pkt_size;
            if (sz > VDEC_SHM_MAX_PKT) sz = VDEC_SHM_MAX_PKT;

            /* Allocate M4U-mapped bitstream buffer BEFORE eVDecDrvInit so we
             * never pass a raw userspace malloc VA as a physical/MVA address. */
            if (!bs_mem_m4u) {
                bs_mem.u4MemType   = VAL_MEM_TYPE_FOR_HW_CACHEABLE;
                bs_mem.u4MemSize   = VDEC_SHM_MAX_PKT;
                bs_mem.u4Alignment = 64;
                if (eVideoMemAlloc(&bs_mem, sizeof(bs_mem)) == VAL_RESULT_NO_ERROR &&
                    bs_mem.pvAlignMemVa != 0 && bs_mem.pvAlignMemPa != 0) {
                    bs_mem_m4u = 1;
                }
            }
            if (!bs_mem_m4u) {
                klog_str("[y1_vdec_hw] M4U bitstream alloc failed; aborting HW init safely\n");
                rsp.status = -1;
                write_full(1, &rsp, sizeof(rsp));
                continue;
            }

            memcpy((void *)(uintptr_t)bs_mem.pvAlignMemVa, shm_pkt, sz);

            VDEC_DRV_RINGBUF_T rb;
            memset(&rb, 0, sizeof(rb));
            rb.rBase.u4VA   = bs_mem.pvAlignMemVa;
            rb.rBase.u4PA   = bs_mem.pvAlignMemPa;
            rb.rBase.u4Size = VDEC_SHM_MAX_PKT;
            rb.u4Read       = rb.rBase.u4VA;
            rb.u4Write      = rb.rBase.u4VA + sz;

            klog_str("[y1_vdec_hw] calling eVDecDrvInit\n");
            VAL_RESULT_T ir = pInit(h_dec, &rb, &seq);
            klog_str_int("[y1_vdec_hw] eVDecDrvInit rc=", ir);
            if (ir == VAL_RESULT_NO_ERROR) {
                inited = 1;
                uint32_t pw = seq.u4PicWidth ? seq.u4PicWidth : 1280;
                uint32_t ph = seq.u4PicHeight ? seq.u4PicHeight : 720;
                cur_w  = (seq.u4DispWidth && seq.u4DispWidth <= pw) ? seq.u4DispWidth : pw;
                cur_h  = (seq.u4DispHeight && seq.u4DispHeight <= ph) ? seq.u4DispHeight : ph;
                cur_bw = (pw + 15U) & ~15U;
                cur_bh = (ph + 15U) & ~15U;
                dpb_frame_sz = (size_t)cur_bw * (size_t)cur_bh * 3 / 2;
                if (dpb_frame_sz > VDEC_SHM_MAX_YUV) {
                    klog_str("[y1_vdec_hw] frame too large for SHM\n");
                    rsp.status = -2;
                } else {
                    /* Allocate M4U-mapped DPB frame pool (never fall back to raw malloc VA) */
                    int alloc_ok = 1;
                    for (int i = 0; i < MAX_DPB_BUFS; i++) {
                        dpb_mem[i].u4MemType   = VAL_MEM_TYPE_FOR_HW_CACHEABLE;
                        dpb_mem[i].u4MemSize   = (uint32_t)dpb_frame_sz;
                        dpb_mem[i].u4Alignment = 64;
                        if (eVideoMemAlloc(&dpb_mem[i], sizeof(dpb_mem[i])) == VAL_RESULT_NO_ERROR &&
                            dpb_mem[i].pvAlignMemVa != 0 && dpb_mem[i].pvAlignMemPa != 0) {
                            dpb_m4u[i]     = 1;
                            dpb[i].u4VA    = dpb_mem[i].pvAlignMemVa;
                            dpb[i].u4PA    = dpb_mem[i].pvAlignMemPa;
                        } else {
                            alloc_ok = 0;
                            break;
                        }
                        dpb[i].u4Size      = (uint32_t)dpb_frame_sz;
                        dpb[i].u4Width     = cur_w;
                        dpb[i].u4Height    = cur_h;
                        dpb[i].u4BufWidth  = cur_bw;
                        dpb[i].u4BufHeight = cur_bh;
                        dpb_in_use[i]      = 0;
                    }
                    if (!alloc_ok) {
                        klog_str("[y1_vdec_hw] DPB allocation failed\n");
                        rsp.status = -3;
                    } else {
                        klog_str("[y1_vdec_hw] MT6572 HW VDEC initialized OK\n");
                        rsp.status     = 0;
                        rsp.width      = cur_w;
                        rsp.height     = cur_h;
                        rsp.y_stride   = cur_bw;
                        rsp.uv_stride  = cur_bw / 2;
                        rsp.buf_height = cur_bh;
                    }
                }
            } else {
                klog_str_int("[y1_vdec_hw] eVDecDrvInit failed rc=", ir);
                rsp.status = -1;
            }
            write_full(1, &rsp, sizeof(rsp));
            continue;
        }

        if (req.cmd == VDEC_CMD_DECODE) {
            if (!inited) {
                rsp.status = -1;
                write_full(1, &rsp, sizeof(rsp));
                continue;
            }

            /* Reclaim any freed DPB slots first */
            for (int r = 0; r < MAX_DPB_BUFS; r++) {
                VDEC_DRV_FRAMEBUF_T *freed = NULL;
                if (pGetParam(h_dec, VDEC_DRV_GET_TYPE_GET_FREE_FRAME_BUFFER, NULL, &freed) != VAL_RESULT_NO_ERROR || !freed)
                    break;
                for (int i = 0; i < MAX_DPB_BUFS; i++) {
                    if (&dpb[i] == freed) { dpb_in_use[i] = 0; break; }
                }
            }

            int slot = -1;
            for (int i = 0; i < MAX_DPB_BUFS; i++) {
                if (!dpb_in_use[i] && dpb[i].u4VA) { slot = i; break; }
            }
            if (slot < 0) {
                /* Force-free oldest slot if DPB pool is saturated */
                slot = 0;
                dpb_in_use[0] = 0;
            }

            uint32_t sz = req.pkt_size;
            if (sz > VDEC_SHM_MAX_PKT) sz = VDEC_SHM_MAX_PKT;

            VDEC_DRV_RINGBUF_T rb;
            memset(&rb, 0, sizeof(rb));
            if (sz > 0) {
                uint8_t *bs_dst = bs_mem_m4u ? (uint8_t *)(uintptr_t)bs_mem.pvAlignMemVa : bs_init_buf;
                uint32_t bs_va  = (uint32_t)(uintptr_t)bs_dst;
                uint32_t bs_pa  = bs_mem_m4u ? bs_mem.pvAlignMemPa : bs_va;
                memcpy(bs_dst, shm_pkt, sz);
                rb.rBase.u4VA   = bs_va;
                rb.rBase.u4PA   = bs_pa;
                rb.rBase.u4Size = VDEC_SHM_MAX_PKT;
                rb.u4Read       = bs_va;
                rb.u4Write      = bs_va + sz;
                rb.u4Timestamp  = (uint32_t)(req.pts_ms & 0xFFFFFFFFU);
            }

            dpb[slot].u4Timestamp = (uint32_t)(req.pts_ms & 0xFFFFFFFFU);
            dpb_in_use[slot] = 1;

            VAL_RESULT_T dr = pDecode(h_dec, sz > 0 ? &rb : NULL, &dpb[slot]);
            if (dr == VDEC_DRV_MRESULT_FATAL) {
                rsp.status = -3;
                write_full(1, &rsp, sizeof(rsp));
                continue;
            }

            VDEC_DRV_FRAMEBUF_T *disp = NULL;
            if (pGetParam(h_dec, VDEC_DRV_GET_TYPE_GET_DISP_FRAME_BUFFER, NULL, &disp) == VAL_RESULT_NO_ERROR &&
                disp && disp->u4VA != 0) {
                uint32_t fw = disp->u4Width ? disp->u4Width : cur_w;
                uint32_t fh = disp->u4Height ? disp->u4Height : cur_h;
                uint32_t bw = disp->u4BufWidth ? disp->u4BufWidth : cur_bw;
                uint32_t bh = disp->u4BufHeight ? disp->u4BufHeight : cur_bh;
                size_t y_sz = (size_t)bw * (size_t)bh;
                size_t total_copy = y_sz + (y_sz / 2);
                if (total_copy <= VDEC_SHM_MAX_YUV) {
                    memcpy(shm_yuv, (const void *)(uintptr_t)disp->u4VA, total_copy);
                    rsp.status     = 1;
                    rsp.width      = fw;
                    rsp.height     = fh;
                    rsp.y_stride   = bw;
                    rsp.uv_stride  = bw / 2;
                    rsp.buf_height = bh;
                    rsp.pts_ms     = req.pts_ms;
                } else {
                    rsp.status = 0;
                }
            } else {
                rsp.status = 0;
            }
            write_full(1, &rsp, sizeof(rsp));
        }
    }

    /* Stock eVDecDrvRelease frees the decoder instance buffer before
     * eValDeInit dereferences it. CMA mappings are unmapped immediately, so
     * calling it would fault. Exiting closes /dev/Vcodec and lets the driver
     * free all CMA buffers owned by this process. */
    (void)inited;
    (void)pDeInit;
    (void)pRelease;
    _exit(0);
}

static const struct b_structors g_bionic_structors = { NULL, NULL, NULL };

void _start_c(void *raw_args)
{
    __libc_init(raw_args, NULL, (int (*)(int, char **, char **))main, &g_bionic_structors);
    _exit(127);
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "mov r0, sp\n"
        "b _start_c\n"
    );
}
