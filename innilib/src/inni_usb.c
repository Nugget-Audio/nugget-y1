/***************************************************************************
 * liby1 - Android USB Mass Storage Gadget Driver (MT6572)
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <time.h>
#include <linux/rtc.h>
#include <linux/fs.h>

#include "innilib.h"
#include "inni_backend.h"

#define INNI_CFGFS_ROOT   "/sys/kernel/config"
#define INNI_CFGFS_GADGET "/sys/kernel/config/usb_gadget/nugget"

static bool use_configfs_usb(void)
{
    if (access("/sys/class/android_usb/android0/enable", F_OK) == 0)
        return false;
    return true;
}

static bool cfgfs_ensure_mounted(void)
{
    if (access(INNI_CFGFS_ROOT "/usb_gadget", F_OK) == 0)
        return true;
    mkdir(INNI_CFGFS_ROOT, 0755);
    if (mount("configfs", INNI_CFGFS_ROOT, "configfs", 0, NULL) == 0 || errno == EBUSY) {
        return access(INNI_CFGFS_ROOT "/usb_gadget", F_OK) == 0;
    }
    return false;
}

static bool cfgfs_find_udc(char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return false;
    out[0] = '\0';
    DIR *d = opendir("/sys/class/udc");
    if (!d)
        return false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        snprintf(out, out_sz, "%s", ent->d_name);
        closedir(d);
        return true;
    }
    closedir(d);
    return false;
}

static bool cfgfs_write_raw(const char *path, const char *val, size_t len)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t w = write(fd, val, len);
    close(fd);
    return w == (ssize_t)len;
}

static bool cfgfs_write_str(const char *path, const char *val)
{
    if (!val)
        return false;
    return cfgfs_write_raw(path, val, strlen(val));
}

static bool storage_attached = false;
static bool usb_perf_boosted = false;
static char saved_scheduler[32] = "cfq";
static char saved_read_ahead[16] = "128";
static bool saved_queue_params = false;
static uint64_t g_pre_usb_sys_hash = 0;
static bool g_pre_usb_sys_valid = false;

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t hash_dir_tree(const char *path, uint64_t h)
{
    DIR *d = opendir(path);
    if (!d)
        return h;

    struct dirent *ent;
    char child[512];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (strcmp(ent->d_name, "inni_debug.txt") == 0 ||
            strcmp(ent->d_name, "y1_debug.txt") == 0 ||
            strcmp(ent->d_name, "y1_boot_dmesg.txt") == 0 ||
            strcmp(ent->d_name, "y1_vdec.log") == 0 ||
            strcmp(ent->d_name, "boot_stderr.txt") == 0 ||
            strcmp(ent->d_name, "boot_trace.txt") == 0 ||
            strcmp(ent->d_name, "bt_log.txt") == 0 ||
            strcmp(ent->d_name, "rtc.dat") == 0)
            continue;

        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        struct stat st;
        if (lstat(child, &st) != 0)
            continue;

        h = fnv1a_update(h, child, strlen(child) + 1);
        uint64_t meta[3] = {
            (uint64_t)st.st_mode,
            (uint64_t)st.st_size,
            (uint64_t)st.st_mtime
        };
        h = fnv1a_update(h, meta, sizeof(meta));

        if (S_ISDIR(st.st_mode))
            h = hash_dir_tree(child, h);
    }
    closedir(d);
    return h;
}

static uint64_t compute_sys_tree_hash(void)
{
    uint64_t h = 14695981039346656037ULL;
    h = hash_dir_tree("/mnt/sdcard/.system", h);
    return h;
}

static void check_sys_tree_modified_and_reboot(void)
{
    if (!g_pre_usb_sys_valid)
        return;

    g_pre_usb_sys_valid = false;
    uint64_t post_hash = compute_sys_tree_hash();
    if (post_hash != g_pre_usb_sys_hash) {
        inni_log("[liby1-usb] .system modified over USB; rebooting...\n");
        sync();
        inni_sys_reboot();
    }
}

static void write_usb_line(const char *path, const char *value)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s\n", value ? value : "");
    inni_sysfs_write(path, buf);
}

static void read_active_scheduler(const char *path, char *out, size_t out_sz)
{
    char buf[256];
    if (!inni_sysfs_read(path, buf, sizeof(buf)))
        return;

    char *lb = strchr(buf, '[');
    char *rb = lb ? strchr(lb + 1, ']') : NULL;
    if (lb && rb && (size_t)(rb - lb - 1) < out_sz) {
        size_t n = (size_t)(rb - lb - 1);
        memcpy(out, lb + 1, n);
        out[n] = '\0';
    }
}

static bool read_usb_perf_tune_setting(void)
{
    static const char * const paths[] = {
        "/mnt/sdcard/.system/configapp/settings.conf",
        "/.system/configapp/settings.conf",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f)
            continue;
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char key[64];
            int val = 0;
            if (sscanf(line, "%63[^=]=%d", key, &val) == 2 &&
                strcmp(key, "usb_perf_tune") == 0) {
                fclose(f);
                return val != 0;
            }
        }
        fclose(f);
    }
    return true;
}

void inni_usb_tune_performance(bool enable)
{
    static const char * const sched_path = "/sys/block/mmcblk1/queue/scheduler";
    static const char * const ra_path    = "/sys/block/mmcblk1/queue/read_ahead_kb";
    static const char * const bdi_ra     = "/sys/block/mmcblk1/bdi/read_ahead_kb";

    if (enable) {
        if (!saved_queue_params) {
            read_active_scheduler(sched_path, saved_scheduler, sizeof(saved_scheduler));
            char ra_buf[16];
            if (inni_sysfs_read(ra_path, ra_buf, sizeof(ra_buf))) {
                int v = atoi(ra_buf);
                if (v > 0)
                    snprintf(saved_read_ahead, sizeof(saved_read_ahead), "%d", v);
            }
            saved_queue_params = true;
        }

        if (!inni_sysfs_write(sched_path, "noop\n"))
            inni_sysfs_write(sched_path, "deadline\n");

        inni_sysfs_write(ra_path, "2048\n");
        inni_sysfs_write(bdi_ra, "2048\n");
        if (!inni_sysfs_write("/sys/block/mmcblk1/queue/nr_requests", "512\n"))
            inni_sysfs_write("/sys/block/mmcblk1/queue/nr_requests", "256\n");
        inni_sysfs_write("/sys/block/mmcblk1/queue/iostats", "0\n");
        inni_sysfs_write("/sys/block/mmcblk1/queue/add_random", "0\n");
        inni_sysfs_write("/sys/block/mmcblk1/queue/nomerges", "0\n");

        int hw_max = 0;
        if (inni_sysfs_read_int("/sys/block/mmcblk1/queue/max_hw_sectors_kb", &hw_max) && hw_max > 128) {
            int target_kb = (hw_max > 512) ? 512 : hw_max;
            char kb_str[16];
            snprintf(kb_str, sizeof(kb_str), "%d\n", target_kb);
            inni_sysfs_write("/sys/block/mmcblk1/queue/max_sectors_kb", kb_str);
        }

        if (!usb_perf_boosted) {
            inni_sysfs_write("/proc/sys/vm/dirty_background_ratio", "5\n");
            inni_sysfs_write("/proc/sys/vm/dirty_ratio", "60\n");
            inni_sysfs_write("/proc/sys/vm/dirty_writeback_centisecs", "100\n");
            inni_sysfs_write("/proc/cpufreq/usb_raise_freq", "1\n");
            inni_cpu_boost_for_conversion(true);
            usb_perf_boosted = true;
        }
        inni_log("[liby1-usb] USB 2.0 mass-storage performance tuning enabled (noop, 2MB RA, 1.3GHz dual-core)\n");
    } else {
        if (saved_queue_params) {
            write_usb_line(sched_path, saved_scheduler);
            write_usb_line(ra_path, saved_read_ahead);
            write_usb_line(bdi_ra, saved_read_ahead);
        } else {
            inni_sysfs_write(sched_path, "cfq\n");
            inni_sysfs_write(ra_path, "128\n");
            inni_sysfs_write(bdi_ra, "128\n");
        }
        inni_sysfs_write("/sys/block/mmcblk1/queue/nr_requests", "128\n");
        inni_sysfs_write("/sys/block/mmcblk1/queue/iostats", "1\n");

        if (usb_perf_boosted) {
            inni_sysfs_write("/proc/sys/vm/dirty_background_ratio", "10\n");
            inni_sysfs_write("/proc/sys/vm/dirty_ratio", "20\n");
            inni_sysfs_write("/proc/sys/vm/dirty_writeback_centisecs", "60000\n");
            inni_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            inni_cpu_boost_for_conversion(false);
            usb_perf_boosted = false;
        }
    }
}

/* Linux f_mass_storage enforces: if (count > 28) return -EINVAL;
 * Appending a newline causes 28-char inquiry strings to be 29 bytes and silently fail.
 * Write exact raw bytes without newline across all possible lun inquiry sysfs nodes. */
