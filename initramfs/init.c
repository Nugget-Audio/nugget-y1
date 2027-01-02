/*
 * init.c - Production PID 1 Init for Innioasis Y1 Hosted Rockbox Linux
 *
 * Provides:
 *  - Devtmpfs and device node auto-discovery (/dev/graphics/fb0 <-> /dev/fb0)
 *  - Dynamic Physical MicroSD discovery via /proc/partitions (waiting up to 5s for SDXC)
 *  - Exclusive Physical SD card primary mounting (eMMC virtual SD is excluded per design)
 *  - Multi-partition physical MicroSD mounting at boot
 *  - USB Mass Storage & LUN initialization for PC music transfer (Windows/Mac/Linux)
 *  - Click wheel touch scanning activation (/proc/tpd_keys_enable)
 *  - Optional event, CPU-process, and battery diagnostics to /mnt/sdcard/.system/y1_debug.txt
 *    and /dev/kmsg
 *  - Hardware Framebuffer unblanking & visual splash verification
 *  - Execution of /mnt/sdcard/.system/app or /mnt/sdcard/.rockbox/rockbox with error recovery
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/sysmacros.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <dirent.h>
#include <sys/wait.h>
#include <termios.h>
#include <poll.h>
#include <time.h>
#include <stdint.h>
#include <sys/time.h>
#include <linux/rtc.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <sys/klog.h>
#include <signal.h>
#include <math.h>
#include "charger_glyphs.h"

#ifndef MTKFB_POWERON
#define MTKFB_POWERON  0x4f48
#endif
#ifndef MTKFB_POWEROFF
#define MTKFB_POWEROFF 0x4f49
#endif

#ifndef VESA_NO_BLANKING
#define VESA_NO_BLANKING 0
#endif

#ifndef NUGGET_BUILD_DATE
#define NUGGET_BUILD_DATE __DATE__ " " __TIME__
#endif

#ifndef NUGGET_GIT_REV
#define NUGGET_GIT_REV "unknown"
#endif

static char active_sd_dev[64] = {0};
static char active_ext_dev[64] = {0};
static char early_log_buf[8192];
static size_t early_log_len;
static void log_line(const char *msg);
static int is_mounted(const char *target);

static int logging_enabled_from_config(void)
{
    const char *cfg_paths[] = {
        "/mnt/sdcard/.system/system.cfg",
        "/mnt/sdcard/.rockbox/config.cfg",
        NULL
    };

    for (int i = 0; cfg_paths[i]; i++) {
        FILE *fp = fopen(cfg_paths[i], "r");
        if (!fp)
            continue;

        char line[128];
        char value[16];
        while (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, "y1 logging: %15s", value) == 1) {
                fclose(fp);
                return strcmp(value, "on") == 0;
            }
        }
        fclose(fp);
    }
    return 0;
}

static int read_text_file(const char *path, char *buffer, size_t size)
{
    if (size == 0)
        return 0;

    FILE *fp = fopen(path, "r");
    if (!fp) {
        buffer[0] = '\0';
        return 0;
    }

    int ok = fgets(buffer, size, fp) != NULL;
    fclose(fp);
    if (!ok) {
        buffer[0] = '\0';
        return 0;
    }

    buffer[strcspn(buffer, "\r\n")] = '\0';
    return 1;
}

static int is_ipod_usb_mode_enabled(void);

struct process_cpu_sample {
    int pid;
    unsigned long long ticks;
    char name[32];
};

#define MAX_DIAGNOSTIC_PROCESSES 512
#define TOP_DIAGNOSTIC_PROCESSES 5

static size_t sample_process_cpu(struct process_cpu_sample *samples,
                                size_t max_samples)
{
    DIR *proc = opendir("/proc");
    if (!proc)
        return 0;

    size_t count = 0;
    struct dirent *entry;
    while (count < max_samples && (entry = readdir(proc)) != NULL) {
        char *end = NULL;
        long pid = strtol(entry->d_name, &end, 10);
        if (!entry->d_name[0] || !end || *end || pid <= 0)
            continue;

        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        FILE *fp = fopen(path, "r");
        if (!fp)
            continue;

        char line[1024];
        if (!fgets(line, sizeof(line), fp)) {
            fclose(fp);
            continue;
        }
        fclose(fp);

        char *name_start = strchr(line, '(');
        char *name_end = strrchr(line, ')');
        if (!name_start || !name_end || name_end <= name_start)
            continue;

        size_t name_len = (size_t)(name_end - name_start - 1);
        if (name_len >= sizeof(samples[count].name))
            name_len = sizeof(samples[count].name) - 1;
        memcpy(samples[count].name, name_start + 1, name_len);
        samples[count].name[name_len] = '\0';

        char *cursor = name_end + 1;
        while (*cursor == ' ')
            cursor++;

        unsigned long long user_ticks = 0;
        unsigned long long system_ticks = 0;
        int field = 3;
        char *saveptr = NULL;
        char *token = strtok_r(cursor, " ", &saveptr);
        while (token && field <= 15) {
            if (field == 14)
                user_ticks = strtoull(token, NULL, 10);
            else if (field == 15)
                system_ticks = strtoull(token, NULL, 10);
            token = strtok_r(NULL, " ", &saveptr);
            field++;
        }
        if (field <= 15)
            continue;

        samples[count].pid = (int)pid;
        samples[count].ticks = user_ticks + system_ticks;
        count++;
    }

    closedir(proc);
    return count;
}

static int previous_process_sample(const struct process_cpu_sample *samples,
                                   size_t count, int pid,
                                   unsigned long long *ticks)
{
    for (size_t i = 0; i < count; i++) {
        if (samples[i].pid == pid) {
            *ticks = samples[i].ticks;
            return 1;
        }
    }
    return 0;
}

static void log_battery_diagnostics(void)
{
    DIR *supplies = opendir("/sys/class/power_supply");
    if (!supplies) {
        log_line("[diag] Battery telemetry unavailable: no power_supply sysfs\n");
        return;
    }

    struct dirent *entry;
    int found_battery = 0;
    while ((entry = readdir(supplies)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;

        char path[320];
        char type[32];
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type",
                 entry->d_name);
        if (!read_text_file(path, type, sizeof(type)) ||
            strcmp(type, "Battery") != 0)
            continue;

        char capacity[32] = "n/a";
        char voltage[32] = "n/a";
        char current[32] = "n/a";
        char temperature[32] = "n/a";
        char status[32] = "n/a";
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/capacity",
                 entry->d_name);
        read_text_file(path, capacity, sizeof(capacity));
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/voltage_now",
                 entry->d_name);
        read_text_file(path, voltage, sizeof(voltage));
        if (voltage[0] == '\0') {
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/batt_vol",
                     entry->d_name);
            read_text_file(path, voltage, sizeof(voltage));
        }
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/current_now",
                 entry->d_name);
        read_text_file(path, current, sizeof(current));
        if (current[0] == '\0') {
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/batt_current",
                     entry->d_name);
            read_text_file(path, current, sizeof(current));
        }
        if (current[0] == '\0') {
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/BatteryAverageCurrent",
                     entry->d_name);
            read_text_file(path, current, sizeof(current));
        }
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/temp",
                 entry->d_name);
        read_text_file(path, temperature, sizeof(temperature));
        if (temperature[0] == '\0') {
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/batt_temp",
                     entry->d_name);
            read_text_file(path, temperature, sizeof(temperature));
        }
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/status",
                 entry->d_name);
        read_text_file(path, status, sizeof(status));

        char message[256];
        snprintf(message, sizeof(message),
                 "[diag] battery=%s%% voltage_now=%s_uV current_now=%s_uA "
                 "temp_raw=%s status=%s\n",
                 capacity, voltage, current, temperature, status);
        log_line(message);
        found_battery = 1;
    }
    closedir(supplies);

    if (!found_battery)
        log_line("[diag] Battery telemetry unavailable: battery supply not found\n");

    char cpu_freq[32] = "n/a";
    char load[96] = "n/a";
    read_text_file(
        "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq",
        cpu_freq, sizeof(cpu_freq));
    read_text_file("/proc/loadavg", load, sizeof(load));
    char message[192];
    snprintf(message, sizeof(message),
             "[diag] cpu0_freq=%s_kHz loadavg=%s\n", cpu_freq, load);
    log_line(message);
}

static void diagnostic_monitor(void)
{
    struct process_cpu_sample previous[MAX_DIAGNOSTIC_PROCESSES];
    struct process_cpu_sample current[MAX_DIAGNOSTIC_PROCESSES];
    size_t previous_count = sample_process_cpu(previous,
                                                MAX_DIAGNOSTIC_PROCESSES);
    long ticks_per_second = sysconf(_SC_CLK_TCK);
    if (ticks_per_second <= 0)
        ticks_per_second = 100;

    while (1) {
        if (!logging_enabled_from_config()) {
            /* Logging disabled: exit telemetry monitor process to eliminate any MicroSD wakeups */
            break;
        }

        sleep(60);
        if (!logging_enabled_from_config())
            break;

        size_t current_count = sample_process_cpu(current,
                                                  MAX_DIAGNOSTIC_PROCESSES);
        log_battery_diagnostics();

        struct process_cpu_sample top[TOP_DIAGNOSTIC_PROCESSES] = {0};
        unsigned long long top_delta[TOP_DIAGNOSTIC_PROCESSES] = {0};
        for (size_t i = 0; i < current_count; i++) {
            unsigned long long old_ticks;
            if (!previous_process_sample(previous, previous_count,
                                         current[i].pid, &old_ticks) ||
                current[i].ticks < old_ticks)
                continue;

            unsigned long long delta = current[i].ticks - old_ticks;
            for (size_t rank = 0; rank < TOP_DIAGNOSTIC_PROCESSES; rank++) {
                if (delta <= top_delta[rank])
                    continue;
                for (size_t move = TOP_DIAGNOSTIC_PROCESSES - 1;
                     move > rank; move--) {
                    top_delta[move] = top_delta[move - 1];
                    top[move] = top[move - 1];
                }
                top_delta[rank] = delta;
                top[rank] = current[i];
                break;
            }
        }

        for (size_t i = 0; i < TOP_DIAGNOSTIC_PROCESSES; i++) {
            if (top_delta[i] == 0)
                continue;
            unsigned long long cpu_hundredths =
                top_delta[i] * 10000ULL /
                ((unsigned long long)ticks_per_second * 60ULL);
            char message[160];
            snprintf(message, sizeof(message),
                     "[diag] top_cpu_%zu pid=%d name=%s usage=%llu.%02llu%% "
                     "over_60s\n",
                     i + 1, top[i].pid, top[i].name,
                     cpu_hundredths / 100, cpu_hundredths % 100);
            log_line(message);
        }

        memcpy(previous, current,
               current_count * sizeof(struct process_cpu_sample));
        previous_count = current_count;
    }
}

static void write_sysfs(const char *path, const char *val);

static uint64_t hotkey_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int screenshot_enabled_from_config(void)
{
    const char *paths[] = {
        "/mnt/sdcard/.system/configapp/settings.conf",
        "/.system/configapp/settings.conf",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[128];
        int enabled = 0;
        while (fgets(line, sizeof(line), f)) {
            char key[64];
            int val = 0;
            if (sscanf(line, "%63[^=]=%d", key, &val) == 2) {
                if (strcmp(key, "screenshot") == 0) {
                    enabled = val ? 1 : 0;
                    break;
                }
            }
        }
        fclose(f);
        return enabled;
    }
    return 0; /* Disabled by default */
}

static void capture_fb_screenshot(void)
{
    if (!is_mounted("/mnt/sdcard"))
        return;

    int fbfd = open("/dev/graphics/fb0", O_RDONLY | O_CLOEXEC);
    if (fbfd < 0) fbfd = open("/dev/fb0", O_RDONLY | O_CLOEXEC);
    if (fbfd < 0) return;

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        close(fbfd);
        return;
    }

    int w = (int)vinfo.xres;
    int h = (int)vinfo.yres;
    int bpp = (int)vinfo.bits_per_pixel;
    if (w <= 0 || h <= 0 || w > 1920 || h > 1920 || (bpp != 16 && bpp != 32)) {
        close(fbfd);
        return;
    }

    size_t map_sz = finfo.smem_len;
    uint8_t *fb_mem = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, fbfd, 0);
    if (fb_mem == MAP_FAILED) {
        close(fbfd);
        return;
    }

    mkdir("/mnt/sdcard/Screenshots", 0777);
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char path[128];
    if (tm) {
        snprintf(path, sizeof(path), "/mnt/sdcard/Screenshots/screenshot_%04d%02d%02d_%02d%02d%02d.bmp",
                 tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                 tm->tm_hour, tm->tm_min, tm->tm_sec);
    } else {
        snprintf(path, sizeof(path), "/mnt/sdcard/Screenshots/screenshot_%llu.bmp", (unsigned long long)now);
    }

    int row_stride = (w * 3 + 3) & ~3;
    uint32_t img_sz = (uint32_t)(row_stride * h);
    uint32_t file_sz = 54 + img_sz;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (uint8_t)(file_sz & 0xFF);
    hdr[3] = (uint8_t)((file_sz >> 8) & 0xFF);
    hdr[4] = (uint8_t)((file_sz >> 16) & 0xFF);
    hdr[5] = (uint8_t)((file_sz >> 24) & 0xFF);
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (uint8_t)(w & 0xFF);
    hdr[19] = (uint8_t)((w >> 8) & 0xFF);
    hdr[22] = (uint8_t)(h & 0xFF);
    hdr[23] = (uint8_t)((h >> 8) & 0xFF);
    hdr[26] = 1;
    hdr[28] = 24;
    hdr[34] = (uint8_t)(img_sz & 0xFF);
    hdr[35] = (uint8_t)((img_sz >> 8) & 0xFF);
    hdr[36] = (uint8_t)((img_sz >> 16) & 0xFF);
    hdr[37] = (uint8_t)((img_sz >> 24) & 0xFF);

    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(hdr, 1, 54, fp);
        uint8_t *row_buf = malloc((size_t)row_stride);
        if (row_buf) {
            size_t base_off = (size_t)vinfo.yoffset * (size_t)finfo.line_length;
            if (base_off + (size_t)h * (size_t)finfo.line_length > map_sz)
                base_off = 0;

            for (int y = h - 1; y >= 0; y--) {
                const uint8_t *src = fb_mem + base_off + (size_t)y * (size_t)finfo.line_length;
                memset(row_buf, 0, (size_t)row_stride);
                if (bpp == 32) {
                    const uint32_t *s32 = (const uint32_t *)src;
                    for (int x = 0; x < w; x++) {
                        uint32_t px = s32[x];
                        uint8_t r = (uint8_t)((px >> vinfo.red.offset) & 0xFF);
                        uint8_t g = (uint8_t)((px >> vinfo.green.offset) & 0xFF);
                        uint8_t b = (uint8_t)((px >> vinfo.blue.offset) & 0xFF);
                        row_buf[x * 3 + 0] = b;
                        row_buf[x * 3 + 1] = g;
                        row_buf[x * 3 + 2] = r;
                    }
                } else {
                    const uint16_t *s16 = (const uint16_t *)src;
                    for (int x = 0; x < w; x++) {
                        uint16_t px = s16[x];
                        uint8_t r = (uint8_t)(((px >> 11) & 0x1F) * 255 / 31);
                        uint8_t g = (uint8_t)(((px >> 5)  & 0x3F) * 255 / 63);
                        uint8_t b = (uint8_t)((px & 0x1F) * 255 / 31);
                        row_buf[x * 3 + 0] = b;
                        row_buf[x * 3 + 1] = g;
                        row_buf[x * 3 + 2] = r;
                    }
                }
                fwrite(row_buf, 1, (size_t)row_stride, fp);
            }
            free(row_buf);
        }
        fclose(fp);
        write_sysfs("/sys/class/timed_output/vibrator/enable", "35\n");
    }

    munmap(fb_mem, map_sz);
    close(fbfd);
}

static void global_hotkey_monitor(void)
{
    int fds[16];
    int is_accdet[16];
    int nfds_open = 0;

    for (int i = 0; i < 16; i++) {
        char p[32];
        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        fds[i] = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        is_accdet[i] = 0;
        if (fds[i] >= 0) {
            char name[64] = {0};
            if (ioctl(fds[i], EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
                if (strstr(name, "ACCDET") || strstr(name, "accdet"))
                    is_accdet[i] = 1;
            }
            nfds_open++;
        }
    }
    if (nfds_open == 0)
        _exit(0);

    int play_held = 0;
    int menu_held = 0;
    uint64_t play_press_ms = 0;
    uint64_t last_ss_ms = 0;

    while (1) {
        struct pollfd pfds[16];
        int map[16];
        nfds_t n = 0;
        for (int i = 0; i < 16; i++) {
            if (fds[i] >= 0) {
                pfds[n].fd = fds[i];
                pfds[n].events = POLLIN;
                pfds[n].revents = 0;
                map[n] = i;
                n++;
            }
        }

        /* 0% CPU when idle; 200ms wake while Play/Pause is held for 10s shutdown */
        int rc = poll(pfds, n, play_held ? 200 : -1);
        if (rc > 0) {
            for (nfds_t k = 0; k < n; k++) {
                if (!(pfds[k].revents & POLLIN)) continue;
                int dev = map[k];
                struct input_event ev;
                while (read(fds[dev], &ev, sizeof(ev)) == sizeof(ev)) {
                    if (ev.type != EV_KEY || is_accdet[dev]) continue;
                    int is_play = (ev.code == KEY_PLAYPAUSE || ev.code == KEY_PLAY || ev.code == 119);
                    int is_menu = (ev.code == KEY_BACK || ev.code == KEY_MENU);
                    if (is_play) {
                        if (ev.value == 1 && !play_held) {
                            play_held = 1;
                            play_press_ms = hotkey_monotonic_ms();
                        } else if (ev.value == 0) {
                            play_held = 0;
                        }
                    } else if (is_menu) {
                        if (ev.value == 1) menu_held = 1;
                        else if (ev.value == 0) menu_held = 0;
                    }

                    /* MENU + Play/Pause -> Global Screenshot (when enabled in ConfigApp) */
                    if (play_held && menu_held) {
                        uint64_t now = hotkey_monotonic_ms();
                        if (now - last_ss_ms >= 1000) {
                            last_ss_ms = now;
                            if (screenshot_enabled_from_config())
                                capture_fb_screenshot();
                        }
                    }
                }
            }
        }

        /* 10-second continuous Play/Pause hold -> Hard Power Off regardless of software */
        if (play_held && (hotkey_monotonic_ms() - play_press_ms >= 10000ULL)) {
            write_sysfs("/sys/class/timed_output/vibrator/enable", "60\n");
            write_sysfs("/sys/class/leds/vibrator/brightness", "1\n");
            write_sysfs("/sys/class/backlight/y1-backlight/brightness", "0\n");
            write_sysfs("/sys/class/backlight/y2-backlight/brightness", "0\n");
            write_sysfs("/sys/class/leds/lcd-backlight/brightness", "0\n");
            sync();
            reboot(RB_POWER_OFF);
            while (1) sleep(1);
        }
    }
}

static void start_global_hotkey_monitor(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        global_hotkey_monitor();
        _exit(0);
    }
}

static void start_diagnostic_monitor(void)
{
    if (!logging_enabled_from_config())
        return;

    pid_t monitor_pid = fork();
    if (monitor_pid == 0) {
        diagnostic_monitor();
        _exit(0);
    }
    if (monitor_pid < 0)
        log_line("[diag] Failed to start telemetry monitor\n");
    else
        log_line("[diag] CPU and battery telemetry enabled (60-second interval)\n");
}

static void log_line(const char *msg)
{
    if (!logging_enabled_from_config()) {
        size_t len = strlen(msg);
        if (early_log_len + len < sizeof(early_log_buf)) {
            memcpy(early_log_buf + early_log_len, msg, len);
            early_log_len += len;
        }
        return;
    }

    size_t len = strlen(msg);

    struct stat sys_st;
    if (is_mounted("/mnt/sdcard") &&
        stat("/mnt/sdcard/.system", &sys_st) == 0 && S_ISDIR(sys_st.st_mode)) {
        int fd = open("/mnt/sdcard/.system/y1_debug.txt",
                      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) {
            if (early_log_len > 0) {
                (void)!write(fd, early_log_buf, early_log_len);
                early_log_len = 0;
            }
            (void)!write(fd, msg, len);
            close(fd);
        }
    }

    (void)!write(1, msg, len);
    int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0) {
        (void)!write(kfd, "<6>[init] ", 10);
        (void)!write(kfd, msg, len);
        close(kfd);
    }
}

static void write_sysfs(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!write(fd, val, strlen(val));
        close(fd);
    }
}

static void write_sysfs_exact(const char *path, const void *buf, size_t len)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!write(fd, buf, len);
        close(fd);
    }
}

/* Dynamically parse /proc/partitions and generate corresponding /dev and /dev/block nodes */
static void scan_proc_partitions_and_create_nodes(void)
{
    mkdir("/dev/block", 0755);

    FILE *fp = fopen("/proc/partitions", "r");
    if (!fp) return;

    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        int major, minor;
        unsigned long long blocks;
        char name[64];
        if (sscanf(line, "%d %d %llu %63s", &major, &minor, &blocks, name) == 4) {
            char p1[128], p2[128];
            snprintf(p1, sizeof(p1), "/dev/%s", name);
            snprintf(p2, sizeof(p2), "/dev/block/%s", name);

            if (access(p1, F_OK) != 0) {
                mknod(p1, S_IFBLK | 0660, makedev(major, minor));
            }
            if (access(p2, F_OK) != 0) {
                mknod(p2, S_IFBLK | 0660, makedev(major, minor));
            }
        }
    }
    fclose(fp);
}

/* Check if physical MicroSD (mmcblk1) has been discovered by kernel MMC subsystem */
static int is_mmcblk1_in_proc_partitions(void)
{
    FILE *fp = fopen("/proc/partitions", "r");
    if (!fp) return 0;

    char line[128];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "mmcblk1")) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

/* Check if physical MicroSD partition 1 (mmcblk1p1) is registered in /proc/partitions */
static int is_mmcblk1p1_in_proc_partitions(void)
{
    FILE *fp = fopen("/proc/partitions", "r");
    if (!fp) return 0;

    char line[128];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "mmcblk1p1")) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

static void load_y2_display_module(void)
{
    if (access("/lib/modules/mediatek-drm.ko", F_OK) != 0)
        return;

    (void)!system("/bin/insmod /lib/modules/mediatek-drm.ko");

    /* Wait up to 1 s for the DRM driver to bind and create fb0. */
    for (int i = 0; i < 100; i++) {
        if (access("/dev/fb0", F_OK) == 0 || access("/dev/graphics/fb0", F_OK) == 0)
            break;
        usleep(10000);
    }
}

static void make_device_nodes(void)
{
    mkdir("/dev/graphics", 0755);
    mkdir("/dev/block", 0755);
    mkdir("/dev/input", 0755);

    /* Framebuffer nodes */
    if (access("/dev/graphics/fb0", F_OK) != 0 && access("/dev/fb0", F_OK) != 0) {
        mknod("/dev/fb0", S_IFCHR | 0660, makedev(29, 0));
    }
    if (access("/dev/graphics/fb0", F_OK) == 0 && access("/dev/fb0", F_OK) != 0) {
        (void)!symlink("/dev/graphics/fb0", "/dev/fb0");
    } else if (access("/dev/fb0", F_OK) == 0 && access("/dev/graphics/fb0", F_OK) != 0) {
        (void)!symlink("/dev/fb0", "/dev/graphics/fb0");
    }

    /* Standard character nodes */
    if (access("/dev/console", F_OK) != 0) mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
    if (access("/dev/null", F_OK) != 0) mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
    if (access("/dev/ttyMT0", F_OK) != 0) mknod("/dev/ttyMT0", S_IFCHR | 0600, makedev(204, 0));

    /* Input event nodes (support up to 16 devices) */
    for (int i = 0; i < 16; i++) {
        char p[32];
        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        if (access(p, F_OK) != 0) {
            mknod(p, S_IFCHR | 0660, makedev(13, 64 + i));
        }
    }

    /* MediaTek WMT / STP / Bluetooth / FM character device nodes */
    if (access("/dev/stpwmt", F_OK) != 0)  mknod("/dev/stpwmt",  S_IFCHR | 0666, makedev(190, 0));
    if (access("/dev/stpgps", F_OK) != 0)  mknod("/dev/stpgps",  S_IFCHR | 0666, makedev(191, 0));
    if (access("/dev/stpbt",  F_OK) != 0)  mknod("/dev/stpbt",   S_IFCHR | 0666, makedev(192, 0));
    if (access("/dev/fm",     F_OK) != 0)  mknod("/dev/fm",      S_IFCHR | 0666, makedev(193, 0));
    if (access("/dev/stpfm",  F_OK) != 0)  mknod("/dev/stpfm",   S_IFCHR | 0666, makedev(193, 0));
    if (access("/dev/wmtWifi", F_OK) != 0) mknod("/dev/wmtWifi", S_IFCHR | 0666, makedev(153, 0));
    if (access("/dev/urandom", F_OK) != 0) mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));

    /* Hardware RTC device node (/dev/rtc0) so RTC_RD_TIME/RTC_SET_TIME work across reboots */
    if (access("/dev/rtc0", F_OK) != 0) {
        unsigned int rtc_maj = 254, rtc_min = 0;
        FILE *rf = fopen("/sys/class/rtc/rtc0/dev", "r");
        if (rf) {
            (void)fscanf(rf, "%u:%u", &rtc_maj, &rtc_min);
            fclose(rf);
        }
        mknod("/dev/rtc0", S_IFCHR | 0666, makedev(rtc_maj, rtc_min));
    }
    if (access("/dev/rtc", F_OK) != 0)
        symlink("rtc0", "/dev/rtc");

    /* Note: mmcblk1 and partition nodes are created dynamically via /proc/partitions */
}

static void auto_repair_fat(const char *devpath)
{
    if (!devpath)
        return;

    /* 1. If fsck.vfat / dosfsck / fsck.fat is available, run automatic repair */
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
                log_line("Ran fsck.vfat automatic repair on storage.\n");
                return;
            }
        }
    }

    /* 2. Built-in safe FAT16/FAT32 dirty-bit & FSInfo repair when dosfsck is absent */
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

    bool is_fat32 = (fatsz16 == 0 && fatsz32 != 0 &&
                     memcmp(&bpb[82], "FAT32", 5) == 0);
    bool is_fat16 = (!is_fat32 && memcmp(&bpb[54], "FAT16", 5) == 0);
    if (!is_fat32 && !is_fat16) {
        close(fd);
        return;
    }

    bool modified = false;
    /* Clear BPB dirty bit (BS_Reserved1 bit 0: offset 65 for FAT32, 37 for FAT16) */
    int bpb_dirty_off = is_fat32 ? 65 : 37;
    if (bpb[bpb_dirty_off] & 0x01) {
        bpb[bpb_dirty_off] &= (unsigned char)~0x01;
        if (pwrite(fd, bpb, sizeof(bpb), 0) == (ssize_t)sizeof(bpb))
            modified = true;
    }

    /* Clear FAT[1] clean-shutdown/dirty bit across all FAT tables */
    unsigned char fat_sec[512];
    for (unsigned int f = 0; f < nfats; f++) {
        off_t fat_off = (off_t)(rsvd + f * fatsz) * (off_t)bps;
        if (pread(fd, fat_sec, sizeof(fat_sec), fat_off) != (ssize_t)sizeof(fat_sec))
            continue;
        bool fmod = false;
        if (is_fat32) {
            /* FAT32 entry 1 (bytes 4..7): bit 27 = ClnShutBit (1 = clean, 0 = dirty) */
            if ((fat_sec[7] & 0x08) == 0) {
                fat_sec[7] |= 0x08;
                fmod = true;
            }
        } else {
            /* FAT16 entry 1 (bytes 2..3): bit 15 = ClnShutBit (1 = clean, 0 = dirty) */
            if ((fat_sec[3] & 0x80) == 0) {
                fat_sec[3] |= 0x80;
                fmod = true;
            }
        }
        if (fmod && pwrite(fd, fat_sec, sizeof(fat_sec), fat_off) == (ssize_t)sizeof(fat_sec))
            modified = true;
    }

    /* On FAT32, validate FSInfo signatures and reset corrupted free-cluster hints */
    if (is_fat32) {
        unsigned int fsinfo_sec = (unsigned int)bpb[48] | ((unsigned int)bpb[49] << 8);
        if (fsinfo_sec > 0 && fsinfo_sec < rsvd) {
            unsigned char fsi[512];
            off_t fsi_off = (off_t)fsinfo_sec * (off_t)bps;
            if (pread(fd, fsi, sizeof(fsi), fsi_off) == (ssize_t)sizeof(fsi)) {
                bool sig_ok = (fsi[0] == 0x52 && fsi[1] == 0x52 && fsi[2] == 0x61 && fsi[3] == 0x41 &&
                               fsi[484] == 0x72 && fsi[485] == 0x72 && fsi[486] == 0x41 && fsi[487] == 0x61 &&
                               fsi[510] == 0x55 && fsi[511] == 0xAA);
                if (sig_ok && modified) {
                    /* Mark free count & next-free unknown (0xFFFFFFFF) after dirty recovery */
                    memset(&fsi[488], 0xFF, 8);
                    (void)pwrite(fd, fsi, sizeof(fsi), fsi_off);
                }
            }
        }
    }

    if (modified) {
        fsync(fd);
        log_line("Auto-repaired dirty FAT volume flags before mount.\n");
    }
    close(fd);
}

