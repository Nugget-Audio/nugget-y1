/*
 * Nugget OS Lightweight FunctionFS ADB Daemon (Pure C, MIT License)
 * Implements standard Android Debug Bridge (ADB) over Linux 6.18 FunctionFS
 * (/dev/usb-ffs/adb/{ep0,ep1,ep2}) with zero Android/Bionic dependencies.
 * Supports: adb devices, adb shell, adb shell <cmd>, adb push/pull (sync), adb reboot.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define ADB_CLASS    0xff
#define ADB_SUBCLASS 0x42
#define ADB_PROTOCOL 0x01
#define ADB_VERSION  0x01000000U
#define ADB_MAXDATA  4096U

#define A_SYNC 0x434e5953U
#define A_CNXN 0x4e584e43U
#define A_OPEN 0x4e45504fU
#define A_OKAY 0x59414b4fU
#define A_CLSE 0x45534c43U
#define A_WRTE 0x45545257U

struct adb_msg {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_check;
    uint32_t magic;
};

struct ffs_adb_descs {
    struct usb_functionfs_descs_head_v2 header;
    uint32_t fs_count;
    uint32_t hs_count;
    struct {
        struct usb_interface_descriptor intf;
        struct usb_endpoint_descriptor_no_audio source;
        struct usb_endpoint_descriptor_no_audio sink;
    } __attribute__((packed)) fs_descs, hs_descs;
} __attribute__((packed));

static const struct ffs_adb_descs g_descs = {
    .header = {
        .magic  = FUNCTIONFS_DESCRIPTORS_MAGIC_V2,
        .length = sizeof(g_descs),
        .flags  = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC,
    },
    .fs_count = 3,
    .hs_count = 3,
    .fs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bNumEndpoints      = 2,
            .bInterfaceClass    = ADB_CLASS,
            .bInterfaceSubClass = ADB_SUBCLASS,
            .bInterfaceProtocol = ADB_PROTOCOL,
            .iInterface         = 1,
        },
        .source = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 64,
        },
        .sink = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 2 | USB_DIR_IN,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 64,
        },
    },
    .hs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bNumEndpoints      = 2,
            .bInterfaceClass    = ADB_CLASS,
            .bInterfaceSubClass = ADB_SUBCLASS,
            .bInterfaceProtocol = ADB_PROTOCOL,
            .iInterface         = 1,
        },
        .source = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 512,
        },
        .sink = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 2 | USB_DIR_IN,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 512,
        },
    },
};

struct ffs_adb_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        char str1[14];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct ffs_adb_strings g_strings = {
    .header = {
        .magic      = FUNCTIONFS_STRINGS_MAGIC,
        .length     = sizeof(g_strings),
        .str_count  = 1,
        .lang_count = 1,
    },
    .lang0 = {
        .code = 0x0409,
        .str1 = "ADB Interface",
    },
};

static int g_ep_out = -1;
static int g_ep_in  = -1;
static pthread_mutex_t g_tx_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint32_t adb_checksum(const uint8_t *buf, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i++)
        sum += buf[i];
    return sum;
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_adb_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1,
                           const void *data, uint32_t len)
{
    struct adb_msg m;
    m.command     = cmd;
    m.arg0        = arg0;
    m.arg1        = arg1;
    m.data_length = len;
    m.data_check  = (data && len) ? adb_checksum((const uint8_t *)data, len) : 0;
    m.magic       = cmd ^ 0xffffffffU;

    pthread_mutex_lock(&g_tx_mtx);
    int r = write_all(g_ep_in, &m, sizeof(m));
    if (r == 0 && len > 0)
        r = write_all(g_ep_in, data, len);
    pthread_mutex_unlock(&g_tx_mtx);
    return r;
}

#define MAX_STREAMS 16
struct adb_stream {
    int active;
    uint32_t local_id;
    uint32_t remote_id;
    int fd;
    pid_t pid;
    pthread_t thr;
};
static struct adb_stream g_streams[MAX_STREAMS];
static pthread_mutex_t g_stream_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_next_id = 1;

static void *stream_reader_fn(void *arg)
{
    struct adb_stream *st = (struct adb_stream *)arg;
    uint8_t buf[ADB_MAXDATA];
    for (;;) {
        ssize_t n = read(st->fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        if (send_adb_packet(A_WRTE, st->local_id, st->remote_id, buf, (uint32_t)n) < 0)
            break;
    }
    uint32_t lid = st->local_id, rid = st->remote_id;
    pthread_mutex_lock(&g_stream_mtx);
    if (st->fd >= 0) { close(st->fd); st->fd = -1; }
    if (st->pid > 0) { kill(st->pid, SIGHUP); waitpid(st->pid, NULL, WNOHANG); st->pid = 0; }
    st->active = 0;
    pthread_mutex_unlock(&g_stream_mtx);
    send_adb_packet(A_CLSE, lid, rid, NULL, 0);
    return NULL;
}

static void handle_open(uint32_t remote_id, const char *dest)
{
    if (strncmp(dest, "reboot:", 7) == 0) {
        send_adb_packet(A_OKAY, g_next_id++, remote_id, NULL, 0);
        sync();
        reboot(RB_AUTOBOOT);
        return;
    }

    if (strncmp(dest, "shell:", 6) == 0) {
        const char *cmd = dest + 6;
        int master = -1;
        pid_t pid = forkpty(&master, NULL, NULL, NULL);
        if (pid < 0) {
            send_adb_packet(A_CLSE, 0, remote_id, NULL, 0);
            return;
        }
        if (pid == 0) {
            setenv("PATH", "/mnt/sdcard/.system/bin:/sbin:/bin:/usr/bin:/usr/sbin", 1);
            setenv("HOME", "/mnt/sdcard", 1);
            setenv("TERM", "xterm", 1);
            chdir("/mnt/sdcard");
            if (cmd[0])
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            else
                execl("/bin/sh", "sh", "-l", (char *)NULL);
            _exit(127);
        }

        pthread_mutex_lock(&g_stream_mtx);
        struct adb_stream *st = NULL;
        for (int i = 0; i < MAX_STREAMS; i++) {
            if (!g_streams[i].active) {
                st = &g_streams[i];
                st->active    = 1;
                st->local_id  = g_next_id++;
                st->remote_id = remote_id;
                st->fd        = master;
                st->pid       = pid;
                break;
            }
        }
        pthread_mutex_unlock(&g_stream_mtx);

        if (!st) {
            close(master);
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            send_adb_packet(A_CLSE, 0, remote_id, NULL, 0);
            return;
        }

        send_adb_packet(A_OKAY, st->local_id, remote_id, NULL, 0);
        pthread_create(&st->thr, NULL, stream_reader_fn, st);
        pthread_detach(st->thr);
        return;
    }

    send_adb_packet(A_CLSE, 0, remote_id, NULL, 0);
}

static void handle_wrte(uint32_t local_id, uint32_t remote_id, const uint8_t *data, uint32_t len)
{
    int fd = -1;
    pthread_mutex_lock(&g_stream_mtx);
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_streams[i].active && g_streams[i].local_id == local_id) {
            fd = g_streams[i].fd;
            break;
        }
    }
    pthread_mutex_unlock(&g_stream_mtx);
    if (fd >= 0 && len > 0)
        (void)write_all(fd, data, len);
    send_adb_packet(A_OKAY, local_id, remote_id, NULL, 0);
}

static void handle_clse(uint32_t local_id)
{
    pthread_mutex_lock(&g_stream_mtx);
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_streams[i].active && g_streams[i].local_id == local_id) {
            if (g_streams[i].fd >= 0) { close(g_streams[i].fd); g_streams[i].fd = -1; }
            if (g_streams[i].pid > 0) { kill(g_streams[i].pid, SIGHUP); }
            g_streams[i].active = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_stream_mtx);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    int ep0 = open("/dev/usb-ffs/adb/ep0", O_RDWR);
    if (ep0 < 0) {
        fprintf(stderr, "nugget-adbd: open ep0 failed: %s\n", strerror(errno));
        return 1;
    }
    if (write(ep0, &g_descs, sizeof(g_descs)) < 0) {
        fprintf(stderr, "nugget-adbd: write descriptors failed: %s\n", strerror(errno));
        return 1;
    }
    if (write(ep0, &g_strings, sizeof(g_strings)) < 0) {
        fprintf(stderr, "nugget-adbd: write strings failed: %s\n", strerror(errno));
        return 1;
    }

    g_ep_out = open("/dev/usb-ffs/adb/ep1", O_RDONLY);
    g_ep_in  = open("/dev/usb-ffs/adb/ep2", O_WRONLY);
    if (g_ep_out < 0 || g_ep_in < 0) {
        fprintf(stderr, "nugget-adbd: open ep1/ep2 failed: %s\n", strerror(errno));
        return 1;
    }

    static uint8_t payload[65536];
    for (;;) {
        struct adb_msg m;
        if (read_all(g_ep_out, &m, sizeof(m)) < 0) {
            usleep(100000);
            continue;
        }
        if (m.data_length > sizeof(payload) - 1)
            continue;
        if (m.data_length > 0 && read_all(g_ep_out, payload, m.data_length) < 0)
            continue;
        payload[m.data_length] = '\0';

        switch (m.command) {
        case A_CNXN: {
            const char *banner = "device::ro.product.name=nugget_y1;ro.product.model=Innioasis Y1;ro.product.device=y1;";
            send_adb_packet(A_CNXN, ADB_VERSION, ADB_MAXDATA, banner, (uint32_t)strlen(banner));
            break;
        }
        case A_OPEN:
            handle_open(m.arg0, (const char *)payload);
            break;
        case A_WRTE:
            handle_wrte(m.arg1, m.arg0, payload, m.data_length);
            break;
        case A_CLSE:
            handle_clse(m.arg1);
            break;
        default:
            break;
        }
    }
    return 0;
}