static void write_inquiry_string(const char *inq)
{
    static const char * const inq_paths[] = {
        "/sys/class/android_usb/android0/f_mass_storage/lun0/inquiry_string",
        "/sys/class/android_usb/android0/f_mass_storage/lun1/inquiry_string",
        "/sys/class/android_usb/android0/f_mass_storage/lun/inquiry_string",
        "/sys/class/android_usb/android0/f_mass_storage/inquiry_string",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun0/inquiry_string",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun1/inquiry_string",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun/inquiry_string",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/inquiry_string",
        NULL
    };
    static const char * const cdrom_paths[] = {
        "/sys/class/android_usb/android0/f_mass_storage/lun0/cdrom",
        "/sys/class/android_usb/android0/f_mass_storage/lun1/cdrom",
        "/sys/class/android_usb/android0/f_mass_storage/lun/cdrom",
        "/sys/class/android_usb/android0/f_mass_storage/cdrom",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun0/cdrom",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun1/cdrom",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/lun/cdrom",
        "/sys/devices/virtual/android_usb/android0/f_mass_storage/cdrom",
        NULL
    };
    for (int i = 0; cdrom_paths[i]; i++) {
        inni_sysfs_write(cdrom_paths[i], "0");
    }
    if (!inq)
        return;
    size_t len = strlen(inq);
    if (len > 28)
        len = 28;
    for (int i = 0; inq_paths[i]; i++) {
        int fd = open(inq_paths[i], O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t w = write(fd, inq, len);
            (void)w;
            close(fd);
        }
    }
}

static const char *find_sd_device(void)
{
    if (access("/dev/block/mmcblk1", F_OK) == 0)
        return "/dev/block/mmcblk1";
    if (access("/dev/mmcblk1", F_OK) == 0)
        return "/dev/mmcblk1";
    if (access("/dev/block/mmcblk1p1", F_OK) == 0)
        return "/dev/block/mmcblk1p1";
    if (access("/dev/mmcblk1p1", F_OK) == 0)
        return "/dev/mmcblk1p1";
    return NULL;
}

static const char *find_ext_device(void)
{
    if (access("/dev/block/mmcblk1p2", F_OK) == 0)
        return "/dev/block/mmcblk1p2";
    if (access("/dev/mmcblk1p2", F_OK) == 0)
        return "/dev/mmcblk1p2";
    return NULL;
}

bool inni_usb_is_serial_active(void)
{
    char buf[64];
    if (use_configfs_usb()) {
        if (access(INNI_CFGFS_GADGET "/configs/c.1/acm.usb0", F_OK) == 0 &&
            inni_sysfs_read(INNI_CFGFS_GADGET "/UDC", buf, sizeof(buf)) &&
            buf[0] != '\0') {
            return true;
        }
        return false;
    }
    if (inni_sysfs_read("/sys/class/android_usb/android0/functions", buf, sizeof(buf))) {
        if (strstr(buf, "acm") != NULL || strstr(buf, "adb") != NULL)
            return true;
    }
    return false;
}

#define INNI_IPOD_MODE_FLAG_PATH "/mnt/sdcard/.system/ipod_usb_mode"
#define INNI_ROCKBOX_CFG_PATH    "/mnt/sdcard/.rockbox/config.cfg"
#define IPOD_5G_VID            "05ac"
#define IPOD_5G_PID            "1209"
#define IPOD_5G_BCD_DEVICE     "0002"
#define IPOD_5G_MANUFACTURER   "Apple"
#define IPOD_5G_PRODUCT        "iPod"
#define IPOD_5G_DEFAULT_GUID   "000A270019B48C1F"
#define IPOD_5G_INQUIRY        "Apple   iPod            1.62"

