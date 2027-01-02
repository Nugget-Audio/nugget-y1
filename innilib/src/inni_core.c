/***************************************************************************
 * liby1 - Core, Sysfs, Logging, Battery & Power Control
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "innilib.h"
#include "inni_backend.h"

static bool g_log_enabled = false;
static int  g_kmsg_fd = -1;
static int  g_dbg_fd = -1;

int inni_init(void)
{
    mkdir(INNI_SYSTEM_DIR, 0777);
    inni_fb_init();
    inni_backlight_set_percent(50);
    inni_input_set_touch_scanning(true);
    inni_input_init();
    return 0;
}

void inni_shutdown(void)
{
    inni_audio_close();
    inni_fm_power(false);
    inni_input_close();
    inni_fb_close();
    if (g_dbg_fd >= 0) {
        close(g_dbg_fd);
        g_dbg_fd = -1;
    }
    if (g_kmsg_fd >= 0) {
        close(g_kmsg_fd);
        g_kmsg_fd = -1;
    }
}

bool inni_sysfs_write(const char *path, const char *val)
{
    if (!path || !val)
        return false;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t len = strlen(val);
    ssize_t w = write(fd, val, len);
    close(fd);
    return (w == (ssize_t)len);
}

bool inni_sysfs_write_int(const char *path, int val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d\n", val);
    return inni_sysfs_write(path, buf);
}

bool inni_sysfs_read(const char *path, char *buf, size_t size)
{
    if (!path || !buf || size == 0)
        return false;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t r = read(fd, buf, size - 1);
    close(fd);
    if (r < 0)
        return false;
    buf[r] = '\0';
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) {
        buf[--r] = '\0';
    }
    return true;
}

bool inni_sysfs_read_int(const char *path, int *out_val)
{
    char buf[64];
    if (!inni_sysfs_read(path, buf, sizeof(buf)))
        return false;
    if (out_val)
        *out_val = atoi(buf);
    return true;
}

void inni_log_set_enabled(bool enabled)
{
    g_log_enabled = enabled;
    if (!enabled && g_dbg_fd >= 0) {
        close(g_dbg_fd);
        g_dbg_fd = -1;
    }
}

bool inni_log_is_enabled(void)
{
    return g_log_enabled;
}

void inni_log_raw(const char *msg, size_t len)
{
    if (!g_log_enabled) {
        if (g_dbg_fd >= 0) {
            close(g_dbg_fd);
            g_dbg_fd = -1;
        }
        return;
    }
    if (!msg || len == 0)
        return;

    (void)!write(1, msg, len);

    if (g_kmsg_fd < 0)
        g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (g_kmsg_fd >= 0)
        (void)!write(g_kmsg_fd, msg, len);

    if (g_dbg_fd < 0) {
        mkdir(INNI_SYSTEM_DIR, 0777);
        g_dbg_fd = open(INNI_DEBUG_LOG_PATH,
                        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    }
    if (g_dbg_fd >= 0) {
        if (write(g_dbg_fd, msg, len) < 0) {
            close(g_dbg_fd);
            g_dbg_fd = -1;
        }
    }
}

void inni_log(const char *msg)
{
    if (!g_log_enabled || !msg)
        return;
    inni_log_raw(msg, strlen(msg));
}

const char *inni_device_id(void)
{
    return inni_backend_get()->caps.id;
}

const char *inni_device_name(void)
{
    return inni_backend_get()->caps.name;
}

void inni_logf(const char *fmt, ...)
{
    if (!g_log_enabled || !fmt)
        return;

    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (len > 0) {
        if ((size_t)len >= sizeof(buf))
            len = (int)(sizeof(buf) - 1);
        inni_log_raw(buf, (size_t)len);
    }
}

/* Calibrated MT6323 25 C Li-Po OCV-to-SOC fallback (used if capacity sysfs is absent) */
static int inni_vbat_mv_to_pct(int mv)
{
    static const struct { int mv; int pct; } lut[] = {
        { 4100, 100 }, { 4079, 95 }, { 4032, 90 }, { 3981, 85 },
        { 3943, 80 },  { 3905, 75 }, { 3871, 70 }, { 3842, 65 },
        { 3820, 60 },  { 3806, 55 }, { 3779, 50 }, { 3755, 45 },
        { 3711, 40 },  { 3674, 35 }, { 3647, 30 }, { 3622, 25 },
        { 3590, 20 },  { 3557, 15 }, { 3514, 10 }, { 3471, 5 },
        { 3400, 0 },
    };
    if (mv >= lut[0].mv)
        return 100;
    for (size_t i = 0; i < sizeof(lut) / sizeof(lut[0]) - 1; i++) {
        if (mv >= lut[i + 1].mv) {
            int dv = lut[i].mv - lut[i + 1].mv;
            int dp = lut[i].pct - lut[i + 1].pct;
            return lut[i + 1].pct + ((mv - lut[i + 1].mv) * dp + dv / 2) / dv;
        }
    }
    return 0;
}