static int try_mount_storage(const char *devpath, const char *target)
{
    mkdir(target, 0755);
    auto_repair_fat(devpath);

    /* 1. Try VFAT (UTF-8, mixed shortnames, full executable permissions for plugins) */
    if (mount(devpath, target, "vfat", MS_NOATIME | MS_NODIRATIME, "utf8,shortname=mixed,umask=0000,fmask=0000,dmask=0000,errors=continue") == 0) {
        return 0;
    }
    if (mount(devpath, target, "vfat", MS_NOATIME | MS_NODIRATIME, "utf8,shortname=mixed,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "vfat", MS_NOATIME | MS_NODIRATIME, "codepage=437,iocharset=utf8,shortname=mixed,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "vfat", MS_NOATIME | MS_NODIRATIME, "umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "vfat", MS_NOATIME | MS_NODIRATIME, "") == 0) {
        return 0;
    }

    /* 2. Try exFAT (full permissions for dlopen) */
    if (mount(devpath, target, "exfat", MS_NOATIME | MS_NODIRATIME, "utf8,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "exfat", MS_NOATIME | MS_NODIRATIME, "iocharset=utf8,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "exfat", MS_NOATIME | MS_NODIRATIME, "iocharset=utf8,codepage=437,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "exfat", MS_NOATIME | MS_NODIRATIME, "umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "exfat", MS_NOATIME | MS_NODIRATIME, NULL) == 0) {
        return 0;
    }

    /* 3. Try NTFS */
    if (mount(devpath, target, "ntfs", MS_NOATIME | MS_NODIRATIME, "utf8,umask=0000,fmask=0000,dmask=0000") == 0) {
        return 0;
    }
    if (mount(devpath, target, "ntfs", MS_NOATIME | MS_NODIRATIME, "") == 0) {
        return 0;
    }

    /* 4. Try ext4 */
    if (mount(devpath, target, "ext4", MS_NOATIME | MS_NODIRATIME, "") == 0) {
        return 0;
    }

    return -1;
}

static int is_mounted(const char *target)
{
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        char dev[64], mnt[64];
        if (sscanf(line, "%63s %63s", dev, mnt) == 2) {
            if (strcmp(mnt, target) == 0) {
                found = 1;
                break;
            }
        }
    }
    fclose(fp);
    return found;
}

static char custom_app_override[256] = {0};

/* Scan /mnt/sdcard/.* /APP_MANIFEST.NUG to resolve any installed app dynamically
 * (by id, name, or folder name without hardcoding specific players). */
static int resolve_manifest_app_exec(const char *wanted, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return 0;
    out[0] = '\0';

    DIR *d = opendir("/mnt/sdcard");
    if (!d) return 0;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') continue;
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
            strcmp(de->d_name, ".system") == 0 || strcmp(de->d_name, ".applet") == 0 ||
            strcmp(de->d_name, ".fseventsd") == 0 || strcmp(de->d_name, ".Spotlight-V100") == 0 ||
            strncmp(de->d_name, ".Trash", 6) == 0)
            continue;

        char dir_path[256], mpath[300];
        snprintf(dir_path, sizeof(dir_path), "/mnt/sdcard/%s", de->d_name);
        snprintf(mpath, sizeof(mpath), "%s/APP_MANIFEST.NUG", dir_path);
        FILE *mf = fopen(mpath, "r");
        if (!mf) continue;

        char id[64] = "", name[64] = "", exec_rel[192] = "";
        char line[256];
        while (fgets(line, sizeof(line), mf)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') continue;
            char *nl = strpbrk(p, "\r\n");
            if (nl) *nl = '\0';
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = '\0';
            char *k = p, *v = eq + 1;
            for (int i = (int)strlen(k) - 1; i >= 0 && (k[i] == ' ' || k[i] == '\t'); i--) k[i] = '\0';
            while (*v == ' ' || *v == '\t') v++;
            if (strcmp(k, "id") == 0) snprintf(id, sizeof(id), "%s", v);
            else if (strcmp(k, "name") == 0) snprintf(name, sizeof(name), "%s", v);
            else if (strcmp(k, "exec") == 0) snprintf(exec_rel, sizeof(exec_rel), "%s", v);
        }
        fclose(mf);
        if (!exec_rel[0]) continue;

        int match = 0;
        if (!wanted || !wanted[0]) {
            match = 1;
        } else {
            const char *folder_bare = (de->d_name[0] == '.') ? (de->d_name + 1) : de->d_name;
            if ((id[0] && strcasecmp(wanted, id) == 0) ||
                (name[0] && strcasecmp(wanted, name) == 0) ||
                strcasecmp(wanted, de->d_name) == 0 ||
                strcasecmp(wanted, folder_bare) == 0)
                match = 1;
        }
        if (!match) continue;

        if (exec_rel[0] == '/')
            snprintf(out, out_sz, "%s", exec_rel);
        else
            snprintf(out, out_sz, "%s/%s", dir_path, exec_rel);

        if (access(out, F_OK) == 0) {
            chmod(out, 0755);
            closedir(d);
            return 1;
        }
        out[0] = '\0';
    }
    closedir(d);
    return 0;
}

static const char *get_sdcard_app_binary(void)
{
    if (!is_mounted("/mnt/sdcard"))
        return NULL;

    if (custom_app_override[0]) {
        static char sd_path[300];
        if (strncmp(custom_app_override, "/mnt/sdcard/", 12) == 0) {
            snprintf(sd_path, sizeof(sd_path), "%s", custom_app_override);
        } else if (custom_app_override[0] == '/') {
            snprintf(sd_path, sizeof(sd_path), "/mnt/sdcard%s", custom_app_override);
        } else {
            snprintf(sd_path, sizeof(sd_path), "/mnt/sdcard/%s", custom_app_override);
        }
        if (access(sd_path, F_OK) == 0) {
            chmod(sd_path, 0755);
            return sd_path;
        }
        /* Fallback to root symlink if pointing into SD card */
        if (access(custom_app_override, F_OK) == 0) {
            chmod(custom_app_override, 0755);
            return custom_app_override;
        }
        return NULL;
    }

    if (access("/mnt/sdcard/.system/app", X_OK) == 0)
        return "/mnt/sdcard/.system/app";

    /* Check configured default player if present (dynamic: path, configapp, or any manifest id/name) */
    FILE *dp_fp = fopen("/mnt/sdcard/.system/default_player", "r");
    if (dp_fp) {
        char player[256] = {0};
        if (fgets(player, sizeof(player), dp_fp)) {
            char *p = player;
            while (*p && (*p == ' ' || *p == '\t')) p++;
            char *e = p + strlen(p) - 1;
            while (e >= p && (*e == '\r' || *e == '\n' || *e == ' ' || *e == '\t')) {
                *e = '\0';
                e--;
            }
            static char custom_dp_path[256];
            if (p[0] == '/') {
                snprintf(custom_dp_path, sizeof(custom_dp_path), "%s", p);
                if (access(custom_dp_path, F_OK) == 0) {
                    chmod(custom_dp_path, 0755);
                    fclose(dp_fp);
                    return custom_dp_path;
                }
            } else if (strcasecmp(p, "configapp") == 0) {
                if (access("/mnt/sdcard/.system/configapp/configapp", F_OK) == 0) {
                    chmod("/mnt/sdcard/.system/configapp/configapp", 0755);
                    fclose(dp_fp);
                    return "/mnt/sdcard/.system/configapp/configapp";
                }
            } else if (p[0] != '\0') {
                if (resolve_manifest_app_exec(p, custom_dp_path, sizeof(custom_dp_path))) {
                    fclose(dp_fp);
                    return custom_dp_path;
                }
                /* Legacy fallback if manifest is absent for .<id>/<id> */
                snprintf(custom_dp_path, sizeof(custom_dp_path), "/mnt/sdcard/.%s/%s", p, p);
                if (access(custom_dp_path, F_OK) == 0) {
                    chmod(custom_dp_path, 0755);
                    fclose(dp_fp);
                    return custom_dp_path;
                }
            }
        }
        fclose(dp_fp);
    }

    if (access("/mnt/sdcard/.system/configapp/configapp", F_OK) == 0) {
        chmod("/mnt/sdcard/.system/configapp/configapp", 0755);
        return "/mnt/sdcard/.system/configapp/configapp";
    }
    {
        static char fallback_app_path[256];
        if (resolve_manifest_app_exec(NULL, fallback_app_path, sizeof(fallback_app_path)))
            return fallback_app_path;
    }
    return NULL;
}

static int has_sdcard_rockbox(void)
{
    struct stat st;
    return (stat("/mnt/sdcard/.system", &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static const char *ftu_html_path = "/mnt/sdcard/!! START !!.html";
static const char *ftu_marker_path = "/mnt/sdcard/.y1_ftu_id";

static int read_trimmed_version_file(const char *path, char *out, size_t out_sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, out, out_sz - 1);
    close(fd);
    if (n <= 0)
        return 0;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = '\0';
    return n > 0 ? 1 : 0;
}

static int version_check_bypassed = 0;

static int is_system_version_matched(void)
{
    char boot_ver[256];
    char sd_ver[256];

    if (version_check_bypassed)
        return 1;

    if (!has_sdcard_rockbox())
        return 1; /* First setup (.system not present yet) -> not a version mismatch */

    if (!read_trimmed_version_file("/etc/VERSION", boot_ver, sizeof(boot_ver)))
        return 1; /* No version stamp in boot image -> allow boot */

    if (!read_trimmed_version_file("/mnt/sdcard/.system/VERSION", sd_ver, sizeof(sd_ver)))
        return 0; /* .system exists but VERSION is missing -> require update */

    return (strcmp(boot_ver, sd_ver) == 0) ? 1 : 0;
}

static int is_system_ready_to_boot(void)
{
    return has_sdcard_rockbox() && is_system_version_matched();
}

static void ensure_ftu_html_file(int is_update_mode)
{
    if (!is_mounted("/mnt/sdcard"))
        return;

    const char *target_url = is_update_mode
        ? "https://nugget-audio.github.io/y1/update/sdcard"
        : "https://nugget-audio.github.io/y1/setup/sdcard?from=y1";
    const char *title = is_update_mode ? "Nugget Y1 Update" : "Nugget Y1 Setup";
    const char *mode_str = is_update_mode ? "update" : "setup";

    char html_content[512];
    snprintf(html_content, sizeof(html_content),
             "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
             "<meta http-equiv=\"refresh\" content=\"0;url=%s\">"
             "<title>%s</title></head><body>"
             "<p>Redirecting to <a href=\"%s\">%s</a>...</p>"
             "</body></html>\n",
             target_url, title, target_url, title);

    char marker_content[128];
    snprintf(marker_content, sizeof(marker_content),
             "device=innioasis_y1\nformat=1\nmode=%s\n", mode_str);

    int need_write_html = 1;
    char existing[512];
    int efd = open(ftu_html_path, O_RDONLY | O_CLOEXEC);
    if (efd >= 0) {
        ssize_t n = read(efd, existing, sizeof(existing) - 1);
        close(efd);
        if (n > 0) {
            existing[n] = '\0';
            if (strcmp(existing, html_content) == 0)
                need_write_html = 0;
        }
    }

    int wrote_any = 0;
    if (need_write_html) {
        int fd = open(ftu_html_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            (void)!write(fd, html_content, strlen(html_content));
            fsync(fd);
            close(fd);
            wrote_any = 1;
        }
    }

    int fd = open(ftu_marker_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        (void)!write(fd, marker_content, strlen(marker_content));
        fsync(fd);
        close(fd);
        wrote_any = 1;
    }

    if (wrote_any) {
        sync();
        log_line(is_update_mode
                 ? "Created !! START !!.html for Update Mode (https://nugget-audio.github.io/y1/update/sdcard).\n"
                 : "Created !! START !!.html for Setup Mode (https://nugget-audio.github.io/y1/setup/sdcard?from=y1).\n");
    }
}

static void ftu_trim_inplace(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static void ftu_set_rtc_epoch64(int64_t epoch)
{
    if (epoch < 1672531200LL)
        return;

    /* 1. Try settimeofday (succeeds when <= INT32_MAX or on 64-bit kernels) */
    struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
    (void)settimeofday(&tv, NULL);

    /* 2. Write hardware RTC (/dev/rtc0) using UTC struct rtc_time */
    time_t t64 = (time_t)epoch;
    struct tm tm_utc;
    if (gmtime_r(&t64, &tm_utc)) {
        int rfd = open("/dev/rtc0", O_RDWR | O_CLOEXEC);
        if (rfd < 0)
            rfd = open("/dev/rtc", O_RDWR | O_CLOEXEC);
        if (rfd >= 0) {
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
            (void)ioctl(rfd, RTC_SET_TIME, &rtm);
            close(rfd);
        }
    }

    /* 3. Persist 64-bit epoch to /mnt/sdcard/.system/rtc.dat (Y2038-safe) */
    int sfd = open("/mnt/sdcard/.system/rtc.dat", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (sfd >= 0) {
        (void)!write(sfd, &epoch, sizeof(epoch));
        fsync(sfd);
        close(sfd);
    }
}

static void ftu_copy_file(const char *src, const char *dst)
{
    int in_fd = open(src, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) return;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (out_fd < 0) {
        close(in_fd);
        return;
    }
    char buf[16384];
    ssize_t n;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w <= 0) break;
            off += w;
        }
    }
    fsync(out_fd);
    close(out_fd);
    close(in_fd);
}

static int ftu_find_cfg_in_dir(const char *dir, char *out_path, size_t out_sz)
{
    static const char *preferred[] = {
        "setup.nug", "nugget_setup.nug", "drag_to_device.nug", "config.nug", NULL
    };
    for (int i = 0; preferred[i]; i++) {
        snprintf(out_path, out_sz, "%s/%s", dir, preferred[i]);
        if (access(out_path, F_OK) == 0)
            return 1;
    }
    /* Fallback: any single *.nug file at package root */
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        size_t len = strlen(de->d_name);
        if (len > 4 && strcasecmp(de->d_name + len - 4, ".nug") == 0) {
            snprintf(out_path, out_sz, "%s/%s", dir, de->d_name);
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static void ftu_apply_nugget_cfg(const char *cfg_path)
{
    FILE *f = fopen(cfg_path, "r");
    if (!f) return;

    /* Load existing ConfigApp settings.conf defaults so unspecified keys stay sane */
    int lang = 0, dark_mode = 0, brightness_pct = 65, eco_mode = 0;
    int touch_scan = 1, vibrate_ms = 20, cpu_mode = 1, dual_core = 1;
    int screen_off_clamp = 1, usb_ipod_mode = 0, usb_perf_tune = 1;
    int debug_log = 0, bt_codec = 0, screenshot = 0, smooth_wheel = 0;
    int wheel_touch_btn = 0, wheel_speed = 3, wheel_accel = 2, wheel_inertia = 1;

    FILE *cur = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (cur) {
        char cline[128];
        while (fgets(cline, sizeof(cline), cur)) {
            char k[64]; int v = 0;
            if (sscanf(cline, "%63[^=]=%d", k, &v) == 2) {
                if (strcmp(k, "lang") == 0) lang = v;
                else if (strcmp(k, "dark_mode") == 0) dark_mode = v;
                else if (strcmp(k, "brightness_pct") == 0) brightness_pct = v;
                else if (strcmp(k, "eco_mode") == 0) eco_mode = v;
                else if (strcmp(k, "touch_scan") == 0) touch_scan = v;
                else if (strcmp(k, "vibrate_ms") == 0) vibrate_ms = v;
                else if (strcmp(k, "cpu_mode") == 0) cpu_mode = v;
                else if (strcmp(k, "dual_core") == 0) dual_core = v;
                else if (strcmp(k, "screen_off_clamp") == 0) screen_off_clamp = v;
                else if (strcmp(k, "usb_ipod_mode") == 0) usb_ipod_mode = v;
                else if (strcmp(k, "usb_perf_tune") == 0) usb_perf_tune = v;
                else if (strcmp(k, "debug_log") == 0) debug_log = v;
                else if (strcmp(k, "bt_codec") == 0) bt_codec = v;
                else if (strcmp(k, "screenshot") == 0) screenshot = v;
                else if (strcmp(k, "smooth_wheel") == 0) smooth_wheel = v;
                else if (strcmp(k, "wheel_touch_btn") == 0) wheel_touch_btn = v;
                else if (strcmp(k, "wheel_speed") == 0) wheel_speed = v;
                else if (strcmp(k, "wheel_accel") == 0) wheel_accel = v;
                else if (strcmp(k, "wheel_inertia") == 0) wheel_inertia = v;
            }
        }
        fclose(cur);
    }

    char wifi_ssid[64] = "";
    char wifi_psk[128] = "";
    int wifi_secured = -1;
    char default_boot[64] = "";
    int64_t epoch_val = 0;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        ftu_trim_inplace(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';')
            continue;
        char *eq = strchr(line, '=');
        if (!eq) eq = strchr(line, ':');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        ftu_trim_inplace(key);
        ftu_trim_inplace(val);

        /* 1. Language */
        if (strcasecmp(key, "lang") == 0 || strcasecmp(key, "language") == 0) {
            if (strcasecmp(val, "ko") == 0 || strcasecmp(val, "korean") == 0 || strcmp(val, "1") == 0)
                lang = 1;
            else
                lang = 0;
        }
        /* 2. Date & Time */
        else if (strcasecmp(key, "epoch") == 0 || strcasecmp(key, "timestamp") == 0 || strcasecmp(key, "unix_time") == 0) {
            epoch_val = strtoll(val, NULL, 10);
        }
        else if (strcasecmp(key, "datetime") == 0 || strcasecmp(key, "date_time") == 0) {
            int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
            if (sscanf(val, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) >= 5 && y >= 2023) {
                struct tm tmv;
                memset(&tmv, 0, sizeof(tmv));
                tmv.tm_year = y - 1900;
                tmv.tm_mon  = mo - 1;
                tmv.tm_mday = d;
                tmv.tm_hour = hh;
                tmv.tm_min  = mm;
                tmv.tm_sec  = ss;
                time_t t = timegm(&tmv);
                if (t != (time_t)-1)
                    epoch_val = (int64_t)t;
            }
        }
        /* 3. Wi-Fi */
        else if (strcasecmp(key, "wifi_ssid") == 0) {
            snprintf(wifi_ssid, sizeof(wifi_ssid), "%s", val);
        }
        else if (strcasecmp(key, "wifi_password") == 0 || strcasecmp(key, "wifi_psk") == 0) {
            snprintf(wifi_psk, sizeof(wifi_psk), "%s", val);
        }
        else if (strcasecmp(key, "wifi_secured") == 0) {
            wifi_secured = atoi(val) ? 1 : 0;
        }
        /* 4. Optimize your device for you (presets + granular keys) */
        else if (strcasecmp(key, "optimize") == 0 || strcasecmp(key, "power_profile") == 0) {
            if (strcasecmp(val, "battery") == 0 || strcasecmp(val, "powersave") == 0 || strcmp(val, "0") == 0) {
                cpu_mode = 0; dual_core = 0; eco_mode = 2; screen_off_clamp = 1;
            } else if (strcasecmp(val, "performance") == 0 || strcmp(val, "2") == 0) {
                cpu_mode = 2; dual_core = 2; eco_mode = 0; screen_off_clamp = 0;
            } else {
                cpu_mode = 1; dual_core = 1; eco_mode = 0; screen_off_clamp = 1;
            }
        }
        else if (strcasecmp(key, "cpu_mode") == 0) {
            cpu_mode = atoi(val);
        }
        else if (strcasecmp(key, "dual_core") == 0) {
            dual_core = atoi(val);
        }
        else if (strcasecmp(key, "eco_mode") == 0) {
            eco_mode = atoi(val);
        }
        else if (strcasecmp(key, "screen_off_clamp") == 0) {
            screen_off_clamp = atoi(val) ? 1 : 0;
        }
        else if (strcasecmp(key, "brightness_pct") == 0 || strcasecmp(key, "brightness") == 0) {
            brightness_pct = atoi(val);
            if (brightness_pct < 1) brightness_pct = 1;
            if (brightness_pct > 100) brightness_pct = 100;
        }
        /* 7. Dark/Light mode Settings/MeUI */
        else if (strcasecmp(key, "dark_mode") == 0 || strcasecmp(key, "ui_theme") == 0) {
            if (strcasecmp(val, "dark") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0)
                dark_mode = 1;
            else
                dark_mode = 0;
        }
        /* 8. iPod USB mode */
        else if (strcasecmp(key, "usb_ipod_mode") == 0) {
            usb_ipod_mode = atoi(val);
        }
        else if (strcasecmp(key, "ipod_mode") == 0 || strcasecmp(key, "ipod_usb_mode") == 0) {
            if (strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "2") == 0)
                usb_ipod_mode = 2;
            else
                usb_ipod_mode = 0;
        }
        /* 9. Smooth Clickwheel */
        else if (strcasecmp(key, "smooth_wheel") == 0 || strcasecmp(key, "smooth_clickwheel") == 0) {
            smooth_wheel = (strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0) ? 1 : 0;
        }
        /* 12. Preferred default boot */
        else if (strcasecmp(key, "default_boot") == 0 || strcasecmp(key, "default_player") == 0) {
            snprintf(default_boot, sizeof(default_boot), "%s", val);
        }
    }
    fclose(f);

    /* Apply RTC */
    if (epoch_val >= 1672531200LL) {
        ftu_set_rtc_epoch64(epoch_val);
        log_line("FTU: Applied 64-bit date/time from setup config.\n");
    }

    /* Write settings.conf */
    mkdir("/mnt/sdcard/.system", 0777);
    mkdir("/mnt/sdcard/.system/configapp", 0777);
    FILE *out = fopen("/mnt/sdcard/.system/configapp/settings.conf", "w");
    if (out) {
        fprintf(out, "lang=%d\n", lang);
        fprintf(out, "dark_mode=%d\n", dark_mode);
        fprintf(out, "brightness_pct=%d\n", brightness_pct);
        fprintf(out, "eco_mode=%d\n", eco_mode);
        fprintf(out, "touch_scan=%d\n", touch_scan);
        fprintf(out, "vibrate_ms=%d\n", vibrate_ms);
        fprintf(out, "cpu_mode=%d\n", cpu_mode);
        fprintf(out, "dual_core=%d\n", dual_core);
        fprintf(out, "screen_off_clamp=%d\n", screen_off_clamp);
        fprintf(out, "usb_ipod_mode=%d\n", usb_ipod_mode);
        fprintf(out, "usb_perf_tune=%d\n", usb_perf_tune);
        fprintf(out, "debug_log=%d\n", debug_log);
        fprintf(out, "bt_codec=%d\n", bt_codec);
        fprintf(out, "screenshot=%d\n", screenshot);
        fprintf(out, "smooth_wheel=%d\n", smooth_wheel);
        fprintf(out, "wheel_touch_btn=%d\n", wheel_touch_btn);
        fprintf(out, "wheel_speed=%d\n", wheel_speed);
        fprintf(out, "wheel_accel=%d\n", wheel_accel);
        fprintf(out, "wheel_inertia=%d\n", wheel_inertia);
        fflush(out);
        fsync(fileno(out));
        fclose(out);
        log_line("FTU: Saved /mnt/sdcard/.system/configapp/settings.conf.\n");
    }

    /* Smooth clickwheel marker */
    if (smooth_wheel) {
        int sfd = open("/mnt/sdcard/.system/enable_smooth_wheel", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (sfd >= 0) { (void)!write(sfd, "1\n", 2); close(sfd); }
    } else {
        unlink("/mnt/sdcard/.system/enable_smooth_wheel");
    }

    /* Wi-Fi saved network */
    if (wifi_ssid[0] != '\0') {
        int sec = (wifi_secured >= 0) ? wifi_secured : (wifi_psk[0] != '\0' ? 1 : 0);
        FILE *wf = fopen("/mnt/sdcard/.system/wifi_networks.dat", "a");
        if (wf) {
            fprintf(wf, "%s\t%d\t%s\n", wifi_ssid, sec, wifi_psk);
            fflush(wf);
            fsync(fileno(wf));
            fclose(wf);
            log_line("FTU: Added Wi-Fi network to wifi_networks.dat.\n");
        }
    }

    /* Preferred default boot (dynamic: accept any app id/name/path) */
    if (default_boot[0] != '\0') {
        const char *norm = (strcasecmp(default_boot, "settings") == 0) ? "configapp" : default_boot;
        FILE *df = fopen("/mnt/sdcard/.system/default_player", "w");
        if (df) {
            fprintf(df, "%s\n", norm);
            fflush(df);
            fsync(fileno(df));
            fclose(df);
            log_line("FTU: Configured preferred default boot player.\n");
        }
    }
}

static void display_screen(const char *name);

static void dbg_draw_text(uint8_t *fb, int stride, int w, int h, int bpp,
                          int px, int py, const char *s, uint32_t fg);

static void ftu_draw_pct_overlay(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const char *devs[] = {"/dev/graphics/fb0", "/dev/fb0", NULL};
    int fbfd = -1;
    for (int i = 0; devs[i]; i++) {
        fbfd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fbfd >= 0) break;
    }
    if (fbfd < 0) return;

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        close(fbfd);
        return;
    }
    size_t fb_size = (size_t)finfo.line_length * (size_t)vinfo.yres;
    uint8_t *fb = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) {
        close(fbfd);
        return;
    }

    int w = (int)vinfo.xres;
    int h = (int)vinfo.yres;
    int bpp = (int)vinfo.bits_per_pixel;
    int stride = (int)finfo.line_length;

    /* Clear small top-left badge background so updated percentage never smears */
    for (int y = 8; y < 24 && y < h; y++) {
        for (int x = 8; x < 64 && x < w; x++) {
            uint8_t *p = fb + y * stride + x * (bpp / 8);
            if (bpp == 32) {
                p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0xFF;
            } else if (bpp == 16) {
                p[0] = 0; p[1] = 0;
            }
        }
    }

    char txt[16];
    snprintf(txt, sizeof(txt), "%d%%", pct);
    dbg_draw_text(fb, stride, w, h, bpp, 12, 12, txt, 0xFFFFFFFFU);

    munmap(fb, fb_size);
    close(fbfd);
}

static int ftu_unzip_with_progress(const char *zip_path, const char *dest_dir,
                                   int pct_start, int pct_end)
{
    char cmd[640];
    int total = 0;

    snprintf(cmd, sizeof(cmd), "/bin/busybox unzip -l \"%s\" 2>/dev/null", zip_path);
    FILE *lf = popen(cmd, "r");
    if (lf) {
        char line[512];
        while (fgets(line, sizeof(line), lf)) {
            if (line[0] == ' ' && line[1] != '-' && strstr(line, "Length") == NULL &&
                strstr(line, "files") == NULL)
                total++;
        }
        pclose(lf);
    }
    if (total < 1) total = 1;

    ftu_draw_pct_overlay(pct_start);

    snprintf(cmd, sizeof(cmd), "/bin/busybox unzip -o \"%s\" -d \"%s\" 2>&1", zip_path, dest_dir);
    FILE *uf = popen(cmd, "r");
    if (!uf) return -1;

    char line[512];
    int done = 0;
    int last_pct = pct_start;
    while (fgets(line, sizeof(line), uf)) {
        if (strstr(line, "inflating:") || strstr(line, "extracting:") || strstr(line, "creating:")) {
            done++;
            int pct = pct_start + (int)(((long long)done * (pct_end - pct_start)) / total);
            if (pct > pct_end) pct = pct_end;
            if (pct != last_pct) {
                last_pct = pct;
                ftu_draw_pct_overlay(pct);
            }
        }
    }
    int rc = pclose(uf);
    if (rc == 0 && last_pct != pct_end)
        ftu_draw_pct_overlay(pct_end);
    return rc;
}