static int g_ipod_usb_mode = -1;

void inni_usb_set_ipod_mode(bool enabled)
{
    g_ipod_usb_mode = enabled ? 1 : 0;
    FILE *fp = fopen(INNI_IPOD_MODE_FLAG_PATH, "w");
    if (fp) {
        fprintf(fp, "%d\n", g_ipod_usb_mode);
        fclose(fp);
    }
    inni_logf("[liby1-usb] iPod 5.5G USB mode set to %s\n", enabled ? "ON" : "OFF");
}

bool inni_usb_get_ipod_mode(void)
{
    if (g_ipod_usb_mode >= 0)
        return g_ipod_usb_mode != 0;

    char buf[32];
    if (inni_sysfs_read(INNI_IPOD_MODE_FLAG_PATH, buf, sizeof(buf))) {
        g_ipod_usb_mode = (atoi(buf) != 0) ? 1 : 0;
        return g_ipod_usb_mode != 0;
    }

    FILE *cfg = fopen(INNI_ROCKBOX_CFG_PATH, "r");
    if (cfg) {
        char line[256];
        while (fgets(line, sizeof(line), cfg)) {
            if (strncmp(line, "y1 ipod usb mode:", 17) == 0) {
                const char *val = line + 17;
                while (*val == ' ' || *val == '\t') val++;
                g_ipod_usb_mode = (strncmp(val, "on", 2) == 0 || *val == '1') ? 1 : 0;
                fclose(cfg);
                return g_ipod_usb_mode != 0;
            }
        }
        fclose(cfg);
    }

    g_ipod_usb_mode = 0;
    return false;
}

static void read_ipod_usb_serial(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s", IPOD_5G_DEFAULT_GUID);
    FILE *fp = fopen("/mnt/sdcard/iPod_Control/Device/SysInfo", "r");
    if (!fp)
        return;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "FirewireGuid:", 13) == 0) {
            const char *p = line + 13;
            while (*p == ' ' || *p == '\t') p++;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
                p += 2;
            size_t n = 0;
            while (n + 1 < out_sz &&
                   ((p[n] >= '0' && p[n] <= '9') ||
                    (p[n] >= 'a' && p[n] <= 'f') ||
                    (p[n] >= 'A' && p[n] <= 'F'))) {
                char c = p[n];
                if (c >= 'a' && c <= 'f')
                    c = (char)(c - 'a' + 'A');
                out[n++] = c;
            }
            if (n >= 8)
                out[n] = '\0';
            else
                snprintf(out, out_sz, "%s", IPOD_5G_DEFAULT_GUID);
            break;
        }
    }
    fclose(fp);
}