int inni_battery_percent(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    int level = -1;
    if (b->battery_dir) {
        snprintf(path, sizeof(path), "%s/capacity", b->battery_dir);
        if (inni_sysfs_read_int(path, &level))
            return level < 0 ? 0 : (level > 100 ? 100 : level);
    }
    if (inni_sysfs_read_int("/sys/class/power_supply/BAT0/capacity", &level))
        return level < 0 ? 0 : (level > 100 ? 100 : level);
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/capacity", &level))
        return level < 0 ? 0 : (level > 100 ? 100 : level);

    /* Fallback to calibrated voltage-to-SOC curve if kernel lacks capacity node */
    int mv = inni_battery_voltage_mv();
    if (mv > 0) {
        if (inni_battery_is_charging())
            mv -= 75;
        return inni_vbat_mv_to_pct(mv);
    }
    return 0;
}

int inni_battery_voltage_mv(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    int v = 0;
    if (b->battery_dir) {
        snprintf(path, sizeof(path), "%s/voltage_now", b->battery_dir);
        if (inni_sysfs_read_int(path, &v) && v > 0)
            return (v > 10000) ? (v / 1000) : v;
        snprintf(path, sizeof(path), "%s/batt_vol", b->battery_dir);
        if (inni_sysfs_read_int(path, &v) && v > 0)
            return (v > 10000) ? (v / 1000) : v;
    }
    /* Legacy MT6572 3.4 fallback */
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/batt_vol", &v) && v > 0)
        return (v > 10000) ? (v / 1000) : v;
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/voltage_now", &v) && v > 0)
        return (v > 10000) ? (v / 1000) : v;
    if (inni_sysfs_read_int("/sys/devices/platform/battery/ADC_BAT_SENSE", &v) && v > 0)
        return (v > 10000) ? (v / 1000) : v;
    return 0;
}

int inni_battery_current_ma(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    int cur = 0;
    if (b->battery_dir) {
        snprintf(path, sizeof(path), "%s/current_now", b->battery_dir);
        if (inni_sysfs_read_int(path, &cur))
            return (cur > 5000 || cur < -5000) ? (cur / 1000) : cur;
    }
    /* Legacy MT6572 fuel gauge nodes */
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/BatteryAverageCurrent", &cur)) {
        return (cur > 5000 || cur < -5000) ? (cur / 1000) : cur;
    }
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/batt_current", &cur)) {
        return (cur > 5000 || cur < -5000) ? (cur / 1000) : cur;
    }
    if (inni_sysfs_read_int("/sys/class/power_supply/battery/current_now", &cur)) {
        return (cur > 5000 || cur < -5000) ? (cur / 1000) : cur;
    }
    if (inni_sysfs_read_int("/sys/devices/platform/battery/FG_Battery_CurrentConsumption", &cur)) {
        /* MT6572 fuel gauge reports 0.1 mA units */
        return cur / 10;
    }
    return 0;
}

bool inni_battery_is_charging(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    char buf[32];
    if (b->battery_dir) {
        snprintf(path, sizeof(path), "%s/status", b->battery_dir);
        if (inni_sysfs_read(path, buf, sizeof(buf)))
            return strncmp(buf, "Charging", 8) == 0;
    }
    if (inni_sysfs_read("/sys/class/power_supply/BAT0/status", buf, sizeof(buf))) {
        return strncmp(buf, "Charging", 8) == 0;
    }
    if (inni_sysfs_read("/sys/class/power_supply/battery/status", buf, sizeof(buf))) {
        return strncmp(buf, "Charging", 8) == 0;
    }
    return false;
}