/* Detects and applies drag_to_device.zip, drag_to_device/, or SD-root setup files.
 * Returns 1 if a setup package was processed (caller should sync & reboot), 0 otherwise. */
static int process_ftu_setup_package(void)
{
    if (!is_mounted("/mnt/sdcard"))
        return 0;

    char pkg_root[256] = "";
    int from_zip = 0;
    int from_dir = 0;
    char cfg_path[320] = "";

    /* Case A: /mnt/sdcard/drag_to_device.zip (extract on SD card, NOT tmpfs/RAM!) */
    if (access("/mnt/sdcard/drag_to_device.zip", F_OK) == 0) {
        display_screen("startf");
        log_line("FTU: Found /mnt/sdcard/drag_to_device.zip; extracting to /mnt/sdcard/.ftu_pkg...\n");
        (void)!system("/bin/busybox rm -rf /mnt/sdcard/.ftu_pkg && /bin/busybox mkdir -p /mnt/sdcard/.ftu_pkg");
        if (ftu_unzip_with_progress("/mnt/sdcard/drag_to_device.zip", "/mnt/sdcard/.ftu_pkg", 0, 15) == 0) {
            struct stat st;
            if (stat("/mnt/sdcard/.ftu_pkg/drag_to_device", &st) == 0 && S_ISDIR(st.st_mode))
                snprintf(pkg_root, sizeof(pkg_root), "/mnt/sdcard/.ftu_pkg/drag_to_device");
            else
                snprintf(pkg_root, sizeof(pkg_root), "/mnt/sdcard/.ftu_pkg");
            from_zip = 1;
        } else {
            log_line("FTU: ERROR extracting drag_to_device.zip!\n");
            (void)!system("/bin/busybox rm -rf /mnt/sdcard/.ftu_pkg");
            unlink("/mnt/sdcard/drag_to_device.zip");
            sync();
            return 0;
        }
    }
    /* Case B: /mnt/sdcard/drag_to_device/ */
    else {
        struct stat st;
        if (stat("/mnt/sdcard/drag_to_device", &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(pkg_root, sizeof(pkg_root), "/mnt/sdcard/drag_to_device");
            from_dir = 1;
            log_line("FTU: Found /mnt/sdcard/drag_to_device/ folder.\n");
        }
        /* Case C: files directly in SD card root */
        else if (access("/mnt/sdcard/rockbox_sdcard.zip", F_OK) == 0 ||
                 ftu_find_cfg_in_dir("/mnt/sdcard", cfg_path, sizeof(cfg_path))) {
            snprintf(pkg_root, sizeof(pkg_root), "/mnt/sdcard");
            log_line("FTU: Found setup files directly in /mnt/sdcard root.\n");
        }
    }

    if (pkg_root[0] == '\0')
        return 0;

    /* Show startf immediately before extraction begins */
    if (!from_zip)
        display_screen("startf");

    /* 1. Extract rockbox_sdcard.zip if present */
    char rb_zip[320];
    snprintf(rb_zip, sizeof(rb_zip), "%s/rockbox_sdcard.zip", pkg_root);
    if (access(rb_zip, F_OK) == 0) {
        log_line("FTU: Extracting rockbox_sdcard.zip to /mnt/sdcard...\n");
        (void)ftu_unzip_with_progress(rb_zip, "/mnt/sdcard", from_zip ? 15 : 0, 100);
    }

    /* 2. Apply Nugget .cfg (items 1, 2, 3, 4, 7, 8, 9, 12) */
    if (ftu_find_cfg_in_dir(pkg_root, cfg_path, sizeof(cfg_path))) {
        ftu_apply_nugget_cfg(cfg_path);
    }

    /* 3. Item 5: User uploaded boot wallpaper (Pictures/boot.raw) */
    char pic_path[320];
    snprintf(pic_path, sizeof(pic_path), "%s/Pictures/boot.raw", pkg_root);
    if (access(pic_path, F_OK) == 0) {
        mkdir("/mnt/sdcard/.system", 0777);
        ftu_copy_file(pic_path, "/mnt/sdcard/.system/custom_boot.raw");
        log_line("FTU: Installed custom boot screen (/mnt/sdcard/.system/custom_boot.raw).\n");
    }

    /* 4. Item 6: User uploaded Settings/MeUI wallpaper (Pictures/wallpaper.png) */
    snprintf(pic_path, sizeof(pic_path), "%s/Pictures/wallpaper.png", pkg_root);
    if (access(pic_path, F_OK) == 0) {
        mkdir("/mnt/sdcard/.system", 0777);
        ftu_copy_file(pic_path, "/mnt/sdcard/.system/pending_wallpaper.png");
        unlink("/mnt/sdcard/.system/meui_wallpaper.raw");
        unlink("/mnt/sdcard/.system/meui_wallpaper_blur.raw");
        log_line("FTU: Staged custom UI wallpaper (/mnt/sdcard/.system/pending_wallpaper.png).\n");
    }

    /* 5. Stage Rockbox items (10 & 11) verbatim for Rockbox itself to handle (GPL-clean) */
    if (strcmp(pkg_root, "/mnt/sdcard") != 0) {
        char rb_dir[320];
        struct stat st;
        snprintf(rb_dir, sizeof(rb_dir), "%s/Rockbox", pkg_root);
        if (stat(rb_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            char cmd[512];
            snprintf(cmd, sizeof(cmd), "/bin/busybox mkdir -p /mnt/sdcard/Rockbox && /bin/busybox cp -a \"%s/.\" /mnt/sdcard/Rockbox/", rb_dir);
            (void)!system(cmd);
            log_line("FTU: Staged Rockbox/ directory for Rockbox first-boot setup.\n");
        }
    }

    /* 6. Always delete update/setup files once extraction completes */
    if (from_zip) {
        unlink("/mnt/sdcard/drag_to_device.zip");
        (void)!system("/bin/busybox rm -rf /mnt/sdcard/.ftu_pkg");
    }
    if (from_dir) {
        (void)!system("/bin/busybox rm -rf /mnt/sdcard/drag_to_device");
    }
    if (strcmp(pkg_root, "/mnt/sdcard") == 0) {
        unlink("/mnt/sdcard/rockbox_sdcard.zip");
        if (cfg_path[0]) unlink(cfg_path);
        unlink("/mnt/sdcard/Pictures/boot.raw");
        unlink("/mnt/sdcard/Pictures/wallpaper.png");
    }
    if (is_system_ready_to_boot()) {
        unlink(ftu_html_path);
        unlink(ftu_marker_path);
        sync();
        log_line("FTU: Setup/Update package applied cleanly and VERSION matches.\n");
        sleep(2);
        return 1;
    }

    sync();
    ensure_ftu_html_file(has_sdcard_rockbox() && !is_system_version_matched());
    log_line("FTU: Package processed, but .system is missing or VERSION still mismatches; entering Setup/Update mode.\n");
    return 0;
}

/* Link all user folders and files from /mnt/sdcard into / so plugins and apps see / as SD root */
static int sdcard_linked = 0;
static void link_sdcard_to_root(void)
{
    if (sdcard_linked)
        return;

    unlink("/.system");
    (void)!symlink("/mnt/sdcard/.system", "/.system");

    /* MediaTek libvcodecdrv.so hardcodes dlopen("/system/lib/libh264dec_xa.ca7.so") */
    mkdir("/system", 0755);
    unlink("/system/lib");
    (void)!symlink("/mnt/sdcard/.system/mtk_bionic/lib", "/system/lib");

    DIR *d = opendir("/mnt/sdcard");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        /* Do not overwrite critical rootfs directories */
        if (strcmp(de->d_name, "bin") == 0 || strcmp(de->d_name, "sbin") == 0 ||
            strcmp(de->d_name, "dev") == 0 || strcmp(de->d_name, "proc") == 0 ||
            strcmp(de->d_name, "sys") == 0 || strcmp(de->d_name, "etc") == 0 ||
            strcmp(de->d_name, "mnt") == 0 || strcmp(de->d_name, "init") == 0 ||
            strcmp(de->d_name, "rootfs") == 0 || strcmp(de->d_name, "usr") == 0 ||
            strcmp(de->d_name, "storage") == 0 || strcmp(de->d_name, "rockbox") == 0 ||
            strcmp(de->d_name, "lib") == 0 || strcmp(de->d_name, "system") == 0 ||
            strcmp(de->d_name, "data") == 0)
            continue;

        char target[512], linkname[512];
        snprintf(target, sizeof(target), "/mnt/sdcard/%s", de->d_name);
        snprintf(linkname, sizeof(linkname), "/%s", de->d_name);

        char existing[512];
        ssize_t len = readlink(linkname, existing, sizeof(existing) - 1);
        if (len > 0) {
            existing[len] = '\0';
            if (strcmp(existing, target) == 0)
                continue; /* Link already points to target, avoid redundant write */
            unlink(linkname);
        } else {
            struct stat st;
            if (lstat(linkname, &st) == 0) {
                if (S_ISLNK(st.st_mode)) {
                    unlink(linkname);
                } else {
                    continue; /* don't remove existing real directory */
                }
            }
        }
        (void)!symlink(target, linkname);
    }
    closedir(d);
    sdcard_linked = 1;
}

/* Mount physical MicroSD storage once during boot (eMMC excluded). */
static void mount_storage_at_boot(int verbose)
{
    scan_proc_partitions_and_create_nodes();

    /* 1. Mount physical MicroSD card to /mnt/sdcard (Primary Storage / Drive 0) */
    if (!is_mounted("/mnt/sdcard")) {
        /* Check partition 1 first (e.g. mmcblk1p1) */
        const char *part1_candidates[] = {
            "/dev/block/mmcblk1p1",
            "/dev/mmcblk1p1",
            NULL
        };
        for (int i = 0; part1_candidates[i]; i++) {
            if (access(part1_candidates[i], F_OK) == 0 &&
                try_mount_storage(part1_candidates[i], "/mnt/sdcard") == 0) {
                snprintf(active_sd_dev, sizeof(active_sd_dev), "%s", part1_candidates[i]);
                if (verbose) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Mounted physical MicroSD partition 1 (%s) on /mnt/sdcard.\n", active_sd_dev);
                    log_line(msg);
                }
                break;
            }
        }

        /* If partition 1 was not found or failed, try unpartitioned superfloppy mmcblk1 */
        if (!active_sd_dev[0]) {
            const char *raw_candidates[] = {
                "/dev/block/mmcblk1",
                "/dev/mmcblk1",
                NULL
            };
            for (int i = 0; raw_candidates[i]; i++) {
                if (access(raw_candidates[i], F_OK) == 0 &&
                    try_mount_storage(raw_candidates[i], "/mnt/sdcard") == 0) {
                    snprintf(active_sd_dev, sizeof(active_sd_dev), "%s", raw_candidates[i]);
                    if (verbose) {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "Mounted unpartitioned physical MicroSD (%s) on /mnt/sdcard.\n", active_sd_dev);
                        log_line(msg);
                    }
                    break;
                }
            }
        }

        /* If mounted, setup standard compatibility symlinks. */
        if (is_mounted("/mnt/sdcard")) {
            mkdir("/storage", 0755);
            unlink("/storage/sdcard0");
            (void)!symlink("/mnt/sdcard", "/storage/sdcard0");
            unlink("/sdcard");
            (void)!symlink("/mnt/sdcard", "/sdcard");

            link_sdcard_to_root();

            /* Bring up loopback interface (needed by adbd) and activate MT6572/MT6627 CONSYS
             * now that /mnt/sdcard/.system/firmware is mounted so hci0/wlan0 are ready. */
            (void)!system("ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up 2>/dev/null");
            if (access("/sys/class/bluetooth/hci0", F_OK) != 0 &&
                access("/sys/devices/platform/soc/18070000.consys/activate", W_OK) == 0) {
                write_sysfs("/sys/devices/platform/soc/18070000.consys/activate", "1\n");
            }
        }
    }

    /* 2. Scan and mount secondary partitions on physical MicroSD (mmcblk1p2..p8) */
    int ext_part_count = 0;
    char found_ext_dev[64] = {0};

    for (int p = 2; p <= 8; p++) {
        char devpath[64], mntpath[64], linkpath[64];
        snprintf(devpath, sizeof(devpath), "/dev/block/mmcblk1p%d", p);
        if (access(devpath, F_OK) != 0) {
            snprintf(devpath, sizeof(devpath), "/dev/mmcblk1p%d", p);
        }

        if (access(devpath, F_OK) == 0) {
            if (ext_part_count == 0) {
                snprintf(mntpath, sizeof(mntpath), "/mnt/extsd");
                snprintf(linkpath, sizeof(linkpath), "/mnt/sdcard/MicroSD_Part%d", p);
                snprintf(found_ext_dev, sizeof(found_ext_dev), "%s", devpath);
            } else {
                snprintf(mntpath, sizeof(mntpath), "/mnt/extsd%d", ext_part_count + 1);
                snprintf(linkpath, sizeof(linkpath), "/mnt/sdcard/MicroSD_Part%d", p);
            }

            if (is_mounted(mntpath) || try_mount_storage(devpath, mntpath) == 0) {
                ext_part_count++;
                unlink(linkpath);
                (void)!symlink(mntpath, linkpath);

                if (verbose) {
                    char logmsg[256];
                    snprintf(logmsg, sizeof(logmsg), "Mounted MicroSD partition %d (%s) on %s, linked %s\n",
                             p, devpath, mntpath, linkpath);
                    log_line(logmsg);
                }
            }
        }
    }

    if (ext_part_count > 0 && is_mounted("/mnt/extsd")) {
        snprintf(active_ext_dev, sizeof(active_ext_dev), "%s", found_ext_dev[0] ? found_ext_dev : "/dev/block/mmcblk1p2");
        unlink("/storage/sdcard1");
        (void)!symlink("/mnt/extsd", "/storage/sdcard1");
        unlink("/mnt/sdcard2");
        (void)!symlink("/mnt/extsd", "/mnt/sdcard2");
        unlink("/mnt/external_sd");
        (void)!symlink("/mnt/extsd", "/mnt/external_sd");
    }
}

static void boost_cpu_for_boot(void)
{
    /* 1. Power on secondary CPU core (CPU1) for fast multi-threaded boot and module loading */
    write_sysfs("/sys/devices/system/cpu/cpu1/online", "1\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_base", "2\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_limit", "2\n");

    /* 2. Boost both MT6572 Cortex-A7 cores to performance governor at 1.209 GHz (1.2 GHz OPP) */
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", "299000\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", "1209000\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "performance\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_setspeed", "1209000\n");

    write_sysfs("/sys/devices/system/cpu/cpu1/cpufreq/scaling_min_freq", "299000\n");
    write_sysfs("/sys/devices/system/cpu/cpu1/cpufreq/scaling_max_freq", "1209000\n");
    write_sysfs("/sys/devices/system/cpu/cpu1/cpufreq/scaling_governor", "performance\n");
    write_sysfs("/sys/devices/system/cpu/cpu1/cpufreq/scaling_setspeed", "1209000\n");

    log_line("Dynamic boot-time CPU clock boosted to 1.2 GHz dual-core.\n");
}

static void apply_powersave_cpu(void)
{
    /* Used when Rockbox exits, crashes, or in charger/low-battery idle to conserve battery */
    write_sysfs("/proc/cpufreq/usb_raise_freq", "0\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "ondemand\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", "299000\n");
    write_sysfs("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", "1001000\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/ondemand/up_threshold", "98\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/ondemand/sampling_down_factor", "1\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/ondemand/sampling_rate", "100000\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/ondemand/io_is_busy", "0\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/ondemand/powersave_bias", "200\n");

    write_sysfs("/sys/devices/system/cpu/cpu1/online", "0\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_base", "1\n");
    write_sysfs("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_limit", "1\n");
}

static void optimize_power_and_battery(void)
{
    log_line("Applying OS power and storage optimizations...\n");

    /* 1. Disable MediaTek USB clock boost and hotplug mechanism */
    write_sysfs("/proc/cpufreq/usb_raise_freq", "0\n");
    write_sysfs("/sys/module/mt_hotplug_mechanism/parameters/g_enable", "0\n");

    /* 2. Enable MT6572 SPM deep-idle & configure infra/CPU power collapse
     *    using verified 3.4.5 kernel sysfs/procfs command syntax */
    write_sysfs("/proc/spm_fs/dpidle", "1 infra_pdn\n");
    write_sysfs("/sys/power/dpidle_state", "cpupdn 1\n");
    /* Clear non-display peripheral clock bits from dpidle_condition_mask via
     * enable_dpidle_by_bit ('enable <clock_id>') so USB gadget / BTIF / PWM / APDMA
     * do not block SPM Deep Idle when the screen is off:
     * 34=APDMA, 48=PWM, 49=UART0, 50=UART1, 51=BTIF, 52=USB, 53=FHCTL */
    write_sysfs("/sys/power/dpidle_state", "enable 34\n");
    write_sysfs("/sys/power/dpidle_state", "enable 48\n");
    write_sysfs("/sys/power/dpidle_state", "enable 49\n");
    write_sysfs("/sys/power/dpidle_state", "enable 50\n");
    write_sysfs("/sys/power/dpidle_state", "enable 51\n");
    write_sysfs("/sys/power/dpidle_state", "enable 52\n");
    write_sysfs("/sys/power/dpidle_state", "enable 53\n");
    write_sysfs("/sys/power/dpidle_state", "time 0\n");
    write_sysfs("/sys/power/dpidle_state", "dpidle 1\n");
    write_sysfs("/sys/power/rgidle_state", "rgidle 1\n");
    /* Hold a userspace wakelock so kernel autosleep does not freeze userspace
     * threads when we trigger early_suspend ('mem' -> /sys/power/state) */
    write_sysfs("/sys/power/wake_lock", "nugget_active\n");

    /* 3. Pin unused Mali-400 GPU to lowest MT6572 OPP (299 MHz).
     *    Do NOT unbind mali-utgard.0: mali_remove() frees Mali subsystems and
     *    clears mali_platform_device without unregistering mali_early_suspend,
     *    causing a kernel panic on sleep. CG_MFG is already clock-gated at 0% load. */
    write_sysfs("/proc/gpufreq/gpufreq_fix_frequency", "299000\n");

    /* Power down unused MT6323 VCAM_IO LDO (0x055e, DIGLDO_CON39 — Y1 has no camera) */
    write_sysfs("/sys/devices/platform/mt-pmic/pmic_access", "055e 0\n");

    /* 4. Linux Kernel Scheduler & VM dirty page flush tuning */
    write_sysfs("/proc/sys/kernel/sched_tunable_scaling", "0\n");
    write_sysfs("/proc/sys/kernel/sched_child_runs_first", "1\n");
    write_sysfs("/proc/sys/vm/swappiness", "0\n");
    write_sysfs("/proc/sys/vm/page-cluster", "0\n");
    write_sysfs("/proc/sys/vm/vfs_cache_pressure", "50\n");
    write_sysfs("/proc/sys/vm/min_free_kbytes", "1024\n");
    write_sysfs("/proc/sys/vm/dirty_background_ratio", "10\n");
    write_sysfs("/proc/sys/vm/dirty_ratio", "20\n");
    write_sysfs("/proc/sys/vm/dirty_writeback_centisecs", "60000\n");
    write_sysfs("/proc/sys/vm/dirty_expire_centisecs", "60000\n");
    write_sysfs("/proc/sys/vm/laptop_mode", "0\n");

    /* 5. Storage queue schedulers, burst-read ahead, and stop card polling wakeups */
    write_sysfs("/sys/block/mmcblk0/events_dfl_poll_msecs", "0\n");
    write_sysfs("/sys/block/mmcblk1/events_dfl_poll_msecs", "0\n");
    write_sysfs("/sys/block/mmcblk1/queue/scheduler", "noop\n");
    write_sysfs("/sys/block/mmcblk1/queue/read_ahead_kb", "2048\n");
    write_sysfs("/sys/block/mmcblk0/queue/scheduler", "noop\n");
    write_sysfs("/sys/block/mmcblk0/queue/read_ahead_kb", "2048\n");

    /* 6. Suppress kernel console wakeups, printk spam & battery driver log */
    write_sysfs("/proc/sys/kernel/printk", "1 1 1 1\n");
    write_sysfs("/proc/sys/kernel/watchdog", "0\n");
    write_sysfs("/proc/sys/kernel/nmi_watchdog", "0\n");
    write_sysfs("/proc/timer_stats", "0\n");
    write_sysfs("/proc/batdrv_log", "0\n");
    write_sysfs("/sys/module/printk/parameters/always_kmsg_dump", "0\n");

    /* 7. Ensure unused wireless/connectivity chips remain unpowered */
    write_sysfs("/sys/class/rfkill/rfkill0/state", "0\n");
    write_sysfs("/sys/class/rfkill/rfkill1/state", "0\n");

    log_line("Battery optimizations active: SPM dpidle, GPU 299MHz, VM/SD flush tuned.\n");
}

static char current_displayed_screen[32] = {0};

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static pid_t boot_spinner_pid = -1;
static volatile sig_atomic_t boot_spinner_stop_flag = 0;

static void boot_spinner_on_sig(int sig)
{
    (void)sig;
    boot_spinner_stop_flag = 1;
}

static void stop_boot_spinner(void)
{
    if (boot_spinner_pid <= 0)
        return;
    pid_t pid = boot_spinner_pid;
    boot_spinner_pid = -1;
    kill(pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 25; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR))
            return;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

/* Cubic-bezier(0.45, 0.0, 0.55, 1.0) ease matching splash-spinner.svg */
static float spinner_ease_svg(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    float lo = 0.0f, hi = 1.0f, u = t;
    for (int i = 0; i < 10; i++) {
        u = 0.5f * (lo + hi);
        float om = 1.0f - u;
        float x = 3.0f * om * om * u * 0.45f + 3.0f * om * u * u * 0.55f + u * u * u;
        if (x < t) lo = u;
        else hi = u;
    }
    return 3.0f * (1.0f - u) * u * u + u * u * u;
}

static float spinner_eval_grow(float p)
{
    if (p < 0.3333f) return 0.0f;
    if (p < 0.5000f) return spinner_ease_svg((p - 0.3333f) / (0.5000f - 0.3333f));
    if (p < 0.8333f) return 1.0f;
    return 1.0f - spinner_ease_svg((p - 0.8333f) / (1.0000f - 0.8333f));
}

static float spinner_eval_spin_rad(float p)
{
    if (p < 0.3750f) return 0.0f;
    if (p < 0.6250f) return (float)M_PI * spinner_ease_svg((p - 0.3750f) / (0.6250f - 0.3750f));
    if (p < 0.8333f) return (float)M_PI;
    return (float)M_PI * (1.0f + spinner_ease_svg((p - 0.8333f) / (1.0000f - 0.8333f)));
}

static void start_boot_spinner(const char *fb_dev, int w, int h, int stride, int bpp,
                               const uint32_t *bg_patch, int box, int x0, int y0,
                               uint8_t sp_r, uint8_t sp_g, uint8_t sp_b)
{
    if (!fb_dev || !bg_patch || box <= 0 || x0 < 0 || y0 < 0 || x0 + box > w || y0 + box > h)
        return;

    stop_boot_spinner();

    pid_t pid = fork();
    if (pid < 0)
        return;
    if (pid > 0) {
        boot_spinner_pid = pid;
        return;
    }

    /* Child process: animate splash-spinner.svg overlaid on boot splash */
    boot_spinner_stop_flag = 0;
    signal(SIGTERM, boot_spinner_on_sig);
    signal(SIGINT, boot_spinner_on_sig);

    int fd = open(fb_dev, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        _exit(0);

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    memset(&finfo, 0, sizeof(finfo));
    memset(&vinfo, 0, sizeof(vinfo));
    ioctl(fd, FBIOGET_FSCREENINFO, &finfo);
    ioctl(fd, FBIOGET_VSCREENINFO, &vinfo);

    size_t map_len = finfo.smem_len ? finfo.smem_len : (size_t)(h * stride);
    uint8_t *fb = (uint8_t *)mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED || fb == NULL) {
        close(fd);
        _exit(0);
    }

    struct timespec ts0;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    double t0 = (double)ts0.tv_sec + (double)ts0.tv_nsec * 1e-9;

    const float scale = (float)box / 64.0f;
    const float rad = 1.8f;
    const float orbit = 18.5f;

    while (!boot_spinner_stop_flag) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        double t = ((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9) - t0;

        float outer = (float)(fmod(t, 2.1) / 2.1 * (2.0 * M_PI));
        float p3    = (float)(fmod(t, 3.0) / 3.0);
        float grow  = spinner_eval_grow(p3);
        float spin  = spinner_eval_spin_rad(p3);
        float half_len = 5.5f * grow;

        float cx[8], cy[8], ax[8], ay[8];
        for (int k = 0; k < 8; k++) {
            float ang = outer + (float)k * ((float)M_PI * 0.25f);
            float ca = cosf(ang), sa = sinf(ang);
            cx[k] = 32.0f + orbit * ca;
            cy[k] = 32.0f + orbit * sa;
            float pang = ang + spin;
            ax[k] = cosf(pang);
            ay[k] = sinf(pang);
        }

        for (int py = 0; py < box; py++) {
            float sy = ((float)py + 0.5f) / scale;
            int fb_y = y0 + py;
            for (int px = 0; px < box; px++) {
                float sx = ((float)px + 0.5f) / scale;
                float min_d = 1e9f;
                for (int k = 0; k < 8; k++) {
                    float dx = sx - cx[k];
                    float dy = sy - cy[k];
                    float proj = dx * ax[k] + dy * ay[k];
                    if (proj < -half_len) proj = -half_len;
                    else if (proj > half_len) proj = half_len;
                    float rx = dx - proj * ax[k];
                    float ry = dy - proj * ay[k];
                    float d = sqrtf(rx * rx + ry * ry) - rad;
                    if (d < min_d) min_d = d;
                }

                float cov = 0.5f - min_d * scale;
                if (cov < 0.0f) cov = 0.0f;
                else if (cov > 1.0f) cov = 1.0f;

                uint32_t bg = bg_patch[py * box + px];
                uint8_t bg_r = (uint8_t)((bg >> 16) & 0xFF);
                uint8_t bg_g = (uint8_t)((bg >> 8) & 0xFF);
                uint8_t bg_b = (uint8_t)(bg & 0xFF);

                uint8_t out_r, out_g, out_b;
                if (cov <= 0.0f) {
                    out_r = bg_r; out_g = bg_g; out_b = bg_b;
                } else if (cov >= 1.0f) {
                    out_r = sp_r; out_g = sp_g; out_b = sp_b;
                } else {
                    float inv = 1.0f - cov;
                    out_r = (uint8_t)(sp_r * cov + bg_r * inv + 0.5f);
                    out_g = (uint8_t)(sp_g * cov + bg_g * inv + 0.5f);
                    out_b = (uint8_t)(sp_b * cov + bg_b * inv + 0.5f);
                }

                int fb_x = x0 + px;
                if (bpp == 32) {
                    uint32_t *row = (uint32_t *)(fb + (size_t)fb_y * (size_t)stride);
                    row[fb_x] = 0xFF000000u | ((uint32_t)out_r << 16) |
                                ((uint32_t)out_g << 8) | (uint32_t)out_b;
                } else if (bpp == 16) {
                    uint16_t *row = (uint16_t *)(fb + (size_t)fb_y * (size_t)stride);
                    row[fb_x] = (uint16_t)(((uint16_t)(out_r >> 3) << 11) |
                                           ((uint16_t)(out_g >> 2) << 5) |
                                           (uint16_t)(out_b >> 3));
                }
            }
        }

        vinfo.yoffset = 0;
        vinfo.xoffset = 0;
        ioctl(fd, FBIOPAN_DISPLAY, &vinfo);
        usleep(33000);
    }

    munmap(fb, map_len);
    close(fd);
    _exit(0);
}

static void display_screen(const char *name)
{
    if (name && current_displayed_screen[0] && strcmp(current_displayed_screen, name) == 0) {
        return; /* Already displaying this exact splash screen, skip redundant FB write! */
    }

    stop_boot_spinner();

    char buf[128];
    const char *devs[] = {"/dev/graphics/fb0", "/dev/fb0", NULL};
    int fd = -1;
    const char *used_dev = NULL;

    for (int i = 0; devs[i]; i++) {
        fd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            used_dev = devs[i];
            break;
        }
    }

    if (fd < 0) {
        log_line("ERROR: Failed to open any framebuffer device!\n");
        return;
    }

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    memset(&finfo, 0, sizeof(finfo));
    memset(&vinfo, 0, sizeof(vinfo));

    ioctl(fd, FBIOGET_FSCREENINFO, &finfo);
    ioctl(fd, FBIOGET_VSCREENINFO, &vinfo);

    /* Unblank the hardware LCD */
    ioctl(fd, FBIOBLANK, VESA_NO_BLANKING);

    size_t map_len = finfo.smem_len ? finfo.smem_len : (vinfo.xres * vinfo.yres * 4);
    uint8_t *fb = (uint8_t *)mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (fb != MAP_FAILED && fb != NULL) {
        int stride = finfo.line_length ? finfo.line_length : (vinfo.xres * (vinfo.bits_per_pixel / 8));
        int w = vinfo.xres;
        int h = vinfo.yres;

        char path[128];
        int img_fd = -1;

        /* 1. For custom boot splash, prefer user-uploaded /mnt/sdcard/.system/custom_boot.raw */
        if (strcmp(name, "boot") == 0) {
            img_fd = open("/mnt/sdcard/.system/custom_boot.raw", O_RDONLY | O_CLOEXEC);
        }
        /* 2. Try initramfs /etc/<name>.raw */
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/etc/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }

        /* 2. Try SD card .system and .rockbox fallbacks */
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/.system/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/mnt/sdcard/.system/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/.rockbox/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/mnt/sdcard/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }
        if (img_fd < 0) {
            snprintf(path, sizeof(path), "/mnt/sdcard/.rockbox/%s.raw", name);
            img_fd = open(path, O_RDONLY | O_CLOEXEC);
        }

        int is_boot = (name && strcmp(name, "boot") == 0);
        const int sp_box = 72;
        int sp_x0 = (w - sp_box) / 2;
        int sp_y0 = (h - sp_box) / 2;
        uint32_t *sp_bg = NULL;
        uint8_t sp_r = 255, sp_g = 255, sp_b = 255;

        if (is_boot && w >= sp_box && h >= sp_box) {
            sp_bg = (uint32_t *)calloc((size_t)sp_box * (size_t)sp_box, sizeof(uint32_t));
        }

        if (img_fd >= 0) {
            if (vinfo.bits_per_pixel == 32) {
                if (stride == w * 4) {
                    /* Direct full-frame read */
                    ssize_t rb = read(img_fd, fb, w * h * 4);
                    (void)rb;
                } else {
                    /* Row by row in case framebuffer stride exceeds width */
                    for (int r = 0; r < h; r++) {
                        ssize_t rb = read(img_fd, fb + r * stride, w * 4);
                        if (rb <= 0) break;
                    }
                }
                if (sp_bg) {
                    /* Check 1x1 pixel on bottom-right of splash image for spinner color */
                    uint32_t br_px = ((const uint32_t *)(fb + (size_t)(h - 1) * (size_t)stride))[w - 1];
                    sp_r = (uint8_t)((br_px >> 16) & 0xFF);
                    sp_g = (uint8_t)((br_px >> 8) & 0xFF);
                    sp_b = (uint8_t)(br_px & 0xFF);
                    for (int py = 0; py < sp_box; py++) {
                        const uint32_t *src_row = (const uint32_t *)(fb + (size_t)(sp_y0 + py) * (size_t)stride);
                        memcpy(sp_bg + (size_t)py * (size_t)sp_box, src_row + sp_x0,
                               (size_t)sp_box * sizeof(uint32_t));
                    }
                }
            } else {
                /* 16-bit RGB565 fallback: convert each 32-bit pixel */
                uint32_t line_buf[480];
                for (int r = 0; r < h; r++) {
                    ssize_t rb = read(img_fd, line_buf, sizeof(line_buf));
                    if (rb <= 0) break;
                    if (sp_bg) {
                        if (r >= sp_y0 && r < sp_y0 + sp_box && sp_x0 + sp_box <= 480) {
                            memcpy(sp_bg + (size_t)(r - sp_y0) * (size_t)sp_box,
                                   line_buf + sp_x0, (size_t)sp_box * sizeof(uint32_t));
                        }
                        if (r == h - 1 && w > 0 && w <= 480) {
                            uint32_t br_px = line_buf[w - 1];
                            sp_r = (uint8_t)((br_px >> 16) & 0xFF);
                            sp_g = (uint8_t)((br_px >> 8) & 0xFF);
                            sp_b = (uint8_t)(br_px & 0xFF);
                        }
                    }
                    uint16_t *row16 = (uint16_t *)(fb + r * stride);
                    for (int c = 0; c < w; c++) {
                        uint32_t px = line_buf[c];
                        uint16_t r5 = (px >> 19) & 0x1F;
                        uint16_t g6 = (px >> 10) & 0x3F;
                        uint16_t b5 = (px >> 3) & 0x1F;
                        row16[c] = (r5 << 11) | (g6 << 5) | b5;
                    }
                }
            }
            close(img_fd);
            snprintf(buf, sizeof(buf), "Displayed hardware screen '%s.raw' (%s).\n", name, used_dev ? used_dev : "fb0");
            log_line(buf);
        } else {
            /* Fallback to clean black screen */
            memset(fb, 0, map_len);
            snprintf(buf, sizeof(buf), "Notice: Screen asset '%s.raw' not found, cleared screen to black.\n", name);
            log_line(buf);
        }

        /* Signal display controller to refresh */
        vinfo.yoffset = 0;
        vinfo.xoffset = 0;
        ioctl(fd, FBIOPAN_DISPLAY, &vinfo);
        munmap(fb, map_len);

        if (sp_bg) {
            start_boot_spinner(used_dev, w, h, stride, vinfo.bits_per_pixel,
                               sp_bg, sp_box, sp_x0, sp_y0, sp_r, sp_g, sp_b);
            free(sp_bg);
        }
    } else {
        log_line("ERROR: mmap framebuffer failed during display screen!\n");
    }

    close(fd);
    if (name)
        snprintf(current_displayed_screen, sizeof(current_displayed_screen), "%s", name);
}