static bool attach_mass_storage_configfs(const char *target, bool ipod_mode)
{
    if (!cfgfs_ensure_mounted()) {
        inni_log("[innilib-usb] ERROR: configfs not available at /sys/kernel/config/usb_gadget\n");
        return false;
    }

    char udc[128];
    if (!cfgfs_find_udc(udc, sizeof(udc))) {
        inni_log("[innilib-usb] ERROR: No UDC found in /sys/class/udc/\n");
        return false;
    }

    /* Create ConfigFS gadget skeleton */
    mkdir(INNI_CFGFS_GADGET, 0755);
    /* Unbind UDC first before modifying descriptors or functions */
    cfgfs_write_str(INNI_CFGFS_GADGET "/UDC", "\n");
    unlink(INNI_CFGFS_GADGET "/configs/c.1/mass_storage.usb0");
    unlink(INNI_CFGFS_GADGET "/configs/c.1/acm.usb0");
    unlink(INNI_CFGFS_GADGET "/configs/c.1/ffs.adb");
    unlink(INNI_CFGFS_GADGET "/configs/c.2/mass_storage.usb0");
    rmdir(INNI_CFGFS_GADGET "/configs/c.2/strings/0x409");
    rmdir(INNI_CFGFS_GADGET "/configs/c.2");

    mkdir(INNI_CFGFS_GADGET "/strings", 0755);
    mkdir(INNI_CFGFS_GADGET "/strings/0x409", 0755);
    mkdir(INNI_CFGFS_GADGET "/configs", 0755);
    mkdir(INNI_CFGFS_GADGET "/configs/c.1", 0755);
    mkdir(INNI_CFGFS_GADGET "/configs/c.1/strings", 0755);
    mkdir(INNI_CFGFS_GADGET "/configs/c.1/strings/0x409", 0755);
    mkdir(INNI_CFGFS_GADGET "/functions", 0755);
    mkdir(INNI_CFGFS_GADGET "/functions/mass_storage.usb0", 0755);

    cfgfs_write_str(INNI_CFGFS_GADGET "/bcdUSB", "0x0200\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/bMaxPacketSize0", "0x40\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/bDeviceClass", "0x00\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/bDeviceSubClass", "0x00\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/bDeviceProtocol", "0x00\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.1/bmAttributes", ipod_mode ? "0xc0\n" : "0x80\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.1/MaxPower", "500\n");

    const char *inq = "Innioasis_Y1_Player_____0100";
    if (ipod_mode) {
        char serial[32];
        char dev_serial[32] = "8K7289LAV9K";
        read_ipod_usb_serial(serial, sizeof(serial));
        FILE *sfp = fopen("/mnt/sdcard/iPod_Control/Device/SysInfo", "r");
        if (sfp) {
            char sline[256];
            while (fgets(sline, sizeof(sline), sfp)) {
                if (strncmp(sline, "pszSerialNumber:", 16) == 0) {
                    const char *p = sline + 16;
                    while (*p == ' ' || *p == '\t') p++;
                    size_t n = 0;
                    while (n + 1 < sizeof(dev_serial) &&
                           ((p[n] >= '0' && p[n] <= '9') ||
                            (p[n] >= 'A' && p[n] <= 'Z') ||
                            (p[n] >= 'a' && p[n] <= 'z'))) {
                        dev_serial[n] = p[n];
                        n++;
                    }
                    if (n > 0)
                        dev_serial[n] = '\0';
                    break;
                }
            }
            fclose(sfp);
        }
        const char *vpd_proc = inni_backend_get()->ipod_vpd_proc;
        if (vpd_proc) {
            char vpd_cmd[96];
            snprintf(vpd_cmd, sizeof(vpd_cmd), "on %s %s\n", dev_serial, serial);
            inni_sysfs_write(vpd_proc, vpd_cmd);
        }

        cfgfs_write_str(INNI_CFGFS_GADGET "/idVendor", "0x" IPOD_5G_VID "\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/idProduct", "0x" IPOD_5G_PID "\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/bcdDevice", "0x" IPOD_5G_BCD_DEVICE "\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/manufacturer", IPOD_5G_MANUFACTURER "\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/product", IPOD_5G_PRODUCT "\n");
        char ser_line[40];
        snprintf(ser_line, sizeof(ser_line), "%s\n", serial);
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/serialnumber", ser_line);
        cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.1/strings/0x409/configuration", "iPod Mass Storage\n");
        inq = IPOD_5G_INQUIRY;
        inni_logf("[innilib-usb] ConfigFS iPod 5.5G mode (VID=0x%s PID=0x%s Serial=%s, UDC=%s)\n",
                  IPOD_5G_VID, IPOD_5G_PID, serial, udc);
    } else {
        const char *vpd_proc = inni_backend_get()->ipod_vpd_proc;
        if (vpd_proc)
            inni_sysfs_write(vpd_proc, "off\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/idVendor", "0x0e8d\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/idProduct", "0x0001\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/bcdDevice", "0x0100\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/manufacturer", "Innioasis\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/product", inni_device_name());
        cfgfs_write_str(INNI_CFGFS_GADGET "/strings/0x409/serialnumber", "0123456789ABCDEF\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.1/strings/0x409/configuration", "Mass Storage\n");
        inni_logf("[innilib-usb] ConfigFS Mass Storage mode (dev=%s, UDC=%s)\n", target, udc);
    }

    /* Flush pending filesystem writes before exposing backing block device */
    sync();
    if (!inni_kernel_is_nugget()) {
        int bfd = open(target, O_RDONLY | O_CLOEXEC);
        if (bfd >= 0) {
            (void)ioctl(bfd, BLKFLSBUF, 0);
            close(bfd);
        }
    }

    /* Configure mass_storage.usb0 LUN0 */
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/stall", "0\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/cdrom", "0\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/removable", "1\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/ro", "0\n");
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/nofua", "1\n");
    {
        size_t inq_len = strlen(inq);
        if (inq_len > 28) inq_len = 28;
        cfgfs_write_raw(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/inquiry_string", inq, inq_len);
    }
    cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/file", target);

    /* Secondary LUN1 only in normal mode when ext storage exists (iPod requires strictly 1 LUN) */
    if (!ipod_mode) {
        const char *ext = find_ext_device();
        if (ext) {
            mkdir(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1", 0755);
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/cdrom", "0\n");
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/removable", "1\n");
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/ro", "0\n");
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/nofua", "1\n");
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/file", ext);
        } else {
            cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/file", "\n");
            rmdir(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1");
        }
    } else {
        cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/file", "\n");
        rmdir(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1");
    }

    (void)symlink(INNI_CFGFS_GADGET "/functions/mass_storage.usb0",
                  INNI_CFGFS_GADGET "/configs/c.1/mass_storage.usb0");

    /* Authentic iPod 5.5G exposes 2 USB configurations (bNumConfigurations = 2).
     * macOS AMPDevicesAgent ITIPodValidateUSBConfiguration asserts (numConfigurations == 2)
     * and rejects single-configuration gadgets with RegisterIPodDevice failed (1137). */
    if (ipod_mode) {
        mkdir(INNI_CFGFS_GADGET "/configs/c.2", 0755);
        mkdir(INNI_CFGFS_GADGET "/configs/c.2/strings", 0755);
        mkdir(INNI_CFGFS_GADGET "/configs/c.2/strings/0x409", 0755);
        cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.2/bmAttributes", "0xc0\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.2/MaxPower", "500\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/configs/c.2/strings/0x409/configuration", "iPod Mass Storage\n");
        (void)symlink(INNI_CFGFS_GADGET "/functions/mass_storage.usb0",
                      INNI_CFGFS_GADGET "/configs/c.2/mass_storage.usb0");
    }

    g_pre_usb_sys_hash = compute_sys_tree_hash();
    g_pre_usb_sys_valid = true;

    inni_usb_tune_performance(read_usb_perf_tune_setting());

    char udc_line[140];
    snprintf(udc_line, sizeof(udc_line), "%s\n", udc);
    if (!cfgfs_write_str(INNI_CFGFS_GADGET "/UDC", udc_line)) {
        inni_logf("[innilib-usb] ERROR: Failed to bind UDC '%s' (errno=%d)\n", udc, errno);
        return false;
    }

    storage_attached = true;
    return true;
}

bool inni_usb_attach_mass_storage(void)
{
    if (inni_usb_is_serial_active())
        return false;

    const char *target = find_sd_device();
    if (!target)
        return false;

    bool ipod_mode = inni_usb_get_ipod_mode();
    if (ipod_mode)
        inni_ipod_ensure_device_files();

    sync();

    if (use_configfs_usb())
        return attach_mass_storage_configfs(target, ipod_mode);

    write_usb_line("/sys/class/android_usb/android0/enable", "0");
    write_usb_line("/sys/class/android_usb/android0/functions", "mass_storage");
    write_usb_line("/sys/class/android_usb/android0/bDeviceClass", "0");
    write_usb_line("/sys/class/android_usb/android0/bDeviceSubClass", "0");
    write_usb_line("/sys/class/android_usb/android0/bDeviceProtocol", "0");
    if (ipod_mode) {
        char serial[32];
        read_ipod_usb_serial(serial, sizeof(serial));

        if (access("/lib/modules/ipod_vpd.ko", F_OK) == 0 &&
            access("/sys/module/ipod_vpd", F_OK) != 0) {
            char dev_serial[32] = "8K7289LAV9K";
            FILE *sfp = fopen("/mnt/sdcard/iPod_Control/Device/SysInfo", "r");
            if (sfp) {
                char sline[256];
                while (fgets(sline, sizeof(sline), sfp)) {
                    if (strncmp(sline, "pszSerialNumber:", 16) == 0) {
                        const char *p = sline + 16;
                        while (*p == ' ' || *p == '\t') p++;
                        size_t n = 0;
                        while (n + 1 < sizeof(dev_serial) &&
                               ((p[n] >= '0' && p[n] <= '9') ||
                                (p[n] >= 'A' && p[n] <= 'Z') ||
                                (p[n] >= 'a' && p[n] <= 'z'))) {
                            dev_serial[n] = p[n];
                            n++;
                        }
                        if (n > 0)
                            dev_serial[n] = '\0';
                        break;
                    }
                }
                fclose(sfp);
            }
            char cmd[256];
            snprintf(cmd, sizeof(cmd),
                     "insmod /lib/modules/ipod_vpd.ko serial=%s guid=%s",
                     dev_serial, serial);
            (void)!system(cmd);
        }

        write_usb_line("/sys/class/android_usb/android0/idVendor", IPOD_5G_VID);
        write_usb_line("/sys/class/android_usb/android0/idProduct", IPOD_5G_PID);
        write_usb_line("/sys/class/android_usb/android0/bcdDevice", IPOD_5G_BCD_DEVICE);
        write_usb_line("/sys/class/android_usb/android0/iManufacturer", IPOD_5G_MANUFACTURER);
        write_usb_line("/sys/class/android_usb/android0/iProduct", IPOD_5G_PRODUCT);
        write_usb_line("/sys/class/android_usb/android0/iSerial", serial);
        write_inquiry_string(IPOD_5G_INQUIRY);
        /* Disable MediaTek BICR (Built-in CD-ROM) so the device presents as a
         * Direct Access Disk (SCSI TYPE_DISK 0x00), NOT a virtual CD-ROM ("File-CD Gadget").
         */
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/bicr", "0");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/nluns", "1");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/luns", "1");
        inni_logf("[liby1-usb] Spoofing iPod 5.5G (VID=%s PID=%s Serial=%s, Single LUN)\n",
                IPOD_5G_VID, IPOD_5G_PID, serial);
    } else {
        if (access("/sys/module/ipod_vpd", F_OK) == 0)
            (void)!system("rmmod ipod_vpd");
        write_usb_line("/sys/class/android_usb/android0/idVendor", "0e8d");
        write_usb_line("/sys/class/android_usb/android0/idProduct", "0001");
        write_usb_line("/sys/class/android_usb/android0/bcdDevice", "0100");
        write_usb_line("/sys/class/android_usb/android0/iManufacturer", "Innioasis");
        write_usb_line("/sys/class/android_usb/android0/iProduct", "Y1 Player");
        write_usb_line("/sys/class/android_usb/android0/iSerial", "0123456789ABCDEF");
        write_inquiry_string("Innioasis_Y1_Player_____0100");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/bicr", "0");
    }

    /* Flush all pending filesystem writes (e.g. Play Counts, OTGPlaylistInfo,
     * iTunesDB playlist edits) to the SD card before exposing LUN0 to host. */
    sync();
    if (!inni_kernel_is_nugget()) {
        int bfd = open(target, O_RDONLY | O_CLOEXEC);
        if (bfd >= 0) {
            (void)ioctl(bfd, BLKFLSBUF, 0);
            close(bfd);
        }
    }

    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun0/file", target);
    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun/file", target);
    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun0/nofua", "1");
    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun/nofua", "1");
    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun0/ro", "0");
    write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun/ro", "0");

    /* iTunes / Apple iPod requires strictly 1 LUN. Secondary LUN causes iTunes detection to fail. */
    if (!ipod_mode) {
        const char *ext = find_ext_device();
        if (ext) {
            write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/file", ext);
            write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/nofua", "1");
            write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/ro", "0");
        } else {
            write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "");
        }
    } else {
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "");
    }

    g_pre_usb_sys_hash = compute_sys_tree_hash();
    g_pre_usb_sys_valid = true;

    inni_usb_tune_performance(read_usb_perf_tune_setting());
    write_usb_line("/sys/class/android_usb/android0/enable", "1");
    storage_attached = true;
    return true;
}

#define INNI_RTC_SAVE_PATH       "/mnt/sdcard/.rockbox/rtc.dat"
#define INNI_RTC_SAVE_PATH_ALT   "/mnt/sdcard/.system/rtc.dat"
#define INNI_RTC_MIN_VALID_EPOCH 1672531200LL /* 2023-01-01 00:00:00 UTC */
#define INNI_RTC_MAX_VALID_EPOCH 4102444800LL /* 2100-01-01 00:00:00 UTC */
#define INNI_RTC_INT32_MAX       2147483647LL /* 2038-01-19 03:14:07 UTC */

static bool    g_rtc_synced = false;
static bool    g_rtc_use_mono = false;
static int64_t g_rtc_base_epoch64 = 0;
static int64_t g_rtc_base_mono_sec = 0;
static int64_t g_rtc_last_saved_epoch = 0;

static void inni_rtc_ensure_dev(void)
{
    if (access("/dev/rtc0", F_OK) == 0)
        return;
    unsigned int rtc_maj = 254, rtc_min = 0;
    FILE *rf = fopen("/sys/class/rtc/rtc0/dev", "r");
    if (rf) {
        (void)fscanf(rf, "%u:%u", &rtc_maj, &rtc_min);
        fclose(rf);
    }
    (void)mknod("/dev/rtc0", S_IFCHR | 0666, makedev(rtc_maj, rtc_min));
    if (access("/dev/rtc", F_OK) != 0)
        (void)symlink("rtc0", "/dev/rtc");
}

static int64_t inni_rtc_mono_sec(void)
{
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    /* CLOCK_BOOTTIME includes time spent in mem suspend (unlike CLOCK_MONOTONIC) */
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0)
        return (int64_t)ts.tv_sec;
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec;
    return 0;
}