bool inni_power_usb_online(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    int present = 0;
    if (b->ac_power_dir) {
        snprintf(path, sizeof(path), "%s/online", b->ac_power_dir);
        if (inni_sysfs_read_int(path, &present) && present > 0)
            return true;
    }
    if (b->usb_power_dir) {
        snprintf(path, sizeof(path), "%s/online", b->usb_power_dir);
        if (inni_sysfs_read_int(path, &present) && present > 0)
            return true;
    }
    if (inni_sysfs_read_int("/sys/class/power_supply/ac/online", &present) && present > 0)
        return true;
    if (inni_sysfs_read_int("/sys/class/power_supply/usb/online", &present) && present > 0)
        return true;
    return false;
}

bool inni_power_usb_data_online(void)
{
    const struct inni_hal_backend *b = inni_backend_get();
    char path[128];
    int present = 0;
    if (b->usb_power_dir) {
        snprintf(path, sizeof(path), "%s/online", b->usb_power_dir);
        if (inni_sysfs_read_int(path, &present))
            return present > 0;
    }
    if (inni_sysfs_read_int("/sys/class/power_supply/usb/online", &present))
        return present > 0;

    /* Fallback only when power_supply/usb is absent: check active UDC state */
    DIR *ud = opendir("/sys/class/udc");
    if (ud) {
        struct dirent *de;
        char st[32];
        while ((de = readdir(ud)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            snprintf(path, sizeof(path), "/sys/class/udc/%s/state", de->d_name);
            if (inni_sysfs_read(path, st, sizeof(st)) &&
                (strncmp(st, "configured", 10) == 0 || strncmp(st, "addressed", 9) == 0)) {
                closedir(ud);
                return true;
            }
        }
        closedir(ud);
    }
    return false;
}

#define INNI_VIBRATOR_SYSFS "/sys/class/timed_output/vibrator/enable"
static int vib_fd = -1;
static pthread_mutex_t vib_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vib_cond = PTHREAD_COND_INITIALIZER;
static bool vib_thread_started = false;
static bool vib_stop_pending = false;
static struct timespec vib_stop_ts;

static const char *vib_get_sysfs_path(bool *is_led_out)
{
    const struct inni_hal_backend *b = inni_backend_get();
    if (b->vibrator_path && access(b->vibrator_path, W_OK) == 0) {
        if (is_led_out)
            *is_led_out = (strstr(b->vibrator_path, "/leds/") != NULL);
        return b->vibrator_path;
    }
    if (access("/sys/class/timed_output/vibrator/enable", W_OK) == 0) {
        if (is_led_out) *is_led_out = false;
        return "/sys/class/timed_output/vibrator/enable";
    }
    if (access("/sys/class/leds/vibrator/brightness", W_OK) == 0) {
        if (is_led_out) *is_led_out = true;
        return "/sys/class/leds/vibrator/brightness";
    }
    return NULL;
}

static int vib_ff_fd = -1;
static int vib_ff_id = -1;

static int vib_open_ff_haptic(void)
{
    if (vib_ff_fd >= 0)
        return vib_ff_fd;
    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        char name[64] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
            (strstr(name, "haptic") != NULL || strstr(name, "vibr") != NULL ||
             strstr(name, "Haptic") != NULL || strstr(name, "Vibr") != NULL)) {
            vib_ff_fd = fd;
            vib_ff_id = -1;
            return vib_ff_fd;
        }
        close(fd);
    }
    return -1;
}

bool inni_vibrate_available(void)
{
    if (vib_get_sysfs_path(NULL) != NULL)
        return true;
    return vib_open_ff_haptic() >= 0;
}