#include <sys/syscall.h>
#include <poll.h>

#ifndef LINUX_REBOOT_MAGIC1
#define LINUX_REBOOT_MAGIC1 0xfee1dead
#endif
#ifndef LINUX_REBOOT_MAGIC2
#define LINUX_REBOOT_MAGIC2 672274793
#endif
#ifndef LINUX_REBOOT_CMD_RESTART2
#define LINUX_REBOOT_CMD_RESTART2 0xa1b2c3d4
#endif

static void clear_android_bcb(void);
static void setup_usb_gadget(const char *sd_dev, const char *ext_dev, int allow_ipod);

static void clear_android_bcb(void)
{
    const char *misc_paths[] = {
        "/dev/block/platform/mtk-msdc.0/by-name/para",
        "/dev/block/platform/mtk-msdc.0/by-name/misc",
        "/dev/misc",
        "/dev/para",
        NULL
    };
    for (int i = 0; misc_paths[i]; i++) {
        int fd = open(misc_paths[i], O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            char bcb[2048];
            memset(bcb, 0, sizeof(bcb));
            (void)!write(fd, bcb, sizeof(bcb));
            close(fd);
            sync();
        }
    }
}

static void boot_into_android(void)
{
    log_line("Bootloader Menu: Booting Android...\n");
    clear_android_bcb();

    /* Check for Android stock ramdisk archive in .system first, then fallbacks */
    const char *ramdisk_paths[] = {
        "/mnt/sdcard/.system/ramdisk_android.cpio.gz",
        "/mnt/sdcard/.system/ramdisk.cpio.gz",
        "/mnt/sdcard/.rockbox/ramdisk_android.cpio.gz",
        "/mnt/sdcard/.rockbox/ramdisk.cpio.gz",
        "/etc/ramdisk_android.cpio.gz",
        NULL
    };
    const char *ramdisk_archive = NULL;
    for (int i = 0; ramdisk_paths[i]; i++) {
        if (access(ramdisk_paths[i], R_OK) == 0) {
            ramdisk_archive = ramdisk_paths[i];
            break;
        }
    }

    if (ramdisk_archive) {
        /* Copy archive to /tmp so we can safely unmount /mnt/sdcard before extracting */
        mkdir("/tmp", 0755);
        int sfd = open(ramdisk_archive, O_RDONLY | O_CLOEXEC);
        int dfd = open("/tmp/android_ramdisk.cpio.gz", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (sfd >= 0 && dfd >= 0) {
            char cpbuf[16384];
            ssize_t r;
            while ((r = read(sfd, cpbuf, sizeof(cpbuf))) > 0) {
                (void)!write(dfd, cpbuf, r);
            }
            ramdisk_archive = "/tmp/android_ramdisk.cpio.gz";
        }
        if (sfd >= 0) close(sfd);
        if (dfd >= 0) close(dfd);
    } else {
        log_line("Notice: Android ramdisk archive not found.\n");
    }

    log_line("Extracting Android ramdisk and handing over to Android /init...\n");
    sync();

    /* 1. Detach SD card and secondary partitions so Android vold can claim them cleanly */
    umount2("/mnt/extsd", MNT_DETACH);
    umount2("/mnt/sdcard", MNT_DETACH);

    /* 2. Remove all user-space symlinks in / created by link_sdcard_to_root() */
    DIR *d = opendir("/");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char path[512];
            snprintf(path, sizeof(path), "/%s", de->d_name);
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
                char target[512];
                ssize_t len = readlink(path, target, sizeof(target) - 1);
                if (len > 0) {
                    target[len] = '\0';
                    /* Remove symlinks pointing into /mnt or /storage, or specific SD card paths */
                    if (strncmp(target, "/mnt/", 5) == 0 ||
                        strncmp(target, "/storage/", 9) == 0 ||
                        strcmp(de->d_name, "sdcard") == 0 ||
                        strcmp(de->d_name, ".system") == 0 ||
                        strcmp(de->d_name, ".rockbox") == 0) {
                        unlink(path);
                    }
                }
            }
        }
        closedir(d);
    }
    unlink("/sdcard");
    unlink("/storage/sdcard0");
    unlink("/storage/sdcard1");
    unlink("/.system");
    unlink("/.rockbox");

    /* 3. Clean up conflicting root directories before extracting stock Android ramdisk.
     * /etc MUST NOT exist as a directory, otherwise Android's init.rc 'symlink /system/etc /etc'
     * fails with EEXIST, causing vold to fail loading /etc/vold.fstab and crashing SystemServer! */
    (void)!system("/bin/busybox rm -rf /etc");

    /* Remove sbin so Android's sbin (adbd, e2fsck, meta_tst, tune2fs, ueventd, watchdogd) extracts cleanly */
    (void)!system("/bin/busybox rm -rf /sbin");

    /* Clean /mnt and /storage so Android init's 'symlink /storage/sdcard0 /mnt/sdcard' doesn't collide
     * with the real /mnt/sdcard directory created during Nugget Linux boot */
    (void)!system("/bin/busybox rm -rf /mnt /storage /sdcard");
    mkdir("/mnt", 0775);
    mkdir("/storage", 0055);

    /* Replace our PID 1 /init binary prior to extraction so busybox cpio can write Android's /init */
    rename("/init", "/init.rockbox");

    /* 4. Extract stock Android ramdisk unconditionally (-i -d -u) */
    if (ramdisk_archive) {
        char cmd[512];
        /* Note: -u forces unconditional overwrite; preserving kernel-created /emmc@* symlinks */
        snprintf(cmd, sizeof(cmd),
                 "/bin/busybox gzip -dc '%s' | (cd / && /bin/busybox cpio -idu)",
                 ramdisk_archive);
        (void)!system(cmd);
        unlink("/tmp/android_ramdisk.cpio.gz");
    }
    unlink("/init.rockbox");

    /* Remove lingering temporary files & unused Nugget rootfs directories */
    (void)!system("/bin/busybox rm -rf /tmp /usr /var");

    /* Guarantee /etc is NOT a directory (Stock ramdisk creates /etc via symlink to /system/etc) */
    struct stat etc_st;
    if (lstat("/etc", &etc_st) == 0 && S_ISDIR(etc_st.st_mode)) {
        (void)!system("/bin/busybox rm -rf /etc");
    }

    /* 5. Unmount virtual filesystems that Android's /init mounts itself in early-init */
    umount2("/dev/pts", MNT_DETACH);
    umount2("/dev", MNT_DETACH);
    umount2("/sys", MNT_DETACH);
    umount2("/proc", MNT_DETACH);

    /* Close all open file descriptors (except stdio) */
    for (int fd = 3; fd < 256; fd++) {
        close(fd);
    }

    /* Hand off PID 1 execution directly to stock Android /init */
    (void)!chdir("/");
    char *const init_argv[] = { "/init", NULL };
    char *const init_envp[] = { "PATH=/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin", NULL };
    execve("/init", init_argv, init_envp);

    sleep(2);
}

static void reboot_to_android(void)
{
    boot_into_android();
}

static int is_menu_button_held_at_boot(void)
{
    int held = 0;
    uint8_t key_bits[KEY_MAX / 8 + 1];

    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        memset(key_bits, 0, sizeof(key_bits));
        if (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) >= 0) {
            /* KEY_BACK = 158, KEY_MENU = 139 */
            if ((key_bits[158 / 8] & (1 << (158 % 8))) ||
                (key_bits[139 / 8] & (1 << (139 % 8)))) {
                held = 1;
            }
        }

        /* Linux 3.4.5 emits 16-byte 32-bit-timeval input_event records */
        struct { uint32_t sec, usec; uint16_t type, code; int32_t value; } ev32;
        while (read(fd, &ev32, sizeof(ev32)) == sizeof(ev32)) {
            if (ev32.type == EV_KEY && (ev32.code == 158 || ev32.code == 139) && ev32.value != 0) {
                held = 1;
            }
        }
        close(fd);
    }
    return held;
}

static int bootloader_menu_enabled_from_config(void)
{
    const char *cfg_paths[] = {
        "/mnt/sdcard/.system/system.cfg",
        "/mnt/sdcard/.rockbox/config.cfg",
        NULL
    };

    for (int i = 0; cfg_paths[i]; i++) {
        FILE *fp = fopen(cfg_paths[i], "r");
        if (!fp)
            continue;

        char line[128];
        char value[16];
        while (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, "bootloader menu: %15s", value) == 1) {
                fclose(fp);
                return (strcmp(value, "on") == 0);
            }
        }
        fclose(fp);
    }
    return 0;
}

static void run_usb_serial_shell(const char *tty_name, int tab_num)
{
    char sys_path[64];
    snprintf(sys_path, sizeof(sys_path), "/sys/class/tty/%s/dev", tty_name);

    char dev_str[32] = {0};
    for (int r = 0; r < 50; r++) {
        if (read_text_file(sys_path, dev_str, sizeof(dev_str)) && dev_str[0])
            break;
        usleep(100000);
    }

    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", tty_name);

    int maj = 0, min = 0;
    if (sscanf(dev_str, "%d:%d", &maj, &min) == 2) {
        unlink(dev_path);
        mknod(dev_path, S_IFCHR | 0666, makedev(maj, min));
    } else {
        (void)!system("/bin/busybox mdev -s");
    }

    while (access("/tmp/exit_terminal", F_OK) != 0) {
        int fd = open(dev_path, O_RDWR);
        if (fd < 0) {
            usleep(250000);
            continue;
        }

        /* Configure line discipline for serial console terminal */
        struct termios tio;
        if (tcgetattr(fd, &tio) == 0) {
            tio.c_iflag |= (ICRNL | IXON);
            tio.c_oflag |= (OPOST | ONLCR);
            tio.c_lflag |= (ISIG | ICANON | ECHO | ECHOE | ECHOK);
            tcsetattr(fd, TCSANOW, &tio);
        }

        /* Immediate greeting banner upon COM port open */
        char banner[2048];
        snprintf(banner, sizeof(banner),
            "Nugget for Y1 terminal [Tab %d: /dev/%s]\r\n"
            "\r\n"
            "            ################################\r\n"
            "           ## ######################### ## ##\r\n"
            "           ## #                       # ## ##\r\n"
            "           ## #                       # ## ##\r\n"
            "           ## #      ##       ##      # ## ##\r\n"
            "           ## #                       # ## ##\r\n"
            "           ## #      ##       ##      # ## ##\r\n"
            "           ## #       #########       # ## ##\r\n"
            "           ## #                       # ## ##\r\n"
            "           ## ######################### ## ##\r\n"
            "           ##                           ## ##\r\n"
            "           ##         #########         ## ##\r\n"
            "           ##       ##         ##       ## ##\r\n"
            "           ##      ##   #####   ##      ## ##\r\n"
            "           ##     ##   #     #   ##     ## ##\r\n"
            "           ##     ##   #     #   ##     ## ##\r\n"
            "           ##      ##   #####   ##      ## ##\r\n"
            "           ##       ##         ##       ## ##\r\n"
            "           ##         #########         ## ##\r\n"
            "           ##                           ## ##\r\n"
            "            ################################\r\n"
            "                    #           #\r\n"
            "                    #           #\r\n"
            "                #####       #####\r\n"
            "\r\n"
            "         https://github.com/nugget-audio/nugget-y1\r\n"
            "       Welcome! Root shell active on /dev/%s [Tab %d].\r\n"
            "       * Tip: Open Tab 1 (/dev/ttyGS0) & Tab 2 (/dev/ttyGS1) concurrently.\r\n"
            "       * Type 'menu' to return to the Bootloader Menu.\r\n\r\n",
            tab_num, tty_name, tty_name, tab_num);

        (void)!write(fd, banner, strlen(banner));

        pid_t sh_pid = fork();
        if (sh_pid == 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
            setsid();
            ioctl(0, TIOCSCTTY, 1);

            setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:/mnt/sdcard/.system/bin:/mnt/sdcard/.rockbox/bin:/mnt/sdcard/.meui/bin:/mnt/sdcard/.custom/bin", 1);
            setenv("LD_LIBRARY_PATH", "/mnt/sdcard/.meui/lib:/mnt/sdcard/.custom/lib:/mnt/sdcard/.system/lib:/mnt/sdcard/.rockbox/lib:/lib:/usr/lib", 1);
            setenv("HOME", "/mnt/sdcard", 1);
            setenv("TERM", "vt100", 1);
            setenv("USER", "root", 1);

            char ps1[32];
            if (tab_num > 1)
                snprintf(ps1, sizeof(ps1), "nugget-y1[tab%d]:# ", tab_num);
            else
                snprintf(ps1, sizeof(ps1), "nugget-y1:# ");
            setenv("PS1", ps1, 1);

            (void)!chdir("/mnt/sdcard");

            execl("/bin/sh", "sh", "-i", NULL);
            execl("/bin/busybox", "busybox", "sh", "-i", NULL);
            _exit(1);
        }

        close(fd);
        if (sh_pid > 0) {
            int status = 0;
            waitpid(sh_pid, &status, 0);
        }

        if (access("/tmp/exit_terminal", F_OK) == 0)
            break;

        /* If tab 1 exited normally via 'exit', request return to bootloader */
        if (tab_num == 1) {
            int ef = open("/tmp/exit_terminal", O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (ef >= 0) close(ef);
            break;
        }

        /* For secondary tab, wait briefly before accepting next connection */
        usleep(300000);
    }
}

static int read_trimmed_line(const char *path, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return -1;
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, out, out_sz - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = '\0';
    return 0;
}

static void append_file_tail(FILE *out, const char *label, const char *path, size_t max_bytes)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        off_t offset = 0;
        size_t to_read = (size_t)st.st_size;
        if (to_read > max_bytes) {
            offset = st.st_size - (off_t)max_bytes;
            to_read = max_bytes;
        }
        if (offset > 0)
            lseek(fd, offset, SEEK_SET);
        char *buf = malloc(to_read + 1);
        if (buf) {
            ssize_t r = read(fd, buf, to_read);
            if (r > 0) {
                buf[r] = '\0';
                fprintf(out, "\n[%s (last %zd/%lld bytes)]\n%s%s",
                        label, r, (long long)st.st_size, buf,
                        (buf[r - 1] == '\n') ? "" : "\n");
            }
            free(buf);
        }
    }
    close(fd);
}

static void dump_mmc_host_info(FILE *out, const char *host)
{
    char host_dir[128];
    snprintf(host_dir, sizeof(host_dir), "/sys/class/mmc_host/%s", host);
    DIR *d = opendir(host_dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, host, strlen(host)) == 0 && strchr(de->d_name, ':')) {
            char p[256];
            char name[32] = "?", manf[16] = "?", oem[16] = "?", prv[16] = "?",
                 hw[16] = "?", fw[16] = "?", type[16] = "?";
            snprintf(p, sizeof(p), "%s/%s/name", host_dir, de->d_name);
            read_trimmed_line(p, name, sizeof(name));
            snprintf(p, sizeof(p), "%s/%s/manfid", host_dir, de->d_name);
            read_trimmed_line(p, manf, sizeof(manf));
            snprintf(p, sizeof(p), "%s/%s/oemid", host_dir, de->d_name);
            read_trimmed_line(p, oem, sizeof(oem));
            snprintf(p, sizeof(p), "%s/%s/prv", host_dir, de->d_name);
            read_trimmed_line(p, prv, sizeof(prv));
            snprintf(p, sizeof(p), "%s/%s/hwrev", host_dir, de->d_name);
            read_trimmed_line(p, hw, sizeof(hw));
            snprintf(p, sizeof(p), "%s/%s/fwrev", host_dir, de->d_name);
            read_trimmed_line(p, fw, sizeof(fw));
            snprintf(p, sizeof(p), "%s/%s/type", host_dir, de->d_name);
            read_trimmed_line(p, type, sizeof(type));
            fprintf(out, "%s(%s): type=%s name=%s manf=%s oem=%s prv=%s hw=%s fw=%s\n",
                    host, de->d_name, type, name, manf, oem, prv, hw, fw);
        }
    }
    closedir(d);
}

static void dump_dir_names(FILE *out, const char *label, const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d)
        return;
    fprintf(out, "%s=", label);
    struct dirent *de;
    int first = 1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        fprintf(out, "%s%s", first ? "" : ",", de->d_name);
        first = 0;
    }
    if (first)
        fprintf(out, "(empty)");
    fputc('\n', out);
    closedir(d);
}

static long file_kb(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    return (long)((st.st_size + 1023) / 1024);
}

static int write_compact_debug_info(char *saved_path, size_t saved_path_sz)
{
    if (saved_path && saved_path_sz > 0)
        saved_path[0] = '\0';

    time_t now = time(NULL);
    struct tm tm_now;
    char date_tag[32] = "unknown";
    char date_iso[32] = "unknown";
    if (localtime_r(&now, &tm_now)) {
        strftime(date_tag, sizeof(date_tag), "%Y%m%d_%H%M%S", &tm_now);
        strftime(date_iso, sizeof(date_iso), "%Y-%m-%d %H:%M:%S", &tm_now);
    }

    char out_path[128];
    snprintf(out_path, sizeof(out_path), "/mnt/sdcard/debuginfo%s.txt", date_tag);
    if (saved_path && saved_path_sz > 0)
        snprintf(saved_path, saved_path_sz, "%s", out_path);

    FILE *out = fopen(out_path, "w");
    if (!out) {
        log_line("Bootloader Menu: Failed to create debuginfo file on /mnt/sdcard.\n");
        return -1;
    }

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);

    fprintf(out, "=== Nugget Y1 Debug Info ===\n");
    fprintf(out, "[build]\n");
    fprintf(out, "date=%s\n", date_iso);
    fprintf(out, "build_date=%s\n", NUGGET_BUILD_DATE);
    fprintf(out, "git_rev=%s\n", NUGGET_GIT_REV);
    fprintf(out, "init_compiled=%s %s\n", __DATE__, __TIME__);
    fprintf(out, "kernel=%s %s %s %s\n", uts.sysname, uts.release, uts.version, uts.machine);

    char buf[512];
    if (read_trimmed_line("/proc/cmdline", buf, sizeof(buf)) == 0)
        fprintf(out, "cmdline=%s\n", buf);

    /* Hardware variations (board/CPU/FB/MMC/input) */
    fprintf(out, "\n[hardware]\n");
    FILE *cpufp = fopen("/proc/cpuinfo", "r");
    if (cpufp) {
        char line[160];
        while (fgets(line, sizeof(line), cpufp)) {
            if (strncmp(line, "Processor", 9) == 0 ||
                strncmp(line, "Hardware", 8) == 0 ||
                strncmp(line, "Revision", 8) == 0 ||
                strncmp(line, "Serial", 6) == 0 ||
                strncmp(line, "BogoMIPS", 8) == 0) {
                fputs(line, out);
            }
        }
        fclose(cpufp);
    }

    int fbfd = open("/dev/graphics/fb0", O_RDONLY | O_CLOEXEC);
    if (fbfd >= 0) {
        struct fb_var_screeninfo vinfo;
        struct fb_fix_screeninfo finfo;
        if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) == 0 &&
            ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) == 0) {
            fprintf(out, "fb0=%s %ux%u@%ubpp stride=%u smem=%u\n",
                    finfo.id, vinfo.xres, vinfo.yres, vinfo.bits_per_pixel,
                    finfo.line_length, finfo.smem_len);
        }
        close(fbfd);
    }
    if (read_trimmed_line("/proc/lcm", buf, sizeof(buf)) == 0)
        fprintf(out, "lcm=%s\n", buf);

    dump_mmc_host_info(out, "mmc0");
    dump_mmc_host_info(out, "mmc1");

    FILE *ifp = fopen("/proc/bus/input/devices", "r");
    if (ifp) {
        char line[256];
        while (fgets(line, sizeof(line), ifp)) {
            if (strncmp(line, "I: ", 3) == 0 ||
                strncmp(line, "N: ", 3) == 0 ||
                strncmp(line, "P: ", 3) == 0 ||
                strncmp(line, "H: ", 3) == 0) {
                fputs(line, out);
            }
        }
        fclose(ifp);
    }

    /* System State */
    fprintf(out, "\n[system_state]\n");
    char uptime[64] = "?";
    read_trimmed_line("/proc/uptime", uptime, sizeof(uptime));
    char cpu0_freq[32] = "?", gov[32] = "?", cpu1_on[16] = "?";
    read_trimmed_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", cpu0_freq, sizeof(cpu0_freq));
    read_trimmed_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", gov, sizeof(gov));
    read_trimmed_line("/sys/devices/system/cpu/cpu1/online", cpu1_on, sizeof(cpu1_on));
    fprintf(out, "uptime=%s cpu0_khz=%s gov=%s cpu1_online=%s\n", uptime, cpu0_freq, gov, cpu1_on);

    FILE *mfp = fopen("/proc/meminfo", "r");
    if (mfp) {
        char line[128];
        while (fgets(line, sizeof(line), mfp)) {
            if (strncmp(line, "MemTotal:", 9) == 0 ||
                strncmp(line, "MemFree:", 8) == 0 ||
                strncmp(line, "MemAvailable:", 13) == 0) {
                fputs(line, out);
            }
        }
        fclose(mfp);
    }

    char cap[16] = "?", volt[32] = "?", curr[32] = "?", bstat[32] = "?", usb_on[16] = "?";
    read_trimmed_line("/sys/class/power_supply/battery/capacity", cap, sizeof(cap));
    read_trimmed_line("/sys/class/power_supply/battery/voltage_now", volt, sizeof(volt));
    read_trimmed_line("/sys/class/power_supply/battery/current_now", curr, sizeof(curr));
    read_trimmed_line("/sys/class/power_supply/battery/status", bstat, sizeof(bstat));
    read_trimmed_line("/sys/class/power_supply/usb/online", usb_on, sizeof(usb_on));
    fprintf(out, "battery=%s%% status=%s volt=%s curr=%s usb_online=%s\n",
            cap, bstat, volt, curr, usb_on);

    char wlock[128] = "?", h2w[16] = "?", tpd[16] = "?";
    read_trimmed_line("/sys/power/wake_lock", wlock, sizeof(wlock));
    read_trimmed_line("/sys/class/switch/h2w/state", h2w, sizeof(h2w));
    read_trimmed_line("/proc/tpd_keys_enable", tpd, sizeof(tpd));
    fprintf(out, "wake_lock=[%s] h2w=%s tpd_keys=%s\n", wlock, h2w, tpd);

    char usb_en[16] = "?", usb_fn[64] = "?", usb_vid[16] = "?", usb_pid[16] = "?";
    read_trimmed_line("/sys/class/android_usb/android0/enable", usb_en, sizeof(usb_en));
    read_trimmed_line("/sys/class/android_usb/android0/functions", usb_fn, sizeof(usb_fn));
    read_trimmed_line("/sys/class/android_usb/android0/idVendor", usb_vid, sizeof(usb_vid));
    read_trimmed_line("/sys/class/android_usb/android0/idProduct", usb_pid, sizeof(usb_pid));
    fprintf(out, "usb_en=%s usb_fn=%s vid=%s pid=%s ipod_cfg=%d dbg_cfg=%d\n",
            usb_en, usb_fn, usb_vid, usb_pid,
            is_ipod_usb_mode_enabled(), logging_enabled_from_config());

    /* Available Components */
    fprintf(out, "\n[available_components]\n");
    fprintf(out, "dev: fb0=%d eac=%d fm=%d stpwmt=%d stpbt=%d ttyGS0=%d\n",
            access("/dev/graphics/fb0", F_OK) == 0,
            access("/dev/eac", F_OK) == 0,
            access("/dev/fm", F_OK) == 0,
            access("/dev/stpwmt", F_OK) == 0,
            access("/dev/stpbt", F_OK) == 0,
            access("/dev/ttyGS0", F_OK) == 0);
    fprintf(out, "bin_kb: rockbox=%ld meui=%ld custom=%ld sys_app=%ld ipod_sync=%ld\n",
            file_kb("/mnt/sdcard/.rockbox/rockbox"),
            file_kb("/mnt/sdcard/.meui/meui"),
            file_kb("/mnt/sdcard/.custom/launch"),
            file_kb("/mnt/sdcard/.system/app"),
            file_kb("/bin/ipod_sync"));
    fprintf(out, "sys_kb: liby1=%ld liby1video=%ld android_ramdisk=%ld ipod_vpd_ko=%ld\n",
            file_kb("/mnt/sdcard/.system/lib/liby1.so"),
            file_kb("/mnt/sdcard/.system/lib/liby1video.so"),
            file_kb("/mnt/sdcard/.system/ramdisk_android.cpio.gz"),
            file_kb("/lib/modules/ipod_vpd.ko"));
    fprintf(out, "itunes_kb: iTunesDB=%ld ArtworkDB=%ld PlayCounts=%ld\n",
            file_kb("/mnt/sdcard/iPod_Control/iTunes/iTunesDB"),
            file_kb("/mnt/sdcard/iPod_Control/Artwork/ArtworkDB"),
            file_kb("/mnt/sdcard/iPod_Control/iTunes/Play Counts"));
    dump_dir_names(out, "sys_bin", "/mnt/sdcard/.system/bin");
    dump_dir_names(out, "bt_blobs", "/mnt/sdcard/.system/bt");

    /* Storage & Partitions */
    struct statvfs vfs;
    unsigned long long total_mb = 0, free_mb = 0;
    if (statvfs("/mnt/sdcard", &vfs) == 0) {
        total_mb = ((unsigned long long)vfs.f_blocks * vfs.f_frsize) >> 20;
        free_mb = ((unsigned long long)vfs.f_bavail * vfs.f_frsize) >> 20;
    }
    fprintf(out, "\n[storage]\n");
    fprintf(out, "sd_dev=%s ext_dev=%s sd_total_mb=%llu sd_free_mb=%llu\n",
            active_sd_dev[0] ? active_sd_dev : "none",
            active_ext_dev[0] ? active_ext_dev : "none",
            total_mb, free_mb);

    FILE *pfp = fopen("/proc/partitions", "r");
    if (pfp) {
        char line[128];
        while (fgets(line, sizeof(line), pfp))
            fputs(line, out);
        fclose(pfp);
    }

    FILE *mntfp = fopen("/proc/mounts", "r");
    if (mntfp) {
        char line[256];
        fprintf(out, "\n[mounts]\n");
        while (fgets(line, sizeof(line), mntfp)) {
            if (strstr(line, "/mnt/sdcard") || strstr(line, "mmcblk"))
                fputs(line, out);
        }
        fclose(mntfp);
    }

    FILE *modfp = fopen("/proc/modules", "r");
    if (modfp) {
        char line[256];
        fprintf(out, "\n[modules]\n");
        while (fgets(line, sizeof(line), modfp)) {
            char name[64];
            unsigned long sz = 0;
            if (sscanf(line, "%63s %lu", name, &sz) == 2)
                fprintf(out, "%s (%lu)\n", name, sz);
        }
        fclose(modfp);
    }

    /* Compact Logs */
    if (early_log_len > 0) {
        fprintf(out, "\n[init_log]\n");
        fwrite(early_log_buf, 1, early_log_len, out);
        if (early_log_buf[early_log_len - 1] != '\n')
            fputc('\n', out);
    }

    char *kbuf = malloc(16384 + 1);
    if (kbuf) {
        int kn = klogctl(3, kbuf, 16384);
        if (kn > 0) {
            kbuf[kn] = '\0';

            /* Compact hardware-probe lines from dmesg */
            fprintf(out, "\n[hw_probe_dmesg]\n");
            int probe_lines = 0;
            char *p = kbuf;
            while (p && *p && probe_lines < 25) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                if (strstr(p, "lcm") || strstr(p, "LCM") ||
                    strstr(p, "tpd") || strstr(p, "accdet") ||
                    strstr(p, "msdc") || strstr(p, "mt6323") ||
                    strstr(p, "mt6627") || strstr(p, "eac")) {
                    fprintf(out, "%s\n", p);
                    probe_lines++;
                }
                if (nl) *nl = '\n';
                p = nl ? (nl + 1) : NULL;
            }

            const char *tail = (kn > 3072) ? (kbuf + kn - 3072) : kbuf;
            if (kn > 3072) {
                const char *nl = strchr(tail, '\n');
                if (nl) tail = nl + 1;
            }
            fprintf(out, "\n[dmesg_tail]\n%s%s", tail,
                    (kbuf[kn - 1] == '\n') ? "" : "\n");
        }
        free(kbuf);
    }

    append_file_tail(out, "y1_debug.txt", "/mnt/sdcard/.system/y1_debug.txt", 2048);

    fflush(out);
    fsync(fileno(out));
    fclose(out);
    sync();

    char msg[192];
    snprintf(msg, sizeof(msg), "Bootloader Menu: Debug info saved to %s\n", out_path);
    log_line(msg);
    return 0;
}