static void inni_rtc_save_file(int64_t t)
{
    if (t < INNI_RTC_MIN_VALID_EPOCH || t > INNI_RTC_MAX_VALID_EPOCH)
        return;
    int fd = open(INNI_RTC_SAVE_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd >= 0) {
        (void)!write(fd, &t, sizeof(t));
        fsync(fd);
        close(fd);
        g_rtc_last_saved_epoch = t;
    }
}

static bool inni_rtc_write_hw(int64_t t)
{
    inni_rtc_ensure_dev();
    time_t t64 = (time_t)t;
    struct tm tm_utc;
    if (!gmtime_r(&t64, &tm_utc))
        return false;
    int rfd = open("/dev/rtc0", O_RDWR | O_CLOEXEC);
    if (rfd < 0)
        rfd = open("/dev/rtc", O_RDWR | O_CLOEXEC);
    if (rfd < 0)
        return false;
    struct rtc_time rtm;
    memset(&rtm, 0, sizeof(rtm));
    rtm.tm_sec  = tm_utc.tm_sec;
    rtm.tm_min  = tm_utc.tm_min;
    rtm.tm_hour = tm_utc.tm_hour;
    rtm.tm_mday = tm_utc.tm_mday;
    rtm.tm_mon  = tm_utc.tm_mon;
    rtm.tm_year = tm_utc.tm_year;
    rtm.tm_wday = tm_utc.tm_wday;
    rtm.tm_yday = tm_utc.tm_yday;
    bool ok = (ioctl(rfd, RTC_SET_TIME, &rtm) == 0);
    close(rfd);
    return ok;
}