static void vib_write_ms(int ms)
{
    bool is_led = false;
    const char *vpath = vib_get_sysfs_path(&is_led);
    if (vpath) {
        if (vib_fd < 0)
            vib_fd = open(vpath, O_WRONLY | O_CLOEXEC);

        if (vib_fd >= 0) {
            char buf[16];
            int val = is_led ? (ms > 0 ? 1 : 0) : ms;
            int len = snprintf(buf, sizeof(buf), "%d\n", val);
            lseek(vib_fd, 0, SEEK_SET);
            ssize_t w = write(vib_fd, buf, (size_t)len);
            if (w < 0) {
                close(vib_fd);
                vib_fd = open(vpath, O_WRONLY | O_CLOEXEC);
                if (vib_fd >= 0)
                    (void)!write(vib_fd, buf, (size_t)len);
            }
            return;
        }
    }

    /* Nugget 6.18 EV_FF regulator-haptic (/dev/input/event*) */
    int fd = vib_open_ff_haptic();
    if (fd < 0)
        return;

    if (ms <= 0) {
        if (vib_ff_id >= 0) {
            struct input_event stop_ev;
            memset(&stop_ev, 0, sizeof(stop_ev));
            stop_ev.type = EV_FF;
            stop_ev.code = (uint16_t)vib_ff_id;
            stop_ev.value = 0;
            (void)!write(fd, &stop_ev, sizeof(stop_ev));
        }
        return;
    }

    struct ff_effect eff;
    memset(&eff, 0, sizeof(eff));
    eff.type = FF_RUMBLE;
    eff.id = (int16_t)vib_ff_id;
    eff.u.rumble.strong_magnitude = 0xffff;
    eff.u.rumble.weak_magnitude = 0xffff;
    eff.replay.length = (uint16_t)(ms > 1000 ? 1000 : ms);
    eff.replay.delay = 0;
    if (ioctl(fd, EVIOCSFF, &eff) == 0) {
        vib_ff_id = eff.id;
        struct input_event play_ev;
        memset(&play_ev, 0, sizeof(play_ev));
        play_ev.type = EV_FF;
        play_ev.code = (uint16_t)vib_ff_id;
        play_ev.value = 1;
        (void)!write(fd, &play_ev, sizeof(play_ev));
    }
}

static void *vib_timer_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&vib_mtx);
    while (1) {
        while (!vib_stop_pending)
            pthread_cond_wait(&vib_cond, &vib_mtx);

        struct timespec target = vib_stop_ts;
        int rc = pthread_cond_timedwait(&vib_cond, &vib_mtx, &target);
        if (rc == ETIMEDOUT && vib_stop_pending) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > vib_stop_ts.tv_sec ||
                (now.tv_sec == vib_stop_ts.tv_sec && now.tv_nsec >= vib_stop_ts.tv_nsec)) {
                vib_stop_pending = false;
                vib_write_ms(0);
            }
        }
    }
    return NULL;
}

void inni_vibrate(int ms)
{
    if (ms < 0) ms = 0;
    if (ms > 1000) ms = 1000;

    pthread_mutex_lock(&vib_mtx);
    if (ms == 0) {
        vib_stop_pending = false;
        vib_write_ms(0);
        pthread_cond_signal(&vib_cond);
        pthread_mutex_unlock(&vib_mtx);
        return;
    }

    if (!vib_thread_started) {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&vib_cond, &attr);
        pthread_condattr_destroy(&attr);

        pthread_t tid;
        if (pthread_create(&tid, NULL, vib_timer_thread, NULL) == 0) {
            pthread_detach(tid);
            vib_thread_started = true;
        }
    }

    vib_write_ms(ms);
    if (vib_thread_started) {
        clock_gettime(CLOCK_MONOTONIC, &vib_stop_ts);
        vib_stop_ts.tv_sec += ms / 1000;
        vib_stop_ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (vib_stop_ts.tv_nsec >= 1000000000L) {
            vib_stop_ts.tv_sec += 1;
            vib_stop_ts.tv_nsec -= 1000000000L;
        }
        vib_stop_pending = true;
        pthread_cond_signal(&vib_cond);
    }
    pthread_mutex_unlock(&vib_mtx);
}

void inni_sys_poweroff(void)
{
    inni_backlight_set_raw(0);
    inni_shutdown();
    sync();
    reboot(RB_POWER_OFF);
    (void)!system("/bin/busybox poweroff -f");
    (void)!system("/sbin/poweroff");
    while (1) {
        usleep(10000);
    }
}

void inni_sys_reboot(void)
{
    inni_backlight_set_raw(0);
    inni_shutdown();
    sync();
    reboot(RB_AUTOBOOT);
    (void)!system("/bin/busybox reboot -f");
    (void)!system("/sbin/reboot");
    while (1) {
        usleep(10000);
    }
}