static const unsigned char dbg_font8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /*   */
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* ! */
    {0x6C,0x6C,0x48,0x00,0x00,0x00,0x00,0x00}, /* " */
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, /* # */
    {0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00}, /* $ */
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, /* % */
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, /* & */
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* ' */
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, /* ( */
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, /* ) */
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* * */
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, /* + */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, /* , */
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, /* - */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* . */
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, /* / */
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, /* 0 */
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, /* 1 */
    {0x7C,0xC6,0x06,0x1C,0x30,0x60,0xFE,0x00}, /* 2 */
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, /* 3 */
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x1E,0x00}, /* 4 */
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, /* 5 */
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, /* 6 */
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, /* 7 */
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, /* 8 */
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, /* 9 */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, /* : */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, /* ; */
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, /* < */
    {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00}, /* = */
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, /* > */
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, /* ? */
    {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00}, /* @ */
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* A */
    {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00}, /* B */
    {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00}, /* C */
    {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00}, /* D */
    {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00}, /* E */
    {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00}, /* F */
    {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00}, /* G */
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* H */
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* I */
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, /* J */
    {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00}, /* K */
    {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00}, /* L */
    {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00}, /* M */
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, /* N */
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* O */
    {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, /* P */
    {0x7C,0xC6,0xC6,0xC6,0xD6,0x7C,0x0E,0x00}, /* Q */
    {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00}, /* R */
    {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00}, /* S */
    {0x7E,0x7E,0x5A,0x18,0x18,0x18,0x3C,0x00}, /* T */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* U */
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, /* V */
    {0xC6,0xC6,0xD6,0xFE,0xFE,0xEE,0xC6,0x00}, /* W */
    {0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00}, /* X */
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00}, /* Y */
    {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00}, /* Z */
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, /* [ */
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, /* \ */
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, /* ] */
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, /* ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* _ */
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* ` */
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, /* a */
    {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00}, /* b */
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, /* c */
    {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00}, /* d */
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, /* e */
    {0x38,0x6C,0x64,0xF0,0x60,0x60,0xF0,0x00}, /* f */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0xF8}, /* g */
    {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00}, /* h */
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, /* i */
    {0x06,0x00,0x06,0x06,0x06,0x66,0x66,0x3C}, /* j */
    {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00}, /* k */
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* l */
    {0x00,0x00,0xCC,0xFE,0xFE,0xD6,0xC6,0x00}, /* m */
    {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00}, /* n */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, /* o */
    {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0}, /* p */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E}, /* q */
    {0x00,0x00,0xDC,0x76,0x66,0x60,0xF0,0x00}, /* r */
    {0x00,0x00,0x7E,0xC0,0x7C,0x06,0xFC,0x00}, /* s */
    {0x30,0x30,0xFC,0x30,0x30,0x34,0x18,0x00}, /* t */
    {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00}, /* u */
    {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* v */
    {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00}, /* w */
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, /* x */
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0xFC}, /* y */
    {0x00,0x00,0xFE,0x8C,0x18,0x32,0xFE,0x00}, /* z */
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, /* { */
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* | */
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, /* } */
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, /* ~ */
};

static void dbg_draw_char(uint8_t *fb, int stride, int w, int h, int bpp,
                          int px, int py, char ch, uint32_t fg)
{
    unsigned char uc = (unsigned char)ch;
    if (uc < 0x20 || uc > 0x7E) uc = '?';
    const unsigned char *glyph = dbg_font8x8[uc - 0x20];
    uint16_t fg16 = (uint16_t)((((fg >> 19) & 0x1F) << 11) |
                               (((fg >> 10) & 0x3F) << 5) |
                               ((fg >> 3) & 0x1F));

    for (int row = 0; row < 8; row++) {
        int y = py + row;
        if (y < 0 || y >= h) continue;
        unsigned char bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            int x = px + col;
            if (x < 0 || x >= w) continue;
            if (bits & (0x80 >> col)) {
                if (bpp == 32) {
                    uint32_t *p = (uint32_t *)(fb + y * stride);
                    p[x] = fg;
                } else {
                    uint16_t *p = (uint16_t *)(fb + y * stride);
                    p[x] = fg16;
                }
            }
        }
    }
}

static void dbg_draw_text(uint8_t *fb, int stride, int w, int h, int bpp,
                          int px, int py, const char *s, uint32_t fg)
{
    while (*s && px + 8 <= w) {
        dbg_draw_char(fb, stride, w, h, bpp, px, py, *s, fg);
        px += 8;
        s++;
    }
}

static void show_debug_info_screen(const char *saved_path, int saved_ok, int *event_fds)
{
    const char *devs[] = {"/dev/graphics/fb0", "/dev/fb0", NULL};
    int fbfd = -1;
    for (int i = 0; devs[i]; i++) {
        fbfd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fbfd >= 0) break;
    }
    if (fbfd < 0) return;

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    memset(&finfo, 0, sizeof(finfo));
    memset(&vinfo, 0, sizeof(vinfo));
    ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo);
    ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo);
    ioctl(fbfd, FBIOBLANK, VESA_NO_BLANKING);

    int w = vinfo.xres ? (int)vinfo.xres : 480;
    int h = vinfo.yres ? (int)vinfo.yres : 360;
    int bpp = vinfo.bits_per_pixel ? (int)vinfo.bits_per_pixel : 32;
    int stride = finfo.line_length ? (int)finfo.line_length : (w * (bpp / 8));
    size_t map_len = finfo.smem_len ? finfo.smem_len : (size_t)(stride * h);
    uint8_t *fb = (uint8_t *)mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED || !fb) {
        close(fbfd);
        return;
    }

    char lines[64][64];
    int nlines = 0;
    if (saved_ok == 0 && saved_path && saved_path[0]) {
        snprintf(lines[nlines++], 64, "Saved: %s", saved_path);
    } else {
        snprintf(lines[nlines++], 64, "SD not writable (showing live info)");
    }

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);
    snprintf(lines[nlines++], 64, "Build: %s (%s)", NUGGET_BUILD_DATE, NUGGET_GIT_REV);
    snprintf(lines[nlines++], 64, "Kernel: %s %s", uts.release, uts.machine);

    char tmp[128];
    if (read_trimmed_line("/proc/lcm", tmp, sizeof(tmp)) == 0)
        snprintf(lines[nlines++], 64, "LCM: %s", tmp);
    snprintf(lines[nlines++], 64, "FB0: %dx%d @ %dbpp", w, h, bpp);

    char cap[16] = "?", bstat[32] = "?", usb_on[16] = "?";
    read_trimmed_line("/sys/class/power_supply/battery/capacity", cap, sizeof(cap));
    read_trimmed_line("/sys/class/power_supply/battery/status", bstat, sizeof(bstat));
    read_trimmed_line("/sys/class/power_supply/usb/online", usb_on, sizeof(usb_on));
    snprintf(lines[nlines++], 64, "Batt: %s%% (%s) USB:%s", cap, bstat, usb_on);

    snprintf(lines[nlines++], 64, "SD: %s  Ext: %s",
             active_sd_dev[0] ? active_sd_dev : "none",
             active_ext_dev[0] ? active_ext_dev : "none");

    if (saved_ok == 0 && saved_path && saved_path[0]) {
        FILE *fp = fopen(saved_path, "r");
        if (fp) {
            char fline[256];
            while (nlines < 64 && fgets(fline, sizeof(fline), fp)) {
                size_t len = strlen(fline);
                while (len > 0 && (fline[len - 1] == '\n' || fline[len - 1] == '\r'))
                    fline[--len] = '\0';
                if (len == 0) continue;
                snprintf(lines[nlines++], 64, "%.57s", fline);
            }
            fclose(fp);
        }
    }

    int max_vis = (h - 48) / 10;
    if (max_vis < 1) max_vis = 1;
    int scroll = 0;

    usleep(200000);
    for (int k = 0; k < 16; k++) {
        if (event_fds[k] >= 0) {
            struct input_event fev;
            while (read(event_fds[k], &fev, sizeof(fev)) == sizeof(fev));
        }
    }

    int done = 0;
    while (!done) {
        if (bpp == 32) {
            for (int y = 0; y < h; y++) {
                uint32_t *row = (uint32_t *)(fb + y * stride);
                for (int x = 0; x < w; x++) row[x] = 0xFF10141C;
            }
        } else {
            memset(fb, 0, map_len);
        }

        dbg_draw_text(fb, stride, w, h, bpp, 8, 8, "=== Nugget Y1 Debug Info ===", 0xFF55CCFF);
        for (int i = 0; i < max_vis && (scroll + i) < nlines; i++) {
            uint32_t col = (scroll + i == 0) ? (saved_ok == 0 ? 0xFF55FF88 : 0xFFFF6666) : 0xFFE6E6E6;
            dbg_draw_text(fb, stride, w, h, bpp, 8, 24 + i * 10, lines[scroll + i], col);
        }
        dbg_draw_text(fb, stride, w, h, bpp, 8, h - 14,
                      "Press Menu/Center to go back", 0xFFAAAAAA);

        struct pollfd pfd[16];
        int map_idx[16];
        nfds_t n = 0;
        for (int i = 0; i < 16; i++) {
            if (event_fds[i] >= 0) {
                pfd[n].fd = event_fds[i];
                pfd[n].events = POLLIN;
                pfd[n].revents = 0;
                map_idx[n] = i;
                n++;
            }
        }
        if (poll(pfd, n, 200) > 0) {
            for (nfds_t i = 0; i < n; i++) {
                if (!(pfd[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(event_fds[map_idx[i]], &ev, sizeof(ev)) == sizeof(ev)) {
                    if (ev.type != EV_KEY || ev.value != 1) continue;
                    if (ev.code == 105 || ev.code == 165 || ev.code == 103) {
                        if (scroll > 0) scroll--;
                    } else if (ev.code == 106 || ev.code == 163 || ev.code == 108) {
                        if (scroll + max_vis < nlines) scroll++;
                    } else {
                        done = 1;
                        break;
                    }
                }
                if (done) break;
            }
        }
    }

    munmap(fb, map_len);
    close(fbfd);
}

static void run_fallback_text_menu(int event_fds[16])
{
    int fbfd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
    if (fbfd < 0)
        fbfd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fbfd < 0)
        return;

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    memset(&finfo, 0, sizeof(finfo));
    memset(&vinfo, 0, sizeof(vinfo));
    ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo);
    ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo);
    ioctl(fbfd, FBIOBLANK, VESA_NO_BLANKING);

    int w = vinfo.xres ? (int)vinfo.xres : 480;
    int h = vinfo.yres ? (int)vinfo.yres : 360;
    int bpp = vinfo.bits_per_pixel ? (int)vinfo.bits_per_pixel : 32;
    int stride = finfo.line_length ? (int)finfo.line_length : (w * (bpp / 8));
    size_t map_len = finfo.smem_len ? finfo.smem_len : (size_t)(stride * h);
    uint8_t *fb = (uint8_t *)mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED || !fb) {
        close(fbfd);
        return;
    }

    const char *opts[3] = { "USB", "Serial Console", "Shut Down" };
    int sel = 0;

    usleep(200000);
    for (int k = 0; k < 16; k++) {
        if (event_fds[k] >= 0) {
            struct input_event fev;
            while (read(event_fds[k], &fev, sizeof(fev)) == sizeof(fev));
        }
    }

    while (1) {
        if (bpp == 32) {
            for (int y = 0; y < h; y++) {
                uint32_t *row = (uint32_t *)(fb + y * stride);
                for (int x = 0; x < w; x++) row[x] = 0xFF10141C;
            }
        } else {
            memset(fb, 0, map_len);
        }

        dbg_draw_text(fb, stride, w, h, bpp, 24, 24, "SD Card Not Present - Recovery Menu", 0xFF55CCFF);
        for (int i = 0; i < 3; i++) {
            char line[64];
            snprintf(line, sizeof(line), "%s %s", (i == sel) ? ">" : " ", opts[i]);
            dbg_draw_text(fb, stride, w, h, bpp, 32, 72 + i * 24, line,
                          (i == sel) ? 0xFF55FF88 : 0xFFE6E6E6);
        }
        dbg_draw_text(fb, stride, w, h, bpp, 24, h - 24,
                      "Wheel/L/R: Select   Center: Confirm", 0xFFAAAAAA);

        struct pollfd pfd[16];
        int map_idx[16];
        nfds_t n = 0;
        for (int i = 0; i < 16; i++) {
            if (event_fds[i] >= 0) {
                pfd[n].fd = event_fds[i];
                pfd[n].events = POLLIN;
                pfd[n].revents = 0;
                map_idx[n] = i;
                n++;
            }
        }

        if (poll(pfd, n, 100) > 0) {
            for (nfds_t i = 0; i < n; i++) {
                if (!(pfd[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(event_fds[map_idx[i]], &ev, sizeof(ev)) == sizeof(ev)) {
                    if (ev.type != EV_KEY || ev.value != 1) continue;
                    if (ev.code == 105 || ev.code == 165 || ev.code == 103) {
                        sel = (sel + 2) % 3;
                    } else if (ev.code == 106 || ev.code == 163 || ev.code == 108) {
                        sel = (sel + 1) % 3;
                    } else if (ev.code == 232 || ev.code == 28 || ev.code == 96 ||
                               ev.code == 352 || ev.code == 353 || ev.code == 314 ||
                               ev.code == 315 || ev.code == 304) {
                        if (sel == 0) {
                            /* USB */
                            setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                                             active_ext_dev[0] ? active_ext_dev : NULL, 0);
                            if (bpp == 32) {
                                for (int y = 0; y < h; y++) {
                                    uint32_t *row = (uint32_t *)(fb + y * stride);
                                    for (int x = 0; x < w; x++) row[x] = 0xFF10141C;
                                }
                            } else {
                                memset(fb, 0, map_len);
                            }
                            dbg_draw_text(fb, stride, w, h, bpp, 24, 60, "USB Mass Storage Active", 0xFF55FF88);
                            dbg_draw_text(fb, stride, w, h, bpp, 24, 90, "Press any button to return", 0xFFE6E6E6);
                            usleep(300000);
                            for (int k = 0; k < 16; k++) {
                                if (event_fds[k] >= 0) {
                                    struct input_event fev;
                                    while (read(event_fds[k], &fev, sizeof(fev)) == sizeof(fev));
                                }
                            }
                            int exit_usb = 0;
                            const char *fb_lun0 = NULL;
                            if (access("/dev/block/mmcblk1", F_OK) == 0)
                                fb_lun0 = "/dev/block/mmcblk1";
                            else if (access("/dev/mmcblk1", F_OK) == 0)
                                fb_lun0 = "/dev/mmcblk1";
                            else if (active_sd_dev[0] && access(active_sd_dev, F_OK) == 0)
                                fb_lun0 = active_sd_dev;
                            while (!exit_usb) {
                                /* If PC clicked Eject, keep the USB LUN attached (do not unmount). */
                                if (fb_lun0) {
                                    char lbuf[128] = {0};
                                    int is_cfgfs = (access("/sys/class/android_usb/android0/enable", F_OK) != 0);
                                    int lfd = -1;
                                    if (is_cfgfs) {
                                        lfd = open("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", O_RDONLY);
                                    } else {
                                        lfd = open("/sys/class/android_usb/android0/f_mass_storage/lun0/file", O_RDONLY);
                                        if (lfd < 0)
                                            lfd = open("/sys/class/android_usb/android0/f_mass_storage/lun/file", O_RDONLY);
                                    }
                                    if (lfd >= 0) {
                                        ssize_t lr = read(lfd, lbuf, sizeof(lbuf) - 1);
                                        close(lfd);
                                        if (lr <= 0 || lbuf[0] == '\n' || lbuf[0] == '\0') {
                                            char rebuf[140];
                                            snprintf(rebuf, sizeof(rebuf), "%s\n", fb_lun0);
                                            if (is_cfgfs) {
                                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", rebuf);
                                                if (active_ext_dev[0] && access(active_ext_dev, F_OK) == 0) {
                                                    snprintf(rebuf, sizeof(rebuf), "%s\n", active_ext_dev);
                                                    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", rebuf);
                                                }
                                            } else {
                                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/file", rebuf);
                                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/file", rebuf);
                                                if (active_ext_dev[0] && access(active_ext_dev, F_OK) == 0) {
                                                    snprintf(rebuf, sizeof(rebuf), "%s\n", active_ext_dev);
                                                    write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", rebuf);
                                                }
                                            }
                                        }
                                    }
                                }
                                struct pollfd upfd[16];
                                nfds_t un = 0;
                                int umap[16];
                                for (int k = 0; k < 16; k++) {
                                    if (event_fds[k] >= 0) {
                                        upfd[un].fd = event_fds[k];
                                        upfd[un].events = POLLIN;
                                        upfd[un].revents = 0;
                                        umap[un] = k;
                                        un++;
                                    }
                                }
                                if (poll(upfd, un, 100) > 0) {
                                    for (nfds_t k = 0; k < un; k++) {
                                        if (upfd[k].revents & POLLIN) {
                                            struct input_event uev;
                                            while (read(event_fds[umap[k]], &uev, sizeof(uev)) == sizeof(uev)) {
                                                if (uev.type == EV_KEY && uev.value == 1) {
                                                    exit_usb = 1;
                                                    break;
                                                }
                                            }
                                        }
                                        if (exit_usb) break;
                                    }
                                }
                            }
                            if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/file", "\n");
                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/file", "\n");
                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "\n");
                                write_sysfs("/sys/class/android_usb/android0/f_mass_storage/bicr", "0\n");
                                write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
                            } else {
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", "\n");
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", "\n");
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
                            }
                            sync();
                        } else if (sel == 1) {
                            /* Serial Console */
                            unlink("/tmp/exit_terminal");
                            if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
                                write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
                                write_sysfs("/sys/class/android_usb/android0/idVendor", "0e8d\n");
                                write_sysfs("/sys/class/android_usb/android0/idProduct", "2007\n");
                                write_sysfs("/sys/class/android_usb/android0/f_acm/instances", "2\n");
                                write_sysfs("/sys/class/android_usb/android0/functions", "acm\n");
                                write_sysfs("/sys/class/android_usb/android0/bDeviceClass", "0\n");
                                write_sysfs("/sys/class/android_usb/android0/bDeviceSubClass", "0\n");
                                write_sysfs("/sys/class/android_usb/android0/bDeviceProtocol", "0\n");
                                write_sysfs("/sys/class/android_usb/android0/enable", "1\n");
                            } else {
                                mkdir("/sys/kernel/config", 0755);
                                (void)mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
                                mkdir("/sys/kernel/config/usb_gadget/nugget", 0755);
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
                                unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/mass_storage.usb0");
                                unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
                                unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.2/mass_storage.usb0");
                                rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings/0x409");
                                rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2");
                                mkdir("/sys/kernel/config/usb_gadget/nugget/strings", 0755);
                                mkdir("/sys/kernel/config/usb_gadget/nugget/strings/0x409", 0755);
                                mkdir("/sys/kernel/config/usb_gadget/nugget/configs", 0755);
                                mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1", 0755);
                                mkdir("/sys/kernel/config/usb_gadget/nugget/functions", 0755);
                                mkdir("/sys/kernel/config/usb_gadget/nugget/functions/acm.usb0", 0755);
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x0e8d\n");
                                write_sysfs("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x2007\n");
                                (void)!symlink("/sys/kernel/config/usb_gadget/nugget/functions/acm.usb0",
                                               "/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
                                DIR *ud = opendir("/sys/class/udc");
                                if (ud) {
                                    struct dirent *de;
                                    while ((de = readdir(ud)) != NULL) {
                                        if (de->d_name[0] != '.') {
                                            char ubuf[140];
                                            snprintf(ubuf, sizeof(ubuf), "%s\n", de->d_name);
                                            write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", ubuf);
                                            break;
                                        }
                                    }
                                    closedir(ud);
                                }
                            }

                            if (bpp == 32) {
                                for (int y = 0; y < h; y++) {
                                    uint32_t *row = (uint32_t *)(fb + y * stride);
                                    for (int x = 0; x < w; x++) row[x] = 0xFF10141C;
                                }
                            } else {
                                memset(fb, 0, map_len);
                            }
                            dbg_draw_text(fb, stride, w, h, bpp, 24, 60, "Serial Console Active (ttyGS0 / ttyGS1)", 0xFF55FF88);
                            dbg_draw_text(fb, stride, w, h, bpp, 24, 90, "Type 'exit' or 'menu' in shell to return", 0xFFE6E6E6);

                            pid_t term_pid2 = fork();
                            if (term_pid2 == 0) {
                                setpgid(0, 0);
                                run_usb_serial_shell("ttyGS1", 2);
                                _exit(0);
                            }
                            pid_t term_pid1 = fork();
                            if (term_pid1 == 0) {
                                setpgid(0, 0);
                                run_usb_serial_shell("ttyGS0", 1);
                                _exit(0);
                            }
                            int st = 0;
                            waitpid(term_pid1, &st, 0);
                            int ef = open("/tmp/exit_terminal", O_WRONLY | O_CREAT | O_TRUNC, 0666);
                            if (ef >= 0) close(ef);
                            if (term_pid2 > 0) {
                                kill(term_pid2, SIGTERM);
                                waitpid(term_pid2, NULL, WNOHANG);
                            }
                            unlink("/tmp/exit_terminal");
                            write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
                            write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
                            unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
                        } else if (sel == 2) {
                            /* Shut Down */
                            munmap(fb, map_len);
                            close(fbfd);
                            sync();
                            reboot(RB_POWER_OFF);
                            while (1) sleep(1);
                        }
                    }
                }
            }
        }
    }
}

static void run_bootloader_menu(void)
{
    stop_boot_spinner();
    log_line("Entering Bootloader Menu...\n");

    int event_fds[16];
    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        event_fds[i] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    }

    const char *cfg_bin = NULL;
    if (is_system_ready_to_boot()) {
        if (access("/mnt/sdcard/.system/configapp/configapp", F_OK) == 0) {
            chmod("/mnt/sdcard/.system/configapp/configapp", 0755);
            cfg_bin = "/mnt/sdcard/.system/configapp/configapp";
        } else if (access("/.system/configapp/configapp", F_OK) == 0) {
            chmod("/.system/configapp/configapp", 0755);
            cfg_bin = "/.system/configapp/configapp";
        }
    }

    if (cfg_bin) {
        for (int k = 0; k < 16; k++) {
            if (event_fds[k] >= 0) {
                close(event_fds[k]);
                event_fds[k] = -1;
            }
        }
        unlink("/tmp/configapp_launch");
        pid_t cpid = fork();
        if (cpid == 0) {
            setenv("LD_LIBRARY_PATH", "/mnt/sdcard/.system/lib:/.system/lib:/lib", 1);
            char *const argv[] = { (char *)cfg_bin, "--bootmenu", NULL };
            execv(cfg_bin, argv);
            _exit(127);
        }
        if (cpid > 0) {
            int st = 0;
            waitpid(cpid, &st, 0);
        }
        FILE *lf = fopen("/tmp/configapp_launch", "r");
        if (lf) {
            char target[256] = {0};
            if (fgets(target, sizeof(target), lf)) {
                size_t len = strlen(target);
                while (len > 0 && (target[len - 1] == '\n' || target[len - 1] == '\r'))
                    target[--len] = '\0';
            }
            fclose(lf);
            unlink("/tmp/configapp_launch");
            if (strcmp(target, "__ANDROID__") == 0) {
                boot_into_android();
            } else if (target[0] != '\0') {
                strncpy(custom_app_override, target, sizeof(custom_app_override) - 1);
                custom_app_override[sizeof(custom_app_override) - 1] = '\0';
            }
        }
        display_screen("boot");
        return;
    }

    run_fallback_text_menu(event_fds);
    for (int k = 0; k < 16; k++) {
        if (event_fds[k] >= 0) close(event_fds[k]);
    }
}

static int is_center_button_held(void)
{
    static const int center_codes[] = { 232, KEY_ENTER, KEY_KPENTER, 352, 353, 314, 315, 304 };
    uint8_t key_bits[KEY_MAX / 8 + 1];

    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        memset(key_bits, 0, sizeof(key_bits));
        if (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) >= 0) {
            for (size_t c = 0; c < sizeof(center_codes) / sizeof(center_codes[0]); c++) {
                int code = center_codes[c];
                if (code >= 0 && code <= KEY_MAX &&
                    (key_bits[code / 8] & (1 << (code % 8)))) {
                    close(fd);
                    return 1;
                }
            }
        }
        close(fd);
    }
    return 0;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    return 0;
}

static void flush_block_dev(const char *path)
{
    if (!path || !path[0])
        return;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd);
        (void)ioctl(fd, BLKFLSBUF, 0);
        close(fd);
    }
}

static void flush_sd_block_caches(void)
{
    sync();
    /* Flush BOTH whole-disk (mmcblk1, used by USB LUN0) and partition (mmcblk1p1,
     * used by VFAT mount) so Linux 3.4.5's separate block-device page caches stay coherent. */
    flush_block_dev("/dev/block/mmcblk1");
    flush_block_dev("/dev/mmcblk1");
    flush_block_dev(active_sd_dev);
    flush_block_dev(active_ext_dev);
    write_sysfs("/proc/sys/vm/drop_caches", "3\n");
    sync();
}

static void unmount_sdcard_for_usb(void)
{
    sync();
    if (is_mounted("/mnt/sdcard")) {
        if (umount("/mnt/sdcard") != 0)
            umount2("/mnt/sdcard", MNT_DETACH);
    }
    if (is_mounted("/mnt/extsd")) {
        if (umount("/mnt/extsd") != 0)
            umount2("/mnt/extsd", MNT_DETACH);
    }
    flush_sd_block_caches();
}

static void remount_sdcard_after_usb(void)
{
    if (!active_sd_dev[0])
        return;

    /* Detach mass-storage LUNs first so f_mass_storage releases the block device */
    if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/file", "\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/file", "\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "\n");
        write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
    } else {
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", "\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", "\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
    }
    usleep(300000);
    sync();

    if (is_mounted("/mnt/sdcard")) {
        if (umount("/mnt/sdcard") != 0)
            umount2("/mnt/sdcard", MNT_DETACH);
    }

    flush_sd_block_caches();
    usleep(100000);

    try_mount_storage(active_sd_dev, "/mnt/sdcard");
    sdcard_linked = 0;
}

static int error_screen_center_pressed(void)
{
    static int event_fds[16];
    static int initialized = 0;
    struct pollfd poll_fds[16];
    int event_indices[16];
    nfds_t count = 0;

    if (!initialized) {
        for (int i = 0; i < 16; i++)
            event_fds[i] = -1;
        initialized = 1;
    }

    for (int i = 0; i < 16; i++) {
        if (event_fds[i] < 0) {
            char path[32];
            snprintf(path, sizeof(path), "/dev/input/event%d", i);
            event_fds[i] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        }
        if (event_fds[i] >= 0) {
            poll_fds[count].fd = event_fds[i];
            poll_fds[count].events = POLLIN;
            poll_fds[count].revents = 0;
            event_indices[count] = i;
            count++;
        }
    }

    if (poll(poll_fds, count, 0) <= 0)
        return 0;

    for (nfds_t i = 0; i < count; i++) {
        if (!(poll_fds[i].revents & POLLIN))
            continue;

        struct input_event event;
        while (read(event_fds[event_indices[i]], &event, sizeof(event)) == sizeof(event)) {
            if (event.type == EV_KEY && event.value == 1 &&
                (event.code == 232 || event.code == KEY_ENTER ||
                 event.code == KEY_KPENTER || event.code == 352 ||
                 event.code == 353 || event.code == 314 ||
                 event.code == 315 || event.code == 304))
                return 1;
        }
    }

    return 0;
}

static int is_error_status_screen(const char *screen)
{
    return strcmp(screen, "sdcard") == 0 ||
           strcmp(screen, "error") == 0 ||
           strcmp(screen, "errconnect") == 0;
}

static void power_off_from_error_screen(void)
{
    log_line("Center button pressed on error screen; powering off.\n");
    sync();
    reboot(RB_POWER_OFF);
    log_line("ERROR: Device power-off failed.\n");
}

static void init_bluetooth_subsystem(void)
{
    /* Ensure /system/etc/firmware and /system/etc/fmr symlinks point to /.system/bt
     * for mtk_stp_wmt.ko and mtk_fm_drv.ko. */
    mkdir("/system", 0755);
    mkdir("/system/etc", 0755);
    unlink("/system/etc/firmware");
    (void)!symlink("/etc/firmware", "/system/etc/firmware");
    unlink("/etc/firmware/mt6627");
    (void)!symlink("/.system/bt/mt6627", "/etc/firmware/mt6627");
    unlink("/etc/fmr");
    (void)!symlink("/.system/bt/fmr", "/etc/fmr");
    unlink("/system/etc/fmr");
    (void)!symlink("/.system/bt/fmr", "/system/etc/fmr");
    mkdir("/data", 0777);

    if (access("/dev/stpwmt", F_OK) != 0) mknod("/dev/stpwmt", S_IFCHR | 0666, makedev(190, 0));
    if (access("/dev/stpbt",  F_OK) != 0) mknod("/dev/stpbt",  S_IFCHR | 0666, makedev(192, 0));
    if (access("/dev/fm",     F_OK) != 0) mknod("/dev/fm",     S_IFCHR | 0666, makedev(193, 0));
}

static void enable_touch_keys(void)
{
    int fd = open("/proc/tpd_keys_enable", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!write(fd, "1\n", 2);
        close(fd);
        log_line("Touch keypad scanning enabled (/proc/tpd_keys_enable).\n");
    }
}

static void force_hardware_shutdown(void)
{
    int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0) {
        const char *msg = "<0>[watchdog] Play/Pause held for 10s: Forceful hardware shutdown triggered!\n";
        (void)!write(kfd, msg, strlen(msg));
        close(kfd);
    }
    sync();
    reboot(RB_POWER_OFF);
    (void)!system("/bin/busybox poweroff -f");
    (void)!system("/sbin/poweroff");
    while (1) {
        sleep(1);
    }
}

static void play_shutdown_watchdog_loop(void)
{
    int event_fds[16];
    int num_fds = 0;

    while (1) {
        num_fds = 0;
        for (int i = 0; i < 16; i++) {
            char path[32];
            snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                char name[64] = {0};
                if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
                    if (strstr(name, "ACCDET") != NULL || strstr(name, "accdet") != NULL) {
                        close(fd);
                        continue;
                    }
                }
                event_fds[num_fds++] = fd;
            }
        }

        if (num_fds == 0) {
            usleep(250000);
            continue;
        }

        struct pollfd pfds[16];
        int play_held = 0;
        struct timespec press_start_ts;
        memset(&press_start_ts, 0, sizeof(press_start_ts));

        while (1) {
            for (int i = 0; i < num_fds; i++) {
                pfds[i].fd = event_fds[i];
                pfds[i].events = POLLIN;
                pfds[i].revents = 0;
            }

            /* Block indefinitely when idle (0 wakeups/sec); wake every 200ms only while Play/Pause is held */
            int timeout_ms = play_held ? 200 : -1;
            int pr = poll(pfds, num_fds, timeout_ms);
            if (pr < 0 && errno == EINTR) {
                continue;
            }

            int dev_error = 0;
            if (pr > 0) {
                for (int i = 0; i < num_fds; i++) {
                    if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        dev_error = 1;
                        break;
                    }
                    if (pfds[i].revents & POLLIN) {
                        struct input_event ev;
                        while (read(pfds[i].fd, &ev, sizeof(ev)) == sizeof(ev)) {
                            if (ev.type == EV_KEY &&
                                (ev.code == 164 /* KEY_PLAYPAUSE */ ||
                                 ev.code == 207 /* KEY_PLAY */ ||
                                 ev.code == 119 /* KEY_PAUSE */ ||
                                 ev.code == 200 /* KEY_PLAYCD */)) {
                                if (ev.value == 1) {
                                    if (!play_held) {
                                        play_held = 1;
                                        clock_gettime(CLOCK_MONOTONIC, &press_start_ts);
                                    }
                                } else if (ev.value == 0) {
                                    play_held = 0;
                                }
                            }
                        }
                    }
                }
            }

            if (dev_error) {
                for (int i = 0; i < num_fds; i++) {
                    if (event_fds[i] >= 0) close(event_fds[i]);
                }
                break;
            }

            /* Query hardware key state via EVIOCGKEY to prevent missed releases or start while already pressed */
            int key_pressed_now = 0;
            uint8_t key_bits[KEY_MAX / 8 + 1];
            for (int i = 0; i < num_fds; i++) {
                memset(key_bits, 0, sizeof(key_bits));
                if (ioctl(event_fds[i], EVIOCGKEY(sizeof(key_bits)), key_bits) >= 0) {
                    if ((key_bits[164 / 8] & (1 << (164 % 8))) ||
                        (key_bits[207 / 8] & (1 << (207 % 8))) ||
                        (key_bits[119 / 8] & (1 << (119 % 8))) ||
                        (key_bits[200 / 8] & (1 << (200 % 8)))) {
                        key_pressed_now = 1;
                        break;
                    }
                }
            }

            if (!key_pressed_now) {
                play_held = 0;
            } else {
                if (!play_held) {
                    play_held = 1;
                    clock_gettime(CLOCK_MONOTONIC, &press_start_ts);
                } else {
                    struct timespec now_ts;
                    clock_gettime(CLOCK_MONOTONIC, &now_ts);
                    long elapsed_ms = (now_ts.tv_sec - press_start_ts.tv_sec) * 1000 +
                                      (now_ts.tv_nsec - press_start_ts.tv_nsec) / 1000000;
                    if (elapsed_ms >= 10000) {
                        force_hardware_shutdown();
                    }
                }
            }
        }
    }
}

static void start_play_shutdown_watchdog(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        log_line("WARNING: Failed to fork Play/Pause shutdown watchdog!\n");
        return;
    }
    if (pid == 0) {
        play_shutdown_watchdog_loop();
        _exit(0);
    }
    log_line("Hardware 10s Play/Pause power-off watchdog started.\n");
}


static void init_set_backlight_raw(int val_0_255)
{
    if (val_0_255 < 0) val_0_255 = 0;
    if (val_0_255 > 255) val_0_255 = 255;
    static const char *const dirs[] = {
        "/sys/class/backlight/y1-backlight",
        "/sys/class/backlight/y2-backlight",
        "/sys/class/backlight/backlight",
        "/sys/class/leds/lcd-backlight",
        NULL
    };
    for (int i = 0; dirs[i]; i++) {
        char bpath[128], mpath[128], vbuf[16];
        snprintf(bpath, sizeof(bpath), "%s/brightness", dirs[i]);
        if (access(bpath, W_OK) != 0)
            continue;
        snprintf(mpath, sizeof(mpath), "%s/max_brightness", dirs[i]);
        int max_hw = 255;
        char mbuf[16];
        if (read_text_file(mpath, mbuf, sizeof(mbuf))) {
            int mv = atoi(mbuf);
            if (mv > 0) max_hw = mv;
        }
        int hw_val = (max_hw == 255) ? val_0_255 : ((val_0_255 * max_hw + 127) / 255);
        if (val_0_255 > 0 && hw_val == 0) hw_val = 1;
        snprintf(vbuf, sizeof(vbuf), "%d\n", hw_val);
        write_sysfs(bpath, vbuf);
        return;
    }
}

static int is_udc_attached(void)
{
    DIR *ud = opendir("/sys/class/udc");
    if (!ud)
        return 0;
    struct dirent *de;
    char path[256], st[32];
    int attached = 0;
    while ((de = readdir(ud)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/sys/class/udc/%s/state", de->d_name);
        if (read_text_file(path, st, sizeof(st))) {
            /* Only active host enumeration counts as attached; MUSB transitions
             * to "suspended" on unplug when PHY session is forced valid. */
            if (strncmp(st, "configured", 10) == 0 ||
                strncmp(st, "addressed", 9) == 0) {
                attached = 1;
                break;
            }
        }
    }
    closedir(ud);
    return attached;
}

static int is_usb_power_online(void)
{
    char buf[16];
    if (read_text_file("/sys/class/power_supply/usb/online", buf, sizeof(buf)))
        return atoi(buf) > 0 ? 1 : 0;
    if (read_text_file("/sys/class/power_supply/y2-usb-presence/online", buf, sizeof(buf)))
        return atoi(buf) > 0 ? 1 : 0;
    return is_udc_attached();
}

static int is_ipod_usb_mode_enabled(void)
{
    char buf[64];
    if (read_text_file("/mnt/sdcard/.system/ipod_usb_mode", buf, sizeof(buf))) {
        return atoi(buf) != 0 ? 1 : 0;
    }

    FILE *cfg = fopen("/mnt/sdcard/.rockbox/config.cfg", "r");
    if (cfg) {
        char line[256];
        while (fgets(line, sizeof(line), cfg)) {
            if (strncmp(line, "y1 ipod usb mode:", 17) == 0) {
                const char *val = line + 17;
                while (*val == ' ' || *val == '\t') val++;
                fclose(cfg);
                return (strncmp(val, "on", 2) == 0 || *val == '1') ? 1 : 0;
            }
        }
        fclose(cfg);
    }
    return 1;
}

static void read_ipod_usb_serial(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "000A270019B48C1F\n");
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
            char hex[32];
            size_t n = 0;
            while (n + 1 < sizeof(hex) &&
                   ((p[n] >= '0' && p[n] <= '9') ||
                    (p[n] >= 'a' && p[n] <= 'f') ||
                    (p[n] >= 'A' && p[n] <= 'F'))) {
                char c = p[n];
                if (c >= 'a' && c <= 'f')
                    c = (char)(c - 'a' + 'A');
                hex[n++] = c;
            }
            hex[n] = '\0';
            if (n >= 8)
                snprintf(out, out_sz, "%s\n", hex);
            break;
        }
    }
    fclose(fp);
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
        write_sysfs(cdrom_paths[i], "0\n");
    }
    if (!inq)
        return;
    size_t len = strlen(inq);
    if (len > 28)
        len = 28;
    for (int i = 0; inq_paths[i]; i++) {
        write_sysfs_exact(inq_paths[i], inq, len);
    }
}

static void ensure_ipod_device_files(void)
{
    mkdir("/mnt/sdcard/iPod_Control", 0777);
    mkdir("/mnt/sdcard/iPod_Control/Device", 0777);
    mkdir("/mnt/sdcard/iPod_Control/iTunes", 0777);
    mkdir("/mnt/sdcard/iPod_Control/Music", 0777);
    mkdir("/mnt/sdcard/iPod_Control/Artwork", 0777);
    mkdir("/mnt/sdcard/Playlists", 0777);
    mkdir("/mnt/sdcard/Videos", 0777);
    mkdir("/mnt/sdcard/.system", 0777);
    mkdir("/mnt/sdcard/.rockbox", 0777);
    mkdir("/mnt/sdcard/.rockbox/albumart", 0777);
    mkdir("/mnt/sdcard/.rockbox/video_thumbs", 0777);

    for (int i = 0; i < 20; i++) {
        char fdir[128];
        snprintf(fdir, sizeof(fdir), "/mnt/sdcard/iPod_Control/Music/F%02d", i);
        mkdir(fdir, 0777);
    }

    if (access("/mnt/sdcard/iPod_Control", F_OK) == 0 && access("/iPod_Control", F_OK) != 0)
        (void)!symlink("/mnt/sdcard/iPod_Control", "/iPod_Control");
    if (access("/mnt/sdcard/Playlists", F_OK) == 0 && access("/Playlists", F_OK) != 0)
        (void)!symlink("/mnt/sdcard/Playlists", "/Playlists");
    if (access("/mnt/sdcard/Videos", F_OK) == 0 && access("/Videos", F_OK) != 0)
        (void)!symlink("/mnt/sdcard/Videos", "/Videos");

    char serial[48] = {0};
    char guid[32] = {0};
    snprintf(serial, sizeof(serial), "8K7289LAV9K");
    snprintf(guid, sizeof(guid), "000A270019B48C1F");

    FILE *rfp = fopen("/mnt/sdcard/iPod_Control/Device/SysInfo", "r");
    if (rfp) {
        char line[256];
        while (fgets(line, sizeof(line), rfp)) {
            if (strncmp(line, "pszSerialNumber:", 16) == 0) {
                const char *p = line + 16;
                while (*p == ' ' || *p == '\t') p++;
                size_t l = strlen(p);
                while (l > 0 && (p[l-1] == '\r' || p[l-1] == '\n' || p[l-1] == ' ')) l--;
                if (l > 0 && l < sizeof(serial)) {
                    memcpy(serial, p, l);
                    serial[l] = '\0';
                }
            } else if (strncmp(line, "FirewireGuid:", 13) == 0) {
                const char *p = line + 13;
                while (*p == ' ' || *p == '\t') p++;
                if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
                char hex[32]; size_t n = 0;
                while (n + 1 < sizeof(hex) && isxdigit((unsigned char)p[n])) {
                    hex[n] = (char)toupper((unsigned char)p[n]);
                    n++;
                }
                hex[n] = '\0';
                if (n >= 8) snprintf(guid, sizeof(guid), "%s", hex);
            }
        }
        fclose(rfp);
    }

    struct stat st;
    if (stat("/mnt/sdcard/iPod_Control/Device/SysInfo", &st) != 0 || st.st_size < 100) {
        FILE *wfp = fopen("/mnt/sdcard/iPod_Control/Device/SysInfo", "w");
        if (wfp) {
            fprintf(wfp,
                "BoardHwName: iPod M25\r\n"
                "pszSerialNumber: %s\r\n"
                "ModelNumStr: MA450\r\n"
                "FirewireGuid: 0x%s\r\n"
                "HddFirmwareRev: BU011A\r\n"
                "RegionCode: FB(0x001A)\r\n"
                "PolicyFlags: 0x00000000\r\n"
                "buildID: 0x06118000 (6.1.1)\r\n"
                "visibleBuildID: 0x01128000 (1.2.1)\r\n"
                "boardHwRev: 0x00000000 (0.0 0)\r\n"
                "boardHwSwInterfaceRev: 0x000C0005 (0.0.12 5)\r\n"
                "bootLoaderImageRev: 0x00000000 (0.0 0)\r\n"
                "diskModeImageRev: 0x00000000 (0.0 0)\r\n"
                "diagImageRev: 0x00000000 (0.0 0)\r\n"
                "osImageRev: 0x00000000 (0.0 0)\r\n"
                "iPodFamily: 0x00000006\r\n"
                "updaterFamily: 0x00000006\r\n",
                serial, guid);
            fflush(wfp);
            fclose(wfp);
        }
    }
}

static void setup_usb_gadget_configfs(const char *sd_dev, const char *ext_dev, int ipod_mode)
{
    if (access("/sys/kernel/config/usb_gadget", F_OK) != 0) {
        mkdir("/sys/kernel/config", 0755);
        (void)mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
    }

    char udc[128] = "";
    DIR *ud = opendir("/sys/class/udc");
    if (ud) {
        struct dirent *de;
        while ((de = readdir(ud)) != NULL) {
            if (de->d_name[0] != '.') {
                snprintf(udc, sizeof(udc), "%s", de->d_name);
                break;
            }
        }
        closedir(ud);
    }
    if (!udc[0]) {
        log_line("[usb-cfgfs] ERROR: No UDC found in /sys/class/udc\n");
        return;
    }

    const char *g = "/sys/kernel/config/usb_gadget/nugget";
    mkdir(g, 0755);
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
    unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/mass_storage.usb0");
    unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
    unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.2/mass_storage.usb0");
    rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings/0x409");
    rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2");

    mkdir("/sys/kernel/config/usb_gadget/nugget/strings", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/strings/0x409", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/configs", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings/0x409", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/functions", 0755);
    mkdir("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0", 0755);

    write_sysfs("/sys/kernel/config/usb_gadget/nugget/bcdUSB", "0x0200\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/bDeviceClass", "0x00\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/bDeviceSubClass", "0x00\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/bDeviceProtocol", "0x00\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.1/bmAttributes", ipod_mode ? "0xc0\n" : "0x80\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.1/MaxPower", "500\n");

    const char *inq = "Innioasis Y1 Player     0100";
    if (ipod_mode) {
        char serial_buf[48];
        char dev_serial[32] = "8K7289LAV9K";
        read_ipod_usb_serial(serial_buf, sizeof(serial_buf));
        /* Strip trailing newline for VPD proc command */
        char guid_clean[48];
        snprintf(guid_clean, sizeof(guid_clean), "%s", serial_buf);
        size_t gl = strlen(guid_clean);
        while (gl > 0 && (guid_clean[gl - 1] == '\n' || guid_clean[gl - 1] == '\r'))
            guid_clean[--gl] = '\0';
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
                    if (n > 0) dev_serial[n] = '\0';
                    break;
                }
            }
            fclose(sfp);
        }
        if (access("/proc/y1_ipod_vpd", W_OK) == 0) {
            char vpd_cmd[96];
            snprintf(vpd_cmd, sizeof(vpd_cmd), "on %s %s\n", dev_serial, guid_clean);
            write_sysfs("/proc/y1_ipod_vpd", vpd_cmd);
        }
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x05ac\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x1209\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/bcdDevice", "0x0002\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/manufacturer", "Apple\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/product", "iPod\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/serialnumber", serial_buf);
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings/0x409/configuration", "iPod Mass Storage\n");
        inq = "Apple   iPod            1.62";
    } else {
        if (access("/proc/y1_ipod_vpd", W_OK) == 0)
            write_sysfs("/proc/y1_ipod_vpd", "off\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x0e8d\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x0001\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/bcdDevice", "0x0100\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/manufacturer", "Innioasis\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/product", "Innioasis Player\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/strings/0x409/serialnumber", "0123456789ABCDEF\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings/0x409/configuration", "Mass Storage\n");
    }

    const char *target_lun0 = NULL;
    if (access("/dev/block/mmcblk1", F_OK) == 0) target_lun0 = "/dev/block/mmcblk1";
    else if (access("/dev/mmcblk1", F_OK) == 0) target_lun0 = "/dev/mmcblk1";
    else if (sd_dev && access(sd_dev, F_OK) == 0) target_lun0 = sd_dev;
    else if (access("/dev/block/mmcblk1p1", F_OK) == 0) target_lun0 = "/dev/block/mmcblk1p1";
    else if (access("/dev/mmcblk1p1", F_OK) == 0) target_lun0 = "/dev/mmcblk1p1";

    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/stall", "0\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/cdrom", "0\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/removable", "1\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/ro", "0\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/nofua", "1\n");
    {
        int ifd = open("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/inquiry_string", O_WRONLY | O_CLOEXEC);
        if (ifd >= 0) {
            size_t il = strlen(inq);
            if (il > 28) il = 28;
            (void)!write(ifd, inq, il);
            close(ifd);
        }
    }
    if (target_lun0) {
        char fbuf[128];
        snprintf(fbuf, sizeof(fbuf), "%s\n", target_lun0);
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", fbuf);
    }

    if (!ipod_mode && ext_dev && access(ext_dev, F_OK) == 0) {
        char ebuf[128];
        snprintf(ebuf, sizeof(ebuf), "%s\n", ext_dev);
        mkdir("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1", 0755);
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/cdrom", "0\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/removable", "1\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/ro", "0\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/nofua", "1\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", ebuf);
    } else {
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", "\n");
        rmdir("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1");
    }

    (void)symlink("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0",
                  "/sys/kernel/config/usb_gadget/nugget/configs/c.1/mass_storage.usb0");

    /* Authentic iPod 5.5G exposes 2 USB configurations (bNumConfigurations = 2).
     * macOS AMPDevicesAgent ITIPodValidateUSBConfiguration asserts (numConfigurations == 2). */
    if (ipod_mode) {
        mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2", 0755);
        mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings", 0755);
        mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings/0x409", 0755);
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.2/bmAttributes", "0xc0\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.2/MaxPower", "500\n");
        write_sysfs("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings/0x409/configuration", "iPod Mass Storage\n");
        (void)symlink("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0",
                      "/sys/kernel/config/usb_gadget/nugget/configs/c.2/mass_storage.usb0");
    }

    char ubuf[140];
    snprintf(ubuf, sizeof(ubuf), "%s\n", udc);
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", ubuf);
    log_line("[usb-cfgfs] Bound ConfigFS USB Mass Storage gadget.\n");
}

static void setup_usb_gadget(const char *sd_dev, const char *ext_dev, int allow_ipod)
{
    log_line("Configuring USB Mass Storage gadget for PC access...\n");

    int ipod_mode = allow_ipod ? is_ipod_usb_mode_enabled() : 0;
    if (ipod_mode) {
        ensure_ipod_device_files();
        if (access("/bin/ipod_sync", X_OK) == 0) {
            (void)!system("/bin/ipod_sync init");
        }
    }
    sync();

    if (access("/sys/class/android_usb/android0/enable", F_OK) != 0) {
        setup_usb_gadget_configfs(sd_dev, ext_dev, ipod_mode);
        return;
    }

    /* 1. Disable gadget while reconfiguring */
    write_sysfs("/sys/class/android_usb/android0/enable", "0\n");

    /* 2. Configure USB descriptors */
    write_sysfs("/sys/class/android_usb/android0/functions", "mass_storage\n");
    write_sysfs("/sys/class/android_usb/android0/bDeviceClass", "0\n");
    write_sysfs("/sys/class/android_usb/android0/bDeviceSubClass", "0\n");
    write_sysfs("/sys/class/android_usb/android0/bDeviceProtocol", "0\n");

    if (ipod_mode) {
        char serial_buf[48];
        read_ipod_usb_serial(serial_buf, sizeof(serial_buf));

        if (access("/lib/modules/ipod_vpd.ko", F_OK) == 0 &&
            access("/sys/module/ipod_vpd", F_OK) != 0) {
            char dev_serial[32] = "8K7289LAV9K";
            char dev_guid[48] = "000A270019B48C1F";
            snprintf(dev_guid, sizeof(dev_guid), "%s", serial_buf);
            size_t gl = strlen(dev_guid);
            while (gl > 0 && (dev_guid[gl - 1] == '\n' || dev_guid[gl - 1] == '\r'))
                dev_guid[--gl] = '\0';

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
                     dev_serial, dev_guid);
            (void)!system(cmd);
        }

        write_sysfs("/sys/class/android_usb/android0/idVendor", "05ac\n");
        write_sysfs("/sys/class/android_usb/android0/idProduct", "1209\n");
        write_sysfs("/sys/class/android_usb/android0/bcdDevice", "0002\n");
        write_sysfs("/sys/class/android_usb/android0/iManufacturer", "Apple\n");
        write_sysfs("/sys/class/android_usb/android0/iProduct", "iPod\n");
        write_sysfs("/sys/class/android_usb/android0/iSerial", serial_buf);
        write_inquiry_string("Apple___iPod____________1.62");
        /* Disable MediaTek BICR (Built-in CD-ROM) so the device presents the
         * physical MicroSD card directly as a Direct Access Disk (SCSI TYPE_DISK 0x00).
         * Do NOT enable bicr (Built-In CD-ROM) as it overrides LUN0 with internal storage/ISO.
         */
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/bicr", "0\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/nluns", "1\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/luns", "1\n");
    } else {
        if (access("/sys/module/ipod_vpd", F_OK) == 0)
            (void)!system("rmmod ipod_vpd");
        write_sysfs("/sys/class/android_usb/android0/idVendor", "0e8d\n");
        write_sysfs("/sys/class/android_usb/android0/idProduct", "0001\n");
        write_sysfs("/sys/class/android_usb/android0/bcdDevice", "0100\n");
        write_sysfs("/sys/class/android_usb/android0/iManufacturer", "Innioasis\n");
        write_sysfs("/sys/class/android_usb/android0/iProduct", "Y1 Rockbox Player\n");
        write_sysfs("/sys/class/android_usb/android0/iSerial", "0123456789ABCDEF\n");
        write_inquiry_string("Innioasis_Y1_Player_____0100");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/bicr", "0\n");
    }

    /* 3. Determine primary backing device for LUN0 (prefer whole raw MicroSD disk) */
    const char *target_lun0 = NULL;
    if (access("/dev/block/mmcblk1", F_OK) == 0) {
        target_lun0 = "/dev/block/mmcblk1";
    } else if (access("/dev/mmcblk1", F_OK) == 0) {
        target_lun0 = "/dev/mmcblk1";
    } else if (sd_dev && access(sd_dev, F_OK) == 0) {
        target_lun0 = sd_dev;
    } else if (access("/dev/block/mmcblk1p1", F_OK) == 0) {
        target_lun0 = "/dev/block/mmcblk1p1";
    } else if (access("/dev/mmcblk1p1", F_OK) == 0) {
        target_lun0 = "/dev/mmcblk1p1";
    }

    /* 4. Configure LUN0 backing file BEFORE enabling gadget */
    if (target_lun0 && access(target_lun0, F_OK) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s\n", target_lun0);

        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/file", buf);
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/file", buf);

        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/nofua", allow_ipod ? "1\n" : "0\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/nofua", allow_ipod ? "1\n" : "0\n");

        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/ro", "0\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/ro", "0\n");

        char logmsg[128];
        snprintf(logmsg, sizeof(logmsg), "Attached %s to USB LUN0 (Physical MicroSD).\n", target_lun0);
        log_line(logmsg);
    } else {
        log_line("Notice: Waiting for MicroSD insertion to bind USB LUN0.\n");
    }

    /* 5. Configure LUN1 for secondary partition if present (strictly disabled in iPod mode) */
    if (!ipod_mode && ext_dev && access(ext_dev, F_OK) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s\n", ext_dev);

        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", buf);
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/nofua", "1\n");
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/ro", "0\n");

        char logmsg[128];
        snprintf(logmsg, sizeof(logmsg), "Attached %s to USB LUN1 (Secondary Partition).\n", ext_dev);
        log_line(logmsg);
    } else {
        /* Clear LUN1 if no secondary storage or in iPod mode */
        write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "\n");
    }

    /* 6. Tune MMC block queue & VM writeback */
    write_sysfs("/proc/sys/vm/dirty_background_ratio", "5\n");
    write_sysfs("/proc/sys/vm/dirty_ratio", allow_ipod ? "60\n" : "10\n");
    write_sysfs("/proc/sys/vm/dirty_writeback_centisecs", "100\n");
    write_sysfs("/sys/block/mmcblk1/queue/scheduler", "deadline\n");
    write_sysfs("/sys/block/mmcblk1/queue/scheduler", "noop\n");
    write_sysfs("/sys/block/mmcblk1/queue/read_ahead_kb", "2048\n");
    write_sysfs("/sys/block/mmcblk1/bdi/read_ahead_kb", "2048\n");
    write_sysfs("/sys/block/mmcblk1/queue/nr_requests", "256\n");
    write_sysfs("/sys/block/mmcblk1/queue/nr_requests", "512\n");
    write_sysfs("/sys/block/mmcblk1/queue/iostats", "0\n");
    write_sysfs("/sys/block/mmcblk1/queue/add_random", "0\n");
    write_sysfs("/sys/block/mmcblk1/queue/nomerges", "0\n");
    {
        int hwfd = open("/sys/block/mmcblk1/queue/max_hw_sectors_kb", O_RDONLY);
        if (hwfd >= 0) {
            char hw_buf[32] = {0};
            ssize_t r = read(hwfd, hw_buf, sizeof(hw_buf) - 1);
            close(hwfd);
            if (r > 0) {
                int hw_max = atoi(hw_buf);
                if (hw_max > 128) {
                    char kb_str[16];
                    snprintf(kb_str, sizeof(kb_str), "%d\n", hw_max > 512 ? 512 : hw_max);
                    write_sysfs("/sys/block/mmcblk1/queue/max_sectors_kb", kb_str);
                }
            }
        }
    }

    /* 7. Enable gadget after LUNs and queue tuning are assigned */
    write_sysfs("/sys/class/android_usb/android0/enable", "1\n");
    write_sysfs("/proc/cpufreq/usb_raise_freq", "1\n");
    log_line("USB Mass Storage activated (PC music transfer ready).\n");
}

/* ============================================================================
 * Off-Mode Charging (KPOC) & Low-Battery (<5%) Idle Screen
 * ============================================================================ */

enum {
    BATTERY_SCREEN_CHARGING = 0,
    BATTERY_SCREEN_FULL     = 1,
    BATTERY_SCREEN_LOW      = 2
};

static int read_battery_percent(void)
{
    char buf[32];
    if (!read_text_file("/sys/class/power_supply/battery/capacity", buf, sizeof(buf)) ||
        buf[0] == '\0')
        return -1;
    int pct = atoi(buf);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static int read_battery_voltage_mv(void)
{
    char buf[32];
    if (read_text_file("/sys/class/power_supply/battery/voltage_now", buf, sizeof(buf)) ||
        read_text_file("/sys/class/power_supply/battery/batt_vol", buf, sizeof(buf))) {
        int v = atoi(buf);
        return (v > 10000) ? (v / 1000) : v;
    }
    return 0;
}

static int is_charger_online(void)
{
    char buf[32];
    if (read_text_file("/sys/class/power_supply/ac/online", buf, sizeof(buf)) && atoi(buf) > 0)
        return 1;
    if (read_text_file("/sys/class/power_supply/usb/online", buf, sizeof(buf)) && atoi(buf) > 0)
        return 1;
    if (read_text_file("/sys/class/power_supply/battery/status", buf, sizeof(buf))) {
        if (strncmp(buf, "Charging", 8) == 0 || strncmp(buf, "Full", 4) == 0)
            return 1;
    }
    /* MT6572 mt_battery VBUS ADC voltage (mV): >3000mV confirms physical charger presence
     * even before BC1.2 USB type detection settles or when full ("Not charging"). */
    if (read_text_file("/sys/devices/platform/battery/ADC_Charger_Voltage", buf, sizeof(buf)) &&
        atoi(buf) > 3000)
        return 1;
    if (read_text_file("/sys/class/power_supply/battery/Charger_Voltage", buf, sizeof(buf)) &&
        atoi(buf) > 3000)
        return 1;
    return 0;
}

static int is_battery_full(int pct)
{
    if (pct >= 100)
        return 1;
    char buf[32];
    if (read_text_file("/sys/class/power_supply/battery/status", buf, sizeof(buf))) {
        if (strncmp(buf, "Full", 4) == 0)
            return 1;
    }
    return 0;
}

static int is_charger_boot_mode(void)
{
    char buf[512];
    /* MT6572 boot_mode sysfs: 8 = KERNEL_POWER_OFF_CHARGING_BOOT, 9 = LOW_POWER_OFF_CHARGING_BOOT */
    if (read_text_file("/sys/class/BOOT/BOOT/boot/boot_mode", buf, sizeof(buf))) {
        int mode = atoi(buf);
        if (mode == 8 || mode == 9)
            return 1;
    }
    if (read_text_file("/proc/cmdline", buf, sizeof(buf))) {
        if (strstr(buf, "androidboot.mode=charger") != NULL)
            return 1;
    }
    return 0;
}

static float charger_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
    float r = x;
    /* Fast Newton-Raphson (no libm dependency) */
    for (int i = 0; i < 10; i++)
        r = 0.5f * (r + x / r);
    return r;
}

static inline void fb_blend_px(uint8_t *fb, int stride, int w, int h, int bpp,
                               const struct fb_var_screeninfo *vinfo,
                               int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    if (x < 0 || x >= w || y < 0 || y >= h || alpha == 0)
        return;

    if (bpp == 32) {
        uint32_t *dst = (uint32_t *)(fb + (size_t)y * (size_t)stride) + x;
        int ro = vinfo->red.length ? (int)vinfo->red.offset : 16;
        int go = vinfo->green.length ? (int)vinfo->green.offset : 8;
        int bo = vinfo->blue.length ? (int)vinfo->blue.offset : 0;
        if (alpha == 255) {
            *dst = 0xFF000000U | ((uint32_t)r << ro) | ((uint32_t)g << go) | ((uint32_t)b << bo);
        } else {
            uint32_t bg = *dst;
            uint32_t br = (bg >> ro) & 0xFF;
            uint32_t bgc = (bg >> go) & 0xFF;
            uint32_t bb = (bg >> bo) & 0xFF;
            uint32_t inv = 255U - alpha;
            uint32_t nr = (r * alpha + br * inv + 127U) / 255U;
            uint32_t ng = (g * alpha + bgc * inv + 127U) / 255U;
            uint32_t nb = (b * alpha + bb * inv + 127U) / 255U;
            *dst = 0xFF000000U | (nr << ro) | (ng << go) | (nb << bo);
        }
    } else if (bpp == 16) {
        uint16_t *dst = (uint16_t *)(fb + (size_t)y * (size_t)stride) + x;
        if (alpha == 255) {
            *dst = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        } else {
            uint16_t bg = *dst;
            uint32_t br = ((bg >> 11) & 0x1F) * 255U / 31U;
            uint32_t bgc = ((bg >> 5) & 0x3F) * 255U / 63U;
            uint32_t bb = (bg & 0x1F) * 255U / 31U;
            uint32_t inv = 255U - alpha;
            uint32_t nr = (r * alpha + br * inv + 127U) / 255U;
            uint32_t ng = (g * alpha + bgc * inv + 127U) / 255U;
            uint32_t nb = (b * alpha + bb * inv + 127U) / 255U;
            *dst = (uint16_t)(((nr >> 3) << 11) | ((ng >> 2) << 5) | (nb >> 3));
        }
    }
}

static inline uint8_t sdf_to_alpha(float d)
{
    if (d <= -0.5f) return 255;
    if (d >= 0.5f)  return 0;
    return (uint8_t)((0.5f - d) * 255.0f + 0.5f);
}

/* Point-in-polygon test for the 6-vertex Material lightning bolt (16x23) */
static int point_in_bolt(float x, float y)
{
    static const float vx[6] = { 10.2f,  0.8f,  7.6f,  5.6f, 15.2f,  8.4f };
    static const float vy[6] = {  0.2f, 12.6f, 12.6f, 22.8f, 10.4f, 10.4f };
    int inside = 0;
    for (int i = 0, j = 5; i < 6; j = i++) {
        if (((vy[i] > y) != (vy[j] > y)) &&
            (x < (vx[j] - vx[i]) * (y - vy[i]) / (vy[j] - vy[i]) + vx[i])) {
            inside = !inside;
        }
    }
    return inside;
}

static void draw_bolt_icon(uint8_t *fb, int stride, int w, int h, int bpp,
                           const struct fb_var_screeninfo *vinfo,
                           int ox, int oy, uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = 0; y < 23; y++) {
        for (int x = 0; x < 16; x++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                float fy = (float)y + ((float)sy + 0.5f) * 0.25f;
                for (int sx = 0; sx < 4; sx++) {
                    float fx = (float)x + ((float)sx + 0.5f) * 0.25f;
                    if (point_in_bolt(fx, fy))
                        hits++;
                }
            }
            if (hits > 0) {
                uint8_t a = (uint8_t)((hits * 255 + 8) / 16);
                fb_blend_px(fb, stride, w, h, bpp, vinfo, ox + x, oy + y, r, g, b, a);
            }
        }
    }
}

/* Rounded exclamation mark (6x21) matching Figma priority_high icon */
static void draw_exclamation_icon(uint8_t *fb, int stride, int w, int h, int bpp,
                                  const struct fb_var_screeninfo *vinfo,
                                  int ox, int oy, uint8_t r, uint8_t g, uint8_t b)
{
    const float cx = 2.5f;
    const float rad = 2.4f;
    for (int y = 0; y < 22; y++) {
        for (int x = 0; x < 6; x++) {
            float fx = (float)x + 0.5f;
            float fy = (float)y + 0.5f;
            /* Top vertical capsule: y in [2.5 .. 11.5] */
            float cy_bar = fy < 2.5f ? 2.5f : (fy > 11.5f ? 11.5f : fy);
            float d_bar = charger_sqrtf((fx - cx) * (fx - cx) + (fy - cy_bar) * (fy - cy_bar)) - rad;
            /* Bottom dot: center (2.5, 18.0), radius 2.5 */
            float d_dot = charger_sqrtf((fx - cx) * (fx - cx) + (fy - 18.0f) * (fy - 18.0f)) - 2.5f;
            float d = d_bar < d_dot ? d_bar : d_dot;
            uint8_t a = sdf_to_alpha(d);
            if (a > 0)
                fb_blend_px(fb, stride, w, h, bpp, vinfo, ox + x, oy + y, r, g, b, a);
        }
    }
}

static void draw_battery_screen(int pct, int mode)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    const char *devs[] = {"/dev/graphics/fb0", "/dev/fb0", NULL};
    int fd = -1;
    for (int i = 0; devs[i]; i++) {
        fd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fd >= 0) break;
    }
    if (fd < 0) return;

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    memset(&finfo, 0, sizeof(finfo));
    memset(&vinfo, 0, sizeof(vinfo));
    ioctl(fd, FBIOGET_FSCREENINFO, &finfo);
    ioctl(fd, FBIOGET_VSCREENINFO, &vinfo);
    ioctl(fd, FBIOBLANK, VESA_NO_BLANKING);
    ioctl(fd, MTKFB_POWERON);

    int w = vinfo.xres ? (int)vinfo.xres : 480;
    int h = vinfo.yres ? (int)vinfo.yres : 360;
    int bpp = vinfo.bits_per_pixel ? (int)vinfo.bits_per_pixel : 32;
    int stride = finfo.line_length ? (int)finfo.line_length : (w * (bpp / 8));
    size_t map_len = finfo.smem_len ? (size_t)finfo.smem_len : (size_t)(stride * h);

    uint8_t *fb = (uint8_t *)mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb != MAP_FAILED && fb != NULL) {
        size_t clear_len = (size_t)stride * (size_t)h;
        if (clear_len > map_len)
            clear_len = map_len;
        /* Solid black background */
        memset(fb, 0, clear_len);

        /* Palette per Figma design */
        uint8_t pill_r, pill_g, pill_b;
        uint8_t fg_r, fg_g, fg_b;
        if (mode == BATTERY_SCREEN_FULL) {
            pill_r = 255; pill_g = 255; pill_b = 255; /* #ffffff */
            fg_r = 0;     fg_g = 0;     fg_b = 0;     /* #000000 */
        } else if (mode == BATTERY_SCREEN_LOW) {
            pill_r = 228; pill_g = 105; pill_b = 105; /* #e46969 */
            fg_r = 255;   fg_g = 255;   fg_b = 255;   /* #ffffff */
        } else {
            pill_r = 105; pill_g = 228; pill_b = 132; /* #69e484 */
            fg_r = 255;   fg_g = 255;   fg_b = 255;   /* #ffffff */
        }

        /* Battery geometry: 95x64 capsule + 5px gap + 16x28 crescent terminal nub */
        const int pill_w = 95;
        const int pill_h = 64;
        const int nub_gap = 5;
        const int total_icon_w = pill_w + nub_gap + CHARGER_NUB_W;
        const int px = (w - total_icon_w) / 2;
        const int py = (h - pill_h) / 2;

        /* 1. Draw anti-aliased pill (stadium SDF) */
        const float pr = (float)pill_h * 0.5f;
        const float seg_x0 = (float)px + pr;
        const float seg_x1 = (float)(px + pill_w) - pr;
        const float cy = (float)py + pr;
        for (int y = py - 1; y <= py + pill_h + 1; y++) {
            float dy = ((float)y + 0.5f) - cy;
            for (int x = px - 1; x <= px + pill_w + 1; x++) {
                float fx = (float)x + 0.5f;
                float cx = fx < seg_x0 ? seg_x0 : (fx > seg_x1 ? seg_x1 : fx);
                float dx = fx - cx;
                float d = charger_sqrtf(dx * dx + dy * dy) - pr;
                uint8_t a = sdf_to_alpha(d);
                if (a > 0)
                    fb_blend_px(fb, stride, w, h, bpp, &vinfo, x, y, pill_r, pill_g, pill_b, a);
            }
        }

        /* 2. Draw right terminal nub (crescent SVG shape, 16x28) */
        const int nx = px + pill_w + nub_gap;
        const int ny = py + (pill_h - CHARGER_NUB_H) / 2;
        for (int r_y = 0; r_y < CHARGER_NUB_H; r_y++) {
            for (int r_x = 0; r_x < CHARGER_NUB_W; r_x++) {
                uint8_t a = charger_nub_data[r_y * CHARGER_NUB_W + r_x];
                if (a > 0)
                    fb_blend_px(fb, stride, w, h, bpp, &vinfo,
                                nx + r_x, ny + r_y, pill_r, pill_g, pill_b, a);
            }
        }

        /* 3. Format percentage digits and measure content width */
        char num_str[8];
        if (mode == BATTERY_SCREEN_FULL)
            snprintf(num_str, sizeof(num_str), "100");
        else
            snprintf(num_str, sizeof(num_str), "%d", pct);

        int len = (int)strlen(num_str);
        int kern = (len >= 3) ? 1 : 2;
        int digits_w = 0;
        for (int i = 0; i < len; i++) {
            int d = num_str[i] - '0';
            if (d < 0 || d > 9) continue;
            digits_w += charger_digit_glyphs[d].w;
            if (i + 1 < len) digits_w += kern;
        }

        int icon_w = 0;
        int icon_gap = 0;
        if (mode == BATTERY_SCREEN_CHARGING) {
            icon_w = 16;
            icon_gap = 3;
        } else if (mode == BATTERY_SCREEN_LOW) {
            icon_w = 6;
            icon_gap = 10;
        }

        int content_w = digits_w + (icon_w ? (icon_gap + icon_w) : 0);
        int cur_x = px + (pill_w - content_w) / 2;

        /* 4. Blit anti-aliased digits */
        for (int i = 0; i < len; i++) {
            int d = num_str[i] - '0';
            if (d < 0 || d > 9) continue;
            const struct charger_glyph *g = &charger_digit_glyphs[d];
            int gy0 = py + (pill_h - (int)g->h) / 2;
            for (int r_y = 0; r_y < (int)g->h; r_y++) {
                for (int r_x = 0; r_x < (int)g->w; r_x++) {
                    uint8_t a = g->alpha[r_y * g->w + r_x];
                    if (a > 0)
                        fb_blend_px(fb, stride, w, h, bpp, &vinfo,
                                    cur_x + r_x, gy0 + r_y, fg_r, fg_g, fg_b, a);
                }
            }
            cur_x += (int)g->w + kern;
        }

        /* 5. Draw bolt or exclamation icon */
        if (mode == BATTERY_SCREEN_CHARGING) {
            int ix = cur_x - kern + icon_gap;
            int iy = py + (pill_h - 23) / 2;
            draw_bolt_icon(fb, stride, w, h, bpp, &vinfo, ix, iy, fg_r, fg_g, fg_b);
        } else if (mode == BATTERY_SCREEN_LOW) {
            int ix = cur_x - kern + icon_gap;
            int iy = py + (pill_h - 21) / 2;
            draw_exclamation_icon(fb, stride, w, h, bpp, &vinfo, ix, iy, fg_r, fg_g, fg_b);
        }

        vinfo.xoffset = 0;
        vinfo.yoffset = 0;
        ioctl(fd, FBIOPAN_DISPLAY, &vinfo);
        munmap(fb, map_len);
    }

    close(fd);
    current_displayed_screen[0] = '\0';
}

static void battery_mode_enable_keypad_wakeup(void)
{
    write_sysfs("/sys/devices/platform/mtk-kpd/power/wakeup", "enabled\n");
    for (int i = 0; i < 16; i++) {
        char path[96];
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/power/wakeup", i);
        write_sysfs(path, "enabled\n");
    }
}

static void battery_mode_enter_sleep(int allow_full_mem_suspend)
{
    init_set_backlight_raw(0);
    write_sysfs("/proc/tpd_keys_enable", "0\n");
    battery_mode_enable_keypad_wakeup();
    if (allow_full_mem_suspend) {
        write_sysfs("/sys/power/wake_unlock", "nugget_active\n");
        write_sysfs("/sys/power/wake_unlock", "y1play\n");
    } else {
        /* Keep wakelock held while USB/charger is connected so kernel enters
         * early_suspend (LCD/touch/GPU off + SPM deep idle) without a USB
         * full-mem-suspend crash/reboot on MT6572. */
        write_sysfs("/sys/power/wake_lock", "nugget_active\n");
    }
    write_sysfs("/sys/power/state", "mem\n");
}

static void battery_mode_wake_display(int pct, int mode)
{
    write_sysfs("/sys/power/wake_lock", "nugget_active\n");
    write_sysfs("/sys/power/state", "on\n");
    usleep(120000);
    draw_battery_screen(pct, mode);
    usleep(15000);
    init_set_backlight_raw(128);
}

static int open_battery_input_fds(int fds[16])
{
    int count = 0;
    for (int i = 0; i < 16; i++) {
        char p[32];
        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        fds[i] = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fds[i] >= 0) {
            char name[64] = {0};
            if (ioctl(fds[i], EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
                (strstr(name, "ACCDET") || strstr(name, "accdet"))) {
                close(fds[i]);
                fds[i] = -1;
                continue;
            }
            count++;
        }
    }
    return count;
}

static void close_battery_input_fds(int fds[16])
{
    for (int i = 0; i < 16; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
}

/* Forward declaration so low-battery mode can seamlessly transition to charger mode */
static int run_charger_mode(void);

/*
 * Off-mode charging loop (MT6572 KPOC).
 * Returns 1 if user held Play/Pause or Power to boot into the OS (with battery >= 5%).
 * Powers off the device if the charger is unplugged.
 */
static int run_charger_mode(void)
{
    log_line("[charger] Entering off-mode charging screen.\n");
    optimize_power_and_battery();
    apply_powersave_cpu();
    write_sysfs("/sys/class/rfkill/rfkill0/state", "0\n");
    write_sysfs("/sys/class/rfkill/rfkill1/state", "0\n");
    battery_mode_enable_keypad_wakeup();

    int fds[16];
    open_battery_input_fds(fds);

    int pct = read_battery_percent();
    if (pct < 0) pct = 0;
    int screen_mode = is_battery_full(pct) ? BATTERY_SCREEN_FULL : BATTERY_SCREEN_CHARGING;
    int last_pct = pct;
    int last_mode = screen_mode;

    battery_mode_wake_display(pct, screen_mode);
    int screen_on = 1;
    uint64_t start_ms = hotkey_monotonic_ms();
    uint64_t screen_on_since = start_ms;
    int boot_key_held = 0;
    uint64_t boot_key_since = 0;
    int saw_charger_online = is_charger_online();
    uint64_t unplugged_since = 0;

    while (1) {
        struct pollfd pfds[16];
        int map[16];
        nfds_t n = 0;
        for (int i = 0; i < 16; i++) {
            if (fds[i] >= 0) {
                pfds[n].fd = fds[i];
                pfds[n].events = POLLIN;
                pfds[n].revents = 0;
                map[n] = i;
                n++;
            }
        }

        int timeout_ms = screen_on ? 250 : 2000;
        int rc = (n > 0) ? poll(pfds, n, timeout_ms) : (usleep((useconds_t)timeout_ms * 1000), 0);
        uint64_t now = hotkey_monotonic_ms();

        int woke_by_input = 0;
        if (rc > 0) {
            for (nfds_t k = 0; k < n; k++) {
                if (!(pfds[k].revents & POLLIN)) continue;
                int dev = map[k];
                struct input_event ev;
                while (read(fds[dev], &ev, sizeof(ev)) == sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    int is_boot_key = (ev.code == KEY_PLAYPAUSE || ev.code == KEY_PLAY ||
                                       ev.code == 119 || ev.code == KEY_POWER);
                    if (ev.value == 1) {
                        woke_by_input = 1;
                        if (is_boot_key && !boot_key_held) {
                            boot_key_held = 1;
                            boot_key_since = now;
                        }
                    } else if (ev.value == 0) {
                        if (is_boot_key)
                            boot_key_held = 0;
                    }
                }
            }
        }

        /* Check if charger was unplugged.
         * Wait at least 8s after entering KPOC (or until charger sysfs reports online once)
         * and require 2.5s of continuous offline status before powering off, because MT6572
         * mt_battery/USB BC1.2 detection can report offline briefly at boot and calling
         * RB_POWER_OFF while VBUS is still present causes the MT6323 PMIC to reboot! */
        if (is_charger_online()) {
            saw_charger_online = 1;
            unplugged_since = 0;
        } else if (saw_charger_online || (now - start_ms >= 8000ULL)) {
            if (unplugged_since == 0) {
                unplugged_since = now;
            } else if (now - unplugged_since >= 2500ULL) {
                log_line("[charger] Charger unplugged; powering off.\n");
                close_battery_input_fds(fds);
                init_set_backlight_raw(0);
                sync();
                reboot(RB_POWER_OFF);
                while (1) sleep(1);
            }
        }

        pct = read_battery_percent();
        if (pct < 0) pct = last_pct;
        screen_mode = is_battery_full(pct) ? BATTERY_SCREEN_FULL : BATTERY_SCREEN_CHARGING;

        /* Hold Play/Pause or Power for 2.5s to boot into OS */
        if (boot_key_held && (now - boot_key_since >= 2500ULL)) {
            if (pct >= 5) {
                log_line("[charger] Boot key held; continuing normal boot.\n");
                write_sysfs("/sys/class/timed_output/vibrator/enable", "35\n");
                close_battery_input_fds(fds);
                write_sysfs("/sys/power/wake_lock", "nugget_active\n");
                write_sysfs("/sys/power/state", "on\n");
                return 1;
            } else {
                /* Too low to boot yet: flash low battery indicator */
                if (!screen_on) {
                    battery_mode_wake_display(pct, BATTERY_SCREEN_LOW);
                    screen_on = 1;
                } else {
                    draw_battery_screen(pct, BATTERY_SCREEN_LOW);
                }
                last_mode = BATTERY_SCREEN_LOW;
                screen_on_since = now;
                boot_key_held = 0;
            }
        }

        if (woke_by_input) {
            if (!screen_on) {
                battery_mode_wake_display(pct, screen_mode);
                screen_on = 1;
                last_pct = pct;
                last_mode = screen_mode;
            }
            screen_on_since = now;
        }

        if (screen_on) {
            if (pct != last_pct || screen_mode != last_mode) {
                draw_battery_screen(pct, screen_mode);
                last_pct = pct;
                last_mode = screen_mode;
            }
            if (!boot_key_held && (now - screen_on_since >= 6000ULL)) {
                screen_on = 0;
                battery_mode_enter_sleep(0);
            }
        }
    }
}

/*
 * Low-battery (<5%) low-power idle state.
 * Shows the red low-battery screen briefly, then enters mem suspend.
 * Wakes on any button press to show the low-battery screen again, then returns to sleep.
 * If a charger is plugged in, transitions smoothly into run_charger_mode().
 */
static int run_low_battery_mode(void)
{
    log_line("[power] Entering low-battery (<5%%) idle state.\n");
    optimize_power_and_battery();
    apply_powersave_cpu();
    write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
    write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
    write_sysfs("/sys/class/rfkill/rfkill0/state", "0\n");
    write_sysfs("/sys/class/rfkill/rfkill1/state", "0\n");
    battery_mode_enable_keypad_wakeup();

    int fds[16];
    open_battery_input_fds(fds);

    int pct = read_battery_percent();
    if (pct < 0) pct = 0;

    battery_mode_wake_display(pct, BATTERY_SCREEN_LOW);
    int screen_on = 1;
    uint64_t screen_on_since = hotkey_monotonic_ms();
    int last_pct = pct;

    while (1) {
        struct pollfd pfds[16];
        int map[16];
        nfds_t n = 0;
        for (int i = 0; i < 16; i++) {
            if (fds[i] >= 0) {
                pfds[n].fd = fds[i];
                pfds[n].events = POLLIN;
                pfds[n].revents = 0;
                map[n] = i;
                n++;
            }
        }

        int timeout_ms = screen_on ? 250 : 5000;
        int rc = (n > 0) ? poll(pfds, n, timeout_ms) : (usleep((useconds_t)timeout_ms * 1000), 0);
        uint64_t now = hotkey_monotonic_ms();

        int woke_by_input = 0;
        if (rc > 0) {
            for (nfds_t k = 0; k < n; k++) {
                if (!(pfds[k].revents & POLLIN)) continue;
                int dev = map[k];
                struct input_event ev;
                while (read(fds[dev], &ev, sizeof(ev)) == sizeof(ev)) {
                    if (ev.type == EV_KEY && ev.value == 1)
                        woke_by_input = 1;
                }
            }
        }

        /* If user plugged in a charger, switch to off-mode charging screen */
        if (is_charger_online()) {
            log_line("[power] Charger detected in low-battery idle; switching to charger mode.\n");
            close_battery_input_fds(fds);
            return run_charger_mode();
        }

        pct = read_battery_percent();
        if (pct < 0) pct = last_pct;

        /* Protect Li-Po cell from deep over-discharge at critical empty */
        int mv = read_battery_voltage_mv();
        if (pct == 0 && mv > 0 && mv < 3350) {
            log_line("[power] Critical empty battery voltage; powering off.\n");
            close_battery_input_fds(fds);
            init_set_backlight_raw(0);
            sync();
            reboot(RB_POWER_OFF);
            while (1) sleep(1);
        }

        if (woke_by_input) {
            if (!screen_on) {
                battery_mode_wake_display(pct, BATTERY_SCREEN_LOW);
                screen_on = 1;
                last_pct = pct;
            }
            screen_on_since = now;
        }

        if (screen_on) {
            if (pct != last_pct) {
                draw_battery_screen(pct, BATTERY_SCREEN_LOW);
                last_pct = pct;
            }
            if (now - screen_on_since >= 4000ULL) {
                screen_on = 0;
                battery_mode_enter_sleep(1);
            }
        }
    }
}

static int normal_boot_hw_inited = 0;
static void init_normal_boot_hardware(void)
{
    if (normal_boot_hw_inited)
        return;
    normal_boot_hw_inited = 1;

    start_diagnostic_monitor();
    enable_touch_keys();
    /* Load 8-pad capacitive wheel modules (flashes MCU only if opt-in flag exists) */
    if (access("/mnt/sdcard/.system/enable_smooth_wheel", F_OK) == 0 &&
        access("/proc/y1_wheel_pads", F_OK) != 0 &&
        access("/lib/modules/nugget_wheel_fw.ko", F_OK) == 0) {
        (void)!system("insmod /lib/modules/nugget_wheel_fw.ko op=apply");
        usleep(120000);
    }
    if (access("/lib/modules/nugget_wheel_pads.ko", F_OK) == 0 &&
        access("/proc/y1_wheel_pads", F_OK) != 0) {
        (void)!system("insmod /lib/modules/nugget_wheel_pads.ko");
    }
    if (access("/lib/modules/nugget_cntvct.ko", F_OK) == 0 &&
        access("/proc/y1_cntvct", F_OK) != 0) {
        (void)!system("insmod /lib/modules/nugget_cntvct.ko");
    }
    if (access("/lib/modules/nugget_refresh.ko", F_OK) == 0 &&
        access("/proc/y1_refresh", F_OK) != 0) {
        (void)!system("insmod /lib/modules/nugget_refresh.ko");
    }
    if (access("/lib/modules/nugget_raw_gadget.ko", F_OK) == 0 &&
        access("/sys/class/misc/raw-gadget/dev", F_OK) != 0) {
        (void)!system("insmod /lib/modules/nugget_raw_gadget.ko");
    }
    if (access("/dev/raw-gadget", F_OK) != 0 &&
        access("/sys/class/misc/raw-gadget/dev", R_OK) == 0) {
        char rg_dev[32] = {0};
        int rg_maj = 0, rg_min = 0;
        if (read_text_file("/sys/class/misc/raw-gadget/dev", rg_dev, sizeof(rg_dev)) &&
            sscanf(rg_dev, "%d:%d", &rg_maj, &rg_min) == 2) {
            mknod("/dev/raw-gadget", S_IFCHR | 0666, makedev(rg_maj, rg_min));
            chmod("/dev/raw-gadget", 0666);
        }
    }
    init_bluetooth_subsystem();
}

int main(int argc, char *argv[])
{
    (void)argc; (void)argv;

    /* 1. Mount essential virtual filesystems */
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);

    mkdir("/sys", 0755);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mkdir("/sys/kernel/config", 0755);
    mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
    write_sysfs("/sys/class/android_usb/android0/f_mass_storage/bicr", "0\n");

    /* Boost CPU to 1.2 GHz Dual-Core immediately for maximum boot performance */
    boost_cpu_for_boot();

    mkdir("/dev", 0755);
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0) {
        mount("tmpfs", "/dev", "tmpfs", 0, NULL);
    }

    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    if (access("/dev/ptmx", F_OK) != 0)
        mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
    chmod("/dev/ptmx", 0666);

    /* 2. Load Y2 display module, then create device nodes & enable touch keys early */
    load_y2_display_module();
    make_device_nodes();
    chmod("/dev/Vcodec", 0666);
    chmod("/dev/M4U_device", 0666);
    chmod("/dev/ashmem", 0666);
    chmod("/dev/devmap", 0666);
    clear_android_bcb();
    enable_touch_keys();
    /* Start unified 0%-CPU hotkey daemon early (handles 10s Play/Pause hard shutdown
     * and MENU+Play screenshot with poll(-1) — replaces redundant 500ms watchdog) */
    start_global_hotkey_monitor();

    /* 2b. Off-mode charging (MT6572 KPOC) & low-battery (<5%) boot guard */
    if (is_charger_boot_mode()) {
        if (!run_charger_mode()) {
            init_set_backlight_raw(0);
            sync();
            reboot(RB_POWER_OFF);
            while (1) sleep(1);
        }
        boost_cpu_for_boot();
        enable_touch_keys();
    } else if (!is_charger_online()) {
        int boot_batt = read_battery_percent();
        if (boot_batt >= 0 && boot_batt < 5) {
            if (!run_low_battery_mode()) {
                init_set_backlight_raw(0);
                sync();
                reboot(RB_POWER_OFF);
                while (1) sleep(1);
            }
            boost_cpu_for_boot();
            enable_touch_keys();
        }
    }

    int menu_held = is_menu_button_held_at_boot();

    /* 3. Display hardware boot splash from boot.png immediately */
    display_screen("boot");

    /* 4. Prepare mount points */
    mkdir("/mnt", 0755);
    mkdir("/mnt/sdcard", 0755);
    mkdir("/mnt/extsd", 0755);

    log_line("=================================================\n");
    log_line("   Innioasis Y1 Hosted Rockbox Linux Boot       \n");
    log_line("=================================================\n");

    /* 5. Wait up to 5 seconds for physical MicroSD card (mmcblk1) detection with 10ms fast polling */
    log_line("Waiting up to 5s for physical MicroSD card (mmcblk1)...\n");
    int card_found = 0;
    for (int i = 0; i < 500; i++) {
        if (!menu_held && is_menu_button_held_at_boot()) {
            menu_held = 1;
        }
        scan_proc_partitions_and_create_nodes();
        if (is_mmcblk1_in_proc_partitions()) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Physical MicroSD detected after %d ms!\n", (i + 1) * 10);
            log_line(msg);

            /* Fast poll for kernel partition table scanner to register mmcblk1p1 */
            if (!is_mmcblk1p1_in_proc_partitions()) {
                for (int p = 0; p < 20; p++) {
                    usleep(10000); /* 10ms */
                    scan_proc_partitions_and_create_nodes();
                    if (is_mmcblk1p1_in_proc_partitions())
                        break;
                }
            } else {
                scan_proc_partitions_and_create_nodes();
            }
            card_found = 1;
            break;
        }
        usleep(10000); /* 10ms fast poll */
    }

    /* If MENU was held and card not found, allow user to boot Android or shut down */
    if (!card_found && menu_held) {
        run_bootloader_menu();
    }

    if (!card_found) {
        log_line("Notice: MicroSD card not detected, displaying sdcard.raw...\n");
        display_screen("sdcard");
    }

    /* 6. Mount physical MicroSD and its secondary partitions. */
    mount_storage_at_boot(1);

    /* Apply drag_to_device.zip / drag_to_device/ / SD-root FTU setup package if present.
     * We are already at early boot before any services/apps load, so continue directly
     * into normal boot after applying instead of rebooting (prevents any bootloop). */
    if (process_ftu_setup_package()) {
        sync();
    }

    /* Immediately display user's custom Boot Screen Image only when system is ready & version matches */
    if (is_system_ready_to_boot() && access("/mnt/sdcard/.system/custom_boot.raw", R_OK) == 0) {
        current_displayed_screen[0] = '\0';
        display_screen("boot");
    }

    /* Check for Rockbox Reboot to Android flag */
    if (access("/mnt/sdcard/.boot_android", F_OK) == 0) {
        unlink("/mnt/sdcard/.boot_android");
        sync();
        reboot_to_android();
    }

    /* 7. Apply battery and power saving optimizations BEFORE bootloader menu
     *    so VM dirty writeback, SPM dpidle, and GPU OPP are tuned even in bootmenu. */
    optimize_power_and_battery();

    /* Bootloader Menu check:
     * Re-sample MENU key right after SD mount / splash so holding MENU during boot
     * logo reliably opens ConfigApp (when system is ready) or rescue text menu. */
    if (!menu_held && is_menu_button_held_at_boot()) {
        menu_held = 1;
    }
    if (menu_held || (is_system_ready_to_boot() && bootloader_menu_enabled_from_config())) {
        run_bootloader_menu();
    }

    /* 8. Hardware initialization: when .system is missing or VERSION mismatches,
     *    do NOT load any apps, ConfigApp, Bluetooth, wheel modules, or diagnostics.
     *    Crucially, unmount /mnt/sdcard BEFORE exporting it via USB Mass Storage so
     *    Linux and the PC never write to the same FAT32 partition simultaneously. */
    int ftu_is_update_mode = 0;
    int sd_unmounted_for_usb = 0;
    if (is_system_ready_to_boot()) {
        init_normal_boot_hardware();
    } else if (is_mounted("/mnt/sdcard")) {
        ftu_is_update_mode = has_sdcard_rockbox() && !is_system_version_matched();
        ensure_ftu_html_file(ftu_is_update_mode);
        unmount_sdcard_for_usb();
        sd_unmounted_for_usb = 1;
    }
    if (is_usb_power_online() || !is_system_ready_to_boot()) {
        setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                         active_ext_dev[0] ? active_ext_dev : NULL,
                         is_system_ready_to_boot());
    } else {
        if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
            write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun0/file", "\n");
            write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun/file", "\n");
            write_sysfs("/sys/class/android_usb/android0/f_mass_storage/lun1/file", "\n");
            write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
        } else {
            write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file", "\n");
            write_sysfs("/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.1/file", "\n");
            write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
        }
    }

    /* 8. Setup / Update gate: require /mnt/sdcard/.system AND matching VERSION */
    int rockbox_found = 0;
    int waited_for_rockbox = 0;
    int saw_ftu_usb = 0;
    int ftu_wait_unplug = 0;
    uint64_t center_hold_start_ms = 0;
    const char *last_screen = card_found ? "boot" : "sdcard";

    while (1) {
        while (!rockbox_found) {
            if (!waited_for_rockbox && !sd_unmounted_for_usb && is_system_ready_to_boot()) {
                char rb_link[256];
                ssize_t rblen = readlink("/.rockbox", rb_link, sizeof(rb_link) - 1);
                if (rblen <= 0 || strncmp(rb_link, "/mnt/sdcard/.rockbox", rblen) != 0) {
                    unlink("/.rockbox");
                    if (symlink("/mnt/sdcard/.rockbox", "/.rockbox") == 0) {
                        log_line("Linked /.rockbox -> /mnt/sdcard/.rockbox\n");
                    }
                }
                rockbox_found = 1;
                break;
            }

            waited_for_rockbox = 1;

            int usb_to_pc = 0;
            int lun_ejected = 0;
            /* If user transferred files over USB Mass Storage and then ejected
             * or disconnected USB, remount /mnt/sdcard and apply setup/update. */
            {
                if (access("/sys/class/android_usb/android0/state", F_OK) == 0) {
                    if (is_usb_power_online()) {
                        int ufd = open("/sys/class/android_usb/android0/state", O_RDONLY);
                        if (ufd >= 0) {
                            char usb_state[32] = {0};
                            ssize_t rb = read(ufd, usb_state, sizeof(usb_state) - 1);
                            close(ufd);
                            if (rb > 0) {
                                usb_state[rb] = '\0';
                                if (strncmp(usb_state, "CONFIGURED", 10) == 0 ||
                                    strncmp(usb_state, "CONNECTED", 9) == 0)
                                    usb_to_pc = 1;
                            }
                        }
                    }
                } else {
                    if (is_usb_power_online() && is_udc_attached())
                        usb_to_pc = 1;
                }

                if (usb_to_pc && saw_ftu_usb) {
                    const char *lun_paths[] = {
                        "/sys/kernel/config/usb_gadget/nugget/functions/mass_storage.usb0/lun.0/file",
                        "/sys/class/android_usb/android0/f_mass_storage/lun0/file",
                        "/sys/class/android_usb/android0/f_mass_storage/lun/file"
                    };
                    for (int li = 0; li < 3; li++) {
                        int lfd = open(lun_paths[li], O_RDONLY);
                        if (lfd >= 0) {
                            char lbuf[128] = {0};
                            ssize_t lb = read(lfd, lbuf, sizeof(lbuf) - 1);
                            close(lfd);
                            if (lb <= 0) {
                                lun_ejected = 1;
                            } else {
                                int non_ws = 0;
                                for (ssize_t k = 0; k < lb; k++) {
                                    if (lbuf[k] != ' ' && lbuf[k] != '\t' &&
                                        lbuf[k] != '\r' && lbuf[k] != '\n') {
                                        non_ws = 1;
                                        break;
                                    }
                                }
                                if (!non_ws)
                                    lun_ejected = 1;
                            }
                            break;
                        }
                    }
                }

                int check_after_usb = 0;
                if (ftu_wait_unplug) {
                    if (!usb_to_pc) {
                        ftu_wait_unplug = 0;
                        check_after_usb = 1;
                    }
                } else if (usb_to_pc && !lun_ejected) {
                    saw_ftu_usb = 1;
                } else if (saw_ftu_usb && (!usb_to_pc || lun_ejected)) {
                    saw_ftu_usb = 0;
                    check_after_usb = 1;
                }

                if (check_after_usb && active_sd_dev[0]) {
                    remount_sdcard_after_usb();
                    sd_unmounted_for_usb = 0;
                    if (process_ftu_setup_package()) {
                        sync();
                        umount("/mnt/sdcard");
                        sync();
                        reboot(RB_AUTOBOOT);
                    }
                    if (is_system_ready_to_boot()) {
                        display_screen("startf");
                        last_screen = "startf";
                        unlink(ftu_html_path);
                        unlink(ftu_marker_path);
                        sync();
                        sleep(2);
                        log_line("FTU/Update transfer complete; displaying startf.raw and rebooting.\n");
                        umount("/mnt/sdcard");
                        sync();
                        reboot(RB_AUTOBOOT);
                    }
                    /* Still missing .system or VERSION still mismatched -> refresh !! START !!.html,
                     * then unmount /mnt/sdcard BEFORE re-exposing USB Mass Storage. */
                    ftu_is_update_mode = has_sdcard_rockbox() && !is_system_version_matched();
                    ensure_ftu_html_file(ftu_is_update_mode);
                    unmount_sdcard_for_usb();
                    sd_unmounted_for_usb = 1;
                    if (usb_to_pc) {
                        ftu_wait_unplug = 1;
                    } else {
                        setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                                         active_ext_dev[0] ? active_ext_dev : NULL,
                                         0);
                    }
                }
            }

            /* Update Mode bypass: holding Center button for 5 seconds bypasses VERSION mismatch */
            if (ftu_is_update_mode) {
                if (is_center_button_held()) {
                    uint64_t now_ms = monotonic_ms();
                    if (center_hold_start_ms == 0) {
                        center_hold_start_ms = now_ms;
                    } else if (now_ms - center_hold_start_ms >= 5000ULL) {
                        log_line("Update mode: Center button held for 5s; bypassing VERSION check.\n");
                        version_check_bypassed = 1;
                        remount_sdcard_after_usb();
                        sd_unmounted_for_usb = 0;
                        init_normal_boot_hardware();
                        if (is_usb_power_online()) {
                            setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                                             active_ext_dev[0] ? active_ext_dev : NULL,
                                             1);
                        }
                        char rb_link[256];
                        ssize_t rblen = readlink("/.rockbox", rb_link, sizeof(rb_link) - 1);
                        if (rblen <= 0 || strncmp(rb_link, "/mnt/sdcard/.rockbox", rblen) != 0) {
                            unlink("/.rockbox");
                            (void)!symlink("/mnt/sdcard/.rockbox", "/.rockbox");
                        }
                        rockbox_found = 1;
                        break;
                    }
                } else {
                    center_hold_start_ms = 0;
                }
            } else {
                center_hold_start_ms = 0;
            }

            /* Screen selection for FTU / Update mode:
             * - No SD card mounted: sdcard.raw
             * - Connected to PC (FTU or Update): start2.raw
             * - .system exists but VERSION mismatched (idle): update.raw
             * - .system missing (idle): start.raw */
            const char *missing_screen;
            if (!card_found || (!sd_unmounted_for_usb && !is_mounted("/mnt/sdcard"))) {
                missing_screen = "sdcard";
            } else if (usb_to_pc && !lun_ejected && !ftu_wait_unplug) {
                missing_screen = "start2";
            } else if (ftu_is_update_mode) {
                missing_screen = "update";
            } else {
                missing_screen = "start";
            }
            if (strcmp(last_screen, missing_screen) != 0) {
                if (strcmp(missing_screen, "start") == 0) {
                    log_line("First-time setup: displaying start.raw (USB enabled, non-iPod).\n");
                } else if (strcmp(missing_screen, "update") == 0) {
                    log_line("Update mode: .system/VERSION mismatch; displaying update.raw (USB enabled, non-iPod).\n");
                } else if (strcmp(missing_screen, "start2") == 0) {
                    log_line("FTU/Update mode: connected to PC; displaying start2.raw.\n");
                } else {
                    log_line("WARNING: Primary MicroSD card not mounted! Displaying sdcard.raw.\n");
                }
                display_screen(missing_screen);
                last_screen = missing_screen;
            }
            if (is_error_status_screen(last_screen) && error_screen_center_pressed())
                power_off_from_error_screen();
            usleep(200000);
        }

        /* Once issues are resolved, continue operation */
        log_line("Rockbox SD installation present. Continuing operation...\n");
        display_screen("boot");
        last_screen = "boot";

        /* Ensure default Videos and .system directories exist on MicroSD card */
        mkdir("/mnt/sdcard/.system", 0777);
        mkdir("/mnt/sdcard/Videos", 0777);

        /* Link all MicroSD user files/directories to root / for plugins */
        link_sdcard_to_root();

        /* Launch target application from MicroSD card */
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:/mnt/sdcard/.system/bin:/mnt/sdcard/.rockbox/bin:/mnt/sdcard/.meui/bin:/mnt/sdcard/.custom/bin", 1);
        setenv("LD_LIBRARY_PATH", "/mnt/sdcard/.meui/lib:/mnt/sdcard/.custom/lib:/mnt/sdcard/.system/lib:/mnt/sdcard/.rockbox/lib:/lib:/usr/lib", 1);
        setenv("HOME", "/mnt/sdcard", 1);
        setenv("TERM", "linux", 1);

        /* Hard guard: never launch any app (including ConfigApp) on missing .system or VERSION mismatch */
        if (!is_system_ready_to_boot()) {
            ensure_ftu_html_file(has_sdcard_rockbox() && !is_system_version_matched());
            setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                             active_ext_dev[0] ? active_ext_dev : NULL,
                             0);
            rockbox_found = 0;
            waited_for_rockbox = 1;
            continue;
        }

        const char *app_bin = get_sdcard_app_binary();
        if (!app_bin) {
            log_line("No launchable app binary found on MicroSD; returning to First-Time Setup.\n");
            ensure_ftu_html_file(0);
            setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                             active_ext_dev[0] ? active_ext_dev : NULL,
                             0);
            rockbox_found = 0;
            waited_for_rockbox = 1;
            continue;
        }

        /* Start Nugget Modules background daemon if present on MicroSD */
        if (access("/mnt/sdcard/.system/nugget-modd", X_OK) == 0 &&
            access("/tmp/nugget_modd.pid", F_OK) != 0) {
            pid_t mpid = fork();
            if (mpid == 0) {
                setsid();
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) {
                    dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
                    if (dn > 2) close(dn);
                }
                char *const m_argv[] = { "/mnt/sdcard/.system/nugget-modd", NULL };
                execv("/mnt/sdcard/.system/nugget-modd", m_argv);
                _exit(127);
            }
        }

        stop_boot_spinner();
        log_line("Launching application from the MicroSD card...\n");

        sigset_t chld_set, old_set;
        sigemptyset(&chld_set);
        sigaddset(&chld_set, SIGCHLD);
        sigprocmask(SIG_BLOCK, &chld_set, &old_set);

        pid_t rb_pid = fork();
        if (rb_pid == 0) {
            sigprocmask(SIG_SETMASK, &old_set, NULL);
            execl(app_bin, app_bin, NULL);
            _exit(127);
        }

        int crashed = 0;
        if (rb_pid > 0) {
            int status = 0;
            int low_batt_strikes = 0;
            int low_batt_triggered = 0;
            while (1) {
                pid_t wr = waitpid(rb_pid, &status, WNOHANG);
                if (wr == rb_pid || (wr < 0 && errno != EINTR))
                    break;
                int sleep_sec = 60;
                if (!is_charger_online()) {
                    int bp = read_battery_percent();
                    if (bp >= 0 && bp < 5) {
                        low_batt_strikes++;
                        sleep_sec = 5;
                        if (low_batt_strikes >= 2) {
                            low_batt_triggered = 1;
                            break;
                        }
                    } else {
                        low_batt_strikes = 0;
                        if (bp >= 0 && bp <= 15)
                            sleep_sec = 10;
                    }
                } else {
                    low_batt_strikes = 0;
                }
                struct timespec ts = { .tv_sec = sleep_sec, .tv_nsec = 0 };
                (void)sigtimedwait(&chld_set, NULL, &ts);
            }
            sigprocmask(SIG_SETMASK, &old_set, NULL);

            if (low_batt_triggered) {
                log_line("CRITICAL: Battery below 5%! Exiting all apps and entering low-battery idle...\n");
                kill(rb_pid, SIGTERM);
                for (int w = 0; w < 30; w++) {
                    if (waitpid(rb_pid, &status, WNOHANG) == rb_pid)
                        break;
                    usleep(100000);
                }
                if (kill(rb_pid, 0) == 0) {
                    kill(rb_pid, SIGKILL);
                    waitpid(rb_pid, &status, 0);
                }
                write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
                write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
                write_sysfs("/sys/class/rfkill/rfkill0/state", "0\n");
                write_sysfs("/sys/class/rfkill/rfkill1/state", "0\n");
                sync();

                if (run_low_battery_mode()) {
                    boost_cpu_for_boot();
                    enable_touch_keys();
                    display_screen("boot");
                    last_screen = "boot";
                    continue;
                }
                init_set_backlight_raw(0);
                sync();
                reboot(RB_POWER_OFF);
                while (1) sleep(1);
            }

            if (access("/tmp/configapp_switching", F_OK) == 0 ||
                access("/tmp/configapp_launch", F_OK) == 0) {
                unlink("/tmp/configapp_switching");
                FILE *lf = fopen("/tmp/configapp_launch", "r");
                if (lf) {
                    if (fgets(custom_app_override, sizeof(custom_app_override), lf)) {
                        size_t len = strlen(custom_app_override);
                        while (len > 0 && (custom_app_override[len - 1] == '\n' ||
                                           custom_app_override[len - 1] == '\r'))
                            custom_app_override[--len] = '\0';
                    }
                    fclose(lf);
                    unlink("/tmp/configapp_launch");
                }
                log_line("Software switch requested by ConfigApp; launching next app...\n");
                continue;
            }

            char crash_msg[128];
            if (WIFSIGNALED(status)) {
                crashed = 1;
                snprintf(crash_msg, sizeof(crash_msg), "CRITICAL: Rockbox crashed with signal %d!\n", WTERMSIG(status));
            } else if (WEXITSTATUS(status) != 0) {
                crashed = 1;
                snprintf(crash_msg, sizeof(crash_msg), "CRITICAL: Rockbox exited with status %d!\n", WEXITSTATUS(status));
            } else {
                log_line("Rockbox exited normally.\n");
            }
            if (crashed)
                log_line(crash_msg);
        } else {
            crashed = 1;
            log_line("CRITICAL: Failed to fork Rockbox process!\n");
        }

        /* Outside of Rockbox:
         * Drop CPU to powersave while idle in recovery, re-bind USB gadget (iPod/spoofing OFF) */
        apply_powersave_cpu();
        int recovery_allow_ipod = (!crashed && has_sdcard_rockbox());
        if (recovery_allow_ipod && is_ipod_usb_mode_enabled() && access("/bin/ipod_sync", X_OK) == 0) {
            (void)!system("/bin/ipod_sync init");
        }
        setup_usb_gadget(active_sd_dev[0] ? active_sd_dev : NULL,
                         active_ext_dev[0] ? active_ext_dev : NULL,
                         recovery_allow_ipod);
        int saw_usb_pc = 0;

        /* Recovery wait loop:
         * - If critical error & USB connected to PC: errconnect.png
         * - If plugged into PC outside Rockbox: connect.png
         * - If general error without PC: error.png
         * - If .rockbox missing: sdcard.raw
         * - When issues are resolved, seamlessly continue operation! */
        while (1) {
            int usb_to_pc = 0;
            if (access("/sys/class/android_usb/android0/state", F_OK) == 0) {
                if (is_usb_power_online()) {
                    int ufd = open("/sys/class/android_usb/android0/state", O_RDONLY);
                    if (ufd >= 0) {
                        char usb_state[32] = {0};
                        ssize_t rb = read(ufd, usb_state, sizeof(usb_state) - 1);
                        close(ufd);
                        if (rb > 0) {
                            usb_state[rb] = '\0';
                            if (strncmp(usb_state, "CONFIGURED", 10) == 0 ||
                                strncmp(usb_state, "CONNECTED", 9) == 0) {
                                usb_to_pc = 1;
                            }
                        }
                    }
                }
            } else {
                if (is_usb_power_online() && is_udc_attached())
                    usb_to_pc = 1;
            }

            int rb_avail = has_sdcard_rockbox();

            if (crashed) {
                if (usb_to_pc) {
                    if (strcmp(last_screen, "errconnect") != 0) {
                        display_screen("errconnect");
                        last_screen = "errconnect";
                    }
                } else {
                    if (strcmp(last_screen, "error") != 0) {
                        display_screen("error");
                        last_screen = "error";
                    }
                }
            } else if (usb_to_pc) {
                if (strcmp(last_screen, "connect") != 0) {
                    display_screen("connect");
                    last_screen = "connect";
                }
            } else if (!rb_avail) {
                if (strcmp(last_screen, "sdcard") != 0) {
                    display_screen("sdcard");
                    last_screen = "sdcard";
                }
            }

            if (usb_to_pc && !saw_usb_pc) {
                saw_usb_pc = 1;
                boost_cpu_for_boot();
            } else if (!usb_to_pc && saw_usb_pc) {
                apply_powersave_cpu();
            }

            /* If issues resolved and not currently connected to PC, continue operation! */
            if (rb_avail && !usb_to_pc && !crashed) {
                log_line("Issues resolved! Continuing operation...\n");
                write_sysfs("/sys/class/android_usb/android0/enable", "0\n");
                write_sysfs("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
                sync();
                write_sysfs("/proc/sys/vm/drop_caches", "3\n");
                if (!crashed && saw_usb_pc && is_ipod_usb_mode_enabled() && access("/bin/ipod_sync", X_OK) == 0) {
                    boost_cpu_for_boot();
                    (void)!system("/bin/ipod_sync post");
                }
                boost_cpu_for_boot();
                rockbox_found = 1;
                crashed = 0;
                sleep(1);
                break;
            }

            if (is_error_status_screen(last_screen) && error_screen_center_pressed())
                power_off_from_error_screen();

            sleep(2);
        }
    }

    return 0;
}