static int64_t inni_rtc_load_file_path(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int64_t val = 0;
    ssize_t r = read(fd, &val, sizeof(val));
    close(fd);
    if (r == (ssize_t)sizeof(val) &&
        val >= INNI_RTC_MIN_VALID_EPOCH &&
        val <= INNI_RTC_MAX_VALID_EPOCH)
        return val;
    return 0;
}

static int64_t inni_rtc_load_file(void)
{
    int64_t a = inni_rtc_load_file_path(INNI_RTC_SAVE_PATH);
    int64_t b = inni_rtc_load_file_path(INNI_RTC_SAVE_PATH_ALT);
    return (b > a) ? b : a;
}

static int64_t inni_rtc_read_hw(void)
{
    inni_rtc_ensure_dev();
    int rfd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (rfd < 0)
        rfd = open("/dev/rtc", O_RDONLY | O_CLOEXEC);
    if (rfd < 0)
        return 0;
    struct rtc_time rtm;
    memset(&rtm, 0, sizeof(rtm));
    int rc = ioctl(rfd, RTC_RD_TIME, &rtm);
    close(rfd);
    if (rc < 0)
        return 0;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_sec   = rtm.tm_sec;
    tmv.tm_min   = rtm.tm_min;
    tmv.tm_hour  = rtm.tm_hour;
    tmv.tm_mday  = rtm.tm_mday;
    tmv.tm_mon   = rtm.tm_mon;
    tmv.tm_year  = rtm.tm_year;
    tmv.tm_isdst = 0;
    time_t t = timegm(&tmv);
    if (t == (time_t)-1 ||
        (int64_t)t < INNI_RTC_MIN_VALID_EPOCH ||
        (int64_t)t > INNI_RTC_MAX_VALID_EPOCH)
        return 0;
    return (int64_t)t;
}

bool inni_rtc_set_time(int64_t t)
{
    if (t <= 0 || t > INNI_RTC_MAX_VALID_EPOCH)
        return false;

    bool ok = false;
    bool sys_ok = false;

    /* On 32-bit Linux 3.4.5, settimeofday fails with EOVERFLOW past 2038-01-19.
     * Try it when in range (or on 64-bit kernels / QEMU), and fall back to a
     * 64-bit CLOCK_MONOTONIC anchor + /dev/rtc0 + 64-bit rtc.dat otherwise. */
    struct timeval tv = { .tv_sec = (time_t)t, .tv_usec = 0 };
    if (settimeofday(&tv, NULL) == 0) {
        ok = true;
        sys_ok = true;
    }

    if (inni_rtc_write_hw(t))
        ok = true;

    inni_rtc_save_file(t);
    g_rtc_base_epoch64  = t;
    g_rtc_base_mono_sec = inni_rtc_mono_sec();
    g_rtc_use_mono      = (!sys_ok || t > INNI_RTC_INT32_MAX);
    g_rtc_synced        = true;
    return ok || g_rtc_use_mono;
}

int64_t inni_rtc_get_time(void)
{
    if (!g_rtc_synced) {
        g_rtc_synced = true;
        int64_t sys_t  = (int64_t)time(NULL);
        if (sys_t < 0 || sys_t > INNI_RTC_MAX_VALID_EPOCH)
            sys_t = 0;
        int64_t hw_t   = inni_rtc_read_hw();
        int64_t file_t = inni_rtc_load_file();

        int64_t best_t = sys_t;
        if (hw_t > best_t)
            best_t = hw_t;
        if (file_t > best_t)
            best_t = file_t;

        if (best_t >= INNI_RTC_MIN_VALID_EPOCH) {
            if (best_t != sys_t) {
                struct timeval tv = { .tv_sec = (time_t)best_t, .tv_usec = 0 };
                if (settimeofday(&tv, NULL) == 0 && best_t <= INNI_RTC_INT32_MAX) {
                    g_rtc_use_mono = false;
                } else {
                    g_rtc_base_epoch64  = best_t;
                    g_rtc_base_mono_sec = inni_rtc_mono_sec();
                    g_rtc_use_mono      = true;
                }
            }
            /* Keep hardware /dev/rtc0 synced if it was reset/behind */
            if (hw_t < best_t - 2)
                (void)inni_rtc_write_hw(best_t);
            g_rtc_last_saved_epoch = file_t;
        }
    }

    int64_t now_t;
    if (g_rtc_use_mono) {
        int64_t delta = inni_rtc_mono_sec() - g_rtc_base_mono_sec;
        if (delta < 0)
            delta = 0;
        now_t = g_rtc_base_epoch64 + delta;
    } else {
        now_t = (int64_t)time(NULL);
    }

    if (now_t < 0 || now_t > INNI_RTC_MAX_VALID_EPOCH) {
        int64_t sys_t = (int64_t)time(NULL);
        now_t = (sys_t >= 0 && sys_t <= INNI_RTC_MAX_VALID_EPOCH) ? sys_t : INNI_RTC_MIN_VALID_EPOCH;
    }

    /* Periodically persist rtc.dat every 10 minutes so fallback never goes stale */
    if (now_t >= INNI_RTC_MIN_VALID_EPOCH && now_t <= INNI_RTC_MAX_VALID_EPOCH &&
        (g_rtc_last_saved_epoch == 0 || now_t - g_rtc_last_saved_epoch >= 600)) {
        inni_rtc_save_file(now_t);
    }
    return now_t;
}

bool inni_usb_sync_clock_from_sdcard(void)
{
    int64_t now = inni_rtc_get_time();
    int64_t best_mtime = 0;

    static const char * const probe_paths[] = {
        "/mnt/sdcard",
        "/mnt/sdcard/iPod_Control/iTunes/iTunesDB",
        "/mnt/sdcard/iPod_Control/iTunes",
        "/mnt/sdcard/.rockbox",
        "/mnt/sdcard/Playlists",
    };

    for (size_t i = 0; i < sizeof(probe_paths) / sizeof(probe_paths[0]); i++) {
        struct stat st;
        if (stat(probe_paths[i], &st) == 0 && (int64_t)st.st_mtime > best_mtime)
            best_mtime = (int64_t)st.st_mtime;
    }

    DIR *d = opendir("/mnt/sdcard");
    if (d) {
        struct dirent *ent;
        char full[300];
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            snprintf(full, sizeof(full), "/mnt/sdcard/%s", ent->d_name);
            struct stat st;
            if (stat(full, &st) == 0 && (int64_t)st.st_mtime > best_mtime)
                best_mtime = (int64_t)st.st_mtime;
        }
        closedir(d);
    }

    if (best_mtime >= 1700000000LL && best_mtime > now)
        return inni_rtc_set_time(best_mtime);

    return false;
}

static void flush_blockdev_bufs(const char *dev)
{
    if (!dev || !dev[0])
        return;
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)ioctl(fd, BLKFLSBUF, 0);
        close(fd);
    }
}

/* After USB Mass Storage detaches or host ejects, the host may have modified
 * FAT directory entries and clusters (e.g. iTunesDB, Play Counts) directly on
 * the block device. drop_caches=3 alone does NOT invalidate a mounted VFAT
 * superblock or negative dentries, so lazy-unmount /mnt/sdcard (keeping any
 * running executable mmap intact) and mount a fresh VFAT superblock. */
static void inni_auto_repair_fat(const char *devpath)
{
    if (!devpath || !devpath[0])
        return;

    static const char *const fsck_bins[] = {
        "/sbin/fsck.vfat", "/bin/fsck.vfat", "/usr/sbin/fsck.vfat",
        "/sbin/dosfsck",   "/bin/dosfsck",   "/usr/sbin/dosfsck",
        "/sbin/fsck.fat",  "/bin/fsck.fat",  "/usr/sbin/fsck.fat",
        NULL
    };
    for (int i = 0; fsck_bins[i]; i++) {
        if (access(fsck_bins[i], X_OK) == 0) {
            pid_t p = fork();
            if (p == 0) {
                execl(fsck_bins[i], fsck_bins[i], "-a", "-w", devpath, (char *)NULL);
                _exit(127);
            } else if (p > 0) {
                int st = 0;
                waitpid(p, &st, 0);
                return;
            }
        }
    }

    int fd = open(devpath, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return;

    unsigned char bpb[512];
    if (pread(fd, bpb, sizeof(bpb), 0) != (ssize_t)sizeof(bpb) ||
        bpb[510] != 0x55 || bpb[511] != 0xAA) {
        close(fd);
        return;
    }

    unsigned int bps = (unsigned int)bpb[11] | ((unsigned int)bpb[12] << 8);
    unsigned int spc = bpb[13];
    unsigned int rsvd = (unsigned int)bpb[14] | ((unsigned int)bpb[15] << 8);
    unsigned int nfats = bpb[16];
    unsigned int fatsz16 = (unsigned int)bpb[22] | ((unsigned int)bpb[23] << 8);
    unsigned int fatsz32 = (unsigned int)bpb[36] | ((unsigned int)bpb[37] << 8) |
                           ((unsigned int)bpb[38] << 16) | ((unsigned int)bpb[39] << 24);
    unsigned int fatsz = fatsz16 ? fatsz16 : fatsz32;
    if ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) ||
        spc == 0 || rsvd == 0 || nfats == 0 || nfats > 4 || fatsz == 0) {
        close(fd);
        return;
    }

    bool is_fat32 = (fatsz16 == 0 && fatsz32 != 0 && memcmp(&bpb[82], "FAT32", 5) == 0);
    bool is_fat16 = (!is_fat32 && memcmp(&bpb[54], "FAT16", 5) == 0);
    if (!is_fat32 && !is_fat16) {
        close(fd);
        return;
    }

    bool modified = false;
    int bpb_dirty_off = is_fat32 ? 65 : 37;
    if (bpb[bpb_dirty_off] & 0x01) {
        bpb[bpb_dirty_off] &= (unsigned char)~0x01;
        if (pwrite(fd, bpb, sizeof(bpb), 0) == (ssize_t)sizeof(bpb))
            modified = true;
    }

    unsigned char fat_sec[512];
    for (unsigned int f = 0; f < nfats; f++) {
        off_t fat_off = (off_t)(rsvd + f * fatsz) * (off_t)bps;
        if (pread(fd, fat_sec, sizeof(fat_sec), fat_off) != (ssize_t)sizeof(fat_sec))
            continue;
        bool fmod = false;
        if (is_fat32) {
            if ((fat_sec[7] & 0x08) == 0) {
                fat_sec[7] |= 0x08;
                fmod = true;
            }
        } else {
            if ((fat_sec[3] & 0x80) == 0) {
                fat_sec[3] |= 0x80;
                fmod = true;
            }
        }
        if (fmod && pwrite(fd, fat_sec, sizeof(fat_sec), fat_off) == (ssize_t)sizeof(fat_sec))
            modified = true;
    }

    if (is_fat32 && modified) {
        unsigned int fsinfo_sec = (unsigned int)bpb[48] | ((unsigned int)bpb[49] << 8);
        if (fsinfo_sec > 0 && fsinfo_sec < rsvd) {
            unsigned char fsi[512];
            off_t fsi_off = (off_t)fsinfo_sec * (off_t)bps;
            if (pread(fd, fsi, sizeof(fsi), fsi_off) == (ssize_t)sizeof(fsi) &&
                fsi[0] == 0x52 && fsi[1] == 0x52 && fsi[2] == 0x61 && fsi[3] == 0x41 &&
                fsi[484] == 0x72 && fsi[485] == 0x72 && fsi[486] == 0x41 && fsi[487] == 0x61 &&
                fsi[510] == 0x55 && fsi[511] == 0xAA) {
                memset(&fsi[488], 0xFF, 8);
                (void)pwrite(fd, fsi, sizeof(fsi), fsi_off);
            }
        }
    }

    if (modified)
        fsync(fd);
    close(fd);
}

static void refresh_sdcard_mount_after_usb(void)
{
    char dev[128] = "";
    char fstype[32] = "vfat";
    FILE *fp = fopen("/proc/mounts", "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            char m_dev[128], m_dir[128], m_fs[32];
            if (sscanf(line, "%127s %127s %31s", m_dev, m_dir, m_fs) == 3 &&
                strcmp(m_dir, "/mnt/sdcard") == 0) {
                snprintf(dev, sizeof(dev), "%s", m_dev);
                snprintf(fstype, sizeof(fstype), "%s", m_fs);
            }
        }
        fclose(fp);
    }

    sync();
    if (inni_kernel_is_nugget()) {
        /* On Linux 6.18, calling BLKFLSBUF or MS_REMOUNT on /mnt/sdcard while the
         * active app binary/libs are mmap'd from /mnt/sdcard invalidates mapped
         * pages and crashes the device on USB unplug. sync() is safe. */
        return;
    }
    flush_blockdev_bufs(dev);
    flush_blockdev_bufs("/dev/mmcblk1");
    flush_blockdev_bufs("/dev/mmcblk1p1");
    flush_blockdev_bufs("/dev/block/mmcblk1");
    flush_blockdev_bufs("/dev/block/mmcblk1p1");

    if (dev[0]) {
        unsigned long mflags = MS_NOATIME | MS_NODIRATIME;
        write_usb_line("/proc/sys/vm/drop_caches", "3");
        if (umount2("/mnt/sdcard", MNT_DETACH) == 0) {
            flush_blockdev_bufs(dev);
            write_usb_line("/proc/sys/vm/drop_caches", "3");
            if (strcmp(fstype, "vfat") == 0) {
                inni_auto_repair_fat(dev);
                if (mount(dev, "/mnt/sdcard", fstype, mflags, "utf8,errors=continue") != 0 &&
                    mount(dev, "/mnt/sdcard", fstype, mflags, "utf8") != 0) {
                    (void)mount(dev, "/mnt/sdcard", fstype, 0, NULL);
                }
            } else {
                if (mount(dev, "/mnt/sdcard", fstype, mflags, NULL) != 0)
                    (void)mount(dev, "/mnt/sdcard", fstype, 0, NULL);
            }
        }
    }
}

void inni_usb_detach_mass_storage(void)
{
    if (inni_usb_is_serial_active())
        return;

    if (use_configfs_usb()) {
        /* Unbind UDC FIRST so f_mass_storage releases LUN file handles cleanly */
        cfgfs_write_str(INNI_CFGFS_GADGET "/UDC", "\n");
        usleep(50000);
        cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/file", "\n");
        cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/file", "\n");
        if (inni_backend_get()->ipod_vpd_proc)
            inni_sysfs_write(inni_backend_get()->ipod_vpd_proc, "off\n");
    } else {
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun0/file", "");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun/file", "");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "");
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/bicr", "0");
        write_usb_line("/sys/class/android_usb/android0/enable", "0");
    }
    refresh_sdcard_mount_after_usb();
    inni_usb_tune_performance(false);
    storage_attached = false;
    inni_usb_sync_clock_from_sdcard();
    check_sys_tree_modified_and_reboot();
}

bool inni_usb_is_storage_attached(void)
{
    return storage_attached;
}

bool inni_usb_check_host_ejected(void)
{
    if (!storage_attached)
        return false;

    char file[128];
    bool read_ok = false;
    if (use_configfs_usb()) {
        read_ok = inni_sysfs_read(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/file",
                                  file, sizeof(file));
    } else {
        read_ok = inni_sysfs_read("/sys/class/android_usb/android0/f_mass_storage/lun0/file",
                                  file, sizeof(file));
        if (!read_ok)
            read_ok = inni_sysfs_read("/sys/class/android_usb/android0/f_mass_storage/lun/file",
                                      file, sizeof(file));
    }

    if (read_ok && file[0] == '\0') {
        refresh_sdcard_mount_after_usb();
        inni_usb_tune_performance(false);
        storage_attached = false;
        inni_usb_sync_clock_from_sdcard();
        check_sys_tree_modified_and_reboot();
        return true;
    }
    return false;
}

bool inni_usb_reattach_if_ejected(void)
{
    if (!storage_attached || inni_usb_is_serial_active())
        return false;

    char file[128];
    bool read_ok = false;
    if (use_configfs_usb()) {
        read_ok = inni_sysfs_read(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/file",
                                  file, sizeof(file));
    } else {
        read_ok = inni_sysfs_read("/sys/class/android_usb/android0/f_mass_storage/lun0/file",
                                  file, sizeof(file));
        if (!read_ok)
            read_ok = inni_sysfs_read("/sys/class/android_usb/android0/f_mass_storage/lun/file",
                                      file, sizeof(file));
    }

    if (!read_ok || file[0] != '\0')
        return false;

    const char *target = find_sd_device();
    if (!target)
        return false;

    /* Flush all pending filesystem writes (e.g. Play Counts, OTGPlaylistInfo,
     * iTunesDB playlist edits) to the SD card before exposing LUN0 to host. */
    sync();
    if (!inni_kernel_is_nugget()) {
        int bfd = open(target, O_RDONLY | O_CLOEXEC);
        if (bfd >= 0) {
            (void)ioctl(bfd, BLKFLSBUF, 0);
            close(bfd);
        }
    }

    if (use_configfs_usb()) {
        cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.0/file", target);
        if (!inni_usb_get_ipod_mode()) {
            const char *ext = find_ext_device();
            if (ext)
                cfgfs_write_str(INNI_CFGFS_GADGET "/functions/mass_storage.usb0/lun.1/file", ext);
        }
    } else {
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun0/file", target);
        write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun/file", target);
        if (!inni_usb_get_ipod_mode()) {
            const char *ext = find_ext_device();
            if (ext)
                write_usb_line("/sys/class/android_usb/android0/f_mass_storage/lun1/file", ext);
        }
    }
    return true;
}

