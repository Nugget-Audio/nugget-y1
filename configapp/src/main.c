#include "ui_gfx.h"
#include "cfg_registry.h"
#include "modules_ui.h"
#include "hangul_ime.h"
#include "lang.h"
#include "zmodem.h"
#include "innilib.h"
#include "simple_applet.h"

#include <dlfcn.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <strings.h>
#include <signal.h>
#include <termios.h>
#include <time.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>
#include <sys/klog.h>
#include <linux/rtc.h>
#include <linux/fb.h>

#define SETTINGS_CONF_PATH "/mnt/sdcard/.system/configapp/settings.conf"
#define SETTINGS_CONF_FALLBACK "/.system/configapp/settings.conf"

/* =========================================================================
 * Persistent Settings State
 * ========================================================================= */
static struct {
    int  lang;             /* 0 = English, 1 = Korean */
    int  dark_mode;        /* 0 = Light, 1 = Dark */
    int  brightness_pct;
    int  extra_dim_pct;
    int  night_shift_mode;      /* 0=Off, 1=On, 2=Auto */
    int  night_shift_intensity; /* 0..100% */
    int  night_shift_start;     /* 0..23 */
    int  night_shift_end;       /* 0..23 */
    int  invert_colors;         /* 0=Off, 1=On */
    int  color_filter;          /* 0=Off, 1=Gray, 2=Protan, 3=Deutan, 4=Tritan */
    int  color_overlay_mode;    /* 0=Off, 1=Red, 2=Amber, 3=Green, 4=Blue, 5=Sepia */
    int  color_overlay_opacity; /* 0..80% */
    int  sw_contrast;           /* 50..200% */
    int  sw_brightness;         /* -50..+50 */
    int  eco_mode;
    int  dynamic_refresh_rate; /* 0=Off, 1=On (60Hz active / 20Hz idle) */
    int  touch_scan;
    int  vibrate_ms;
    int  cpu_mode;
    int  dual_core;
    int  screen_off_clamp;
    int  usb_ipod_mode;
    int  usb_perf_tune;
    int  debug_log;
    int  bt_codec;
    int  screenshot;       /* 0 = Off (default), 1 = MENU + Play -> /Screenshots */
    int  smooth_wheel;     /* 0 = Off (default), 1 = On */
    int  wheel_touch_btn;  /* 0 = Off, 1 = Require capacitive touch for wheel buttons */
    int  wheel_speed;      /* 1..5 (default 3 = Normal) */
    int  wheel_accel;      /* 0..3 (default 2 = Medium) */
    int  wheel_inertia;    /* 0..3 (default 1 = Low) */
    int  fast_charge;      /* 0 = Off (450mA), 1 = On (800mA) */
    int  charge_limit;     /* 0 = Off, 80, 85, 90, 95 (%) */
    int  dynamic_max_mhz;  /* 299, 598, 806, 1001, 1209, 1300 */
    int  audio_dma_kb;     /* 32, 64, 128, 256 (32 forced in Transparency Mode) */
    int  speaker_enabled;  /* 0 = Off (default, support removed), 1 = On */
    int  speaker_volume_pct; /* 0..100 (%) separate external speaker volume */
    int  screen_timeout;   /* 0 = Off, 1 = 1 min (Center to wake) */
    int  keyclick_enabled; /* 0 = Off, 1 = On */
    int  keyclick_volume;  /* 10..100 (%) */
} g_cfg = {
    .lang             = 0,
    .dark_mode        = 0,
    .brightness_pct   = 65,
    .extra_dim_pct    = 0,
    .night_shift_mode = 0,
    .night_shift_intensity = 50,
    .night_shift_start = 22,
    .night_shift_end  = 7,
    .invert_colors    = 0,
    .color_filter     = 0,
    .color_overlay_mode = 0,
    .color_overlay_opacity = 25,
    .sw_contrast      = 100,
    .sw_brightness    = 0,
    .eco_mode         = 0,
    .dynamic_refresh_rate = 0,
    .touch_scan       = 1,
    .vibrate_ms       = 20,
    .cpu_mode         = INNI_CPU_MODE_DYNAMIC,
    .dual_core        = 1,
    .screen_off_clamp = 1,
    .usb_ipod_mode    = 0,
    .usb_perf_tune    = 1,
    .debug_log        = 0,
    .bt_codec         = INNI_BT_CODEC_AAC,
    .screenshot       = 0,
    .smooth_wheel     = 0,
    .wheel_touch_btn  = 0,
    .wheel_speed      = 3,
    .wheel_accel      = 2,
    .wheel_inertia    = 1,
    .fast_charge      = 0,
    .charge_limit     = 0,
    .dynamic_max_mhz  = 1001,
    .audio_dma_kb     = 64,
    .speaker_enabled  = 0,
    .speaker_volume_pct = 40,
    .screen_timeout   = 1,
    .keyclick_enabled = 0,
    .keyclick_volume  = 70
};

static bool g_should_exit = false;
static bool g_boot_mode = false;
static char g_toast_msg[96] = "";
static struct timespec g_toast_until = {0, 0};
static uint64_t g_toast_start_ms = 0;
static int g_toast_dur_ms = 1200;

/* Modal & slider animation state */
static float g_modal_anim = 0.0f;
static int   g_last_modal_kind = 0; /* 1=slider, 2=choice, 3=switch */
static const struct cfg_item *g_last_modal_item = NULL;
static float g_slider_anim_ratio = 0.0f;
static const struct cfg_item *g_slider_anim_item = NULL;
static uint64_t cfg_now_ms(void);

/* Editable Date/Time staging (synced from system/RTC) */
static int dt_year = 2026;
static int dt_month = 11;
static int dt_day = 22;
static int dt_hour12 = 12; /* 1..12 */
static int dt_minute = 0;
static int dt_ampm = 0;    /* 0 = AM, 1 = PM */
static bool dt_loaded = false;

static void show_toast(const char *msg, int ms)
{
    snprintf(g_toast_msg, sizeof(g_toast_msg), "%s", msg ? msg : "");
    g_toast_start_ms = cfg_now_ms();
    g_toast_dur_ms = ms > 0 ? ms : 1200;
    clock_gettime(CLOCK_MONOTONIC, &g_toast_until);
    g_toast_until.tv_sec += g_toast_dur_ms / 1000;
    g_toast_until.tv_nsec += (long)(g_toast_dur_ms % 1000) * 1000000L;
    if (g_toast_until.tv_nsec >= 1000000000L) {
        g_toast_until.tv_sec += 1;
        g_toast_until.tv_nsec -= 1000000000L;
    }
}

static bool toast_anim_active(void)
{
    if (!g_toast_msg[0]) return false;
    uint64_t el = cfg_now_ms() - g_toast_start_ms;
    return (el < 200ULL || (uint64_t)g_toast_dur_ms - el < 220ULL);
}

static bool toast_active(void)
{
    if (!g_toast_msg[0])
        return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > g_toast_until.tv_sec ||
        (now.tv_sec == g_toast_until.tv_sec && now.tv_nsec >= g_toast_until.tv_nsec)) {
        g_toast_msg[0] = '\0';
        return false;
    }
    return true;
}

static void save_settings_conf(void)
{
    mkdir("/mnt/sdcard/.system", 0777);
    mkdir("/mnt/sdcard/.system/configapp", 0777);
    FILE *f = fopen(SETTINGS_CONF_PATH, "w");
    if (!f)
        f = fopen(SETTINGS_CONF_FALLBACK, "w");
    if (!f)
        return;

    fprintf(f, "lang=%d\n", g_cfg.lang);
    fprintf(f, "dark_mode=%d\n", g_cfg.dark_mode);
    fprintf(f, "brightness_pct=%d\n", g_cfg.brightness_pct);
    fprintf(f, "extra_dim_pct=%d\n", g_cfg.extra_dim_pct);
    fprintf(f, "night_shift_mode=%d\n", g_cfg.night_shift_mode);
    fprintf(f, "night_shift_intensity=%d\n", g_cfg.night_shift_intensity);
    fprintf(f, "night_shift_start=%d\n", g_cfg.night_shift_start);
    fprintf(f, "night_shift_end=%d\n", g_cfg.night_shift_end);
    fprintf(f, "invert_colors=%d\n", g_cfg.invert_colors);
    fprintf(f, "color_filter=%d\n", g_cfg.color_filter);
    fprintf(f, "color_overlay_mode=%d\n", g_cfg.color_overlay_mode);
    fprintf(f, "color_overlay_opacity=%d\n", g_cfg.color_overlay_opacity);
    fprintf(f, "sw_contrast=%d\n", g_cfg.sw_contrast);
    fprintf(f, "sw_brightness=%d\n", g_cfg.sw_brightness);
    fprintf(f, "eco_mode=%d\n", g_cfg.eco_mode);
    fprintf(f, "dynamic_refresh_rate=%d\n", g_cfg.dynamic_refresh_rate);
    fprintf(f, "touch_scan=%d\n", g_cfg.touch_scan);
    fprintf(f, "vibrate_ms=%d\n", g_cfg.vibrate_ms);
    fprintf(f, "cpu_mode=%d\n", g_cfg.cpu_mode);
    fprintf(f, "dual_core=%d\n", g_cfg.dual_core);
    fprintf(f, "screen_off_clamp=%d\n", g_cfg.screen_off_clamp);
    fprintf(f, "usb_ipod_mode=%d\n", g_cfg.usb_ipod_mode);
    fprintf(f, "usb_perf_tune=%d\n", g_cfg.usb_perf_tune);
    fprintf(f, "debug_log=%d\n", g_cfg.debug_log);
    fprintf(f, "bt_codec=%d\n", g_cfg.bt_codec);
    fprintf(f, "screenshot=%d\n", g_cfg.screenshot);
    fprintf(f, "smooth_wheel=%d\n", g_cfg.smooth_wheel);
    fprintf(f, "wheel_touch_btn=%d\n", g_cfg.wheel_touch_btn);
    fprintf(f, "wheel_speed=%d\n", g_cfg.wheel_speed);
    fprintf(f, "wheel_accel=%d\n", g_cfg.wheel_accel);
    fprintf(f, "wheel_inertia=%d\n", g_cfg.wheel_inertia);
    fprintf(f, "fast_charge=%d\n", g_cfg.fast_charge);
    fprintf(f, "charge_limit=%d\n", g_cfg.charge_limit);
    fprintf(f, "dynamic_max_mhz=%d\n", g_cfg.dynamic_max_mhz);
    fprintf(f, "audio_dma_kb=%d\n", g_cfg.audio_dma_kb);
    fprintf(f, "speaker_enabled=%d\n", g_cfg.speaker_enabled);
    fprintf(f, "speaker_volume_pct=%d\n", g_cfg.speaker_volume_pct);
    fprintf(f, "screen_timeout=%d\n", g_cfg.screen_timeout);
    fprintf(f, "keyclick_enabled=%d\n", g_cfg.keyclick_enabled);
    fprintf(f, "keyclick_volume=%d\n", g_cfg.keyclick_volume);
    fclose(f);
    inni_wheel_reload_config();
}

static void apply_all_settings(void)
{
    gfx_set_dark_mode(g_cfg.dark_mode != 0);
    inni_backlight_set_percent(g_cfg.brightness_pct);
    inni_display_set_extra_dim(g_cfg.extra_dim_pct);
    inni_display_set_night_shift(g_cfg.night_shift_mode, g_cfg.night_shift_intensity,
                               g_cfg.night_shift_start, g_cfg.night_shift_end);
    inni_display_set_color_fx(g_cfg.invert_colors, g_cfg.color_filter,
                            g_cfg.color_overlay_mode, g_cfg.color_overlay_opacity,
                            g_cfg.sw_contrast, g_cfg.sw_brightness);
    if (g_cfg.eco_mode != 1)
        inni_fb_set_eco_mode(g_cfg.eco_mode == 2);
    inni_display_set_dynamic_refresh(g_cfg.dynamic_refresh_rate != 0);
    if (g_cfg.touch_scan != 1)
        inni_input_set_touch_scanning(g_cfg.touch_scan == 2);
    if (g_cfg.dual_core != 1)
        inni_cpu_set_dual_core(g_cfg.dual_core == 2);
    if (g_cfg.cpu_mode >= 0)
        inni_cpu_set_mode(g_cfg.cpu_mode);
    inni_cpu_set_dynamic_max_mhz(g_cfg.dynamic_max_mhz);
    inni_audio_set_dma_buffer_kb(g_cfg.audio_dma_kb);
    inni_audio_set_speaker_support_enabled(g_cfg.speaker_enabled != 0);
    inni_audio_set_speaker_volume_pct(g_cfg.speaker_volume_pct);
    inni_sfx_set_config(g_cfg.keyclick_enabled != 0, g_cfg.keyclick_volume);
    inni_power_set_fast_charge(g_cfg.fast_charge != 0);
    inni_power_set_charge_limit(g_cfg.charge_limit);
    if (g_cfg.usb_ipod_mode != 1)
        inni_usb_set_ipod_mode(g_cfg.usb_ipod_mode == 2);
    if (inni_usb_is_storage_attached())
        inni_usb_tune_performance(g_cfg.usb_perf_tune != 0);
    inni_log_set_enabled(g_cfg.debug_log != 0);
}

static void load_settings_conf(void)
{
    FILE *f = fopen(SETTINGS_CONF_PATH, "r");
    if (!f)
        f = fopen(SETTINGS_CONF_FALLBACK, "r");
    if (!f)
        return;

    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char key[64];
        int val = 0;
        if (sscanf(line, "%63[^=]=%d", key, &val) == 2) {
            if (strcmp(key, "lang") == 0) g_cfg.lang = (val == 1) ? 1 : 0;
            else if (strcmp(key, "dark_mode") == 0) g_cfg.dark_mode = val ? 1 : 0;
            else if (strcmp(key, "brightness_pct") == 0) g_cfg.brightness_pct = (val < 1) ? 1 : (val > 100 ? 100 : val);
            else if (strcmp(key, "extra_dim_pct") == 0) g_cfg.extra_dim_pct = (val < 0) ? 0 : (val > 80 ? 80 : val);
            else if (strcmp(key, "night_shift_mode") == 0) g_cfg.night_shift_mode = (val < 0) ? 0 : (val > 2 ? 2 : val);
            else if (strcmp(key, "night_shift_intensity") == 0) g_cfg.night_shift_intensity = (val < 0) ? 0 : (val > 100 ? 100 : val);
            else if (strcmp(key, "night_shift_start") == 0) g_cfg.night_shift_start = (val < 0) ? 0 : (val > 23 ? 23 : val);
            else if (strcmp(key, "night_shift_end") == 0) g_cfg.night_shift_end = (val < 0) ? 0 : (val > 23 ? 23 : val);
            else if (strcmp(key, "invert_colors") == 0) g_cfg.invert_colors = (val != 0) ? 1 : 0;
            else if (strcmp(key, "color_filter") == 0) g_cfg.color_filter = (val < 0) ? 0 : (val > 4 ? 4 : val);
            else if (strcmp(key, "color_overlay_mode") == 0) g_cfg.color_overlay_mode = (val < 0) ? 0 : (val > 5 ? 5 : val);
            else if (strcmp(key, "color_overlay_opacity") == 0) g_cfg.color_overlay_opacity = (val < 0) ? 0 : (val > 80 ? 80 : val);
            else if (strcmp(key, "sw_contrast") == 0) g_cfg.sw_contrast = (val < 50) ? 50 : (val > 200 ? 200 : val);
            else if (strcmp(key, "sw_brightness") == 0) g_cfg.sw_brightness = (val < -50) ? -50 : (val > 50 ? 50 : val);
            else if (strcmp(key, "eco_mode") == 0) g_cfg.eco_mode = val;
            else if (strcmp(key, "dynamic_refresh_rate") == 0) g_cfg.dynamic_refresh_rate = (val != 0) ? 1 : 0;
            else if (strcmp(key, "touch_scan") == 0) g_cfg.touch_scan = val;
            else if (strcmp(key, "vibrate_ms") == 0) g_cfg.vibrate_ms = val;
            else if (strcmp(key, "cpu_mode") == 0) g_cfg.cpu_mode = val;
            else if (strcmp(key, "dual_core") == 0) g_cfg.dual_core = val;
            else if (strcmp(key, "screen_off_clamp") == 0) g_cfg.screen_off_clamp = val;
            else if (strcmp(key, "usb_ipod_mode") == 0) g_cfg.usb_ipod_mode = val;
            else if (strcmp(key, "usb_perf_tune") == 0) g_cfg.usb_perf_tune = val;
            else if (strcmp(key, "debug_log") == 0) g_cfg.debug_log = val;
            else if (strcmp(key, "bt_codec") == 0) g_cfg.bt_codec = val;
            else if (strcmp(key, "screenshot") == 0) g_cfg.screenshot = val ? 1 : 0;
            else if (strcmp(key, "smooth_wheel") == 0) g_cfg.smooth_wheel = val ? 1 : 0;
            else if (strcmp(key, "wheel_touch_btn") == 0) g_cfg.wheel_touch_btn = val ? 1 : 0;
            else if (strcmp(key, "wheel_speed") == 0) g_cfg.wheel_speed = (val < 1) ? 1 : (val > 5 ? 5 : val);
            else if (strcmp(key, "keyclick_enabled") == 0) g_cfg.keyclick_enabled = val ? 1 : 0;
            else if (strcmp(key, "keyclick_volume") == 0) g_cfg.keyclick_volume = (val < 10) ? 10 : (val > 100 ? 100 : val);
            else if (strcmp(key, "wheel_accel") == 0) g_cfg.wheel_accel = (val < 0) ? 0 : (val > 3 ? 3 : val);
            else if (strcmp(key, "wheel_inertia") == 0) g_cfg.wheel_inertia = (val < 0) ? 0 : (val > 3 ? 3 : val);
            else if (strcmp(key, "fast_charge") == 0) g_cfg.fast_charge = val ? 1 : 0;
            else if (strcmp(key, "charge_limit") == 0) g_cfg.charge_limit = (val == 80 || val == 85 || val == 90 || val == 95) ? val : 0;
            else if (strcmp(key, "dynamic_max_mhz") == 0) g_cfg.dynamic_max_mhz = (val >= 299 && val <= 1300) ? val : 1001;
            else if (strcmp(key, "audio_dma_kb") == 0) g_cfg.audio_dma_kb = (val == 32 || val == 64 || val == 128 || val == 256) ? val : 64;
            else if (strcmp(key, "speaker_enabled") == 0) g_cfg.speaker_enabled = val ? 1 : 0;
            else if (strcmp(key, "speaker_volume_pct") == 0) g_cfg.speaker_volume_pct = (val < 0) ? 0 : (val > 100 ? 100 : val);
            else if (strcmp(key, "screen_timeout") == 0) g_cfg.screen_timeout = val ? 1 : 0;
        }
    }
    fclose(f);
    if (access("/mnt/sdcard/.system/enable_smooth_wheel", F_OK) == 0)
        g_cfg.smooth_wheel = 1;
    inni_wheel_reload_config();
}

/* =========================================================================
 * RTC & Date/Time Helpers
 * ========================================================================= */
static void load_datetime_from_sys(void)
{
    time_t now = (time_t)inni_rtc_get_time();
    struct tm *tm = localtime(&now);
    if (tm) {
        dt_year = tm->tm_year + 1900;
        dt_month = tm->tm_mon + 1;
        dt_day = tm->tm_mday;
        dt_ampm = (tm->tm_hour >= 12) ? 1 : 0;
        dt_hour12 = tm->tm_hour % 12;
        if (dt_hour12 == 0) dt_hour12 = 12;
        dt_minute = tm->tm_min;
    }
    dt_loaded = true;
}

static int days_in_month(int y, int m)
{
    static const int dm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 31;
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)))
        return 29;
    return dm[m - 1];
}

static void clamp_day(void)
{
    int md = days_in_month(dt_year, dt_month);
    if (dt_day > md) dt_day = md;
    if (dt_day < 1) dt_day = 1;
}

static void apply_datetime_to_rtc(void)
{
    int hour24 = (dt_hour12 % 12) + (dt_ampm ? 12 : 0);
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = dt_year - 1900;
    t.tm_mon = dt_month - 1;
    t.tm_mday = dt_day;
    t.tm_hour = hour24;
    t.tm_min = dt_minute;
    t.tm_sec = 0;
    t.tm_isdst = -1;

    time_t epoch = mktime(&t);
    if (epoch != (time_t)-1)
        inni_rtc_set_time((int64_t)epoch);
    show_toast(TR_ID(STR_DATE_TIME_SAVED_TO_RTC), 1400);
}

/* =========================================================================
 * Setting Callbacks (Extendible Registry)
 * ========================================================================= */
static void info_battery(char *buf, size_t len)
{
    char status[32] = "";
    const char *state = inni_battery_is_charging() ? TR_ID(STR_CHARGING) : TR_ID(STR_DISCHARGING);
    if (inni_sysfs_read("/sys/class/power_supply/battery/status", status, sizeof(status)) &&
        strncmp(status, "Full", 4) == 0)
        state = TR_ID(STR_FULL);
    snprintf(buf, len, "%d%% (%d mV, %s)",
             inni_battery_percent(), inni_battery_voltage_mv(), state);
}

static void info_current(char *buf, size_t len)
{
    snprintf(buf, len, "%d mA (USB: %s)",
             inni_battery_current_ma(),
             inni_power_usb_online() ? TR_ID(STR_ONLINE) : TR_ID(STR_OFFLINE));
}

static void info_cpu(char *buf, size_t len)
{
    snprintf(buf, len, "%d MHz (%s)",
             inni_cpu_get_freq_mhz(),
             inni_cpu_is_dual_core() ? TR_ID(STR_DUAL_CORE) : TR_ID(STR_SINGLE_CORE));
}

static void info_memory(char *buf, size_t len)
{
    FILE *f = fopen("/proc/meminfo", "r");
    long total_kb = 0, avail_kb = 0, free_kb = 0;
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "MemTotal: %ld kB", &total_kb) == 1) continue;
            if (sscanf(line, "MemAvailable: %ld kB", &avail_kb) == 1) continue;
            if (sscanf(line, "MemFree: %ld kB", &free_kb) == 1) continue;
        }
        fclose(f);
    }
    long free_mb = (avail_kb > 0 ? avail_kb : free_kb) / 1024;
    long total_mb = total_kb / 1024;
    snprintf(buf, len, "%ld MB / %ld MB", free_mb, total_mb);
}

static void info_storage(char *buf, size_t len)
{
    struct statvfs sv;
    if (statvfs("/mnt/sdcard", &sv) == 0) {
        unsigned long long free_mb = ((unsigned long long)sv.f_bavail * sv.f_frsize) >> 20;
        unsigned long long total_mb = ((unsigned long long)sv.f_blocks * sv.f_frsize) >> 20;
        snprintf(buf, len, "%llu.%llu / %llu.%llu GB",
                 free_mb >> 10, ((free_mb % 1024) * 10) >> 10,
                 total_mb >> 10, ((total_mb % 1024) * 10) >> 10);
    } else {
        snprintf(buf, len, "%s", TR_ID(STR_NOT_MOUNTED));
    }
}

static void info_kernel(char *buf, size_t len)
{
    struct utsname u;
    if (uname(&u) == 0)
        snprintf(buf, len, "%s (%s)", u.release, u.machine);
    else
        snprintf(buf, len, "Linux ARMv7");
}

static void info_uptime(char *buf, size_t len)
{
    FILE *f = fopen("/proc/uptime", "r");
    double up = 0.0;
    if (f) {
        if (fscanf(f, "%lf", &up) != 1)
            up = 0.0;
        fclose(f);
    }
    int sec = (int)up;
    snprintf(buf, len, "%dh %02dm %02ds", sec / 3600, (sec / 60) % 60, sec % 60);
}

static int get_dark_mode(void) { return g_cfg.dark_mode; }
static void set_dark_mode(int v)
{
    g_cfg.dark_mode = v ? 1 : 0;
    gfx_set_dark_mode(g_cfg.dark_mode != 0);
    save_settings_conf();
}

static int get_brightness(void) { return g_cfg.brightness_pct; }
static void set_brightness(int v)
{
    g_cfg.brightness_pct = v;
    inni_backlight_set_percent(v);
    save_settings_conf();
}

static int get_extra_dim(void) { return g_cfg.extra_dim_pct; }
static void set_extra_dim(int v)
{
    g_cfg.extra_dim_pct = (v < 0) ? 0 : (v > 80 ? 80 : v);
    inni_display_set_extra_dim(g_cfg.extra_dim_pct);
    save_settings_conf();
}

static int get_dyn_refresh(void) { return g_cfg.dynamic_refresh_rate; }
static void set_dyn_refresh(int v)
{
    g_cfg.dynamic_refresh_rate = (v != 0) ? 1 : 0;
    inni_display_set_dynamic_refresh(g_cfg.dynamic_refresh_rate != 0);
    save_settings_conf();
}

static int get_ns_mode(void) { return g_cfg.night_shift_mode; }
static void set_ns_mode(int v)
{
    g_cfg.night_shift_mode = (v < 0) ? 0 : (v > 2 ? 2 : v);
    inni_display_set_night_shift(g_cfg.night_shift_mode, g_cfg.night_shift_intensity,
                               g_cfg.night_shift_start, g_cfg.night_shift_end);
    save_settings_conf();
}

static int get_ns_intensity(void) { return g_cfg.night_shift_intensity; }
static void set_ns_intensity(int v)
{
    g_cfg.night_shift_intensity = (v < 0) ? 0 : (v > 100 ? 100 : v);
    inni_display_set_night_shift(g_cfg.night_shift_mode, g_cfg.night_shift_intensity,
                               g_cfg.night_shift_start, g_cfg.night_shift_end);
    save_settings_conf();
}

static int get_ns_start(void) { return g_cfg.night_shift_start; }
static void set_ns_start(int v)
{
    g_cfg.night_shift_start = (v < 0) ? 0 : (v > 23 ? 23 : v);
    inni_display_set_night_shift(g_cfg.night_shift_mode, g_cfg.night_shift_intensity,
                               g_cfg.night_shift_start, g_cfg.night_shift_end);
    save_settings_conf();
}

static int get_ns_end(void) { return g_cfg.night_shift_end; }
static void set_ns_end(int v)
{
    g_cfg.night_shift_end = (v < 0) ? 0 : (v > 23 ? 23 : v);
    inni_display_set_night_shift(g_cfg.night_shift_mode, g_cfg.night_shift_intensity,
                               g_cfg.night_shift_start, g_cfg.night_shift_end);
    save_settings_conf();
}

static void apply_color_fx(void)
{
    inni_display_set_color_fx(g_cfg.invert_colors, g_cfg.color_filter,
                            g_cfg.color_overlay_mode, g_cfg.color_overlay_opacity,
                            g_cfg.sw_contrast, g_cfg.sw_brightness);
    save_settings_conf();
}

static int  get_invert_colors(void) { return g_cfg.invert_colors; }
static void set_invert_colors(int v) { g_cfg.invert_colors = v ? 1 : 0; apply_color_fx(); }
static int  get_color_filter(void) { return g_cfg.color_filter; }
static void set_color_filter(int v) { g_cfg.color_filter = (v < 0 ? 0 : (v > 4 ? 4 : v)); apply_color_fx(); }
static int  get_overlay_mode(void) { return g_cfg.color_overlay_mode; }
static void set_overlay_mode(int v) { g_cfg.color_overlay_mode = (v < 0 ? 0 : (v > 5 ? 5 : v)); apply_color_fx(); }
static int  get_overlay_opacity(void) { return g_cfg.color_overlay_opacity; }
static void set_overlay_opacity(int v) { g_cfg.color_overlay_opacity = (v < 0 ? 0 : (v > 80 ? 80 : v)); apply_color_fx(); }
static int  get_sw_contrast(void) { return g_cfg.sw_contrast; }
static void set_sw_contrast(int v) { g_cfg.sw_contrast = (v < 50 ? 50 : (v > 200 ? 200 : v)); apply_color_fx(); }
static int  get_sw_brightness(void) { return g_cfg.sw_brightness; }
static void set_sw_brightness(int v) { g_cfg.sw_brightness = (v < -50 ? -50 : (v > 50 ? 50 : v)); apply_color_fx(); }

static int get_eco_mode(void) { return g_cfg.eco_mode; }
static void set_eco_mode(int v)
{
    g_cfg.eco_mode = (v < 0) ? 0 : (v > 2 ? 2 : v);
    save_settings_conf();
    if (g_cfg.eco_mode != 1)
        inni_fb_set_eco_mode(g_cfg.eco_mode == 2);
    inni_display_set_dynamic_refresh(g_cfg.dynamic_refresh_rate != 0);
}

static int get_touch_scan(void) { return g_cfg.touch_scan; }
static void set_touch_scan(int v)
{
    g_cfg.touch_scan = (v < 0) ? 0 : (v > 2 ? 2 : v);
    save_settings_conf();
    if (g_cfg.touch_scan != 1)
        inni_input_set_touch_scanning(g_cfg.touch_scan == 2);
}

static int get_vibrate_ms(void) { return g_cfg.vibrate_ms; }
static void set_vibrate_ms(int v)
{
    g_cfg.vibrate_ms = v;
    inni_vibrate(v);
    save_settings_conf();
}

static void act_vibrate_test(void)
{
    inni_vibrate(g_cfg.vibrate_ms);
    show_toast(TR_ID(STR_HAPTIC_PULSE_SENT), 1000);
}

static const char *const wheel_speed_choices[] = { "Very Slow", "Slow", "Normal", "Fast", "Very Fast" };
static const char *const wheel_speed_choices_ko[] = { "매우 느림", "느림", "보통", "빠름", "매우 빠름" };
static const char *const wheel_level_choices[] = { "Off", "Low", "Medium", "High" };
static const char *const wheel_level_choices_ko[] = { "끔", "약함", "중간", "강함" };

static int get_smooth_wheel(void) { return g_cfg.smooth_wheel; }
static void set_smooth_wheel(int v)
{
    g_cfg.smooth_wheel = v ? 1 : 0;
    mkdir("/mnt/sdcard/.system", 0777);
    if (g_cfg.smooth_wheel) {
        FILE *f = fopen("/mnt/sdcard/.system/enable_smooth_wheel", "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
        if (access("/proc/y1_wheel_pads", F_OK) != 0) {
            if (access("/lib/modules/nugget_wheel_fw.ko", F_OK) == 0) {
                (void)!system("insmod /lib/modules/nugget_wheel_fw.ko op=apply");
                usleep(120000);
            }
            if (access("/lib/modules/nugget_wheel_pads.ko", F_OK) == 0)
                (void)!system("insmod /lib/modules/nugget_wheel_pads.ko");
        }
        save_settings_conf();
        if (inni_wheel_pads_available()) {
            inni_wheel_pads_set_enabled(true);
            show_toast(TR("Smooth Clickwheel enabled", "부드러운 클릭휠 활성화됨"), 1400);
        } else {
            show_toast(TR("Saved (reboot to apply)", "저장됨 (재부팅 시 적용)"), 1400);
        }
    } else {
        unlink("/mnt/sdcard/.system/enable_smooth_wheel");
        inni_wheel_pads_set_enabled(false);
        save_settings_conf();
        show_toast(TR("Smooth Clickwheel disabled", "부드러운 클릭휠 비활성화됨"), 1200);
    }
}

static int get_wheel_touch_btn(void) { return g_cfg.wheel_touch_btn; }
static void set_wheel_touch_btn(int v)
{
    g_cfg.wheel_touch_btn = v ? 1 : 0;
    save_settings_conf();
}

static int get_wheel_speed(void) { return g_cfg.wheel_speed - 1; }
static void set_wheel_speed(int v)
{
    g_cfg.wheel_speed = (v < 0) ? 1 : (v > 4 ? 5 : v + 1);
    save_settings_conf();
}

static int get_wheel_accel(void) { return g_cfg.wheel_accel; }
static void set_wheel_accel(int v)
{
    g_cfg.wheel_accel = (v < 0) ? 0 : (v > 3 ? 3 : v);
    save_settings_conf();
}

static int get_wheel_inertia(void) { return g_cfg.wheel_inertia; }
static void set_wheel_inertia(int v)
{
    g_cfg.wheel_inertia = (v < 0) ? 0 : (v > 3 ? 3 : v);
    save_settings_conf();
}

#define CFG_WP_MAX 4096
struct cfg_wp_entry {
    char name[128];
    char path[384];
    bool is_dir;
    bool is_clear;
};
static bool                 g_wp_open = false;
static int                  g_picker_mode = 0; /* 0 = Wallpaper, 1 = Font, 2 = Boot Screen */
static char                 g_wp_dir[256] = "/mnt/sdcard";
static struct cfg_wp_entry *g_wp_items = NULL;
static int                  g_wp_count = 0;
static int                  g_wp_cap = 0;
static int                  g_wp_sel = 0;
static int                  g_wp_scroll = 0;
static float                g_wp_scroll_anim = 0.0f;

static struct cfg_wp_entry *cfg_wp_push(void)
{
    if (g_wp_count >= CFG_WP_MAX) return NULL;
    if (g_wp_count >= g_wp_cap) {
        int nc = g_wp_cap > 0 ? g_wp_cap * 2 : 64;
        if (nc > CFG_WP_MAX) nc = CFG_WP_MAX;
        struct cfg_wp_entry *ni = realloc(g_wp_items, sizeof(*ni) * (size_t)nc);
        if (!ni) return NULL;
        g_wp_items = ni;
        g_wp_cap = nc;
    }
    struct cfg_wp_entry *e = &g_wp_items[g_wp_count++];
    memset(e, 0, sizeof(*e));
    return e;
}

static int                 g_cached_cpu_mhz = 390;
static int                 g_cached_bat_pct = 100;
static bool                g_cached_bat_chg = false;

#define CFG_MAX_ITEM_PILLS 24
struct cfg_item_pill {
    int      scope;
    int      idx;
    float    cur;
    float    start;
    float    target;
    uint64_t start_ms;
    bool     active;
    bool     valid;
};
static struct cfg_item_pill g_item_pills[CFG_MAX_ITEM_PILLS];
static int g_item_pill_next = 0;

static void cfg_item_pill_clear_scope(int scope)
{
    for (int i = 0; i < CFG_MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].scope == scope)
            g_item_pills[i].valid = false;
    }
}

static float cfg_item_pill_get(int scope, int idx, bool sel, uint64_t tnow)
{
    float want = sel ? 1.0f : 0.0f;
    struct cfg_item_pill *a = NULL;
    for (int i = 0; i < CFG_MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].scope == scope && g_item_pills[i].idx == idx) {
            a = &g_item_pills[i];
            break;
        }
    }
    if (!a) {
        a = &g_item_pills[g_item_pill_next];
        g_item_pill_next = (g_item_pill_next + 1) % CFG_MAX_ITEM_PILLS;
        a->scope = scope;
        a->idx = idx;
        a->cur = want;
        a->start = want;
        a->target = want;
        a->active = false;
        a->valid = true;
        return a->cur;
    }
    if (a->target != want) {
        a->start = a->cur;
        a->target = want;
        a->start_ms = tnow;
        a->active = true;
    }
    return a->cur;
}

static bool cfg_item_pill_update_all(uint64_t tnow)
{
    bool any = false;
    for (int i = 0; i < CFG_MAX_ITEM_PILLS; i++) {
        struct cfg_item_pill *a = &g_item_pills[i];
        if (!a->valid || !a->active) continue;
        uint64_t el = (tnow >= a->start_ms) ? (tnow - a->start_ms) : 0;
        if (el >= 400) {
            a->cur = a->target;
            a->active = false;
            any = true;
        } else {
            float t = (float)el / 400.0f;
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv;
            a->cur = a->start + (a->target - a->start) * ease;
            any = true;
        }
    }
    return any;
}

static bool cfg_item_pill_any_active(void)
{
    for (int i = 0; i < CFG_MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].active) return true;
    }
    return false;
}

#define CFG_MAX_SW_ANIMS 16
struct cfg_sw_anim {
    int      page;
    int      idx;
    float    cur;
    float    start;
    float    target;
    uint64_t start_ms;
    bool     active;
    bool     valid;
};
static struct cfg_sw_anim g_sw_anims[CFG_MAX_SW_ANIMS];
static int g_sw_anim_next = 0;

static float cfg_sw_get(int page, int idx, float want, uint64_t tnow)
{
    struct cfg_sw_anim *sw = NULL;
    for (int i = 0; i < CFG_MAX_SW_ANIMS; i++) {
        if (g_sw_anims[i].valid && g_sw_anims[i].page == page && g_sw_anims[i].idx == idx) {
            sw = &g_sw_anims[i];
            break;
        }
    }
    if (!sw) {
        sw = &g_sw_anims[g_sw_anim_next];
        g_sw_anim_next = (g_sw_anim_next + 1) % CFG_MAX_SW_ANIMS;
        sw->page = page;
        sw->idx = idx;
        sw->cur = want;
        sw->start = want;
        sw->target = want;
        sw->active = false;
        sw->valid = true;
        return sw->cur;
    }
    if (sw->target != want) {
        sw->start = sw->cur;
        sw->target = want;
        sw->start_ms = tnow;
        sw->active = true;
    }
    return sw->cur;
}

static bool cfg_sw_update_all(uint64_t tnow)
{
    bool any = false;
    for (int i = 0; i < CFG_MAX_SW_ANIMS; i++) {
        struct cfg_sw_anim *sw = &g_sw_anims[i];
        if (!sw->valid || !sw->active) continue;
        uint64_t el = (tnow >= sw->start_ms) ? (tnow - sw->start_ms) : 0;
        if (el >= 260) {
            sw->cur = sw->target;
            sw->active = false;
            any = true;
        } else {
            float t = (float)el / 260.0f;
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv;
            sw->cur = sw->start + (sw->target - sw->start) * ease;
            any = true;
        }
    }
    return any;
}

static bool cfg_sw_any_active(void)
{
    for (int i = 0; i < CFG_MAX_SW_ANIMS; i++) {
        if (g_sw_anims[i].valid && g_sw_anims[i].active) return true;
    }
    return false;
}

static uint32_t cfg_lerp_argb(uint32_t c0, uint32_t c1, float t)
{
    if (t <= 0.0f) return c0;
    if (t >= 1.0f) return c1;
    uint32_t a0 = (c0 >> 24) & 0xFF, r0 = (c0 >> 16) & 0xFF, g0 = (c0 >> 8) & 0xFF, b0 = c0 & 0xFF;
    uint32_t a1 = (c1 >> 24) & 0xFF, r1 = (c1 >> 16) & 0xFF, g1 = (c1 >> 8) & 0xFF, b1 = c1 & 0xFF;
    uint32_t a = (uint32_t)((float)a0 + ((float)a1 - (float)a0) * t + 0.5f);
    uint32_t r = (uint32_t)((float)r0 + ((float)r1 - (float)r0) * t + 0.5f);
    uint32_t g = (uint32_t)((float)g0 + ((float)g1 - (float)g0) * t + 0.5f);
    uint32_t b = (uint32_t)((float)b0 + ((float)b1 - (float)b0) * t + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static bool cfg_has_image_ext(const char *name)
{
    size_t n = strlen(name);
    if (n >= 4 && (strcasecmp(name + n - 4, ".png") == 0 || strcasecmp(name + n - 4, ".jpg") == 0))
        return true;
    if (n >= 5 && strcasecmp(name + n - 5, ".jpeg") == 0)
        return true;
    return false;
}

static bool cfg_has_font_ext(const char *name)
{
    size_t n = strlen(name);
    if (n >= 4 && (strcasecmp(name + n - 4, ".ttf") == 0 || strcasecmp(name + n - 4, ".otf") == 0))
        return true;
    return false;
}

static int cfg_cmp_wp(const void *a, const void *b)
{
    const struct cfg_wp_entry *ea = (const struct cfg_wp_entry *)a;
    const struct cfg_wp_entry *eb = (const struct cfg_wp_entry *)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void cfg_scan_wp_dir(const char *dir)
{
    snprintf(g_wp_dir, sizeof(g_wp_dir), "%s", dir);
    g_wp_count = 0;
    if (g_picker_mode == 0 && gfx_has_wallpaper()) {
        struct cfg_wp_entry *e = cfg_wp_push();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s", TR_ID(STR_CLEAR_WALLPAPER));
            e->is_clear = true;
        }
    } else if (g_picker_mode == 1 && gfx_has_custom_font()) {
        struct cfg_wp_entry *e = cfg_wp_push();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s", TR_ID(STR_RESET_DEFAULT_FONT));
            e->is_clear = true;
        }
    } else if (g_picker_mode == 2 && gfx_has_boot_screen()) {
        struct cfg_wp_entry *e = cfg_wp_push();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s",
                     g_cfg.lang ? "기본 부팅 화면 복원" : "Reset Default Boot Screen");
            e->is_clear = true;
        }
    }
    if (strcmp(g_wp_dir, "/mnt/sdcard") != 0) {
        struct cfg_wp_entry *e = cfg_wp_push();
        if (e) {
            snprintf(e->name, sizeof(e->name), "..");
            snprintf(e->path, sizeof(e->path), "%s", g_wp_dir);
            char *sl = strrchr(e->path, '/');
            if (sl && sl != e->path) *sl = '\0';
            else snprintf(e->path, sizeof(e->path), "/mnt/sdcard");
            e->is_dir = true;
        }
    }
    int sort_start = g_wp_count;
    DIR *d = opendir(g_wp_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && g_wp_count < CFG_WP_MAX) {
        if (de->d_name[0] == '.') continue;
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", g_wp_dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        bool match = (g_picker_mode == 1) ? cfg_has_font_ext(de->d_name) : cfg_has_image_ext(de->d_name);
        if (S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && match)) {
            struct cfg_wp_entry *e = cfg_wp_push();
            if (!e) break;
            snprintf(e->name, sizeof(e->name), "%.127s", de->d_name);
            snprintf(e->path, sizeof(e->path), "%.383s", full);
            e->is_dir = S_ISDIR(st.st_mode);
        }
    }
    closedir(d);
    if (g_wp_count - sort_start > 1)
        qsort(&g_wp_items[sort_start], (size_t)(g_wp_count - sort_start), sizeof(struct cfg_wp_entry), cfg_cmp_wp);
    g_wp_sel = 0; g_wp_scroll = 0; g_wp_scroll_anim = 0.0f;
    cfg_item_pill_clear_scope(100);
}

static void act_open_wallpaper(void)
{
    g_picker_mode = 0;
    cfg_scan_wp_dir("/mnt/sdcard");
    g_wp_open = true;
}

static void act_open_boot_screen(void)
{
    g_picker_mode = 2;
    cfg_scan_wp_dir("/mnt/sdcard");
    g_wp_open = true;
}

static void act_open_font(void)
{
    g_picker_mode = 1;
    cfg_scan_wp_dir("/mnt/sdcard");
    g_wp_open = true;
}

static int get_cpu_mode(void)
{
    int idx = g_cfg.cpu_mode;
    return (idx < 0 || idx > 4) ? 0 : idx;
}
static void set_cpu_mode(int v)
{
    g_cfg.cpu_mode = (v < 0) ? 0 : ((v > 4) ? 4 : v);
    save_settings_conf();
    inni_cpu_set_mode(g_cfg.cpu_mode);
    inni_cpu_set_dynamic_max_mhz(g_cfg.dynamic_max_mhz);
    inni_audio_set_dma_buffer_kb(g_cfg.audio_dma_kb);
    inni_audio_set_speaker_support_enabled(g_cfg.speaker_enabled != 0);
    inni_audio_set_speaker_volume_pct(g_cfg.speaker_volume_pct);
    inni_sfx_set_config(g_cfg.keyclick_enabled != 0, g_cfg.keyclick_volume);
    inni_power_set_fast_charge(g_cfg.fast_charge != 0);
    inni_power_set_charge_limit(g_cfg.charge_limit);
}

static int get_dual_core(void) { return g_cfg.dual_core; }
static void set_dual_core(int v)
{
    g_cfg.dual_core = (v < 0) ? 0 : (v > 2 ? 2 : v);
    save_settings_conf();
    if (g_cfg.dual_core != 1)
        inni_cpu_set_dual_core(g_cfg.dual_core == 2);
}

static int get_screen_clamp(void) { return g_cfg.screen_off_clamp; }
static void set_screen_clamp(int v)
{
    g_cfg.screen_off_clamp = (v < 0) ? 0 : (v > 2 ? 2 : v);
    save_settings_conf();
    if (g_cfg.screen_off_clamp != 1)
        inni_cpu_set_screen_off_clamp(g_cfg.screen_off_clamp == 2);
}

static int get_dt_year(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_year; }
static void set_dt_year(int v) { dt_year = v; clamp_day(); }

static int get_dt_month(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_month; }
static void set_dt_month(int v) { dt_month = v; clamp_day(); }

static int get_dt_day(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_day; }
static void set_dt_day(int v) { dt_day = v; clamp_day(); }

static int get_dt_hour12(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_hour12; }
static void set_dt_hour12(int v) { dt_hour12 = v; }

static int get_dt_minute(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_minute; }
static void set_dt_minute(int v) { dt_minute = v; }

static int get_dt_ampm(void) { if (!dt_loaded) load_datetime_from_sys(); return dt_ampm; }
static void set_dt_ampm(int v) { dt_ampm = v ? 1 : 0; }

static void info_dt_preview(char *buf, size_t len)
{
    if (!dt_loaded) load_datetime_from_sys();
    if (g_cfg.lang == 1) {
        snprintf(buf, len, "%04d-%02d-%02d %s %d:%02d",
                 dt_year, dt_month, dt_day,
                 ampm_choices_ko[dt_ampm ? 1 : 0], dt_hour12, dt_minute);
    } else {
        snprintf(buf, len, "%04d-%02d-%02d %d:%02d %s",
                 dt_year, dt_month, dt_day,
                 dt_hour12, dt_minute, dt_ampm ? "PM" : "AM");
    }
}

static int get_usb_ipod(void) { return g_cfg.usb_ipod_mode; }
static void set_usb_ipod(int v)
{
    g_cfg.usb_ipod_mode = (v < 0) ? 0 : (v > 2 ? 2 : v);
    save_settings_conf();
    if (g_cfg.usb_ipod_mode != 1)
        inni_usb_set_ipod_mode(g_cfg.usb_ipod_mode == 2);
}

static int get_usb_perf(void) { return g_cfg.usb_perf_tune; }
static void set_usb_perf(int v)
{
    g_cfg.usb_perf_tune = v ? 1 : 0;
    if (inni_usb_is_storage_attached())
        inni_usb_tune_performance(g_cfg.usb_perf_tune != 0);
    save_settings_conf();
}

static int get_usb_ums(void) { return inni_usb_is_storage_attached() ? 1 : 0; }
static void set_usb_ums(int v)
{
    if (v) {
        if (inni_usb_attach_mass_storage())
            show_toast(TR_ID(STR_USB_STORAGE_ATTACHED), 1400);
        else
            show_toast(TR_ID(STR_USB_ATTACH_FAILED), 1400);
    } else {
        inni_usb_detach_mass_storage();
        show_toast(TR_ID(STR_USB_STORAGE_DETACHED), 1400);
    }
}

static void act_sync_disks(void)
{
    sync();
    show_toast(TR_ID(STR_FILESYSTEMS_SYNCED), 1200);
}

static void act_drop_caches(void)
{
    sync();
    inni_sysfs_write("/proc/sys/vm/drop_caches", "3\n");
    show_toast(TR_ID(STR_PAGE_CACHE_CLEARED), 1200);
}

static int get_lang(void) { return g_cfg.lang; }
static void set_lang(int v)
{
    g_cfg.lang = (v == 1) ? 1 : 0;
    save_settings_conf();
    show_toast(TR_ID(STR_LANG_CHANGED), 1000);
}

static int get_debug_log(void) { return g_cfg.debug_log; }
static void set_debug_log(int v)
{
    g_cfg.debug_log = v ? 1 : 0;
    inni_log_set_enabled(g_cfg.debug_log != 0);
    save_settings_conf();
}

static int get_screenshot(void) { return g_cfg.screenshot; }
static void set_screenshot(int v)
{
    g_cfg.screenshot = v ? 1 : 0;
    save_settings_conf();
    show_toast(g_cfg.screenshot ? TR_ID(STR_SCREENSHOT_ON_MENU_PLAY)
                                : TR_ID(STR_SCREENSHOT_OFF), 1400);
}

static void act_clear_log(void)
{
    unlink(INNI_DEBUG_LOG_PATH);
    show_toast(TR_ID(STR_DEBUG_LOG_CLEARED), 1200);
}

static char g_bt_ext_owner[64] = "";
static char g_wifi_ext_owner[64] = "";

static int get_bt_enabled(void) { return inni_bt_is_enabled() ? 1 : 0; }
static void set_bt_enabled(int v)
{
    inni_bt_set_enabled(v != 0);
    show_toast(v ? TR_ID(STR_BLUETOOTH_ENABLED) : TR_ID(STR_BLUETOOTH_DISABLED), 1200);
}

static int get_bt_receiver(void) { return inni_bt_is_receiver_mode() ? 1 : 0; }
static void set_bt_receiver(int v)
{
    inni_bt_set_receiver_mode(v != 0);
    show_toast(v ? TR_ID(STR_BT_RECEIVER_MODE_ON)
                 : TR_ID(STR_BT_RECEIVER_MODE_OFF), 1200);
}

static int get_bt_codec(void) { return g_cfg.bt_codec; }
static void set_bt_codec(int v)
{
    g_cfg.bt_codec = v;
    inni_bt_set_active_device_codec(v);
    save_settings_conf();
}

static void act_bt_scan(void)
{
    inni_bt_start_scan();
    inni_bt_ble_start_scan();
    show_toast(TR_ID(STR_SCANNING_FOR_BLUETOOTH_DEVICES), 1500);
}

static void act_bt_disconnect(void)
{
    inni_bt_disconnect();
    show_toast(TR_ID(STR_DISCONNECTED), 1200);
}

static void info_bt_status(char *buf, size_t len)
{
    if (g_bt_ext_owner[0])
        snprintf(buf, len, TR("Controlled by %s", "%s에서 제어 중"), g_bt_ext_owner);
    else {
        int cnt = inni_bt_get_connected_count();
        if (cnt > 1)
            snprintf(buf, len, "%s (+%d)", inni_bt_get_status_str(), cnt - 1);
        else
            snprintf(buf, len, "%s", inni_bt_get_status_str());
    }
}

static void act_return_bootmenu(void) { g_should_exit = true; }
static void act_reboot(void) { save_settings_conf(); inni_sys_reboot(); }
static void act_poweroff(void) { save_settings_conf(); inni_sys_poweroff(); }

static void scan_launch_apps(void);
static void rebuild_default_boot_choices(void);

#define MAX_BOOT_CHOICES 25
static char        g_boot_choice_names[MAX_BOOT_CHOICES][64];
static char        g_boot_choice_names_ko[MAX_BOOT_CHOICES][64];
static char        g_boot_choice_vals[MAX_BOOT_CHOICES][256];
static char        g_boot_choice_ids[MAX_BOOT_CHOICES][64];
static const char *g_boot_choice_ptrs[MAX_BOOT_CHOICES];
static const char *g_boot_choice_ptrs_ko[MAX_BOOT_CHOICES];
static int         g_boot_choice_count = 0;

static int get_default_player(void)
{
    if (g_boot_choice_count == 0)
        scan_launch_apps();
    if (g_boot_choice_count == 0)
        rebuild_default_boot_choices();

    FILE *f = fopen("/mnt/sdcard/.system/default_player", "r");
    if (!f) return 0; /* Default to ConfigApp (index 0) */
    char buf[256] = "";
    if (fgets(buf, sizeof(buf), f)) {
        for (char *p = buf; *p; p++) {
            if (*p == '\r' || *p == '\n') { *p = '\0'; break; }
        }
        int len = (int)strlen(buf);
        while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t'))
            buf[--len] = '\0';
    }
    fclose(f);
    if (!buf[0]) return 0;

    for (int i = 0; i < g_boot_choice_count; i++) {
        if (strcmp(buf, g_boot_choice_vals[i]) == 0 ||
            strcasecmp(buf, g_boot_choice_ids[i]) == 0 ||
            strcasecmp(buf, g_boot_choice_names[i]) == 0)
            return i;
    }
    return 0;
}

static void set_default_player(int v)
{
    if (g_boot_choice_count == 0)
        scan_launch_apps();
    if (g_boot_choice_count == 0)
        rebuild_default_boot_choices();
    if (v < 0 || v >= g_boot_choice_count)
        v = 0;

    mkdir("/mnt/sdcard/.system", 0777);
    FILE *f = fopen("/mnt/sdcard/.system/default_player", "w");
    if (f) {
        fprintf(f, "%s\n", g_boot_choice_vals[v]);
        fclose(f);
        sync();
    }
    char msg[96];
    const char *label = (g_cfg.lang == 1) ? g_boot_choice_names_ko[v] : g_boot_choice_names[v];
    snprintf(msg, sizeof(msg), TR("Default boot: %s", "기본 부팅 앱: %s"), label);
    show_toast(msg, 1200);
}

static void act_reset_settings(void)
{
    unlink(SETTINGS_CONF_PATH);
    unlink(SETTINGS_CONF_FALLBACK);
    g_cfg.lang = 0;
    g_cfg.dark_mode = 0;
    g_cfg.brightness_pct = 65;
    g_cfg.eco_mode = 1;
    g_cfg.touch_scan = 1;
    g_cfg.vibrate_ms = 20;
    g_cfg.cpu_mode = -1;
    g_cfg.dual_core = 1;
    g_cfg.screen_off_clamp = 1;
    g_cfg.usb_ipod_mode = 1;
    g_cfg.usb_perf_tune = 1;
    g_cfg.debug_log = 0;
    g_cfg.bt_codec = INNI_BT_CODEC_AAC;
    g_cfg.screenshot = 0;
    apply_all_settings();
    save_settings_conf();
    show_toast(TR_ID(STR_SETTINGS_RESET_TO_DEFAULTS), 1400);
}

/* =========================================================================
 * Manifest-Driven Software & Applet Scanner
 *   Software: /mnt/sdcard/.<name>/APP_MANIFEST.NUG + APP_ICN.PNG (152x152)
 *   Applets:  /mnt/sdcard/.applet/<name>/APPLET_MANIFEST.NUG + APPLET_ICN.PNG (152x152)
 * ========================================================================= */
#define MAX_LAUNCH_APPS 24
struct launch_entry {
    char name[64];
    char name_ko[64];
    char id[48];
    char folder[64];
    char exec_path[256];
    char plugin_path[256];
    char icon_path[256];
    char description[128];
    char description_ko[128];
};
static struct launch_entry g_launch_apps[MAX_LAUNCH_APPS];
static int g_launch_count = 0;

#define MAX_APPLETS 24
static struct launch_entry g_applets[MAX_APPLETS];
static int g_applet_count = 0;

static void resolve_configapp_imgicn(const char *rel, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!rel || !rel[0]) return;

    const char *sd = getenv("Y1_EMU_SDCARD");
    char cand[256];
    if (sd && sd[0]) {
        snprintf(cand, sizeof(cand), "%s/.system/configapp/imgicn/%s", sd, rel);
        if (access(cand, R_OK) == 0) {
            snprintf(out, out_sz, "%s", cand);
            return;
        }
    }
    const char *roots[] = {
        "/mnt/sdcard/.system/configapp/imgicn",
        "/.system/configapp/imgicn",
        NULL
    };
    for (int i = 0; roots[i]; i++) {
        snprintf(cand, sizeof(cand), "%s/%s", roots[i], rel);
        if (access(cand, R_OK) == 0) {
            snprintf(out, out_sz, "%s", cand);
            return;
        }
    }
}

static bool is_excluded_hidden_dir(const char *dname)
{
    if (strcmp(dname, ".") == 0 || strcmp(dname, "..") == 0)
        return true;
    if (strcmp(dname, ".system") == 0 || strcmp(dname, ".applet") == 0 ||
        strcmp(dname, ".fseventsd") == 0 || strcmp(dname, ".Spotlight-V100") == 0 ||
        strncmp(dname, ".Trash", 6) == 0)
        return true;
    return false;
}

static bool parse_nug_manifest(const char *dir_path, const char *manifest_file,
                               const char *default_icon, struct launch_entry *out)
{
    if (!dir_path || !manifest_file || !out) return false;
    char mpath[256];
    snprintf(mpath, sizeof(mpath), "%s/%s", dir_path, manifest_file);
    FILE *f = fopen(mpath, "r");
    if (!f) return false;

    memset(out, 0, sizeof(*out));
    char exec_rel[192] = "";
    char plugin_rel[192] = "";
    char icon_rel[128] = "";

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') continue;
        char *nl = strpbrk(p, "\r\n");
        if (nl) *nl = '\0';

        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;
        /* Trim trailing spaces on key and leading spaces on val */
        for (int k = (int)strlen(key) - 1; k >= 0 && (key[k] == ' ' || key[k] == '\t'); k--)
            key[k] = '\0';
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "name") == 0)
            snprintf(out->name, sizeof(out->name), "%s", val);
        else if (strcmp(key, "name_ko") == 0)
            snprintf(out->name_ko, sizeof(out->name_ko), "%s", val);
        else if (strcmp(key, "id") == 0)
            snprintf(out->id, sizeof(out->id), "%s", val);
        else if (strcmp(key, "exec") == 0)
            snprintf(exec_rel, sizeof(exec_rel), "%s", val);
        else if (strcmp(key, "plugin") == 0)
            snprintf(plugin_rel, sizeof(plugin_rel), "%s", val);
        else if (strcmp(key, "icon") == 0)
            snprintf(icon_rel, sizeof(icon_rel), "%s", val);
        else if (strcmp(key, "description") == 0)
            snprintf(out->description, sizeof(out->description), "%s", val);
        else if (strcmp(key, "description_ko") == 0)
            snprintf(out->description_ko, sizeof(out->description_ko), "%s", val);
    }
    fclose(f);

    if (!out->name[0] || (!exec_rel[0] && !plugin_rel[0]))
        return false;
    if (!out->name_ko[0])
        snprintf(out->name_ko, sizeof(out->name_ko), "%s", out->name);
    if (!out->description_ko[0])
        snprintf(out->description_ko, sizeof(out->description_ko), "%s", out->description);

    if (plugin_rel[0]) {
        if (plugin_rel[0] == '/')
            snprintf(out->plugin_path, sizeof(out->plugin_path), "%s", plugin_rel);
        else
            snprintf(out->plugin_path, sizeof(out->plugin_path), "%s/%s", dir_path, plugin_rel);
        struct stat st;
        if (stat(out->plugin_path, &st) != 0 || !S_ISREG(st.st_mode) || access(out->plugin_path, R_OK) != 0)
            return false;
    } else {
        if (exec_rel[0] == '/')
            snprintf(out->exec_path, sizeof(out->exec_path), "%s", exec_rel);
        else
            snprintf(out->exec_path, sizeof(out->exec_path), "%s/%s", dir_path, exec_rel);
        struct stat st;
        if (stat(out->exec_path, &st) != 0 || !S_ISREG(st.st_mode) || access(out->exec_path, X_OK) != 0)
            return false;
    }

    const char *ic = icon_rel[0] ? icon_rel : default_icon;
    if (ic && ic[0]) {
        if (ic[0] == '/')
            snprintf(out->icon_path, sizeof(out->icon_path), "%s", ic);
        else
            snprintf(out->icon_path, sizeof(out->icon_path), "%s/%s", dir_path, ic);
        if (access(out->icon_path, R_OK) != 0)
            out->icon_path[0] = '\0';
    }
    return true;
}

static int cmp_launch_entry(const void *a, const void *b)
{
    const struct launch_entry *la = (const struct launch_entry *)a;
    const struct launch_entry *lb = (const struct launch_entry *)b;
    return strcasecmp(la->name, lb->name);
}

static void scan_launch_apps(void)
{
    g_launch_count = 0;
    const char *sd_emu = getenv("Y1_EMU_SDCARD");
    const char *roots[4];
    int nr = 0;
    if (sd_emu && sd_emu[0])
        roots[nr++] = sd_emu;
    roots[nr++] = "/mnt/sdcard";
    roots[nr++] = "/";
    roots[nr] = NULL;

    for (int r = 0; roots[r]; r++) {
        DIR *d = opendir(roots[r]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL && g_launch_count < MAX_LAUNCH_APPS - 1) {
            if (de->d_name[0] != '.' || is_excluded_hidden_dir(de->d_name))
                continue;
            char dir_path[256];
            if (strcmp(roots[r], "/") == 0)
                snprintf(dir_path, sizeof(dir_path), "/%s", de->d_name);
            else
                snprintf(dir_path, sizeof(dir_path), "%s/%s", roots[r], de->d_name);

            struct stat st;
            if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode))
                continue;

            bool dup = false;
            for (int k = 0; k < g_launch_count; k++) {
                if (strcmp(g_launch_apps[k].folder, de->d_name) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            /* Strictly require APP_MANIFEST.NUG for Software detection */
            struct launch_entry ent;
            if (!parse_nug_manifest(dir_path, "APP_MANIFEST.NUG", "APP_ICN.PNG", &ent))
                continue;

            snprintf(ent.folder, sizeof(ent.folder), "%s", de->d_name);
            g_launch_apps[g_launch_count++] = ent;
        }
        closedir(d);
    }

    if (g_launch_count < MAX_LAUNCH_APPS) {
        struct launch_entry *an = &g_launch_apps[g_launch_count];
        memset(an, 0, sizeof(*an));
        snprintf(an->name, sizeof(an->name), "Android");
        snprintf(an->name_ko, sizeof(an->name_ko), "Android");
        snprintf(an->id, sizeof(an->id), "android");
        snprintf(an->folder, sizeof(an->folder), "Stock ROM");
        snprintf(an->exec_path, sizeof(an->exec_path), "__ANDROID__");
        snprintf(an->description, sizeof(an->description), "Reboot to stock Android ROM");
        snprintf(an->description_ko, sizeof(an->description_ko), "순정 Android ROM으로 재부팅");
        resolve_configapp_imgicn("Android.png", an->icon_path, sizeof(an->icon_path));
        g_launch_count++;
    }
    if (g_launch_count > 1)
        qsort(g_launch_apps, (size_t)g_launch_count, sizeof(g_launch_apps[0]), cmp_launch_entry);
    rebuild_default_boot_choices();
}

static void scan_applets(void)
{
    g_applet_count = 0;
    const char *sd_emu = getenv("Y1_EMU_SDCARD");
    char applet_roots[3][256];
    int nr = 0;
    if (sd_emu && sd_emu[0]) {
        snprintf(applet_roots[nr++], sizeof(applet_roots[0]), "%s/.applet", sd_emu);
    }
    snprintf(applet_roots[nr++], sizeof(applet_roots[0]), "/mnt/sdcard/.applet");
    snprintf(applet_roots[nr++], sizeof(applet_roots[0]), "/.applet");

    for (int r = 0; r < nr; r++) {
        DIR *d = opendir(applet_roots[r]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL && g_applet_count < MAX_APPLETS) {
            if (de->d_name[0] == '.') continue;
            char dir_path[256];
            snprintf(dir_path, sizeof(dir_path), "%s/%s", applet_roots[r], de->d_name);
            struct stat st;
            if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode))
                continue;

            bool dup = false;
            for (int k = 0; k < g_applet_count; k++) {
                if (strcmp(g_applets[k].folder, de->d_name) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            /* Strictly require APPLET_MANIFEST.NUG for Applet detection */
            struct launch_entry ent;
            if (!parse_nug_manifest(dir_path, "APPLET_MANIFEST.NUG", "APPLET_ICN.PNG", &ent))
                continue;

            snprintf(ent.folder, sizeof(ent.folder), "%s", de->d_name);
            g_applets[g_applet_count++] = ent;
        }
        closedir(d);
    }
    if (g_applet_count > 1)
        qsort(g_applets, (size_t)g_applet_count, sizeof(g_applets[0]), cmp_launch_entry);
}

static bool open_plugin_applet(const struct launch_entry *ae);

static void launch_applet(const struct launch_entry *ae)
{
    if (!ae) return;
    if (ae->plugin_path[0]) {
        open_plugin_applet(ae);
        return;
    }
    if (!ae->exec_path[0]) return;
    if (access(ae->exec_path, X_OK) != 0) {
        show_toast(TR("Applet binary not executable", "애플릿을 실행할 수 없음"), 1400);
        return;
    }

    save_settings_conf();
    /* Release input devices so the out-of-process Applet owns the clickwheel/buttons cleanly,
     * while ConfigApp (and any running Software behind it) stays alive in background. */
    inni_input_close();

    pid_t pid = fork();
    if (pid == 0) {
        setenv("Y1_APPLET_HOST", "configapp", 1);
        char *const argv_app[] = { (char *)ae->exec_path, NULL };
        execv(ae->exec_path, argv_app);
        _exit(127);
    } else if (pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0) {
            if (errno != EINTR) break;
        }
    }

    inni_input_init();
    struct inni_input_event ev;
    while (inni_input_poll(&ev, 0) > 0) {}
    inni_wheel_pads_flush_pending();
}

/* =========================================================================
 * Serial Terminal Controller (Dual USB ACM ttyGS0 / ttyGS1)
 * ========================================================================= */
static pid_t g_serial_pid1 = -1;
static pid_t g_serial_pid2 = -1;
static bool  g_serial_active = false;

static void serial_shell_worker(const char *tty_name, int tab_num)
{
    char sys_path[64];
    snprintf(sys_path, sizeof(sys_path), "/sys/class/tty/%s/dev", tty_name);
    char dev_str[32] = {0};
    for (int r = 0; r < 50; r++) {
        if (inni_sysfs_read(sys_path, dev_str, sizeof(dev_str)) && dev_str[0])
            break;
        usleep(100000);
    }
    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", tty_name);
    int maj = 0, min = 0;
    if (sscanf(dev_str, "%d:%d", &maj, &min) == 2) {
        unlink(dev_path);
        mknod(dev_path, S_IFCHR | 0666, makedev(maj, min));
    }

    while (access("/tmp/exit_terminal", F_OK) != 0) {
        int fd = open(dev_path, O_RDWR);
        if (fd < 0) {
            usleep(250000);
            continue;
        }
        struct termios tio;
        if (tcgetattr(fd, &tio) == 0) {
            tio.c_iflag |= (ICRNL | IXON);
            tio.c_oflag |= (OPOST | ONLCR);
            tio.c_lflag |= (ISIG | ICANON | ECHO | ECHOE | ECHOK);
            tcsetattr(fd, TCSANOW, &tio);
        }
        char banner[256];
        snprintf(banner, sizeof(banner),
                 "\r\nNugget Y1 Serial Console [Tab %d: /dev/%s]\r\nType 'exit' to close.\r\n\r\n",
                 tab_num, tty_name);
        (void)!write(fd, banner, strlen(banner));

        pid_t sh_pid = fork();
        if (sh_pid == 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
            setsid();
            ioctl(0, TIOCSCTTY, 1);
            setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:/mnt/sdcard/.system/bin", 1);
            setenv("LD_LIBRARY_PATH", "/mnt/sdcard/.system/lib:/.system/lib:/lib", 1);
            setenv("HOME", "/mnt/sdcard", 1);
            setenv("TERM", "vt100", 1);
            (void)!chdir("/mnt/sdcard");
            char *const argv[] = { "/bin/sh", "-i", NULL };
            execv("/bin/sh", argv);
            execv("/bin/busybox", argv);
            _exit(127);
        }
        close(fd);
        if (sh_pid > 0) {
            int st = 0;
            waitpid(sh_pid, &st, 0);
        }
        usleep(100000);
    }
}

static void stop_serial_terminal(void)
{
    if (!g_serial_active)
        return;
    int ef = open("/tmp/exit_terminal", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (ef >= 0) close(ef);
    if (g_serial_pid1 > 0) { kill(g_serial_pid1, SIGTERM); waitpid(g_serial_pid1, NULL, WNOHANG); g_serial_pid1 = -1; }
    if (g_serial_pid2 > 0) { kill(g_serial_pid2, SIGTERM); waitpid(g_serial_pid2, NULL, WNOHANG); g_serial_pid2 = -1; }
    unlink("/tmp/exit_terminal");
    if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
        inni_sysfs_write("/sys/class/android_usb/android0/enable", "0\n");
        inni_sysfs_write("/sys/class/android_usb/android0/bDeviceClass", "0\n");
    } else {
        inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
        unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
    }
    g_serial_active = false;
}

static int get_serial_active(void) { return g_serial_active ? 1 : 0; }
static void set_serial_active(int v)
{
    if (v && !g_serial_active) {
        unlink("/tmp/exit_terminal");
        if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
            inni_sysfs_write("/sys/class/android_usb/android0/enable", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/idVendor", "0e8d\n");
            inni_sysfs_write("/sys/class/android_usb/android0/idProduct", "2007\n");
            inni_sysfs_write("/sys/class/android_usb/android0/f_acm/instances", "2\n");
            inni_sysfs_write("/sys/class/android_usb/android0/functions", "acm\n");
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceClass", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceSubClass", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceProtocol", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/enable", "1\n");
        } else {
            const char *g = "/sys/kernel/config/usb_gadget/nugget";
            mkdir("/sys/kernel/config", 0755);
            (void)mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
            mkdir(g, 0755);
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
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
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x0e8d\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x2007\n");
            (void)symlink("/sys/kernel/config/usb_gadget/nugget/functions/acm.usb0",
                          "/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
            DIR *ud = opendir("/sys/class/udc");
            if (ud) {
                struct dirent *de;
                while ((de = readdir(ud)) != NULL) {
                    if (de->d_name[0] != '.') {
                        char ubuf[140];
                        snprintf(ubuf, sizeof(ubuf), "%s\n", de->d_name);
                        inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", ubuf);
                        break;
                    }
                }
                closedir(ud);
            }
        }

        g_serial_pid2 = fork();
        if (g_serial_pid2 == 0) { setpgid(0, 0); serial_shell_worker("ttyGS1", 2); _exit(0); }
        g_serial_pid1 = fork();
        if (g_serial_pid1 == 0) { setpgid(0, 0); serial_shell_worker("ttyGS0", 1); _exit(0); }
        g_serial_active = true;
        show_toast(TR_ID(STR_SERIAL_CONSOLE_STARTED_TTYGS0_1), 1400);
    } else if (!v && g_serial_active) {
        stop_serial_terminal();
        show_toast(TR_ID(STR_SERIAL_CONSOLE_STOPPED), 1200);
    }
}

static void info_serial_ports(char *buf, size_t len)
{
    snprintf(buf, len, "%s",
             g_serial_active ? TR_ID(STR_ACTIVE_DEV_TTYGS0_TTYGS1)
                             : TR_ID(STR_IDLE));
}

static pid_t g_adb_pid = -1;
static bool  g_adb_active = false;

static const char *find_or_extract_adbd(void)
{
    bool is_configfs = (access("/sys/class/android_usb/android0/enable", F_OK) != 0);
    static const char *cands_nugget[] = {
        "/mnt/sdcard/.system/bin/adbd",
        "/mnt/sdcard/.system/adbd",
        "/sbin/adbd",
        "/tmp/adbd",
        NULL
    };
    static const char *cands_legacy[] = {
        "/sbin/adbd",
        "/mnt/sdcard/.system/bin/adbd",
        "/mnt/sdcard/.system/adbd",
        "/tmp/adbd",
        NULL
    };
    const char **cands = is_configfs ? cands_nugget : cands_legacy;
    for (int i = 0; cands[i]; i++) {
        if (access(cands[i], F_OK) == 0) {
            chmod(cands[i], 0755);
            return cands[i];
        }
    }
    if (access("/mnt/sdcard/.system/ramdisk_android.cpio.gz", R_OK) == 0) {
        (void)!system("mkdir -p /tmp/adb_ext && (cd /tmp/adb_ext && gzip -dc /mnt/sdcard/.system/ramdisk_android.cpio.gz | cpio -idmu sbin/adbd 2>/dev/null) && mv /tmp/adb_ext/sbin/adbd /tmp/adbd 2>/dev/null && chmod 755 /tmp/adbd; rm -rf /tmp/adb_ext");
        if (access("/tmp/adbd", X_OK) == 0)
            return "/tmp/adbd";
    }
    return NULL;
}

static int get_adb_active(void) { return g_adb_active ? 1 : 0; }
static void set_adb_active(int v)
{
    if (v && !g_adb_active) {
        const char *adbd_bin = find_or_extract_adbd();
        if (!adbd_bin) {
            show_toast(TR_ID(STR_ADB_NOT_FOUND), 1400);
            return;
        }
        mkdir("/dev/pts", 0755);
        mount("devpts", "/dev/pts", "devpts", 0, NULL);
        if (access("/dev/ptmx", F_OK) != 0)
            mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
        chmod("/dev/ptmx", 0666);

        mkdir("/system", 0777);
        mkdir("/system/bin", 0777);
        if (access("/system/bin/sh", F_OK) != 0)
            (void)!symlink("/bin/sh", "/system/bin/sh");

        if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
            char dev_str[32] = {0};
            if (inni_sysfs_read("/sys/class/misc/android_adb/dev", dev_str, sizeof(dev_str))) {
                int maj = 0, min = 0;
                if (sscanf(dev_str, "%d:%d", &maj, &min) == 2) {
                    unlink("/dev/android_adb");
                    mknod("/dev/android_adb", S_IFCHR | 0666, makedev(maj, min));
                }
            }

            inni_sysfs_write("/sys/class/android_usb/android0/enable", "0\n");
            if (g_serial_active) {
                inni_sysfs_write("/sys/class/android_usb/android0/idVendor", "0e8d\n");
                inni_sysfs_write("/sys/class/android_usb/android0/idProduct", "201c\n");
                inni_sysfs_write("/sys/class/android_usb/android0/f_acm/instances", "2\n");
                inni_sysfs_write("/sys/class/android_usb/android0/functions", "acm,adb\n");
            } else {
                inni_sysfs_write("/sys/class/android_usb/android0/idVendor", "18d1\n");
                inni_sysfs_write("/sys/class/android_usb/android0/idProduct", "4e11\n");
                inni_sysfs_write("/sys/class/android_usb/android0/functions", "adb\n");
            }
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceClass", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceSubClass", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/bDeviceProtocol", "0\n");
            inni_sysfs_write("/sys/class/android_usb/android0/enable", "1\n");

            pid_t pid = fork();
            if (pid == 0) {
                setsid();
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
                execl(adbd_bin, "adbd", (char *)NULL);
                _exit(127);
            }
            g_adb_pid = pid;
        } else {
            /* Linux 6.18 ConfigFS + FunctionFS (/dev/usb-ffs/adb) */
            const char *g = "/sys/kernel/config/usb_gadget/nugget";
            mkdir("/sys/kernel/config", 0755);
            (void)mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
            mkdir(g, 0755);
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
            unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/mass_storage.usb0");
            unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/ffs.adb");
            unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.2/mass_storage.usb0");
            rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2/strings/0x409");
            rmdir("/sys/kernel/config/usb_gadget/nugget/configs/c.2");
            mkdir("/sys/kernel/config/usb_gadget/nugget/strings", 0755);
            mkdir("/sys/kernel/config/usb_gadget/nugget/strings/0x409", 0755);
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/strings/0x409/manufacturer", "Innioasis\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/strings/0x409/product", "Nugget\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/strings/0x409/serialnumber", "NUGGET0001\n");
            mkdir("/sys/kernel/config/usb_gadget/nugget/configs", 0755);
            mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1", 0755);
            mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings", 0755);
            mkdir("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings/0x409", 0755);
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/configs/c.1/strings/0x409/configuration", "adb\n");
            mkdir("/sys/kernel/config/usb_gadget/nugget/functions", 0755);
            mkdir("/sys/kernel/config/usb_gadget/nugget/functions/ffs.adb", 0755);
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/bcdUSB", "0x0200\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/bDeviceClass", "0x00\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/bDeviceSubClass", "0x00\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/bDeviceProtocol", "0x00\n");
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/configs/c.1/MaxPower", "500\n");
            if (g_serial_active) {
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x0e8d\n");
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x201c\n");
                mkdir("/sys/kernel/config/usb_gadget/nugget/functions/acm.usb0", 0755);
                (void)symlink("/sys/kernel/config/usb_gadget/nugget/functions/acm.usb0",
                              "/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
            } else {
                unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/acm.usb0");
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x18d1\n");
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x4e11\n");
            }
            (void)symlink("/sys/kernel/config/usb_gadget/nugget/functions/ffs.adb",
                          "/sys/kernel/config/usb_gadget/nugget/configs/c.1/ffs.adb");

            /* Ensure loopback interface is up and no stale adbd/functionfs mount remains */
            (void)!system("killall adbd 2>/dev/null; ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up 2>/dev/null");
            (void)umount2("/dev/usb-ffs/adb", MNT_DETACH);
            mkdir("/dev/usb-ffs", 0755);
            mkdir("/dev/usb-ffs/adb", 0755);
            (void)mount("adb", "/dev/usb-ffs/adb", "functionfs", 0, NULL);

            /* Start adbd BEFORE binding UDC so it writes FunctionFS descriptors to ep0 */
            pid_t pid = fork();
            if (pid == 0) {
                setsid();
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
                execl(adbd_bin, "adbd", (char *)NULL);
                _exit(127);
            }
            g_adb_pid = pid;
            for (int w = 0; w < 40; w++) {
                if (access("/dev/usb-ffs/adb/ep1", F_OK) == 0)
                    break;
                usleep(25000);
            }
            DIR *ud = opendir("/sys/class/udc");
            if (ud) {
                struct dirent *de;
                while ((de = readdir(ud)) != NULL) {
                    if (de->d_name[0] != '.') {
                        char ubuf[140];
                        snprintf(ubuf, sizeof(ubuf), "%s\n", de->d_name);
                        inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", ubuf);
                        break;
                    }
                }
                closedir(ud);
            }
        }
        g_adb_active = true;
        show_toast(TR_ID(STR_ADB_STARTED), 1400);
    } else if (!v && g_adb_active) {
        if (g_adb_pid > 0) {
            kill(g_adb_pid, SIGTERM);
            usleep(100000);
            kill(g_adb_pid, SIGKILL);
            waitpid(g_adb_pid, NULL, WNOHANG);
            g_adb_pid = -1;
        }
        (void)!system("killall adbd 2>/dev/null");
        if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
            inni_sysfs_write("/sys/class/android_usb/android0/enable", "0\n");
            if (g_serial_active) {
                inni_sysfs_write("/sys/class/android_usb/android0/idVendor", "0e8d\n");
                inni_sysfs_write("/sys/class/android_usb/android0/idProduct", "2007\n");
                inni_sysfs_write("/sys/class/android_usb/android0/f_acm/instances", "2\n");
                inni_sysfs_write("/sys/class/android_usb/android0/functions", "acm\n");
                inni_sysfs_write("/sys/class/android_usb/android0/enable", "1\n");
            }
        } else {
            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", "\n");
            unlink("/sys/kernel/config/usb_gadget/nugget/configs/c.1/ffs.adb");
            (void)umount2("/dev/usb-ffs/adb", MNT_DETACH);
            if (g_serial_active) {
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idVendor", "0x0e8d\n");
                inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/idProduct", "0x2007\n");
                DIR *ud = opendir("/sys/class/udc");
                if (ud) {
                    struct dirent *de;
                    while ((de = readdir(ud)) != NULL) {
                        if (de->d_name[0] != '.') {
                            char ubuf[140];
                            snprintf(ubuf, sizeof(ubuf), "%s\n", de->d_name);
                            inni_sysfs_write("/sys/kernel/config/usb_gadget/nugget/UDC", ubuf);
                            break;
                        }
                    }
                    closedir(ud);
                }
            }
        }
        g_adb_active = false;
        show_toast(TR_ID(STR_ADB_STOPPED), 1200);
    }
}

/* =========================================================================
 * Debug Info Collector (ConfigApp Native UI + Full SD Export)
 * ========================================================================= */
#define MAX_DBG_LINES 512
#define MAX_DBG_LINE_LEN 256
static char g_dbg_lines[MAX_DBG_LINES][MAX_DBG_LINE_LEN];
static int  g_dbg_count = 0;

static void dbg_add_line(const char *s)
{
    if (!s || g_dbg_count >= MAX_DBG_LINES)
        return;
    char *dst = g_dbg_lines[g_dbg_count++];
    size_t i = 0;
    while (s[i] && s[i] != '\r' && s[i] != '\n' && i < MAX_DBG_LINE_LEN - 1) {
        dst[i] = (s[i] == '\t') ? ' ' : s[i];
        i++;
    }
    dst[i] = '\0';
}

static void dbg_add_linef(const char *fmt, ...)
{
    if (g_dbg_count >= MAX_DBG_LINES)
        return;
    char tmp[MAX_DBG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    dbg_add_line(tmp);
}

static void dbg_dump_mmc_host(const char *host)
{
    char host_dir[96];
    snprintf(host_dir, sizeof(host_dir), "/sys/class/mmc_host/%s", host);
    DIR *d = opendir(host_dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, host, strlen(host)) == 0 && strchr(de->d_name, ':')) {
            char p[160];
            char name[32] = "?", manf[16] = "?", oem[16] = "?", prv[16] = "?",
                 hw[16] = "?", fw[16] = "?", type[16] = "?";
            snprintf(p, sizeof(p), "%s/%s/name", host_dir, de->d_name);
            inni_sysfs_read(p, name, sizeof(name));
            snprintf(p, sizeof(p), "%s/%s/manfid", host_dir, de->d_name);
            inni_sysfs_read(p, manf, sizeof(manf));
            snprintf(p, sizeof(p), "%s/%s/oemid", host_dir, de->d_name);
            inni_sysfs_read(p, oem, sizeof(oem));
            snprintf(p, sizeof(p), "%s/%s/prv", host_dir, de->d_name);
            inni_sysfs_read(p, prv, sizeof(prv));
            snprintf(p, sizeof(p), "%s/%s/hwrev", host_dir, de->d_name);
            inni_sysfs_read(p, hw, sizeof(hw));
            snprintf(p, sizeof(p), "%s/%s/fwrev", host_dir, de->d_name);
            inni_sysfs_read(p, fw, sizeof(fw));
            snprintf(p, sizeof(p), "%s/%s/type", host_dir, de->d_name);
            inni_sysfs_read(p, type, sizeof(type));
            dbg_add_linef("%s(%s): type=%s name=%s manf=%s oem=%s prv=%s hw=%s fw=%s",
                          host, de->d_name, type, name, manf, oem, prv, hw, fw);
        }
    }
    closedir(d);
}

static void dbg_dump_dir_names(const char *label, const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d)
        return;
    char line[MAX_DBG_LINE_LEN];
    int pos = snprintf(line, sizeof(line), "%s=", label);
    struct dirent *de;
    int first = 1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        if (pos < (int)sizeof(line) - 2)
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "%s%s",
                            first ? "" : ",", de->d_name);
        first = 0;
    }
    if (first && pos < (int)sizeof(line) - 8)
        snprintf(line + pos, sizeof(line) - (size_t)pos, "(empty)");
    closedir(d);
    dbg_add_line(line);
}

static long dbg_file_kb(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    return (long)((st.st_size + 1023) / 1024);
}

static void dbg_append_file_tail(const char *label, const char *path, size_t max_bytes)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    long sz = ftell(fp);
    if (sz <= 0) {
        fclose(fp);
        return;
    }
    size_t read_sz = (size_t)sz;
    if (read_sz > max_bytes) {
        read_sz = max_bytes;
        fseek(fp, sz - (long)max_bytes, SEEK_SET);
    } else {
        fseek(fp, 0, SEEK_SET);
    }
    char *buf = malloc(read_sz + 1);
    if (buf) {
        size_t n = fread(buf, 1, read_sz, fp);
        buf[n] = '\0';
        dbg_add_linef("[%s (last %zu/%ld bytes)]", label, n, sz);
        char *p = buf;
        while (p && *p && g_dbg_count < MAX_DBG_LINES) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            if (*p) dbg_add_line(p);
            p = nl ? (nl + 1) : NULL;
        }
        free(buf);
    }
    fclose(fp);
}

static void refresh_debug_info(void)
{
    g_dbg_count = 0;
    time_t now = (time_t)inni_rtc_get_time();
    struct tm tm_now;
    char date_iso[32] = "unknown";
    if (localtime_r(&now, &tm_now))
        strftime(date_iso, sizeof(date_iso), "%Y-%m-%d %H:%M:%S", &tm_now);

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);

    dbg_add_line("[build]");
    dbg_add_linef("date=%s", date_iso);
    dbg_add_linef("configapp_compiled=%s %s", __DATE__, __TIME__);
    dbg_add_linef("kernel=%s %s %s %s", uts.sysname, uts.release, uts.version, uts.machine);

    char buf[512];
    if (inni_sysfs_read("/proc/cmdline", buf, sizeof(buf)))
        dbg_add_linef("cmdline=%s", buf);

    /* Hardware */
    dbg_add_line("[hardware]");
    FILE *cpufp = fopen("/proc/cpuinfo", "r");
    if (cpufp) {
        char line[160];
        while (fgets(line, sizeof(line), cpufp)) {
            if (strncmp(line, "Processor", 9) == 0 ||
                strncmp(line, "Hardware", 8) == 0 ||
                strncmp(line, "Revision", 8) == 0 ||
                strncmp(line, "Serial", 6) == 0 ||
                strncmp(line, "BogoMIPS", 8) == 0) {
                dbg_add_line(line);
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
            dbg_add_linef("fb0=%s %ux%u@%ubpp stride=%u smem=%u",
                          finfo.id, vinfo.xres, vinfo.yres, vinfo.bits_per_pixel,
                          finfo.line_length, finfo.smem_len);
        }
        close(fbfd);
    }
    if (inni_sysfs_read("/proc/lcm", buf, sizeof(buf)))
        dbg_add_linef("lcm=%s", buf);

    dbg_dump_mmc_host("mmc0");
    dbg_dump_mmc_host("mmc1");

    FILE *ifp = fopen("/proc/bus/input/devices", "r");
    if (ifp) {
        char line[256];
        while (fgets(line, sizeof(line), ifp)) {
            if (strncmp(line, "I: ", 3) == 0 ||
                strncmp(line, "N: ", 3) == 0 ||
                strncmp(line, "P: ", 3) == 0 ||
                strncmp(line, "H: ", 3) == 0) {
                dbg_add_line(line);
            }
        }
        fclose(ifp);
    }

    /* System State */
    dbg_add_line("[system_state]");
    char uptime[64] = "?", cpu0_freq[32] = "?", gov[32] = "?", cpu1_on[16] = "?";
    inni_sysfs_read("/proc/uptime", uptime, sizeof(uptime));
    inni_sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", cpu0_freq, sizeof(cpu0_freq));
    inni_sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", gov, sizeof(gov));
    inni_sysfs_read("/sys/devices/system/cpu/cpu1/online", cpu1_on, sizeof(cpu1_on));
    dbg_add_linef("uptime=%s cpu0_khz=%s gov=%s cpu1_online=%s", uptime, cpu0_freq, gov, cpu1_on);

    FILE *mfp = fopen("/proc/meminfo", "r");
    if (mfp) {
        char line[128];
        while (fgets(line, sizeof(line), mfp)) {
            if (strncmp(line, "MemTotal:", 9) == 0 ||
                strncmp(line, "MemFree:", 8) == 0 ||
                strncmp(line, "MemAvailable:", 13) == 0) {
                dbg_add_line(line);
            }
        }
        fclose(mfp);
    }

    char bstat[32] = "?", usb_on[16] = "?";
    inni_sysfs_read("/sys/class/power_supply/battery/status", bstat, sizeof(bstat));
    inni_sysfs_read("/sys/class/power_supply/usb/online", usb_on, sizeof(usb_on));
    dbg_add_linef("battery=%d%% status=%s volt=%dmV curr=%dmA usb_online=%s",
                  inni_battery_percent(), bstat, inni_battery_voltage_mv(),
                  inni_battery_current_ma(), usb_on);

    char wlock[128] = "?", h2w[16] = "?", tpd[16] = "?";
    inni_sysfs_read("/sys/power/wake_lock", wlock, sizeof(wlock));
    inni_sysfs_read("/sys/class/switch/h2w/state", h2w, sizeof(h2w));
    inni_sysfs_read("/proc/tpd_keys_enable", tpd, sizeof(tpd));
    dbg_add_linef("wake_lock=[%s] h2w=%s tpd_keys=%s", wlock, h2w, tpd);

    char usb_en[16] = "?", usb_fn[64] = "?", usb_vid[16] = "?", usb_pid[16] = "?";
    if (access("/sys/class/android_usb/android0/enable", F_OK) == 0) {
        inni_sysfs_read("/sys/class/android_usb/android0/enable", usb_en, sizeof(usb_en));
        inni_sysfs_read("/sys/class/android_usb/android0/functions", usb_fn, sizeof(usb_fn));
        inni_sysfs_read("/sys/class/android_usb/android0/idVendor", usb_vid, sizeof(usb_vid));
        inni_sysfs_read("/sys/class/android_usb/android0/idProduct", usb_pid, sizeof(usb_pid));
    } else {
        inni_sysfs_read("/sys/kernel/config/usb_gadget/nugget/UDC", usb_en, sizeof(usb_en));
        snprintf(usb_fn, sizeof(usb_fn), "%s", "configfs");
        inni_sysfs_read("/sys/kernel/config/usb_gadget/nugget/idVendor", usb_vid, sizeof(usb_vid));
        inni_sysfs_read("/sys/kernel/config/usb_gadget/nugget/idProduct", usb_pid, sizeof(usb_pid));
    }
    dbg_add_linef("usb_en=%s usb_fn=%s vid=%s pid=%s ipod_cfg=%d dbg_cfg=%d",
                  usb_en, usb_fn, usb_vid, usb_pid, g_cfg.usb_ipod_mode, g_cfg.debug_log);

    /* Available Components */
    dbg_add_line("[available_components]");
    dbg_add_linef("dev: fb0=%d eac=%d alsa=%d fm=%d stpwmt=%d stpbt=%d ttyGS0=%d",
                  (access("/dev/fb0", F_OK) == 0 || access("/dev/graphics/fb0", F_OK) == 0),
                  access("/dev/eac", F_OK) == 0,
                  access("/dev/snd/pcmC0D0p", F_OK) == 0,
                  access("/dev/fm", F_OK) == 0,
                  access("/dev/stpwmt", F_OK) == 0,
                  access("/dev/stpbt", F_OK) == 0,
                  access("/dev/ttyGS0", F_OK) == 0);
    dbg_add_linef("bin_kb: rockbox=%ld meui=%ld custom=%ld sys_app=%ld ipod_sync=%ld",
                  dbg_file_kb("/mnt/sdcard/.rockbox/rockbox"),
                  dbg_file_kb("/mnt/sdcard/.meui/meui"),
                  dbg_file_kb("/mnt/sdcard/.custom/launch"),
                  dbg_file_kb("/mnt/sdcard/.system/app"),
                  dbg_file_kb("/bin/ipod_sync"));
    dbg_add_linef("sys_kb: liby1=%ld liby1video=%ld android_ramdisk=%ld ipod_vpd_ko=%ld",
                  dbg_file_kb("/mnt/sdcard/.system/lib/liby1.so"),
                  dbg_file_kb("/mnt/sdcard/.system/lib/liby1video.so"),
                  dbg_file_kb("/mnt/sdcard/.system/ramdisk_android.cpio.gz"),
                  dbg_file_kb("/lib/modules/ipod_vpd.ko"));
    dbg_add_linef("itunes_kb: iTunesDB=%ld ArtworkDB=%ld PlayCounts=%ld",
                  dbg_file_kb("/mnt/sdcard/iPod_Control/iTunes/iTunesDB"),
                  dbg_file_kb("/mnt/sdcard/iPod_Control/Artwork/ArtworkDB"),
                  dbg_file_kb("/mnt/sdcard/iPod_Control/iTunes/Play Counts"));
    dbg_dump_dir_names("sys_bin", "/mnt/sdcard/.system/bin");
    dbg_dump_dir_names("bt_blobs", "/mnt/sdcard/.system/bt");

    /* Storage & Partitions */
    struct statvfs vfs;
    unsigned long long total_mb = 0, free_mb = 0;
    if (statvfs("/mnt/sdcard", &vfs) == 0) {
        total_mb = ((unsigned long long)vfs.f_blocks * vfs.f_frsize) >> 20;
        free_mb = ((unsigned long long)vfs.f_bavail * vfs.f_frsize) >> 20;
    }
    dbg_add_line("[storage]");
    dbg_add_linef("sd_total_mb=%llu sd_free_mb=%llu", total_mb, free_mb);

    FILE *pfp = fopen("/proc/partitions", "r");
    if (pfp) {
        char line[128];
        while (fgets(line, sizeof(line), pfp)) {
            if (line[0] != '\n' && line[0] != '\r')
                dbg_add_line(line);
        }
        fclose(pfp);
    }

    FILE *mntfp = fopen("/proc/mounts", "r");
    if (mntfp) {
        char line[256];
        dbg_add_line("[mounts]");
        while (fgets(line, sizeof(line), mntfp)) {
            if (strstr(line, "/mnt/sdcard") || strstr(line, "mmcblk"))
                dbg_add_line(line);
        }
        fclose(mntfp);
    }

    FILE *modfp = fopen("/proc/modules", "r");
    if (modfp) {
        char line[256];
        dbg_add_line("[modules]");
        while (fgets(line, sizeof(line), modfp)) {
            char name[64];
            unsigned long sz = 0;
            if (sscanf(line, "%63s %lu", name, &sz) == 2)
                dbg_add_linef("%s (%lu)", name, sz);
        }
        fclose(modfp);
    }

    /* Kernel dmesg (hardware probes + tail) */
    char *kbuf = malloc(16384 + 1);
    if (kbuf) {
        int kn = klogctl(3, kbuf, 16384);
        if (kn > 0) {
            kbuf[kn] = '\0';

            dbg_add_line("[hw_probe_dmesg]");
            int probe_lines = 0;
            char *p = kbuf;
            while (p && *p && probe_lines < 25) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                if (strstr(p, "lcm") || strstr(p, "LCM") ||
                    strstr(p, "tpd") || strstr(p, "accdet") ||
                    strstr(p, "msdc") || strstr(p, "mt6323") ||
                    strstr(p, "mt6627") || strstr(p, "eac")) {
                    dbg_add_line(p);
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
            dbg_add_line("[dmesg_tail]");
            p = (char *)tail;
            while (p && *p && g_dbg_count < MAX_DBG_LINES) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                if (*p) dbg_add_line(p);
                p = nl ? (nl + 1) : NULL;
            }
        }
        free(kbuf);
    }

    dbg_append_file_tail("y1_debug.txt", "/mnt/sdcard/.system/y1_debug.txt", 2048);
}

static void act_save_debug_info(void)
{
    refresh_debug_info();
    time_t now = (time_t)inni_rtc_get_time();
    struct tm tm_now;
    char tag[32] = "00000000_000000";
    if (localtime_r(&now, &tm_now))
        strftime(tag, sizeof(tag), "%Y%m%d_%H%M%S", &tm_now);

    char path[128];
    snprintf(path, sizeof(path), "/mnt/sdcard/debuginfo%s.txt", tag);
    FILE *out = fopen(path, "w");
    if (!out) {
        show_toast(TR_ID(STR_SD_NOT_WRITABLE), 1400);
        return;
    }

    fprintf(out, "=== Nugget Y1 Debug Info ===\n");
    for (int i = 0; i < g_dbg_count; i++) {
        if (i > 0 && g_dbg_lines[i][0] == '[')
            fputc('\n', out);
        fprintf(out, "%s\n", g_dbg_lines[i]);
    }

    fflush(out);
    fsync(fileno(out));
    fclose(out);
    sync();
    show_toast(TR_ID(STR_SAVED_DEBUGINFO_TO_SD), 1500);
}

/* =========================================================================
 * Declarative Extendible Settings Tables
 * ========================================================================= */
static struct cfg_item status_items[] = {
    { NULL, STR_BATTERY_EN,    STR_BATTERY_KO,    NULL, NULL, "battery-charging", CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_battery, NULL },
    { NULL, STR_POWER_DRAW_EN, STR_POWER_DRAW_KO, NULL, NULL, "activity",         CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_current, NULL },
    { NULL, STR_PROCESSOR_EN,  STR_PROCESSOR_KO,  NULL, NULL, "cpu",              CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_cpu,     NULL },
    { NULL, STR_MEMORY_EN,     STR_MEMORY_KO,     NULL, NULL, "sliders",          CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_memory,  NULL },
    { NULL, STR_SD_STORAGE_EN, STR_SD_STORAGE_KO, NULL, NULL, "hard-drive",       CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_storage, NULL },
    { NULL, STR_KERNEL_EN,     STR_KERNEL_KO,     NULL, NULL, "info",             CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_kernel,  NULL },
    { NULL, STR_UPTIME_EN,     STR_UPTIME_KO,     NULL, NULL, "refresh-cw",       CFG_TYPE_INFO, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, info_uptime,  NULL },
};

static const char *ns_mode_choices[]       = { "Off", "On", "Auto" };
static const char *ns_mode_choices_ko[]    = { "끔", "켬", "자동" };
static const char *color_filter_choices[]  = { "Off", "Grayscale", "Protanopia", "Deuteranopia", "Tritanopia" };
static const char *color_filter_ko[]       = { "끔", "흑백", "적색맹", "녹색맹", "청색맹" };
static const char *overlay_choices[]       = { "Off", "Red", "Amber", "Green", "Blue", "Sepia" };
static const char *overlay_choices_ko[]    = { "끔", "빨강", "호박색", "초록", "파랑", "세피아" };

static struct cfg_item display_items[] = {
    { "dark_mode",      STR_DARK_MODE_EN,        STR_DARK_MODE_KO,        NULL, NULL, "sliders", CFG_TYPE_TOGGLE,   0, 1,   1, NULL, NULL, NULL, 0, get_dark_mode,    set_dark_mode,    NULL, NULL },
    { NULL,             STR_WALLPAPER_EN,        STR_WALLPAPER_KO,        NULL, NULL, "image",   CFG_TYPE_ACTION,   0, 0,   0, NULL, NULL, NULL, 0, NULL,             NULL,             NULL, act_open_wallpaper },
    { NULL,             "Boot Screen Image",     "부팅 화면 이미지",       NULL, NULL, "image",   CFG_TYPE_ACTION,   0, 0,   0, NULL, NULL, NULL, 0, NULL,             NULL,             NULL, act_open_boot_screen },
    { NULL,             STR_FONT_EN,             STR_FONT_KO,             NULL, NULL, "sliders", CFG_TYPE_ACTION,   0, 0,   0, NULL, NULL, NULL, 0, NULL,             NULL,             NULL, act_open_font },
    { "brightness_pct", STR_BRIGHTNESS_EN,       STR_BRIGHTNESS_KO,       NULL, NULL, "sun",     CFG_TYPE_INT,      1, 100, 5, "%",  NULL, NULL, 0, get_brightness,   set_brightness,   NULL, NULL },
    { "night_shift_mode", "Night Shift",         "나이트 시프트",          "Warm display colors at night", "야간에 화면 색감을 따뜻하게 조절", "sun", CFG_TYPE_CHOICE, 0, 2, 1, NULL, ns_mode_choices, ns_mode_choices_ko, 3, get_ns_mode, set_ns_mode, NULL, NULL },
    { "night_shift_intensity", "Night Shift Intensity", "나이트 시프트 강도", "Warmth strength", "색온도 강도", "sliders", CFG_TYPE_INT, 0, 100, 10, "%", NULL, NULL, 0, get_ns_intensity, set_ns_intensity, NULL, NULL },
    { "night_shift_start", "Night Shift Start",  "나이트 시프트 시작",     "Auto start hour (0-23)", "자동 시작 시간 (0-23시)", "clock", CFG_TYPE_INT, 0, 23, 1, ":00", NULL, NULL, 0, get_ns_start, set_ns_start, NULL, NULL },
    { "night_shift_end", "Night Shift End",      "나이트 시프트 종료",     "Auto end hour (0-23)", "자동 종료 시간 (0-23시)", "clock", CFG_TYPE_INT, 0, 23, 1, ":00", NULL, NULL, 0, get_ns_end, set_ns_end, NULL, NULL },
    { "eco_mode",       STR_DISPLAY_ECO_MODE_EN, STR_DISPLAY_ECO_MODE_KO, STR_PANEL_LOW_POWER_MODE_EN, STR_PANEL_LOW_POWER_MODE_KO, "sliders", CFG_TYPE_TRISTATE, 0, 2, 1, NULL, NULL, NULL, 0, get_eco_mode, set_eco_mode, NULL, NULL },
    { "dynamic_refresh_rate", "Dynamic Refresh Rate", "가변 주사율", "60Hz active / 20Hz idle", "사용 시 60Hz, 대기 시 20Hz", "activity", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_dyn_refresh, set_dyn_refresh, NULL, NULL },
    { "touch_scan",     STR_TOUCH_WHEEL_EN,      STR_TOUCH_WHEEL_KO,      NULL, NULL, "activity",CFG_TYPE_TRISTATE, 0, 2,   1, NULL, NULL, NULL, 0, get_touch_scan,   set_touch_scan,   NULL, NULL },
    { "smooth_wheel",   "Smooth Clickwheel",     "부드러운 클릭휠",        "High-resolution wheel scrolling", "고해상도 휠 스크롤", "disc", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_smooth_wheel, set_smooth_wheel, NULL, NULL },
    { "vibrate_ms",     STR_HAPTIC_DURATION_EN,  STR_HAPTIC_DURATION_KO,  NULL, NULL, "vibrate", CFG_TYPE_INT,      5, 100, 5, "ms", NULL, NULL, 0, get_vibrate_ms,   set_vibrate_ms,   NULL, NULL },
    { NULL,             STR_TEST_HAPTICS_EN,     STR_TEST_HAPTICS_KO,     NULL, NULL, "vibrate", CFG_TYPE_ACTION,   0, 0,   0, NULL, NULL, NULL, 0, NULL,             NULL,             NULL, act_vibrate_test },
};

static struct cfg_item clickwheel_items[] = {
    { "wheel_touch_btn", "Touch Required for Button", "터치 후 버튼 입력", "Require finger touch for wheel keys", "터치 중일 때만 휠 버튼 입력", "activity", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_wheel_touch_btn, set_wheel_touch_btn, NULL, NULL },
    { "wheel_speed",     "Speed",                     "속도",             "Steps per full wheel revolution",     "한 바퀴 회전당 단계 수",       "sliders",  CFG_TYPE_CHOICE, 0, 4, 1, NULL, wheel_speed_choices, wheel_speed_choices_ko, 5, get_wheel_speed, set_wheel_speed, NULL, NULL },
    { "wheel_accel",     "Acceleration",              "가속",             "Fast spin speed multiplier",          "빠른 회전 시 가속 배율",       "activity", CFG_TYPE_CHOICE, 0, 3, 1, NULL, wheel_level_choices, wheel_level_choices_ko, 4, get_wheel_accel, set_wheel_accel, NULL, NULL },
    { "wheel_inertia",   "Inertia",                   "관성",             "Coast after lifting finger",          "손을 뗀 후 관성 스크롤",       "disc",     CFG_TYPE_CHOICE, 0, 3, 1, NULL, wheel_level_choices, wheel_level_choices_ko, 4, get_wheel_inertia, set_wheel_inertia, NULL, NULL },
};

static const char *dyn_max_choices[] = { "299 MHz", "598 MHz", "806 MHz", "1001 MHz", "1209 MHz", "1300 MHz" };
static const int dyn_max_vals[] = { 299, 598, 806, 1001, 1209, 1300 };
static int get_dynamic_max(void) {
    for (int i = 0; i < 6; i++) if (g_cfg.dynamic_max_mhz == dyn_max_vals[i]) return i;
    return 3;
}
static void set_dynamic_max(int idx) {
    if (idx < 0) idx = 0;
    if (idx > 5) idx = 5;
    g_cfg.dynamic_max_mhz = dyn_max_vals[idx];
    save_settings_conf();
    inni_cpu_set_dynamic_max_mhz(g_cfg.dynamic_max_mhz);
}

static int get_fast_charge(void) { return g_cfg.fast_charge; }
static void set_fast_charge(int v) {
    g_cfg.fast_charge = v ? 1 : 0;
    save_settings_conf();
    inni_power_set_fast_charge(g_cfg.fast_charge != 0);
}

static const char *chg_limit_choices[] = { "Off (100%)", "80%", "85%", "90%", "95%" };
static const char *chg_limit_choices_ko[] = { "꺼짐 (100%)", "80%", "85%", "90%", "95%" };
static const int chg_limit_vals[] = { 0, 80, 85, 90, 95 };
static int get_charge_limit(void) {
    for (int i = 0; i < 5; i++) if (g_cfg.charge_limit == chg_limit_vals[i]) return i;
    return 0;
}
static void set_charge_limit(int idx) {
    if (idx < 0) idx = 0;
    if (idx > 4) idx = 4;
    g_cfg.charge_limit = chg_limit_vals[idx];
    save_settings_conf();
    inni_power_set_charge_limit(g_cfg.charge_limit);
}

static const char *dma_buf_choices[] = { "32 KB", "64 KB", "128 KB", "256 KB" };
static const int dma_buf_vals[] = { 32, 64, 128, 256 };
static int get_audio_dma_kb(void) {
    for (int i = 0; i < 4; i++) if (g_cfg.audio_dma_kb == dma_buf_vals[i]) return i;
    return 1;
}
static void set_audio_dma_kb(int idx) {
    if (idx < 0) idx = 0;
    if (idx > 3) idx = 3;
    g_cfg.audio_dma_kb = dma_buf_vals[idx];
    save_settings_conf();
    inni_audio_set_dma_buffer_kb(g_cfg.audio_dma_kb);
}

static int get_screen_timeout(void) { return g_cfg.screen_timeout; }
static void set_screen_timeout(int v) {
    g_cfg.screen_timeout = v ? 1 : 0;
    save_settings_conf();
}

static int get_speaker_enabled(void) { return g_cfg.speaker_enabled; }
static void set_speaker_enabled(int v) {
    g_cfg.speaker_enabled = v ? 1 : 0;
    inni_audio_set_speaker_support_enabled(g_cfg.speaker_enabled != 0);
    save_settings_conf();
}

static int get_speaker_volume_pct(void) { return g_cfg.speaker_volume_pct; }
static void set_speaker_volume_pct(int v) {
    g_cfg.speaker_volume_pct = (v < 0) ? 0 : (v > 100 ? 100 : v);
    inni_audio_set_speaker_volume_pct(g_cfg.speaker_volume_pct);
    save_settings_conf();
}

static struct cfg_item cpu_items[] = {
    { "cpu_mode",         STR_CPU_GOVERNOR_EN,     STR_CPU_GOVERNOR_KO,     NULL, NULL, "cpu",     CFG_TYPE_CHOICE,   0, 4, 1, NULL, cpu_mode_choices, cpu_mode_choices_ko, 5, get_cpu_mode,     set_cpu_mode,     NULL, NULL },
    { "dynamic_max_mhz",  "Dynamic Max Clock",     "동적 최대 클럭",         "Max frequency in Dynamic mode", "동적 모드 최대 CPU 클럭", "cpu", CFG_TYPE_CHOICE, 0, 5, 1, NULL, dyn_max_choices, dyn_max_choices, 6, get_dynamic_max, set_dynamic_max, NULL, NULL },
    { "dual_core",        STR_DUAL_CORE_EN,        STR_DUAL_CORE_KO,        NULL, NULL, "cpu",     CFG_TYPE_TRISTATE, 0, 2, 1, NULL, NULL,             NULL,                0, get_dual_core,    set_dual_core,    NULL, NULL },
    { "screen_off_clamp", STR_SCREEN_OFF_CLAMP_EN, STR_SCREEN_OFF_CLAMP_KO, STR_CLAMP_TO_390MHZ_OFF_SCREEN_EN, STR_CLAMP_TO_390MHZ_OFF_SCREEN_KO, "sliders", CFG_TYPE_TRISTATE, 0, 2, 1, NULL, NULL, NULL, 0, get_screen_clamp, set_screen_clamp, NULL, NULL },
    { "fast_charge",      "Fast Charging (800mA)", "고속 충전 (800mA)",      "Boost MT6323 charger from 450mA to 800mA", "충전 전류를 450mA에서 800mA로 증가", "battery", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_fast_charge, set_fast_charge, NULL, NULL },
    { "charge_limit",     "Charge Limit",          "충전 제한",              "Stop charging at target battery %", "목표 배터리 잔량에서 충전 중지", "battery", CFG_TYPE_CHOICE, 0, 4, 1, NULL, chg_limit_choices, chg_limit_choices_ko, 5, get_charge_limit, set_charge_limit, NULL, NULL },
    { "audio_dma_kb",     "Audio DMA Buffer",      "오디오 DMA 버퍼",        "Larger saves battery (32KB in Transparency)", "클수록 배터리 절약 (주변소리 모드 32KB 고정)", "sliders", CFG_TYPE_CHOICE, 0, 3, 1, NULL, dma_buf_choices, dma_buf_choices, 4, get_audio_dma_kb, set_audio_dma_kb, NULL, NULL },
    { "speaker_enabled",  "External Speaker",      "외장 스피커",            "Off by default (disables speaker support)", "기본 꺼짐 (끄면 스피커 지원 비활성화)", "volume-2", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_speaker_enabled, set_speaker_enabled, NULL, NULL },
    { "speaker_volume_pct", "Speaker Volume",      "스피커 음량",            "Separate volume for external speaker", "외장 스피커 전용 음량", "volume-2", CFG_TYPE_INT, 0, 100, 5, "%", NULL, NULL, 0, get_speaker_volume_pct, set_speaker_volume_pct, NULL, NULL },
    { "screen_timeout",   "Screen Timeout (1m)",   "화면 자동 꺼짐 (1분)",    "Sleep after 1 min; click Center to wake", "1분 후 화면 꺼짐, 센터 버튼으로 켜기", "clock", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_screen_timeout, set_screen_timeout, NULL, NULL },
    { NULL,               STR_LIVE_CLOCK_EN,       STR_LIVE_CLOCK_KO,       NULL, NULL, "activity",CFG_TYPE_INFO,     0, 0, 0, NULL, NULL,             NULL,                0, NULL,             NULL,             info_cpu, NULL },
};

static struct cfg_item datetime_items[] = {
    { NULL, STR_PREVIEW_EN,      STR_PREVIEW_KO,      NULL, NULL, "clock", CFG_TYPE_INFO,   0,    0,    0, NULL, NULL,         NULL,            0, NULL,          NULL,          info_dt_preview, NULL },
    { NULL, STR_YEAR_EN,         STR_YEAR_KO,         NULL, NULL, "clock", CFG_TYPE_INT,    2020, 2099, 1, NULL, NULL,         NULL,            0, get_dt_year,   set_dt_year,   NULL, NULL },
    { NULL, STR_MONTH_EN,        STR_MONTH_KO,        NULL, NULL, "clock", CFG_TYPE_INT,    1,    12,   1, NULL, NULL,         NULL,            0, get_dt_month,  set_dt_month,  NULL, NULL },
    { NULL, STR_DAY_EN,          STR_DAY_KO,          NULL, NULL, "clock", CFG_TYPE_INT,    1,    31,   1, NULL, NULL,         NULL,            0, get_dt_day,    set_dt_day,    NULL, NULL },
    { NULL, STR_AM_PM_EN,        STR_AM_PM_KO,        NULL, NULL, "clock", CFG_TYPE_CHOICE, 0,    1,    1, NULL, ampm_choices, ampm_choices_ko, 2, get_dt_ampm,   set_dt_ampm,   NULL, NULL },
    { NULL, STR_HOUR_EN,         STR_HOUR_KO,         NULL, NULL, "clock", CFG_TYPE_INT,    1,    12,   1, NULL, NULL,         NULL,            0, get_dt_hour12, set_dt_hour12, NULL, NULL },
    { NULL, STR_MINUTE_EN,       STR_MINUTE_KO,       NULL, NULL, "clock", CFG_TYPE_INT,    0,    59,   1, NULL, NULL,         NULL,            0, get_dt_minute, set_dt_minute, NULL, NULL },
    { NULL, STR_APPLY_TO_RTC_EN, STR_APPLY_TO_RTC_KO, NULL, NULL, "check", CFG_TYPE_ACTION, 0,    0,    0, NULL, NULL,         NULL,            0, NULL,          NULL,          NULL, apply_datetime_to_rtc },
};

static struct cfg_item bt_items[] = {
    { NULL,       STR_BLUETOOTH_RADIO_EN, STR_BLUETOOTH_RADIO_KO, NULL, NULL, "bluetooth",  CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL,             NULL,             0, get_bt_enabled,  set_bt_enabled,  NULL, NULL },
    { NULL,       STR_STATUS_EN,          STR_STATUS_KO,          NULL, NULL, "info",       CFG_TYPE_INFO,   0, 0, 0, NULL, NULL,             NULL,             0, NULL,            NULL,            info_bt_status, NULL },
    { NULL,       STR_RECEIVER_MODE_EN,   STR_RECEIVER_MODE_KO,   STR_ACT_AS_BT_AUDIO_SINK_EN, STR_ACT_AS_BT_AUDIO_SINK_KO, "radio", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_bt_receiver, set_bt_receiver, NULL, NULL },
    { "bt_codec", STR_A2DP_CODEC_EN,      STR_A2DP_CODEC_KO,      NULL, NULL, "sliders",    CFG_TYPE_CHOICE, 0, 2, 1, NULL, bt_codec_choices, bt_codec_choices, 3, get_bt_codec,    set_bt_codec,    NULL, NULL },
    { NULL,       STR_SCAN_DEVICES_EN,    STR_SCAN_DEVICES_KO,    NULL, NULL, "refresh-cw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL,             NULL,             0, NULL,            NULL,            NULL, act_bt_scan },
    { NULL,       STR_DISCONNECT_EN,      STR_DISCONNECT_KO,      NULL, NULL, "power",      CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL,             NULL,             0, NULL,            NULL,            NULL, act_bt_disconnect },
};

static int get_wifi_enable(void) { return inni_wifi_is_enabled() ? 1 : 0; }
static void set_wifi_enable(int v)
{
    inni_wifi_init();
    inni_wifi_set_enabled(v != 0);
    show_toast(v ? TR_ID(STR_WI_FI_ENABLED) : TR_ID(STR_WI_FI_DISABLED), 1200);
}
static void info_wifi_status(char *buf, size_t len)
{
    if (g_wifi_ext_owner[0])
        snprintf(buf, len, TR("Controlled by %s", "%s에서 제어 중"), g_wifi_ext_owner);
    else
        snprintf(buf, len, "%s", inni_wifi_get_status_str());
}
static void info_wifi_ip(char *buf, size_t len)
{
    char ip[32] = "";
    inni_wifi_get_ip(ip, sizeof(ip));
    snprintf(buf, len, "%s", ip[0] ? ip : TR_ID(STR_NONE));
}
static void act_wifi_scan(void)
{
    inni_wifi_init();
    if (!inni_wifi_is_enabled())
        inni_wifi_set_enabled(true);
    inni_wifi_start_scan();
    show_toast(TR_ID(STR_SCANNING_WI_FI), 1500);
}
static void act_wifi_disconnect(void)
{
    inni_wifi_disconnect();
    show_toast(TR_ID(STR_WI_FI_DISCONNECTED), 1200);
}

static struct cfg_item wifi_items[] = {
    { NULL, STR_WI_FI_POWER_EN,   STR_WI_FI_POWER_KO,   NULL, NULL, "wifi",       CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_wifi_enable, set_wifi_enable, NULL, NULL },
    { NULL, STR_STATUS_EN,        STR_STATUS_KO,        NULL, NULL, "info",       CFG_TYPE_INFO,   0, 0, 0, NULL, NULL, NULL, 0, NULL,            NULL,            info_wifi_status, NULL },
    { NULL, STR_IP_ADDRESS_EN,    STR_IP_ADDRESS_KO,    NULL, NULL, "globe",      CFG_TYPE_INFO,   0, 0, 0, NULL, NULL, NULL, 0, NULL,            NULL,            info_wifi_ip, NULL },
    { NULL, STR_SCAN_NETWORKS_EN, STR_SCAN_NETWORKS_KO, NULL, NULL, "refresh-cw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL,            NULL,            NULL, act_wifi_scan },
    { NULL, STR_DISCONNECT_EN,    STR_DISCONNECT_KO,    NULL, NULL, "power",      CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL,            NULL,            NULL, act_wifi_disconnect },
};

static struct cfg_item usb_items[] = {
    { "usb_ipod_mode", STR_IPOD_USB_MODE_EN,    STR_IPOD_USB_MODE_KO,    STR_SPOOF_IPOD_5_5G_OVER_USB_EN, STR_SPOOF_IPOD_5_5G_OVER_USB_KO, "usb",        CFG_TYPE_TRISTATE, 0, 2, 1, NULL, NULL, NULL, 0, get_usb_ipod, set_usb_ipod, NULL, NULL },
    { "usb_perf_tune", STR_USB_PERFORMANCE_EN,  STR_USB_PERFORMANCE_KO,  STR_BOOST_USB_GADGET_THROUGHPUT_EN, STR_BOOST_USB_GADGET_THROUGHPUT_KO, "sliders", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_usb_perf, set_usb_perf, NULL, NULL },
    { NULL,            STR_USB_MASS_STORAGE_EN, STR_USB_MASS_STORAGE_KO, NULL, NULL, "hard-drive", CFG_TYPE_TOGGLE,   0, 1, 1, NULL, NULL, NULL, 0, get_usb_ums,  set_usb_ums,  NULL, NULL },
    { NULL,            STR_SYNC_STORAGE_EN,     STR_SYNC_STORAGE_KO,     NULL, NULL, "refresh-cw", CFG_TYPE_ACTION,   0, 0, 0, NULL, NULL, NULL, 0, NULL,         NULL,         NULL, act_sync_disks },
    { NULL,            STR_DROP_CACHES_EN,      STR_DROP_CACHES_KO,      STR_FREE_LINUX_PAGE_CACHE_EN, STR_FREE_LINUX_PAGE_CACHE_KO, "trash-2", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_drop_caches },
};

static struct cfg_item power_items[] = {
    { "lang",       STR_LANGUAGE_EN,       STR_LANGUAGE_KO,       NULL, NULL, "globe",      CFG_TYPE_CHOICE, 0, 1, 1, NULL, lang_choices, lang_choices, 2, get_lang,       set_lang,       NULL, NULL },
    { "screenshot", STR_SCREENSHOT_EN,     STR_SCREENSHOT_KO,     STR_MENU_PLAY_SAVES_TO_SCREENSHOTS_EN, STR_MENU_PLAY_SAVES_TO_SCREENSHOTS_KO, "camera", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_screenshot, set_screenshot, NULL, NULL },
    { "debug_log",  STR_Y1_DEBUG_LOG_EN,   STR_Y1_DEBUG_LOG_KO,   STR_WRITE_SYSTEM_Y1_DEBUG_TXT_EN, STR_WRITE_SYSTEM_Y1_DEBUG_TXT_KO, "info", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_debug_log,  set_debug_log,  NULL, NULL },
    { NULL,         STR_CLEAR_LOG_EN,      STR_CLEAR_LOG_KO,      STR_DELETE_Y1_DEBUG_TXT_EN, STR_DELETE_Y1_DEBUG_TXT_KO, "trash-2",    CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL,           NULL,           NULL, act_clear_log },
    { NULL,         STR_RESET_SETTINGS_EN, STR_RESET_SETTINGS_KO, NULL, NULL, "rotate-ccw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL,           NULL,           NULL, act_reset_settings },
};

static void act_quit_running_app(void);

static struct cfg_item launch_items[] = {
    { NULL, STR_DEFAULT_LAUNCH_APP_EN, STR_DEFAULT_LAUNCH_APP_KO, NULL, NULL, "play",       CFG_TYPE_CHOICE, 0, 0, 1, NULL, g_boot_choice_ptrs, g_boot_choice_ptrs_ko, 0, get_default_player, set_default_player, NULL, NULL },
    { NULL, STR_RESCAN_SOFTWARE_EN,    STR_RESCAN_SOFTWARE_KO,    NULL, NULL, "refresh-cw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL,               NULL,                  0, NULL,               NULL,               NULL, scan_launch_apps },
    { NULL, "Quit Running App",        "실행 중인 앱 종료",        NULL, NULL, "x",          CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL,               NULL,                  0, NULL,               NULL,               NULL, act_quit_running_app },
};

static void rebuild_default_boot_choices(void)
{
    g_boot_choice_count = 0;
    snprintf(g_boot_choice_names[0],    sizeof(g_boot_choice_names[0]),    "ConfigApp");
    snprintf(g_boot_choice_names_ko[0], sizeof(g_boot_choice_names_ko[0]), "ConfigApp");
    snprintf(g_boot_choice_vals[0],     sizeof(g_boot_choice_vals[0]),     "configapp");
    snprintf(g_boot_choice_ids[0],      sizeof(g_boot_choice_ids[0]),      "configapp");
    g_boot_choice_ptrs[0]    = g_boot_choice_names[0];
    g_boot_choice_ptrs_ko[0] = g_boot_choice_names_ko[0];
    g_boot_choice_count = 1;

    for (int i = 0; i < g_launch_count && g_boot_choice_count < MAX_BOOT_CHOICES; i++) {
        const struct launch_entry *le = &g_launch_apps[i];
        if (!le->exec_path[0] || strcmp(le->exec_path, "__ANDROID__") == 0)
            continue;
        int n = g_boot_choice_count;
        snprintf(g_boot_choice_names[n],    sizeof(g_boot_choice_names[n]),    "%s", le->name);
        snprintf(g_boot_choice_names_ko[n], sizeof(g_boot_choice_names_ko[n]), "%s",
                 le->name_ko[0] ? le->name_ko : le->name);
        snprintf(g_boot_choice_vals[n],     sizeof(g_boot_choice_vals[n]),     "%s", le->exec_path);
        const char *id_src = le->id[0] ? le->id : (le->folder[0] == '.' ? le->folder + 1 : le->folder);
        snprintf(g_boot_choice_ids[n],      sizeof(g_boot_choice_ids[n]),      "%s", id_src);
        g_boot_choice_ptrs[n]    = g_boot_choice_names[n];
        g_boot_choice_ptrs_ko[n] = g_boot_choice_names_ko[n];
        g_boot_choice_count++;
    }

    launch_items[0].choices     = g_boot_choice_ptrs;
    launch_items[0].choices_ko  = g_boot_choice_ptrs_ko;
    launch_items[0].num_choices = g_boot_choice_count;
    launch_items[0].max_val     = (g_boot_choice_count > 0) ? (g_boot_choice_count - 1) : 0;
}

static struct cfg_item serial_items[] = {
    { NULL, STR_SERIAL_CONSOLE_EN, STR_SERIAL_CONSOLE_KO, STR_ENABLE_DUAL_USB_ACM_SHELL_EN, STR_ENABLE_DUAL_USB_ACM_SHELL_KO, "terminal", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_serial_active, set_serial_active, NULL, NULL },
    { NULL, STR_USB_ACM_PORTS_EN,  STR_USB_ACM_PORTS_KO,  NULL, NULL, "info",     CFG_TYPE_INFO,   0, 0, 0, NULL, NULL, NULL, 0, NULL,              NULL,              info_serial_ports, NULL },
    { NULL, STR_ADB_DAEMON_EN,     STR_ADB_DAEMON_KO,     STR_ADB_DESC_EN, STR_ADB_DESC_KO, "terminal", CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL, NULL, 0, get_adb_active,    set_adb_active,    NULL, NULL },
};

static struct cfg_item debug_items[] = {
    { NULL, STR_SAVE_DEBUG_INFO_EN, STR_SAVE_DEBUG_INFO_KO, STR_WRITE_DEBUGINFO_TXT_TO_SD_EN, STR_WRITE_DEBUGINFO_TXT_TO_SD_KO, "hard-drive", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_save_debug_info },
};

static struct cfg_item exit_power_items[] = {
    { NULL, STR_EXIT_CONFIGAPP_EN, STR_EXIT_CONFIGAPP_KO, NULL, NULL, "arrow-left", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_return_bootmenu },
    { NULL, "Quit Running App",    "실행 중인 앱 종료",    NULL, NULL, "x",          CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_quit_running_app },
    { NULL, STR_REBOOT_DEVICE_EN,  STR_REBOOT_DEVICE_KO,  NULL, NULL, "rotate-ccw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_reboot },
    { NULL, STR_SHUT_DOWN_EN,      STR_SHUT_DOWN_KO,      NULL, NULL, "power",      CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_poweroff },
};

static struct cfg_item applet_items[] = {
    { NULL, "Rescan Applets", "애플릿 다시 검색", NULL, NULL, "refresh-cw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, scan_applets },
};

static void act_rescan_modules(void)
{
    mod_ui_scan();
    inni_mod_send_control("mod.reload", NULL, NULL);
    show_toast(g_cfg.lang ? "모듈 다시 검색됨" : "Modules rescanned", 1200);
}

static void act_restart_modd(void)
{
    inni_mod_ensure_daemon();
    inni_mod_send_control("mod.reload", NULL, NULL);
    mod_ui_scan();
    show_toast(g_cfg.lang ? "모듈 데몬 다시 로드됨" : "Module daemon reloaded", 1200);
}

static const char *hc_choices[]    = { "Off", "Light HC", "Dark HC", "Amber", "Mono" };
static const char *hc_choices_ko[] = { "끔",  "라이트 고대비", "다크 고대비", "앰버", "흑백" };

static int  get_a11y_hc(void)     { struct inni_a11y_config c; inni_a11y_get(&c); return c.high_contrast_mode; }
static void set_a11y_hc(int v)    { struct inni_a11y_config c; inni_a11y_get(&c); c.high_contrast_mode = v; inni_a11y_set(&c); gfx_refresh_a11y_palette(); }
static int  get_a11y_rm(void)     { struct inni_a11y_config c; inni_a11y_get(&c); return c.reduce_motion ? 1 : 0; }
static void set_a11y_rm(int v)    { struct inni_a11y_config c; inni_a11y_get(&c); c.reduce_motion = (v != 0); inni_a11y_set(&c); }
static int  get_a11y_bs(void)     { struct inni_a11y_config c; inni_a11y_get(&c); return c.button_shapes ? 1 : 0; }
static void set_a11y_bs(int v)    { struct inni_a11y_config c; inni_a11y_get(&c); c.button_shapes = (v != 0); inni_a11y_set(&c); }
static int  get_a11y_fsize(void)  { struct inni_a11y_config c; inni_a11y_get(&c); return c.font_scale_pct; }
static void set_a11y_fsize(int v) { struct inni_a11y_config c; inni_a11y_get(&c); c.font_scale_pct = v; inni_a11y_set(&c); }
static int  get_a11y_lim(void)    { struct inni_a11y_config c; inni_a11y_get(&c); return c.audio_limit_pct; }
static void set_a11y_lim(int v)   { struct inni_a11y_config c; inni_a11y_get(&c); c.audio_limit_pct = v; inni_a11y_set(&c); }
static int  get_a11y_mono(void)   { struct inni_a11y_config c; inni_a11y_get(&c); return c.mono_audio ? 1 : 0; }
static void set_a11y_mono(int v)  { struct inni_a11y_config c; inni_a11y_get(&c); c.mono_audio = (v != 0); inni_a11y_set(&c); }
static int  get_a11y_bal(void)    { struct inni_a11y_config c; inni_a11y_get(&c); return c.audio_balance; }
static void set_a11y_bal(int v)   { struct inni_a11y_config c; inni_a11y_get(&c); c.audio_balance = v; inni_a11y_set(&c); }
static int  get_a11y_lp(void)     { struct inni_a11y_config c; inni_a11y_get(&c); return c.long_press_ms; }
static void set_a11y_lp(int v)    { struct inni_a11y_config c; inni_a11y_get(&c); c.long_press_ms = v; inni_a11y_set(&c); }
static int  get_a11y_mspd(void)   { return inni_a11y_marquee_speed_px(); }
static void set_a11y_mspd(int v)  { struct inni_a11y_config c; inni_a11y_get(&c); c.marquee_speed_px = v; inni_a11y_set(&c); }
static int  get_keyclick_en(void) { return g_cfg.keyclick_enabled; }
static void set_keyclick_en(int v)
{
    g_cfg.keyclick_enabled = v ? 1 : 0;
    inni_sfx_set_config(g_cfg.keyclick_enabled != 0, g_cfg.keyclick_volume);
    save_settings_conf();
    if (g_cfg.keyclick_enabled)
        inni_sfx_play(INNI_SFX_CLICK);
}
static int  get_keyclick_vol(void) { return g_cfg.keyclick_volume; }
static void set_keyclick_vol(int v)
{
    g_cfg.keyclick_volume = (v < 10) ? 10 : (v > 100 ? 100 : v);
    inni_sfx_set_config(g_cfg.keyclick_enabled != 0, g_cfg.keyclick_volume);
    save_settings_conf();
    if (g_cfg.keyclick_enabled)
        inni_sfx_play(INNI_SFX_CLICK);
}

static struct cfg_item a11y_items[] = {
    { NULL, "High Contrast",               "고대비 모드",          "Light, Dark, Amber or Mono",     "라이트, 다크, 앰버, 흑백",       "eye",           CFG_TYPE_CHOICE, 0,    4,    1,   NULL, hc_choices, hc_choices_ko, 5, get_a11y_hc,    set_a11y_hc,    NULL, NULL },
    { "extra_dim_pct",  "Extra Dim",       "추가 어둡게",          "Dim below minimum hardware brightness", "최소 하드웨어 밝기보다 더 어둡게", "sun", CFG_TYPE_INT, 0, 80, 10, "%", NULL, NULL, 0, get_extra_dim, set_extra_dim, NULL, NULL },
    { "invert_colors",  "Invert Colors",   "화면 색상 반전",       "Invert all display colors",      "모든 화면 색상 반전",            "sliders",       CFG_TYPE_TOGGLE, 0,    1,    1,   NULL, NULL,       NULL,          0, get_invert_colors, set_invert_colors, NULL, NULL },
    { "color_filter",   "Color Filter",    "색맹 필터",            "Color blindness correction filter", "색맹 보정 컬러 필터",         "sliders",       CFG_TYPE_CHOICE, 0,    4,    1,   NULL, color_filter_choices, color_filter_ko, 5, get_color_filter, set_color_filter, NULL, NULL },
    { "color_overlay_mode", "Color Overlay", "컬러 오버레이",      "Apply a tinted screen overlay",  "화면에 색상 오버레이 적용",      "sliders",       CFG_TYPE_CHOICE, 0,    5,    1,   NULL, overlay_choices, overlay_choices_ko, 6, get_overlay_mode, set_overlay_mode, NULL, NULL },
    { "color_overlay_opacity", "Overlay Opacity", "오버레이 투명도", "Overlay tint strength",        "오버레이 강도",                  "sliders",       CFG_TYPE_INT,    0,    80,   10,  "%",  NULL,       NULL,          0, get_overlay_opacity, set_overlay_opacity, NULL, NULL },
    { "sw_contrast",    "Software Contrast", "소프트웨어 대비",    "Adjust display contrast in software", "소프트웨어 화면 대비 조절",  "sliders",       CFG_TYPE_INT,    50,   200,  10,  "%",  NULL,       NULL,          0, get_sw_contrast, set_sw_contrast, NULL, NULL },
    { "sw_brightness",  "Software Brightness", "소프트웨어 밝기",  "Adjust display brightness in software", "소프트웨어 화면 밝기 조절", "sun",          CFG_TYPE_INT,    -50,  50,   5,   "%",  NULL,       NULL,          0, get_sw_brightness, set_sw_brightness, NULL, NULL },
    { NULL, "Reduce Motion",               "동작 줄이기",          "Crossfade instead of sliding",   "슬라이드 대신 페이드 전환",      "activity",      CFG_TYPE_TOGGLE, 0,    1,    1,   NULL, NULL,       NULL,          0, get_a11y_rm,    set_a11y_rm,    NULL, NULL },
    { NULL, "Highlight/Underline Buttons", "버튼 강조 및 밑줄",    "Underline interactive labels",   "버튼 텍스트에 밑줄 및 강조",     "type",          CFG_TYPE_TOGGLE, 0,    1,    1,   NULL, NULL,       NULL,          0, get_a11y_bs,    set_a11y_bs,    NULL, NULL },
    { NULL, "Font Size",                   "글꼴 크기",            "Global text scale (85% - 130%)", "전체 텍스트 크기 (85% - 130%)",  "type",          CFG_TYPE_INT,    85,   130,  5,   "%",  NULL,       NULL,          0, get_a11y_fsize, set_a11y_fsize, NULL, NULL },
    { NULL, "Marquee Speed",               "텍스트 스크롤 속도",   NULL,                             NULL,                             "fast-forward",  CFG_TYPE_INT,    45,   180,  15,  "px/s",NULL,      NULL,          0, get_a11y_mspd,  set_a11y_mspd,  NULL, NULL },
    { NULL, "Audio Output Limit",          "오디오 출력 제한",     "Max safe listening volume",      "최대 안전 청취 음량",            "volume-2",      CFG_TYPE_INT,    30,   100,  5,   "%",  NULL,       NULL,          0, get_a11y_lim,   set_a11y_lim,   NULL, NULL },
    { NULL, "Mono Audio",                  "모노 오디오",          "Combine left & right channels",  "좌우 채널을 모노로 합침",        "music",         CFG_TYPE_TOGGLE, 0,    1,    1,   NULL, NULL,       NULL,          0, get_a11y_mono,  set_a11y_mono,  NULL, NULL },
    { NULL, "L/R Balance",                 "좌우 밸런스",          "-100 Left / 0 Center / +100 R",  "-100 왼쪽 / 0 중앙 / +100 오른쪽","sliders",       CFG_TYPE_INT,    -100, 100,  10,  "%",  NULL,       NULL,          0, get_a11y_bal,   set_a11y_bal,   NULL, NULL },
    { NULL, "Long Press Time",             "길게 누르기 시간",     "Hold duration for long press",   "길게 누르기 인식 시간",          "clock",         CFG_TYPE_INT,    300,  2000, 100, "ms", NULL,       NULL,          0, get_a11y_lp,    set_a11y_lp,    NULL, NULL },
    { "keyclick_enabled", "Keyclick",      "키클릭 사운드",        "Play UI click and navigation sounds", "UI 클릭 및 탐색 효과음 재생", "volume-2",   CFG_TYPE_TOGGLE, 0,    1,    1,   NULL, NULL,       NULL,          0, get_keyclick_en, set_keyclick_en, NULL, NULL },
    { "keyclick_volume",  "Keyclick Volume", "키클릭 음량",        "Adjust UI sound effect volume",  "UI 효과음 볼륨 조절",            "volume-2",      CFG_TYPE_INT,    10,   100,  10,  "%",  NULL,       NULL,          0, get_keyclick_vol, set_keyclick_vol, NULL, NULL },
};

static const char *const kbd_layout_choices[] = { "QWERTY", "AZERTY", "QWERTZ", "DVORAK" };
static int  get_kbd_layout(void)  { struct inni_kbd_config c; inni_kbd_get(&c); return c.layout; }
static void set_kbd_layout(int v) { struct inni_kbd_config c; inni_kbd_get(&c); c.layout = v; inni_kbd_set(&c); }
static int  get_kbd_lang_bit(int id) { struct inni_kbd_config c; inni_kbd_get(&c); return (c.enabled_langs_mask & (1u << id)) ? 1 : 0; }
static void set_kbd_lang_bit(int id, int v)
{
    struct inni_kbd_config c;
    inni_kbd_get(&c);
    if (v) {
        c.enabled_langs_mask |= (1u << id);
    } else {
        uint32_t next = c.enabled_langs_mask & ~(1u << id);
        if (next == 0) {
            show_toast(TR("At least one language required", "최소 1개 언어가 필요합니다"), 1200);
            return;
        }
        c.enabled_langs_mask = next;
    }
    inni_kbd_set(&c);
}
static int  get_kbd_lang_en(void)  { return get_kbd_lang_bit(INNI_KBD_LANG_ID_EN); }
static void set_kbd_lang_en(int v) { set_kbd_lang_bit(INNI_KBD_LANG_ID_EN, v); }
static int  get_kbd_lang_ko(void)  { return get_kbd_lang_bit(INNI_KBD_LANG_ID_KO); }
static void set_kbd_lang_ko(int v) { set_kbd_lang_bit(INNI_KBD_LANG_ID_KO, v); }
static int  get_kbd_lang_zh(void)  { return get_kbd_lang_bit(INNI_KBD_LANG_ID_ZH); }
static void set_kbd_lang_zh(int v) { set_kbd_lang_bit(INNI_KBD_LANG_ID_ZH, v); }
static struct cfg_item keyboard_items[] = {
    { NULL, "Layout",   "키보드 배열", NULL, NULL, "keyboard", CFG_TYPE_CHOICE, 0, 3, 1, NULL, kbd_layout_choices, kbd_layout_choices, 4, get_kbd_layout,  set_kbd_layout,  NULL, NULL },
    { NULL, "English",  "영어",       NULL, NULL, "globe",    CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL,               NULL,               0, get_kbd_lang_en, set_kbd_lang_en, NULL, NULL },
    { NULL, "한국어",    "한국어",      NULL, NULL, "globe",    CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL,               NULL,               0, get_kbd_lang_ko, set_kbd_lang_ko, NULL, NULL },
    { NULL, "简体中文",  "중국어(간체)", NULL, NULL, "globe",   CFG_TYPE_TOGGLE, 0, 1, 1, NULL, NULL,               NULL,               0, get_kbd_lang_zh, set_kbd_lang_zh, NULL, NULL },
};

static struct cfg_item module_items[] = {
    { NULL, "Rescan Modules",       "모듈 다시 검색",       NULL, NULL, "refresh-cw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_rescan_modules },
    { NULL, "Reload Module Daemon", "모듈 데몬 다시 로드",  NULL, NULL, "rotate-ccw", CFG_TYPE_ACTION, 0, 0, 0, NULL, NULL, NULL, 0, NULL, NULL, NULL, act_restart_modd },
};

static struct cfg_page g_pages[] = {
    /* Top-level Main Menu cards (Lucide SVG icons) */
    { "favorites",  "Favorites",              "즐겨찾기",                  "Hold Center on any item to pin",  "항목을 길게 눌러 즐겨찾기 추가",     "star",                0xFFF59E0BU, NULL,             0,                                                         false, false, false, false, false, false, false, false, true  },
    { "software",   "Software",               "소프트웨어",                STR_START_INSTALLED_SOFTWARE_EN,   STR_START_INSTALLED_SOFTWARE_KO,     "play",                0xFF10B981U, launch_items,     (int)(sizeof(launch_items) / sizeof(launch_items[0])),     false, false, true,  false, false, false, false, false, false },
    { "applets",    "Applets",                "애플릿",                    "Run alongside Software",          "소프트웨어와 함께 실행",             "layout-grid-circles", 0xFF0EA5E9U, applet_items,     (int)(sizeof(applet_items) / sizeof(applet_items[0])),     false, false, false, true,  false, false, false, false, false },
    { "modules",    "Modules",                "모듈",                      "Background plugins & scripts",    "백그라운드 플러그인 및 스크립트",    "blocks",              0xFF8B5CF6U, module_items,     (int)(sizeof(module_items) / sizeof(module_items[0])),     false, false, false, false, true,  false, false, false, false },
    { "settings",   STR_SETTINGS_EN,          STR_SETTINGS_KO,            "System & hardware settings",      "시스템 및 하드웨어 설정",            "settings",            0xFF64748BU, NULL,             0,                                                         false, false, false, false, false, true,  false, false, false },
    { "exit",       STR_EXIT_SHUT_DOWN_EN,    STR_EXIT_SHUT_DOWN_KO,      STR_EXIT_APP_OR_POWER_OFF_EN,      STR_EXIT_APP_OR_POWER_OFF_KO,        "power",               0xFFDC2626U, exit_power_items, (int)(sizeof(exit_power_items) / sizeof(exit_power_items[0])), false, false, false, false, false, false, false, false, false },
    /* Settings List sub-pages (in_settings_list = true, Lucide SVG icons) */
    { "status",     STR_SYSTEM_STATUS_EN,     STR_SYSTEM_STATUS_KO,       STR_BATTERY_CPU_RAM_DISK_EN,       STR_BATTERY_CPU_RAM_DISK_KO,         "activity",            0xFF16A34AU, status_items,     (int)(sizeof(status_items) / sizeof(status_items[0])),     false, false, false, false, false, false, true,  false, false },
    { "display",    STR_DISPLAY_HAPTICS_EN,   STR_DISPLAY_HAPTICS_KO,     STR_BRIGHTNESS_WHEEL_MOTOR_EN,     STR_BRIGHTNESS_WHEEL_MOTOR_KO,       "sun",                 0xFFD97706U, display_items,    (int)(sizeof(display_items) / sizeof(display_items[0])),   false, false, false, false, false, false, true,  false, false },
    { "a11y",       "Accessibility",          "손쉬운 사용",               "Contrast, motion, audio & hold",  "고대비, 동작, 오디오, 길게 누르기", "accessibility",       0xFF2563EBU, a11y_items,       (int)(sizeof(a11y_items) / sizeof(a11y_items[0])),         false, false, false, false, false, false, true,  false, false },
    { "keyboard",   "Keyboard",               "키보드",                    "Layout & languages",            "배열 및 언어 설정",                 "keyboard",            0xFF0EA5E9U, keyboard_items,   (int)(sizeof(keyboard_items) / sizeof(keyboard_items[0])), false, false, false, false, false, false, true,  false, false },
    { "clickwheel", "Clickwheel",             "클릭휠",                    "Touch, speed, accel & inertia",   "터치, 속도, 가속 및 관성",           "disc",                0xFFF59E0BU, clickwheel_items, (int)(sizeof(clickwheel_items) / sizeof(clickwheel_items[0])), false, false, false, false, false, false, true,  false, false },
    { "cpu",        STR_CPU_POWER_EN,         STR_CPU_POWER_KO,           STR_GOVERNOR_CORE_HOTPLUG_EN,      STR_GOVERNOR_CORE_HOTPLUG_KO,        "cpu",                 0xFF2563EBU, cpu_items,        (int)(sizeof(cpu_items) / sizeof(cpu_items[0])),           false, false, false, false, false, false, true,  false, false },
    { "datetime",   STR_DATE_TIME_EN,         STR_DATE_TIME_KO,           STR_S_12_HOUR_CLOCK_RTC_EN,        STR_S_12_HOUR_CLOCK_RTC_KO,          "clock",               0xFF0EA5E9U, datetime_items,   (int)(sizeof(datetime_items) / sizeof(datetime_items[0])), false, false, false, false, false, false, true,  false, false },
    { "bt",         STR_BLUETOOTH_EN,         STR_BLUETOOTH_KO,           STR_SCAN_PAIR_A2DP_CODEC_EN,       STR_SCAN_PAIR_A2DP_CODEC_KO,         "bluetooth",           0xFF0284C7U, bt_items,         (int)(sizeof(bt_items) / sizeof(bt_items[0])),             true,  false, false, false, false, false, true,  false, false },
    { "wifi",       STR_WI_FI_EN,             STR_WI_FI_KO,               STR_SCAN_CONNECT_WIRELESS_EN,      STR_SCAN_CONNECT_WIRELESS_KO,        "wifi",                0xFF0284C7U, wifi_items,       (int)(sizeof(wifi_items) / sizeof(wifi_items[0])),         false, true,  false, false, false, false, true,  false, false },
    { "usb",        STR_USB_STORAGE_EN,       STR_USB_STORAGE_KO,         STR_IPOD_MODE_DISK_SYNC_EN,        STR_IPOD_MODE_DISK_SYNC_KO,          "usb",                 0xFF7C3AEDU, usb_items,        (int)(sizeof(usb_items) / sizeof(usb_items[0])),           false, false, false, false, false, false, true,  false, false },
    { "serial",     STR_SERIAL_TERMINAL_EN,   STR_SERIAL_TERMINAL_KO,     STR_USB_ACM_ROOT_CONSOLE_EN,       STR_USB_ACM_ROOT_CONSOLE_KO,         "terminal",            0xFF0F766EU, serial_items,     (int)(sizeof(serial_items) / sizeof(serial_items[0])),     false, false, false, false, false, false, true,  false, false },
    { "debug",      STR_DEBUG_INFO_EN,        STR_DEBUG_INFO_KO,          STR_HARDWARE_SYSTEM_DUMP_EN,       STR_HARDWARE_SYSTEM_DUMP_KO,         "bug",                 0xFF6366F1U, debug_items,      (int)(sizeof(debug_items) / sizeof(debug_items[0])),       false, false, false, false, false, false, true,  true,  false },
    { "system",     "System",                 "시스템",                    STR_LANGUAGE_DEBUG_LOGS_EN,        STR_LANGUAGE_DEBUG_LOGS_KO,          "settings",            0xFF64748BU, power_items,      (int)(sizeof(power_items) / sizeof(power_items[0])),       false, false, false, false, false, false, true,  false, false },
};

#define NUM_PAGES ((int)(sizeof(g_pages) / sizeof(g_pages[0])))

static bool page_is_visible(int idx)
{
    if (idx < 0 || idx >= NUM_PAGES) return false;
    if (g_pages[idx].in_settings_list) return false;
    return true;
}

static bool settings_subpage_is_visible(int idx)
{
    if (idx < 0 || idx >= NUM_PAGES) return false;
    if (!g_pages[idx].in_settings_list) return false;
    if (strcmp(g_pages[idx].id, "clickwheel") == 0)
        return g_cfg.smooth_wheel != 0;
    return true;
}

static int settings_list_count(void)
{
    int n = 0;
    for (int i = 0; i < NUM_PAGES; i++)
        if (settings_subpage_is_visible(i)) n++;
    return n;
}

static int settings_list_page_at(int list_idx)
{
    int cur = 0;
    for (int i = 0; i < NUM_PAGES; i++) {
        if (!settings_subpage_is_visible(i)) continue;
        if (cur == list_idx) return i;
        cur++;
    }
    return -1;
}

static int visible_page_count(void)
{
    int n = 0;
    for (int i = 0; i < NUM_PAGES; i++)
        if (page_is_visible(i)) n++;
    return n;
}

static int visible_page_at(int vis_idx)
{
    int cur = 0;
    for (int i = 0; i < NUM_PAGES; i++) {
        if (!page_is_visible(i)) continue;
        if (cur == vis_idx) return i;
        cur++;
    }
    return 0;
}

/* =========================================================================
 * UI Navigation & Rendering State
 * ========================================================================= */
static int   g_home_sel = 0;
static int   g_home_row_scroll = 0;
static float g_home_row_scroll_anim = 0.0f;
static int   g_active_page = -1; /* -1 = Home Grid, >= 0 = Page index */
static int   g_return_page = -1; /* Parent page to return to on MENU (-1 = Home) */
static int   g_return_sel = 0;
static int   g_return_scroll = 0;
static int   g_item_sel = 0;
static int   g_item_scroll = 0;
static float g_item_scroll_anim = 0.0f;
static float g_trans_x = 0.0f;
static float g_bg_blur_anim = 0.0f;
static bool  g_editing_slider = false;
static int   g_slider_orig_val = 0;
static bool  g_editing_choice = false;
static int   g_choice_sel = 0;

/* App Switch Confirmation Modal (when launched from MeUI/Rockbox) */
static bool  g_switch_open = false;
static bool  g_switch_is_quit = false;
static int   g_switch_sel = 1;
static int   g_switch_target_idx = -1;
static pid_t g_switch_pid = 0;
static char  g_switch_cur_name[32] = "";

/* ABC Fast Scroll state */
static uint64_t g_scroll_last_ms = 0;
static int      g_scroll_fast_streak = 0;
static int      g_scroll_last_dir = 0;
static bool     g_abc_active = false;
static uint64_t g_abc_until_ms = 0;
static char     g_abc_label[8] = "";

static bool cfg_wheel_allow_wrap(int cur, int total, int dir, int tag)
{
    if (total <= 1 || !inni_wheel_pads_is_enabled())
        return true;

    static uint32_t s_wrap_gen = 0;
    static int      s_wrap_tag = -99;
    static bool     s_can_wrap_start = false;
    static bool     s_can_wrap_end = false;

    uint32_t tgen = inni_wheel_pads_get_touch_gen();
    if (tgen != s_wrap_gen || tag != s_wrap_tag) {
        s_wrap_gen = tgen;
        s_wrap_tag = tag;
        s_can_wrap_start = (cur == 0);
        s_can_wrap_end = (cur >= total - 1);
    }

    bool allowed = false;
    if (dir < 0 && cur == 0)
        allowed = s_can_wrap_start;
    else if (dir > 0 && cur >= total - 1)
        allowed = s_can_wrap_end;

    s_can_wrap_start = false;
    s_can_wrap_end = false;
    return allowed;
}

static inline float anim_damp(float rate_60hz, float dt_sec)
{
    float steps = dt_sec * 60.0f;
    if (steps <= 0.0f) return 0.0f;
    if (steps > 4.0f) steps = 4.0f;
    return 1.0f - powf(1.0f - rate_60hz, steps);
}

static uint64_t cfg_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int cfg_abc_bucket(const char *s, char *out_lbl, size_t lbl_sz)
{
    static const char *const k_cho[19] = {
        "ㄱ","ㄲ","ㄴ","ㄷ","ㄸ","ㄹ","ㅁ","ㅂ","ㅃ",
        "ㅅ","ㅆ","ㅇ","ㅈ","ㅉ","ㅊ","ㅋ","ㅌ","ㅍ","ㅎ"
    };
    if (!s || !*s) { snprintf(out_lbl, lbl_sz, "#"); return 0; }
    const unsigned char *u = (const unsigned char *)s;
    uint32_t cp = 0;
    if (u[0] < 0x80) cp = u[0];
    else if ((u[0] & 0xE0) == 0xC0 && u[1]) cp = ((u[0] & 0x1F) << 6) | (u[1] & 0x3F);
    else if ((u[0] & 0xF0) == 0xE0 && u[1] && u[2]) cp = ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);

    if (cp >= 'a' && cp <= 'z') cp -= 32;
    if (cp >= 'A' && cp <= 'Z') {
        snprintf(out_lbl, lbl_sz, "%c", (char)cp);
        return (int)(cp - 'A' + 1);
    }
    if (cp >= 0xAC00 && cp <= 0xD7A3) {
        int cho = (int)((cp - 0xAC00) / 588);
        snprintf(out_lbl, lbl_sz, "%s", k_cho[cho]);
        return 100 + cho;
    }
    snprintf(out_lbl, lbl_sz, "#");
    return 0;
}

static void draw_abc_badge(void)
{
    if (!g_abc_active || cfg_now_ms() >= g_abc_until_ms || !g_abc_label[0]) {
        g_abc_active = false;
        return;
    }
    gfx_reset_clip();
    int sz = 88;
    int bx = (UI_W - sz) / 2, by = (UI_H - sz) / 2;
    gfx_fill_round_rect(bx, by, sz, sz, 28, COL_ACCENT);
    gfx_stroke_round_rect(bx, by, sz, sz, 28, 3, COL_BORDER_HI);
    int tw = gfx_text_width(g_abc_label, 42.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx + (sz - tw) / 2, by + 20, g_abc_label, 42.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
}

static struct inni_bt_device g_bt_devs[INNI_BT_MAX_DEVICES];
static int g_bt_dev_count = 0;
static struct inni_bt_ble_device g_ble_devs[INNI_BT_BLE_MAX_DEVICES];
static int g_ble_dev_count = 0;

static void refresh_bt_list(void)
{
    g_bt_dev_count = inni_bt_get_devices(g_bt_devs, INNI_BT_MAX_DEVICES);
    g_ble_dev_count = inni_bt_ble_get_devices(g_ble_devs, INNI_BT_BLE_MAX_DEVICES);
}

static struct inni_wifi_network g_wifi_nets[INNI_WIFI_MAX_NETWORKS];
static int g_wifi_net_count = 0;

static void refresh_wifi_list(void)
{
    g_wifi_net_count = inni_wifi_get_networks(g_wifi_nets, INNI_WIFI_MAX_NETWORKS);
}

/* =========================================================================
 * Favorites Menu (Long-Press SELECT on any item/app/applet/page to pin)
 * ========================================================================= */
#define FAVORITES_CONF_PATH "/mnt/sdcard/.system/configapp/favorites.conf"
#define MAX_FAVORITES 48

enum fav_kind {
    FAV_ITEM = 0,
    FAV_APP,
    FAV_APPLET,
    FAV_PAGE
};

struct fav_entry {
    enum fav_kind kind;
    char          page_id[48];
    char          key[256];
};

static struct fav_entry g_favs[MAX_FAVORITES];
static int              g_fav_count = 0;

static void save_favorites(void)
{
    mkdir("/mnt/sdcard/.system", 0777);
    mkdir("/mnt/sdcard/.system/configapp", 0777);
    FILE *f = fopen(FAVORITES_CONF_PATH, "w");
    if (!f) return;
    for (int i = 0; i < g_fav_count; i++) {
        const struct fav_entry *fe = &g_favs[i];
        if (fe->kind == FAV_ITEM)
            fprintf(f, "item|%s|%s\n", fe->page_id, fe->key);
        else if (fe->kind == FAV_APP)
            fprintf(f, "app|%s\n", fe->key);
        else if (fe->kind == FAV_APPLET)
            fprintf(f, "applet|%s\n", fe->key);
        else if (fe->kind == FAV_PAGE)
            fprintf(f, "page|%s\n", fe->key);
    }
    fclose(f);
    sync();
}

static void load_favorites(void)
{
    g_fav_count = 0;
    FILE *f = fopen(FAVORITES_CONF_PATH, "r");
    if (!f) return;
    char line[384];
    while (fgets(line, sizeof(line), f) && g_fav_count < MAX_FAVORITES) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (!line[0] || line[0] == '#') continue;

        struct fav_entry fe;
        memset(&fe, 0, sizeof(fe));
        if (strncmp(line, "item|", 5) == 0) {
            char *p1 = line + 5;
            char *p2 = strchr(p1, '|');
            if (!p2 || !p2[1]) continue;
            *p2 = '\0';
            fe.kind = FAV_ITEM;
            snprintf(fe.page_id, sizeof(fe.page_id), "%s", p1);
            snprintf(fe.key, sizeof(fe.key), "%s", p2 + 1);
        } else if (strncmp(line, "app|", 4) == 0 && line[4]) {
            fe.kind = FAV_APP;
            snprintf(fe.key, sizeof(fe.key), "%s", line + 4);
        } else if (strncmp(line, "applet|", 7) == 0 && line[7]) {
            fe.kind = FAV_APPLET;
            snprintf(fe.key, sizeof(fe.key), "%s", line + 7);
        } else if (strncmp(line, "page|", 5) == 0 && line[5]) {
            fe.kind = FAV_PAGE;
            snprintf(fe.key, sizeof(fe.key), "%s", line + 5);
        } else {
            continue;
        }
        g_favs[g_fav_count++] = fe;
    }
    fclose(f);
}

static int fav_find(enum fav_kind kind, const char *page_id, const char *key)
{
    for (int i = 0; i < g_fav_count; i++) {
        if (g_favs[i].kind != kind) continue;
        if (kind == FAV_ITEM && strcmp(g_favs[i].page_id, page_id ? page_id : "") != 0)
            continue;
        if (strcmp(g_favs[i].key, key ? key : "") == 0)
            return i;
    }
    return -1;
}

static bool fav_toggle(enum fav_kind kind, const char *page_id, const char *key)
{
    int idx = fav_find(kind, page_id, key);
    if (idx >= 0) {
        for (int i = idx; i + 1 < g_fav_count; i++)
            g_favs[i] = g_favs[i + 1];
        g_fav_count--;
        save_favorites();
        return false;
    }
    if (g_fav_count >= MAX_FAVORITES)
        return false;
    struct fav_entry *fe = &g_favs[g_fav_count++];
    memset(fe, 0, sizeof(*fe));
    fe->kind = kind;
    if (page_id) snprintf(fe->page_id, sizeof(fe->page_id), "%s", page_id);
    if (key) snprintf(fe->key, sizeof(fe->key), "%s", key);
    save_favorites();
    return true;
}

static const struct cfg_item *fav_resolve_item(const struct fav_entry *fe)
{
    if (!fe || fe->kind != FAV_ITEM) return NULL;
    for (int p = 0; p < NUM_PAGES; p++) {
        if (strcmp(g_pages[p].id, fe->page_id) != 0) continue;
        for (int i = 0; i < g_pages[p].num_items; i++) {
            const struct cfg_item *it = &g_pages[p].items[i];
            if ((it->id && strcmp(it->id, fe->key) == 0) ||
                (it->label && strcmp(it->label, fe->key) == 0))
                return it;
        }
    }
    return NULL;
}

static int fav_resolve_app(const struct fav_entry *fe)
{
    if (!fe || fe->kind != FAV_APP) return -1;
    for (int i = 0; i < g_launch_count; i++) {
        if (strcmp(g_launch_apps[i].exec_path, fe->key) == 0)
            return i;
    }
    return -1;
}

static int fav_resolve_applet(const struct fav_entry *fe)
{
    if (!fe || fe->kind != FAV_APPLET) return -1;
    for (int i = 0; i < g_applet_count; i++) {
        if (strcmp(g_applets[i].folder, fe->key) == 0)
            return i;
    }
    return -1;
}

static int fav_resolve_page(const struct fav_entry *fe)
{
    if (!fe || fe->kind != FAV_PAGE) return -1;
    for (int p = 0; p < NUM_PAGES; p++) {
        if (strcmp(g_pages[p].id, fe->key) == 0)
            return p;
    }
    return -1;
}

static int cfg_item_index_for_row(const struct cfg_page *pg, int row)
{
    if (pg->is_favorites_page)
        return -1;
    if (pg->is_launch_page)
        return (row >= g_launch_count && row < g_launch_count + pg->num_items) ? (row - g_launch_count) : -1;
    if (pg->is_applet_page)
        return (row >= g_applet_count && row < g_applet_count + pg->num_items) ? (row - g_applet_count) : -1;
    if (pg->is_modules_page) {
        int mc = mod_ui_count();
        return (row >= mc && row < mc + pg->num_items) ? (row - mc) : -1;
    }
    return (row >= 0 && row < pg->num_items) ? row : -1;
}

static const struct cfg_item *cfg_item_for_row(const struct cfg_page *pg, int row)
{
    if (pg->is_favorites_page) {
        if (row >= 0 && row < g_fav_count && g_favs[row].kind == FAV_ITEM)
            return fav_resolve_item(&g_favs[row]);
        return NULL;
    }
    int idx = cfg_item_index_for_row(pg, row);
    return (idx >= 0) ? &pg->items[idx] : NULL;
}

static const char *cfg_row_label(const struct cfg_page *pg, int idx)
{
    const struct cfg_item *it = cfg_item_for_row(pg, idx);
    if (it) return TR(it->label, it->label_ko);
    if (pg->is_favorites_page && idx >= 0 && idx < g_fav_count) {
        const struct fav_entry *fe = &g_favs[idx];
        if (fe->kind == FAV_APP) {
            int ai = fav_resolve_app(fe);
            if (ai >= 0) return TR(g_launch_apps[ai].name, g_launch_apps[ai].name_ko[0] ? g_launch_apps[ai].name_ko : g_launch_apps[ai].name);
        } else if (fe->kind == FAV_APPLET) {
            int ai = fav_resolve_applet(fe);
            if (ai >= 0) return TR(g_applets[ai].name, g_applets[ai].name_ko[0] ? g_applets[ai].name_ko : g_applets[ai].name);
        } else if (fe->kind == FAV_PAGE) {
            int pi = fav_resolve_page(fe);
            if (pi >= 0) return TR(g_pages[pi].title, g_pages[pi].title_ko);
        }
        return fe->key;
    }
    if (pg->is_launch_page && idx >= 0 && idx < g_launch_count)
        return TR(g_launch_apps[idx].name, g_launch_apps[idx].name_ko[0] ? g_launch_apps[idx].name_ko : g_launch_apps[idx].name);
    if (pg->is_applet_page && idx >= 0 && idx < g_applet_count)
        return TR(g_applets[idx].name, g_applets[idx].name_ko[0] ? g_applets[idx].name_ko : g_applets[idx].name);
    if (pg->is_modules_page && idx >= 0 && idx < mod_ui_count()) {
        const struct mod_entry *me = mod_ui_get(idx);
        if (me) return TR(me->name, me->name_ko[0] ? me->name_ko : me->name);
    }
    int extra = idx - pg->num_items;
    if (pg->is_settings_hub) {
        int tp = settings_list_page_at(extra);
        if (tp >= 0) return TR(g_pages[tp].title, g_pages[tp].title_ko);
    }
    if (pg->is_wifi_page && extra >= 0 && extra < g_wifi_net_count) return g_wifi_nets[extra].ssid;
    if (pg->is_bt_page && extra >= 0 && extra < g_bt_dev_count) return g_bt_devs[extra].name;
    if (pg->is_bt_page && extra >= g_bt_dev_count && (extra - g_bt_dev_count) < g_ble_dev_count)
        return g_ble_devs[extra - g_bt_dev_count].name;
    return "";
}

static void format_12h_clock(char *buf, size_t len)
{
    time_t now = (time_t)inni_rtc_get_time();
    struct tm *tm = localtime(&now);
    if (!tm) {
        now = time(NULL);
        tm = localtime(&now);
    }
    if (!tm)
        tm = gmtime(&now);
    if (!tm) {
        snprintf(buf, len, "--:--");
        return;
    }
    int h12 = tm->tm_hour % 12;
    if (h12 == 0) h12 = 12;
    bool is_pm = (tm->tm_hour >= 12);
    if (g_cfg.lang == 1)
        snprintf(buf, len, "%s %d:%02d", ampm_choices_ko[is_pm ? 1 : 0], h12, tm->tm_min);
    else
        snprintf(buf, len, "%d:%02d %s", h12, tm->tm_min, is_pm ? "PM" : "AM");
}

static void draw_header(const char *title, const char *icon_name)
{
    gfx_set_text_shadow(false);
    gfx_fill_round_rect(8, 6, UI_W - 16, 48, 24, COL_SURFACE);

    char cpu_str[24];
    snprintf(cpu_str, sizeof(cpu_str), "%dM", g_cached_cpu_mhz);
    int cpu_w = gfx_text_width(cpu_str, 18.0f, UI_FONT_SEMIBOLD);

    int bat_pct = g_cached_bat_pct;
    bool bat_chg = g_cached_bat_chg;

    char time_str[24];
    format_12h_clock(time_str, sizeof(time_str));
    int time_w = gfx_text_width(time_str, 22.0f, UI_FONT_SEMIBOLD);

    int rx = UI_W - 22 - time_w;
    gfx_draw_text(rx, 17, time_str, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    rx -= 58 + 10;
    gfx_draw_battery_icon(rx, 14, bat_pct, bat_chg, 0);

    int cpu_pill_w = 26 + cpu_w + 10;
    rx -= cpu_pill_w + 6;
    gfx_fill_round_rect(rx, 13, cpu_pill_w, 34, 17, COL_SURFACE_HI);
    gfx_draw_icon("cpu", rx + 7, 20, 19, COL_TEXT);
    gfx_draw_text(rx + 28, 19, cpu_str, 18.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int max_pill_w = rx - 18;
    int title_w = gfx_text_width(title ? title : "", 23.5f, UI_FONT_SEMIBOLD);
    int pill_w = 40 + title_w + 16;
    if (pill_w > max_pill_w) pill_w = max_pill_w;
    if (pill_w < 80) pill_w = 80;
    gfx_fill_round_rect(12, 10, pill_w, 40, 20, COL_ACCENT);
    gfx_draw_icon(icon_name ? icon_name : "settings", 21, 18, 24, COL_ACCENT_TEXT);
    gfx_draw_text_ellipsize(52, 17, pill_w - 52, title ? title : "", 23.5f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
}

static void draw_toast_overlay(void)
{
    if (!toast_active())
        return;
    gfx_set_text_shadow(false);
    uint64_t now = cfg_now_ms();
    uint64_t el = now - g_toast_start_ms;
    uint64_t total = (uint64_t)g_toast_dur_ms;
    float t = 1.0f;
    if (el < 180ULL) t = (float)el / 180.0f;
    else if (total > 180ULL && el > total - 180ULL) t = (float)(total - el) / 180.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);

    int tw = gfx_text_width(g_toast_msg, 19.5f, UI_FONT_SEMIBOLD);
    int pw = tw + 40;
    if (pw > UI_W - 24) pw = UI_W - 24;
    int px = (UI_W - pw) / 2;
    int slide = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 32.0f);
    int py = UI_H - 58 + slide;
    uint32_t bg = (COL_MODAL_BG & 0x00FFFFFFU) | ((uint32_t)roundf(ease * 245.0f) << 24);
    uint32_t fg = (COL_TEXT & 0x00FFFFFFU) | ((uint32_t)roundf(ease * 255.0f) << 24);
    gfx_fill_round_rect(px, py, pw, 44, 22, bg);
    gfx_draw_text_ellipsize(px + 20, py + 11, pw - 40, g_toast_msg,
                            19.5f, UI_FONT_SEMIBOLD, fg);
}

static void render_home(int ox)
{
    gfx_reset_clip();
    draw_header("ConfigApp", "settings");

    int cols = 2;
    int pad_x = 12;
    int gap_x = 10;
    int gap_y = 12;
    int top_y = 62;
    int card_w = (UI_W - pad_x * 2 - 12 - gap_x) / cols; /* Room for scrollbar */
    int card_h = 138;
    int step_y = card_h + gap_y;
    int visible_rows = 2;

    int vis_n = visible_page_count();
    if (g_home_sel >= vis_n) g_home_sel = vis_n - 1;
    if (g_home_sel < 0) g_home_sel = 0;

    int sel_row = g_home_sel / cols;
    int total_rows = (vis_n + cols - 1) / cols;
    if (sel_row < g_home_row_scroll)
        g_home_row_scroll = sel_row;
    if (sel_row >= g_home_row_scroll + visible_rows)
        g_home_row_scroll = sel_row - visible_rows + 1;
    if (g_home_row_scroll > total_rows - visible_rows && total_rows >= visible_rows)
        g_home_row_scroll = total_rows - visible_rows;
    if (g_home_row_scroll < 0)
        g_home_row_scroll = 0;

    gfx_set_clip_y(60, UI_H - 4);
    uint64_t tnow = cfg_now_ms();
    for (int vi = 0; vi < vis_n; vi++) {
        int i = visible_page_at(vi);
        int col = vi % cols;
        int row = vi / cols;
        int x = pad_x + ox + col * (card_w + gap_x);
        int y = top_y + (int)roundf(((float)row - g_home_row_scroll_anim) * (float)step_y);
        if (y + card_h < 60 || y > UI_H) continue;
        bool sel = (vi == g_home_sel);
        float t = cfg_item_pill_get(-1, i, sel, tnow);
        /* Grid card: slightly round more on selection (24 -> 36), not a pill */
        int r = (int)roundf(24.0f + t * 12.0f);
        uint32_t bg = cfg_lerp_argb(COL_SURFACE, COL_SEL_BG, t);

        gfx_fill_round_rect(x, y, card_w, card_h, r, bg);
        if (sel)
            gfx_stroke_round_rect(x, y, card_w, card_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast())
            gfx_stroke_round_rect(x, y, card_w, card_h, r, 1, COL_BORDER);

        uint32_t badge_bg = (sel && !gfx_has_wallpaper()) ? COL_ACCENT : COL_SURFACE_HI;
        uint32_t icon_col = (sel && !gfx_has_wallpaper()) ? COL_ACCENT_TEXT : COL_TEXT;
        gfx_fill_round_rect(x + 14, y + 14, 54, 54, 22, badge_bg);
        gfx_draw_icon(g_pages[i].icon, x + 26, y + 26, 30, icon_col);

        gfx_set_text_shadow(false);
        gfx_set_marquee_active(sel);
        const char *ptitle = TR(g_pages[i].title, g_pages[i].title_ko);
        const char *psub = TR(g_pages[i].subtitle, g_pages[i].subtitle_ko);
        gfx_draw_text_ellipsize(x + 14, y + 73, card_w - 28,
                                ptitle, 26.0f, UI_FONT_SEMIBOLD, sel ? COL_SEL_TEXT : COL_TEXT);
        gfx_draw_text_ellipsize(x + 14, y + 105, card_w - 28,
                                psub, 21.5f, UI_FONT_REGULAR, COL_TEXT_DIM);
        gfx_set_marquee_active(false);
        gfx_set_text_shadow(false);

        if (sel) {
            gfx_draw_icon("chevron-right", x + card_w - 32, y + 26, 24, COL_SEL_TEXT);
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, top_y, visible_rows * step_y - gap_y,
                       g_home_row_scroll_anim, visible_rows, total_rows);
}

static void render_slider_modal(const struct cfg_item *it, float anim)
{
    gfx_set_text_shadow(false);
    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int mw = 420, mh = 156;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2 + y_off;

    gfx_fill_round_rect(mx, my, mw, mh, 36, COL_MODAL_BG);

    gfx_draw_text(mx + 24, my + 22, TR(it->label, it->label_ko),
                  24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int val = it->get_int ? it->get_int() : it->min_val;
    char vbuf[32];
    snprintf(vbuf, sizeof(vbuf), "%d%s", val, it->unit ? it->unit : "");
    int vw = gfx_text_width(vbuf, 24.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(mx + mw - 24 - vw, my + 22, vbuf, 24.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);

    int range = it->max_val - it->min_val;
    float target_ratio = (range > 0) ? (float)(val - it->min_val) / (float)range : 0.0f;
    if (g_slider_anim_item != it) {
        g_slider_anim_item = it;
        g_slider_anim_ratio = target_ratio;
    }
    bool is_neutral = (it->min_val < 0);
    gfx_draw_figma_slider(mx + 24, my + 74, mw - 48, 60, g_slider_anim_ratio, is_neutral, false);
}

static void render_choice_modal(const struct cfg_item *it, float anim)
{
    if (!it || it->num_choices <= 0) return;
    gfx_set_text_shadow(false);
    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int n = it->num_choices;
    int vis = (n > 4) ? 4 : n;
    int row_h = 46, gap = 6;
    int mw = 380;
    int mh = 72 + vis * (row_h + gap) + 12;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2 + y_off;

    gfx_fill_round_rect(mx, my, mw, mh, 30, COL_MODAL_BG);
    gfx_draw_text_ellipsize(mx + 22, my + 18, mw - 44, TR(it->label, it->label_ko),
                            23.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int cur = it->get_int ? it->get_int() : 0;
    int scroll = 0;
    if (g_choice_sel >= vis) scroll = g_choice_sel - vis + 1;
    if (scroll > n - vis) scroll = n - vis;
    if (scroll < 0) scroll = 0;

    for (int i = 0; i < vis; i++) {
        int ci = scroll + i;
        int ry = my + 58 + i * (row_h + gap);
        bool sel = (ci == g_choice_sel);
        gfx_fill_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2,
                            sel ? COL_SEL_BG : COL_MODAL_HI);
        if (sel) gfx_stroke_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2, 2, COL_BORDER_HI);
        const char *lbl = (g_cfg.lang == 1 && it->choices_ko) ? it->choices_ko[ci] : it->choices[ci];
        gfx_draw_text_ellipsize(mx + 34, ry + 11, mw - 92, lbl,
                                21.5f, UI_FONT_SEMIBOLD, sel ? COL_SEL_TEXT : COL_TEXT);
        if (ci == cur) {
            gfx_draw_icon("check", mx + mw - 50, ry + 13, 20,
                          sel ? COL_SEL_TEXT : COL_ACCENT);
        }
    }
}

static void render_switch_modal(float anim)
{
    if (!g_switch_is_quit && (g_switch_target_idx < 0 || g_switch_target_idx >= g_launch_count))
        return;
    gfx_set_text_shadow(false);
    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int mw = 410, mh = 196;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2 + y_off;

    gfx_fill_round_rect(mx, my, mw, mh, 30, COL_MODAL_BG);
    gfx_draw_text_ellipsize(mx + 24, my + 22, mw - 48,
                            g_switch_is_quit ? TR("Quit Running App?", "실행 중인 앱 종료?") : TR_ID(STR_CLOSE_APP_TITLE),
                            24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    char body[160];
    if (g_switch_is_quit) {
        snprintf(body, sizeof(body), TR("Close %s and stay in ConfigApp?", "%s을(를) 종료하고 ConfigApp에 남을까요?"),
                 g_switch_cur_name[0] ? g_switch_cur_name : "App");
    } else {
        snprintf(body, sizeof(body), TR_ID(STR_CLOSE_APP_BODY),
                 g_switch_cur_name[0] ? g_switch_cur_name : "App",
                 g_launch_apps[g_switch_target_idx].name);
    }
    gfx_draw_text_ellipsize(mx + 24, my + 66, mw - 48, body,
                            21.0f, UI_FONT_REGULAR, COL_TEXT_DIM);

    int bw = (mw - 60) / 2, bh = 50;
    int by = my + mh - bh - 20;
    int bx0 = mx + 22, bx1 = bx0 + bw + 16;

    gfx_fill_round_rect(bx0, by, bw, bh, bh / 2, g_switch_sel == 0 ? COL_SEL_BG : COL_MODAL_HI);
    if (g_switch_sel == 0) gfx_stroke_round_rect(bx0, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *no_lbl = TR_ID(STR_NO);
    int nw = gfx_text_width(no_lbl, 22.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx0 + (bw - nw) / 2, by + 13, no_lbl, 22.0f, UI_FONT_SEMIBOLD,
                  g_switch_sel == 0 ? COL_SEL_TEXT : COL_TEXT);

    gfx_fill_round_rect(bx1, by, bw, bh, bh / 2, g_switch_sel == 1 ? COL_ACCENT : COL_MODAL_HI);
    if (g_switch_sel == 1) gfx_stroke_round_rect(bx1, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *yes_lbl = TR_ID(STR_YES);
    int yw = gfx_text_width(yes_lbl, 22.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx1 + (bw - yw) / 2, by + 13, yes_lbl, 22.0f, UI_FONT_SEMIBOLD,
                  g_switch_sel == 1 ? COL_ACCENT_TEXT : COL_TEXT);
}

static void format_proc_friendly_name(const char *comm, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (!comm || !comm[0]) {
        snprintf(out, out_sz, "App");
        return;
    }
    if (strcmp(comm, "meui") == 0)
        snprintf(out, out_sz, "MeUI");
    else if (strcmp(comm, "rockbox") == 0)
        snprintf(out, out_sz, "Rockbox");
    else
        snprintf(out, out_sz, "%s", comm);
}

static pid_t find_running_app_pid(char *out_name, size_t out_sz)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t self = getpid();
    pid_t found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self) continue;
        char cpath[64], comm[64] = "";
        snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)pid);
        FILE *f = fopen(cpath, "r");
        if (!f) continue;
        if (fgets(comm, sizeof(comm), f)) {
            char *nl = strchr(comm, '\n');
            if (nl) *nl = '\0';
            if (strcmp(comm, "meui") == 0 || strcmp(comm, "rockbox") == 0) {
                found = pid;
                format_proc_friendly_name(comm, out_name, out_sz);
                fclose(f);
                break;
            }
        }
        fclose(f);
    }
    closedir(d);

    if (found == 0) {
        pid_t ppid = getppid();
        if (ppid > 1 && ppid != self) {
            char cpath[64], comm[64] = "";
            snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)ppid);
            FILE *f = fopen(cpath, "r");
            if (f) {
                if (fgets(comm, sizeof(comm), f)) {
                    char *nl = strchr(comm, '\n');
                    if (nl) *nl = '\0';
                    if (comm[0] &&
                        strcmp(comm, "init") != 0 &&
                        strcmp(comm, "sh") != 0 &&
                        strcmp(comm, "ash") != 0 &&
                        strcmp(comm, "busybox") != 0 &&
                        strcmp(comm, "configapp") != 0) {
                        found = ppid;
                        format_proc_friendly_name(comm, out_name, out_sz);
                    }
                }
                fclose(f);
            }
        }
    }
    return found;
}

static bool read_live_owner_file(const char *path, char *out_name, size_t out_sz)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    int pid = 0;
    char comm[64] = "";
    if (fscanf(f, "%d", &pid) == 1) {
        int c;
        while ((c = fgetc(f)) != EOF && c != '\n') {}
        if (fgets(comm, sizeof(comm), f)) {
            char *nl = strchr(comm, '\n');
            if (nl) *nl = '\0';
        }
    }
    fclose(f);

    if (pid <= 1 || pid == (int)getpid())
        return false;

    char ppath[64];
    snprintf(ppath, sizeof(ppath), "/proc/%d", pid);
    if (access(ppath, F_OK) != 0) {
        unlink(path);
        return false;
    }

    if (!comm[0]) {
        char cpath[64];
        snprintf(cpath, sizeof(cpath), "/proc/%d/comm", pid);
        FILE *cf = fopen(cpath, "r");
        if (cf) {
            if (fgets(comm, sizeof(comm), cf)) {
                char *nl = strchr(comm, '\n');
                if (nl) *nl = '\0';
            }
            fclose(cf);
        }
    }
    format_proc_friendly_name(comm, out_name, out_sz);
    return true;
}

static bool bt_external_owner(char *out_name, size_t out_sz)
{
    if (read_live_owner_file("/tmp/inni_bt_owner", out_name, out_sz) ||
        read_live_owner_file("/tmp/y1_bt_owner", out_name, out_sz))
        return true;

    DIR *d = opendir("/proc");
    if (!d) return false;
    pid_t self = getpid();
    bool found = false;
    struct dirent *de;
    while (!found && (de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self) continue;

        char fddir[64];
        snprintf(fddir, sizeof(fddir), "/proc/%d/fd", (int)pid);
        DIR *fdp = opendir(fddir);
        if (!fdp) continue;
        struct dirent *fde;
        while ((fde = readdir(fdp)) != NULL) {
            if (fde->d_name[0] == '.') continue;
            char linkpath[96], target[128];
            snprintf(linkpath, sizeof(linkpath), "%s/%s", fddir, fde->d_name);
            ssize_t len = readlink(linkpath, target, sizeof(target) - 1);
            if (len > 0) {
                target[len] = '\0';
                if (strcmp(target, "/dev/stpbt") == 0) {
                    char cpath[64], comm[64] = "";
                    snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)pid);
                    FILE *cf = fopen(cpath, "r");
                    if (cf) {
                        if (fgets(comm, sizeof(comm), cf)) {
                            char *nl = strchr(comm, '\n');
                            if (nl) *nl = '\0';
                        }
                        fclose(cf);
                    }
                    format_proc_friendly_name(comm, out_name, out_sz);
                    found = true;
                    break;
                }
            }
        }
        closedir(fdp);
    }
    closedir(d);
    return found;
}

static bool wifi_external_owner(char *out_name, size_t out_sz)
{
    if (read_live_owner_file("/tmp/inni_wifi_owner", out_name, out_sz) ||
        read_live_owner_file("/tmp/y1_wifi_owner", out_name, out_sz))
        return true;
    if (!inni_wifi_is_enabled() && access("/sys/class/net/wlan0", F_OK) == 0 &&
        find_running_app_pid(out_name, out_sz) > 0)
        return true;
    return false;
}

static void refresh_ext_radio_owners(void)
{
    if (!bt_external_owner(g_bt_ext_owner, sizeof(g_bt_ext_owner)))
        g_bt_ext_owner[0] = '\0';
    if (!wifi_external_owner(g_wifi_ext_owner, sizeof(g_wifi_ext_owner)))
        g_wifi_ext_owner[0] = '\0';
}

static void act_quit_running_app(void)
{
    pid_t run_pid = !g_boot_mode ? find_running_app_pid(g_switch_cur_name, sizeof(g_switch_cur_name)) : 0;
    if (run_pid <= 0) {
        show_toast(TR("No running app to quit", "종료할 실행 중인 앱 없음"), 1400);
        return;
    }
    g_switch_pid = run_pid;
    g_switch_is_quit = true;
    g_switch_target_idx = -1;
    g_switch_sel = 1;
    g_switch_open = true;
}

static void execute_app_switch(const char *exec_path, pid_t kill_pid)
{
    if (strcmp(exec_path, "__ANDROID__") == 0) {
        if (kill_pid > 0) {
            kill(kill_pid, SIGTERM);
            usleep(200000);
        }
        save_settings_conf();
        inni_sys_reboot();
        return;
    }

    mkdir("/tmp", 0777);
    FILE *lf = fopen("/tmp/configapp_launch", "w");
    if (lf) {
        fprintf(lf, "%s\n", exec_path);
        fclose(lf);
    }
    FILE *sf = fopen("/tmp/configapp_switching", "w");
    if (sf) {
        fprintf(sf, "1\n");
        fclose(sf);
    }
    sync();

    save_settings_conf();
    inni_input_close();
    gfx_shutdown();

    if (kill_pid > 0) {
        kill(kill_pid, SIGTERM);
        char ppath[64];
        snprintf(ppath, sizeof(ppath), "/proc/%d", (int)kill_pid);
        for (int i = 0; i < 30; i++) {
            if (access(ppath, F_OK) != 0) break;
            usleep(50000);
        }
        if (access(ppath, F_OK) == 0)
            kill(kill_pid, SIGKILL);
    }
    _exit(0);
}

static void render_page(int ox)
{
    gfx_reset_clip();
    const struct cfg_page *pg = &g_pages[g_active_page];
    draw_header(TR(pg->title, pg->title_ko), pg->icon);

    if (pg->is_bt_page || pg->is_wifi_page)
        refresh_ext_radio_owners();
    bool page_locked = (pg->is_bt_page && g_bt_ext_owner[0]) ||
                       (pg->is_wifi_page && g_wifi_ext_owner[0]);

    if (pg->is_bt_page && !page_locked)
        refresh_bt_list();
    if (pg->is_wifi_page && !page_locked)
        refresh_wifi_list();
    if (pg->is_debug_page && g_dbg_count == 0)
        refresh_debug_info();

    int extra_rows = 0;
    if (pg->is_favorites_page) extra_rows = g_fav_count;
    else if (pg->is_bt_page && !page_locked) extra_rows = g_bt_dev_count + g_ble_dev_count;
    else if (pg->is_wifi_page && !page_locked) extra_rows = g_wifi_net_count;
    else if (pg->is_launch_page) extra_rows = g_launch_count;
    else if (pg->is_applet_page) extra_rows = g_applet_count;
    else if (pg->is_modules_page) extra_rows = mod_ui_count();
    else if (pg->is_settings_hub) extra_rows = settings_list_count();
    else if (pg->is_debug_page) extra_rows = g_dbg_count;
    int total_rows = pg->num_items + extra_rows;
    if (pg->is_favorites_page && total_rows == 0) {
        const char *m1 = TR("No favorites yet", "즐겨찾기가 비어 있습니다");
        const char *m2 = TR("Hold Center on any item to add", "아무 항목이나 길게 눌러 추가하세요");
        int w1 = gfx_text_width(m1, 24.0f, UI_FONT_SEMIBOLD);
        int w2 = gfx_text_width(m2, 19.0f, UI_FONT_REGULAR);
        gfx_draw_icon("star", (UI_W - 44) / 2, 118, 44, COL_TEXT_MUTED);
        gfx_draw_text((UI_W - w1) / 2, 174, m1, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        gfx_draw_text((UI_W - w2) / 2, 208, m2, 19.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        return;
    }
    int list_top = 60;
    int row_h = 68;
    int gap = 6;
    int step = row_h + gap;
    int visible_rows = 4;

    if (g_item_sel < g_item_scroll)
        g_item_scroll = g_item_sel;
    if (g_item_sel >= g_item_scroll + visible_rows)
        g_item_scroll = g_item_sel - visible_rows + 1;
    if (g_item_scroll < 0)
        g_item_scroll = 0;

    gfx_set_clip_y(58, UI_H - 4);
    int first_idx = (int)floorf(g_item_scroll_anim) - 1;
    if (first_idx < 0) first_idx = 0;
    int last_idx = first_idx + visible_rows + 3;
    if (last_idx > total_rows) last_idx = total_rows;

    int x = 10 + ox;
    int w = UI_W - 30; /* Room for scrollbar */
    uint64_t tnow = cfg_now_ms();
    for (int idx = first_idx; idx < last_idx; idx++) {
        int y = list_top + (int)roundf(((float)idx - g_item_scroll_anim) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (idx == g_item_sel);
        float t = cfg_item_pill_get(g_active_page, idx, sel, tnow);
        int r = (int)roundf(18.0f + t * (float)(row_h / 2 - 18));
        uint32_t bg = cfg_lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(x, y, w, row_h, r, bg);
        if (sel)
            gfx_stroke_round_rect(x, y, w, row_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast())
            gfx_stroke_round_rect(x, y, w, row_h, r, 1, COL_BORDER);
        gfx_set_marquee_active(sel);

        const struct cfg_item *it = cfg_item_for_row(pg, idx);
        if (it) {
            bool item_disabled = page_locked && (it->type != CFG_TYPE_INFO);
            uint32_t title_col = item_disabled ? COL_TEXT_MUTED : COL_TEXT;
            gfx_draw_icon(it->icon ? it->icon : "sliders", x + 14, y + 20, 28, title_col);
            int right_reserve = 28;
            if (item_disabled) right_reserve = 96;
            else if (it->type == CFG_TYPE_TOGGLE) right_reserve = 82;
            else if (it->type == CFG_TYPE_TRISTATE) right_reserve = 106;
            else if (it->type == CFG_TYPE_ACTION) right_reserve = 44;
            else if (it->type == CFG_TYPE_CHOICE && it->get_int && it->choices) {
                int c = it->get_int();
                if (c < 0 || c >= it->num_choices) c = 0;
                const char *vs = (g_cfg.lang == 1 && it->choices_ko) ? it->choices_ko[c] : it->choices[c];
                right_reserve = gfx_text_width(vs, 20.0f, UI_FONT_SEMIBOLD) + 48;
            } else if (it->type == CFG_TYPE_INT && it->get_int) {
                char vb[32];
                snprintf(vb, sizeof(vb), "%d%s", it->get_int(), it->unit ? it->unit : "");
                right_reserve = gfx_text_width(vb, 20.0f, UI_FONT_SEMIBOLD) + 48;
            } else if (it->type == CFG_TYPE_INFO) {
                right_reserve = 200;
            }
            int text_w = w - 52 - right_reserve;
            if (text_w < 120) text_w = 120;
            int title_y = it->subtitle ? (y + 7) : (y + 20);
            gfx_draw_text_ellipsize(x + 52, title_y, text_w, TR(it->label, it->label_ko), 24.0f,
                                    UI_FONT_SEMIBOLD, title_col);
            if (it->subtitle) {
                gfx_draw_text_ellipsize(x + 52, y + 38, text_w, TR(it->subtitle, it->subtitle_ko),
                                        18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
            }

            if (item_disabled) {
                const char *badge = TR("In Use", "사용 중");
                int vw = gfx_text_width(badge, 18.5f, UI_FONT_SEMIBOLD);
                int bw = vw + 24;
                int bx = x + w - 16 - bw;
                gfx_fill_round_rect(bx, y + 16, bw, 36, 18, sel ? COL_SURFACE : COL_SURFACE_HI);
                gfx_draw_text(bx + 12, y + 21, badge, 18.5f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
            } else if (it->type == CFG_TYPE_TOGGLE && it->get_int) {
                int on = it->get_int();
                float t = cfg_sw_get(g_active_page, idx, on ? 1.0f : 0.0f, cfg_now_ms());
                int pw = 58, ph = 34;
                int px = x + w - 16 - pw;
                int py = y + (row_h - ph) / 2;
                gfx_fill_round_rect(px, py, pw, ph, 17, sel ? COL_SURFACE : COL_SURFACE_HI);
                int tx = px + (int)roundf(t * (float)(pw - 34));
                uint32_t thumb_col = cfg_lerp_argb(COL_WARN, COL_SUCCESS, t);
                gfx_fill_round_rect(tx, py, 34, 34, 14, thumb_col);
                gfx_draw_icon(t >= 0.5f ? "check" : "x", tx + 7, py + 7, 20, COL_SWITCH_ICON);
            } else if (it->type == CFG_TYPE_TRISTATE && it->get_int) {
                int st = it->get_int();
                if (st < 0) st = 0;
                if (st > 2) st = 2;
                float want = (st == 0) ? 0.0f : ((st == 1) ? 0.5f : 1.0f);
                float t = cfg_sw_get(g_active_page, idx, want, cfg_now_ms());
                int pw = 82, ph = 34;
                int px = x + w - 16 - pw;
                int py = y + (row_h - ph) / 2;
                gfx_fill_round_rect(px, py, pw, ph, 17, sel ? COL_SURFACE : COL_SURFACE_HI);
                int tx = px + (int)roundf(t * (float)(pw - 34));
                uint32_t thumb_col = (t < 0.5f)
                    ? cfg_lerp_argb(COL_WARN, COL_ACCENT, t * 2.0f)
                    : cfg_lerp_argb(COL_ACCENT, COL_SUCCESS, (t - 0.5f) * 2.0f);
                gfx_fill_round_rect(tx, py, 34, 34, 14, thumb_col);
                if (t < 0.25f) {
                    gfx_draw_icon("x", tx + 7, py + 7, 20, COL_SWITCH_ICON);
                } else if (t > 0.75f) {
                    gfx_draw_icon("check", tx + 7, py + 7, 20, COL_SWITCH_ICON);
                } else {
                    int sw = gfx_text_width("/", 20.0f, UI_FONT_SEMIBOLD);
                    gfx_draw_text(tx + (34 - sw) / 2, py + 5, "/", 20.0f, UI_FONT_SEMIBOLD, COL_SWITCH_ICON);
                }
            } else if (it->type == CFG_TYPE_CHOICE && it->get_int && it->choices) {
                int c = it->get_int();
                if (c < 0 || c >= it->num_choices) c = 0;
                const char *val_str = (g_cfg.lang == 1 && it->choices_ko) ? it->choices_ko[c] : it->choices[c];
                int vw = gfx_text_width(val_str, 20.0f, UI_FONT_SEMIBOLD);
                int bw = vw + 26;
                int bx = x + w - 16 - bw;
                gfx_fill_round_rect(bx, y + 15, bw, 38, 19, COL_ACCENT);
                gfx_draw_text(bx + 13, y + 21, val_str, 20.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
            } else if (it->type == CFG_TYPE_INT && it->get_int) {
                char vbuf[32];
                snprintf(vbuf, sizeof(vbuf), "%d%s", it->get_int(), it->unit ? it->unit : "");
                int vw = gfx_text_width(vbuf, 20.0f, UI_FONT_SEMIBOLD);
                int bw = vw + 26;
                int bx = x + w - 16 - bw;
                gfx_fill_round_rect(bx, y + 15, bw, 38, 16, sel ? COL_SURFACE : COL_SURFACE_HI);
                gfx_draw_text(bx + 13, y + 21, vbuf, 20.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            } else if (it->type == CFG_TYPE_INFO && it->get_str) {
                char ibuf[96];
                it->get_str(ibuf, sizeof(ibuf));
                int max_iw = 190;
                int iw = gfx_text_width(ibuf, 19.5f, UI_FONT_SEMIBOLD);
                if (iw > max_iw) iw = max_iw;
                gfx_draw_text_ellipsize(x + w - 16 - iw, y + 22, max_iw, ibuf,
                                        19.5f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
            } else if (it->type == CFG_TYPE_ACTION) {
                gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
            }
        } else if (pg->is_favorites_page && idx >= 0 && idx < g_fav_count) {
            const struct fav_entry *fe = &g_favs[idx];
            if (fe->kind == FAV_APP) {
                int l_idx = fav_resolve_app(fe);
                if (l_idx >= 0) {
                    const struct launch_entry *le = &g_launch_apps[l_idx];
                    bool drew_png = le->icon_path[0] && gfx_draw_png_icon(le->icon_path, x + 10, y + 10, 48);
                    if (!drew_png)
                        gfx_draw_icon("play", x + 16, y + 20, 28, COL_TEXT);
                    const char *lname = TR(le->name, le->name_ko[0] ? le->name_ko : le->name);
                    const char *lsub = le->description[0]
                        ? TR(le->description, le->description_ko[0] ? le->description_ko : le->description)
                        : le->exec_path;
                    gfx_draw_text_ellipsize(x + 66, y + 7, 224, lname, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
                    gfx_draw_text_ellipsize(x + 66, y + 38, 224, lsub, 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
                    const char *badge = TR_ID(STR_LAUNCH);
                    int bw = gfx_text_width(badge, 19.0f, UI_FONT_SEMIBOLD) + 26;
                    gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, COL_ACCENT);
                    gfx_draw_text(x + w - 14 - bw + 13, y + 21, badge, 19.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
                } else {
                    gfx_draw_icon("play", x + 14, y + 20, 28, COL_TEXT_MUTED);
                    gfx_draw_text_ellipsize(x + 52, y + 20, w - 70, fe->key, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
                }
            } else if (fe->kind == FAV_APPLET) {
                int a_idx = fav_resolve_applet(fe);
                if (a_idx >= 0) {
                    const struct launch_entry *ae = &g_applets[a_idx];
                    bool drew_png = ae->icon_path[0] && gfx_draw_png_icon(ae->icon_path, x + 10, y + 10, 48);
                    if (!drew_png)
                        gfx_draw_icon("layout-grid-circles", x + 16, y + 20, 28, COL_TEXT);
                    const char *aname = TR(ae->name, ae->name_ko[0] ? ae->name_ko : ae->name);
                    const char *asub = ae->description[0]
                        ? TR(ae->description, ae->description_ko[0] ? ae->description_ko : ae->description)
                        : ae->exec_path;
                    gfx_draw_text_ellipsize(x + 66, y + 7, 224, aname, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
                    gfx_draw_text_ellipsize(x + 66, y + 38, 224, asub, 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
                    const char *badge = TR("Open", "열기");
                    int bw = gfx_text_width(badge, 19.0f, UI_FONT_SEMIBOLD) + 26;
                    gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, COL_ACCENT);
                    gfx_draw_text(x + w - 14 - bw + 13, y + 21, badge, 19.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
                } else {
                    gfx_draw_icon("layout-grid-circles", x + 14, y + 20, 28, COL_TEXT_MUTED);
                    gfx_draw_text_ellipsize(x + 52, y + 20, w - 70, fe->key, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
                }
            } else if (fe->kind == FAV_PAGE) {
                int tp = fav_resolve_page(fe);
                if (tp >= 0) {
                    const struct cfg_page *sp = &g_pages[tp];
                    gfx_draw_icon(sp->icon ? sp->icon : "settings", x + 14, y + 20, 28, COL_TEXT);
                    gfx_draw_text_ellipsize(x + 52, y + 7, w - 96, TR(sp->title, sp->title_ko), 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
                    if (sp->subtitle)
                        gfx_draw_text_ellipsize(x + 52, y + 38, w - 96, TR(sp->subtitle, sp->subtitle_ko), 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
                    gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
                }
            } else {
                gfx_draw_icon("star", x + 14, y + 20, 28, COL_TEXT_MUTED);
                gfx_draw_text_ellipsize(x + 52, y + 20, w - 70, fe->key, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
            }
        } else if (pg->is_settings_hub) {
            int s_idx = idx - pg->num_items;
            int target_pg = settings_list_page_at(s_idx);
            if (target_pg >= 0) {
                const struct cfg_page *sp = &g_pages[target_pg];
                gfx_draw_icon(sp->icon ? sp->icon : "settings", x + 14, y + 20, 28, COL_TEXT);
                gfx_draw_text_ellipsize(x + 52, y + 7, w - 96, TR(sp->title, sp->title_ko), 24.0f,
                                        UI_FONT_SEMIBOLD, COL_TEXT);
                if (sp->subtitle) {
                    gfx_draw_text_ellipsize(x + 52, y + 38, w - 96, TR(sp->subtitle, sp->subtitle_ko),
                                            18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
                }
                gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
            }
        } else if (pg->is_launch_page) {
            int l_idx = idx;
            const struct launch_entry *le = &g_launch_apps[l_idx];
            bool drew_png = le->icon_path[0] && gfx_draw_png_icon(le->icon_path, x + 10, y + 10, 48);
            if (!drew_png)
                gfx_draw_icon("play", x + 16, y + 20, 28, COL_TEXT);
            const char *lname = TR(le->name, le->name_ko[0] ? le->name_ko : le->name);
            const char *lsub = le->description[0]
                ? TR(le->description, le->description_ko[0] ? le->description_ko : le->description)
                : le->exec_path;
            gfx_draw_text_ellipsize(x + 66, y + 7, 224, lname, 24.0f,
                                    UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_draw_text_ellipsize(x + 66, y + 38, 224, lsub, 18.5f,
                                    UI_FONT_REGULAR, COL_TEXT_MUTED);
            const char *badge = TR_ID(STR_LAUNCH);
            int bw = gfx_text_width(badge, 19.0f, UI_FONT_SEMIBOLD) + 26;
            gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, COL_ACCENT);
            gfx_draw_text(x + w - 14 - bw + 13, y + 21, badge, 19.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
        } else if (pg->is_applet_page) {
            int a_idx = idx;
            const struct launch_entry *ae = &g_applets[a_idx];
            bool drew_png = ae->icon_path[0] && gfx_draw_png_icon(ae->icon_path, x + 10, y + 10, 48);
            if (!drew_png)
                gfx_draw_icon("layout-grid-circles", x + 16, y + 20, 28, COL_TEXT);
            const char *aname = TR(ae->name, ae->name_ko[0] ? ae->name_ko : ae->name);
            const char *asub = ae->description[0]
                ? TR(ae->description, ae->description_ko[0] ? ae->description_ko : ae->description)
                : ae->exec_path;
            gfx_draw_text_ellipsize(x + 66, y + 7, 224, aname, 24.0f,
                                    UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_draw_text_ellipsize(x + 66, y + 38, 224, asub, 18.5f,
                                    UI_FONT_REGULAR, COL_TEXT_MUTED);
            const char *badge = TR("Open", "열기");
            int bw = gfx_text_width(badge, 19.0f, UI_FONT_SEMIBOLD) + 26;
            gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, COL_ACCENT);
            gfx_draw_text(x + w - 14 - bw + 13, y + 21, badge, 19.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
        } else if (pg->is_modules_page) {
            const struct mod_entry *me = mod_ui_get(idx);
            if (me) {
                gfx_draw_icon("blocks", x + 16, y + 20, 28, COL_TEXT);
                const char *mname = TR(me->name, me->name_ko[0] ? me->name_ko : me->name);
                const char *msub = me->status[0] ? me->status
                    : (me->description[0] ? TR(me->description, me->description_ko[0] ? me->description_ko : me->description)
                                          : me->targets);
                gfx_draw_text_ellipsize(x + 56, y + 7, 250, mname, 24.0f,
                                        UI_FONT_SEMIBOLD, COL_TEXT);
                gfx_draw_text_ellipsize(x + 56, y + 38, 250, msub, 18.5f,
                                        UI_FONT_REGULAR, COL_TEXT_MUTED);
                const char *badge = me->enabled ? TR("ON", "켬") : TR("OFF", "끔");
                int bw = gfx_text_width(badge, 18.5f, UI_FONT_SEMIBOLD) + 24;
                uint32_t bcol = me->enabled ? COL_SUCCESS : (sel ? COL_SURFACE : COL_SURFACE_HI);
                uint32_t tcol = me->enabled ? COL_SWITCH_ICON : COL_TEXT_MUTED;
                gfx_fill_round_rect(x + w - 14 - bw, y + 16, bw, 36, 18, bcol);
                gfx_draw_text(x + w - 14 - bw + 12, y + 21, badge, 18.5f, UI_FONT_SEMIBOLD, tcol);
            }
        } else if (pg->is_debug_page) {
            int d_idx = idx - pg->num_items;
            const char *line = g_dbg_lines[d_idx];
            if (line[0] == '[') {
                gfx_draw_icon("info", x + 14, y + 21, 22, COL_TEXT);
                gfx_draw_text_ellipsize(x + 46, y + 22, w - 60, line, 19.0f,
                                        UI_FONT_SEMIBOLD, COL_TEXT);
            } else {
                gfx_draw_text_ellipsize(x + 16, y + 24, w - 32, line, 16.0f,
                                        UI_FONT_REGULAR, COL_TEXT);
            }
        } else if (pg->is_wifi_page) {
            int w_idx = idx - pg->num_items;
            const struct inni_wifi_network *net = &g_wifi_nets[w_idx];
            gfx_draw_icon(net->secured ? "lock" : "wifi", x + 14, y + 20, 28, COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 7, 220, net->ssid, 24.0f,
                                    UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[64];
            snprintf(sub, sizeof(sub), "%d dBm  •  %s  •  %s",
                     net->rssi,
                     net->secured ? "WPA" : TR_ID(STR_OPEN),
                     net->connected ? TR_ID(STR_CONNECTED)
                                    : (net->saved ? TR_ID(STR_SAVED_RIGHT_FORGET)
                                                  : TR_ID(STR_AVAILABLE)));
            gfx_draw_text_ellipsize(x + 52, y + 38, 230, sub, 18.0f,
                                    UI_FONT_REGULAR, COL_TEXT_MUTED);

            const char *badge = net->connected ? TR_ID(STR_DISCONNECT) : TR_ID(STR_CONNECT);
            int bw = gfx_text_width(badge, 18.5f, UI_FONT_SEMIBOLD) + 24;
            gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19,
                                net->connected ? COL_WARN : COL_ACCENT);
            gfx_draw_text(x + w - 14 - bw + 12, y + 21, badge, 18.5f, UI_FONT_SEMIBOLD,
                          net->connected ? COL_TEXT : COL_ACCENT_TEXT);
        } else {
            int d_idx = idx - pg->num_items;
            if (d_idx < g_bt_dev_count) {
                const struct inni_bt_device *dev = &g_bt_devs[d_idx];
                const char *name = dev->name[0] ? dev->name : TR_ID(STR_UNKNOWN_DEVICE);
                gfx_draw_icon("bluetooth", x + 14, y + 20, 28, COL_TEXT);
                gfx_draw_text_ellipsize(x + 52, y + 7, 220, name, 24.0f,
                                        UI_FONT_SEMIBOLD, COL_TEXT);
                char sub[56];
                snprintf(sub, sizeof(sub), "%02X:%02X:%02X:%02X:%02X:%02X  •  %s",
                         dev->bdaddr[5], dev->bdaddr[4], dev->bdaddr[3],
                         dev->bdaddr[2], dev->bdaddr[1], dev->bdaddr[0],
                         dev->connected ? TR_ID(STR_CONNECTED)
                                        : (dev->paired ? TR_ID(STR_PAIRED_RIGHT_FORGET)
                                                       : TR_ID(STR_DISCOVERED)));
                gfx_draw_text_ellipsize(x + 52, y + 38, 230, sub, 18.0f,
                                        UI_FONT_REGULAR, COL_TEXT_MUTED);

                const char *badge = dev->connected ? TR_ID(STR_DISCONNECT) : TR_ID(STR_CONNECT);
                int bw = gfx_text_width(badge, 18.5f, UI_FONT_SEMIBOLD) + 24;
                gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19,
                                    dev->connected ? COL_WARN : COL_ACCENT);
                gfx_draw_text(x + w - 14 - bw + 12, y + 21, badge, 18.5f, UI_FONT_SEMIBOLD,
                              dev->connected ? COL_TEXT : COL_ACCENT_TEXT);
            } else {
                int b_idx = d_idx - g_bt_dev_count;
                const struct inni_bt_ble_device *ble = &g_ble_devs[b_idx];
                const char *name = ble->name[0] ? ble->name : TR_ID(STR_UNKNOWN_DEVICE);
                gfx_draw_icon("bluetooth", x + 14, y + 20, 28, COL_ACCENT);
                gfx_draw_text_ellipsize(x + 52, y + 7, 220, name, 24.0f,
                                        UI_FONT_SEMIBOLD, COL_TEXT);
                char sub[64];
                snprintf(sub, sizeof(sub), "%s  •  %02X:%02X:%02X:%02X:%02X:%02X",
                         ble->has_hid ? "BLE HID" : "BLE",
                         ble->bdaddr[5], ble->bdaddr[4], ble->bdaddr[3],
                         ble->bdaddr[2], ble->bdaddr[1], ble->bdaddr[0]);
                gfx_draw_text_ellipsize(x + 52, y + 38, 230, sub, 18.0f,
                                        UI_FONT_REGULAR, COL_TEXT_MUTED);

                const char *badge = ble->connected ? TR_ID(STR_DISCONNECT) : TR_ID(STR_CONNECT);
                int bw = gfx_text_width(badge, 18.5f, UI_FONT_SEMIBOLD) + 24;
                gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19,
                                    ble->connected ? COL_WARN : COL_ACCENT);
                gfx_draw_text(x + w - 14 - bw + 12, y + 21, badge, 18.5f, UI_FONT_SEMIBOLD,
                              ble->connected ? COL_TEXT : COL_ACCENT_TEXT);
            }
        }
    }

    gfx_set_marquee_active(false);
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, list_top, visible_rows * step - gap,
                       g_item_scroll_anim, visible_rows, total_rows);

    const struct cfg_item *modal_item = cfg_item_for_row(pg, g_item_sel);
    if (g_editing_slider && modal_item) {
        g_last_modal_kind = 1;
        g_last_modal_item = modal_item;
    } else if (g_editing_choice && modal_item) {
        g_last_modal_kind = 2;
        g_last_modal_item = modal_item;
    } else if (g_switch_open) {
        g_last_modal_kind = 3;
        g_last_modal_item = NULL;
    }
    if (g_modal_anim > 0.02f) {
        uint8_t dim_a = (uint8_t)roundf(g_modal_anim * 100.0f);
        gfx_fill_rect(0, 0, UI_W, UI_H, ((uint32_t)dim_a << 24));
        if (g_last_modal_kind == 1 && g_last_modal_item)
            render_slider_modal(g_last_modal_item, g_modal_anim);
        else if (g_last_modal_kind == 2 && g_last_modal_item)
            render_choice_modal(g_last_modal_item, g_modal_anim);
        else if (g_last_modal_kind == 3)
            render_switch_modal(g_modal_anim);
    }
}

/* =========================================================================
 * On-Screen Keyboard (Wi-Fi Passphrase Entry)
 * ========================================================================= */
static bool g_osk_active = false;
static bool g_osk_for_mod = false;
static char g_osk_ssid[64] = "";
static char g_osk_buf[256] = "";
static int  g_osk_len = 0;
static int  g_osk_cursor = 0;
static int  g_osk_lang = INNI_KBD_LANG_ID_EN;
static int  g_osk_page = 0;      /* 0 = typing, 1 = symbols/numbers */
static int  g_osk_shift = 0;     /* page 0: 0=off, 1=one-shot, 2=lock; page 1: 0=nums, 1=more syms */
static int  g_osk_row = 0;       /* 0..3 */
static int  g_osk_col = 0;
static float g_osk_anim = 0.0f;
static struct hangul_ime g_osk_ime = { -1, -1, -1, 0 };

static void osk_init_mode_from_cfg(void)
{
    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    g_osk_lang = inni_kbd_first_enabled_lang(kcfg.enabled_langs_mask);
    g_osk_page = 0;
    g_osk_shift = 0;
    g_osk_row = 0;
    g_osk_col = 0;
}

static void open_wifi_osk(const char *ssid)
{
    g_osk_for_mod = false;
    snprintf(g_osk_ssid, sizeof(g_osk_ssid), "%s", ssid);
    g_osk_buf[0] = '\0';
    g_osk_len = 0;
    g_osk_cursor = 0;
    osk_init_mode_from_cfg();
    hime_reset(&g_osk_ime);
    g_osk_anim = inni_a11y_reduce_motion() ? 1.0f : 0.0f;
    g_osk_active = true;
}

static void open_mod_osk(const char *title, const char *initial)
{
    g_osk_for_mod = true;
    snprintf(g_osk_ssid, sizeof(g_osk_ssid), "%s", title ? title : "");
    snprintf(g_osk_buf, sizeof(g_osk_buf), "%s", initial ? initial : "");
    g_osk_len = (int)strlen(g_osk_buf);
    g_osk_cursor = g_osk_len;
    osk_init_mode_from_cfg();
    hime_reset(&g_osk_ime);
    g_osk_anim = inni_a11y_reduce_motion() ? 1.0f : 0.0f;
    g_osk_active = true;
}

static void osk_draw_key(int x, int y, int w, int h, bool sel,
                         const char *lbl, const char *icon, uint32_t icon_col)
{
    uint32_t bg = sel ? COL_SEL_BG : COL_KEY_BG;
    gfx_fill_round_rect(x, y, w, h, 10, bg);
    if (sel)
        gfx_stroke_round_rect(x, y, w, h, 10, 3, COL_BORDER_HI);
    if (icon) {
        gfx_draw_icon(icon, x + (w - 20) / 2, y + (h - 20) / 2, 20,
                      sel ? COL_SEL_TEXT : icon_col);
    } else if (lbl && lbl[0]) {
        float fsz = (strlen(lbl) > 2) ? 18.0f : 25.0f;
        int tw = gfx_text_width(lbl, fsz, UI_FONT_REGULAR);
        int ty = y + ((fsz < 20.0f) ? 11 : 7);
        gfx_draw_text(x + (w - tw) / 2, ty, lbl, fsz, UI_FONT_REGULAR,
                      sel ? COL_SEL_TEXT : COL_TEXT);
    }
}

static void osk_draw_wrapped_text(int tx, int y0, int line0_w, int full_w,
                                  const char *buf, int len, int cursor,
                                  const char *placeholder)
{
    if (len <= 0) {
        gfx_draw_text(tx, y0, placeholder, 25.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        gfx_fill_rect(tx, y0, 2, 28, COL_TEXT);
        return;
    }

    int line_start[32], line_end[32];
    int nlines = 0;
    int pos = 0;
    while (pos < len && nlines < 32) {
        int max_w = (nlines == 0) ? line0_w : full_w;
        int ls = pos;
        int le = pos;
        int cur_w = 0;
        while (pos < len) {
            int next = pos + 1;
            while (next < len && ((unsigned char)buf[next] & 0xC0) == 0x80) next++;
            char ch[8];
            int cl = next - pos;
            if (cl > 7) cl = 7;
            memcpy(ch, buf + pos, (size_t)cl);
            ch[cl] = '\0';
            int cw = gfx_text_width(ch, 25.0f, UI_FONT_REGULAR);
            if (cur_w + cw > max_w && le > ls) break;
            cur_w += cw;
            pos = next;
            le = pos;
        }
        if (le == ls) { /* safety */
            int next = pos + 1;
            while (next < len && ((unsigned char)buf[next] & 0xC0) == 0x80) next++;
            le = pos = next;
        }
        line_start[nlines] = ls;
        line_end[nlines] = le;
        nlines++;
    }

    int cur_line = nlines - 1;
    for (int i = 0; i < nlines; i++) {
        if (cursor <= line_end[i]) {
            cur_line = i;
            break;
        }
    }
    int vis_start = (cur_line >= 3) ? (cur_line - 2) : 0;
    static const int k_line_y[3] = { 20, 56, 90 };

    for (int vr = 0; vr < 3; vr++) {
        int li = vis_start + vr;
        if (li >= nlines) break;
        char lbuf[256];
        int ll = line_end[li] - line_start[li];
        if (ll >= (int)sizeof(lbuf)) ll = (int)sizeof(lbuf) - 1;
        memcpy(lbuf, buf + line_start[li], (size_t)ll);
        lbuf[ll] = '\0';
        gfx_draw_text(tx, k_line_y[vr], lbuf, 25.0f, UI_FONT_REGULAR, COL_TEXT);

        if (li == cur_line) {
            int c_off = cursor - line_start[li];
            if (c_off < 0) c_off = 0;
            if (c_off > ll) c_off = ll;
            lbuf[c_off] = '\0';
            int cx = gfx_text_width(lbuf, 25.0f, UI_FONT_REGULAR);
            gfx_fill_rect(tx + cx + 1, k_line_y[vr], 2, 28, COL_TEXT);
        }
    }
}

static void render_osk_modal(void)
{
    gfx_set_text_shadow(false);
    gfx_fill_rect(0, 0, UI_W, UI_H, COL_BG);

    /* Compute status pill bounds matching ConfigApp draw_header exact top-right */
    char clk[24];
    format_12h_clock(clk, sizeof(clk));
    int cw = gfx_text_width(clk, 22.0f, UI_FONT_SEMIBOLD);
    int pill_w = 14 + 58 + 10 + cw + 14;
    int px = UI_W - 8 - pill_w;

    const char *placeholder = g_osk_for_mod
        ? (g_osk_ssid[0] ? g_osk_ssid : TR("Enter text...", "텍스트 입력..."))
        : (g_osk_ssid[0] ? g_osk_ssid : TR_ID(STR_ENTER_WI_FI_PASSWORD));
    osk_draw_wrapped_text(24, 20, px - 38, UI_W - 48, g_osk_buf, g_osk_len, g_osk_cursor, placeholder);

    /* Draw status pill on top */
    gfx_fill_round_rect(px, 6, pill_w, 48, 24, COL_SURFACE);
    gfx_draw_battery_icon(px + 14, 14, g_cached_bat_pct, g_cached_bat_chg, 0);
    gfx_draw_text(px + 82, 17, clk, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    float ease = 1.0f - (1.0f - g_osk_anim) * (1.0f - g_osk_anim) * (1.0f - g_osk_anim);
    int y_slide = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 232.0f);
    int sy = 128 + y_slide;
    gfx_fill_round_rect_corners(0, sy, UI_W, 232, 30, 30, 0, 0, COL_SURFACE);

    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    bool has_globe = (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);

    int kw = 39, gap = 6, kh = 42;
    int n0 = 0;
    const char *const *r0 = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 0, &n0);
    int x0 = (UI_W - (n0 * kw + (n0 - 1) * gap)) / 2;
    int y0 = sy + 16;
    for (int c = 0; c < n0; c++)
        osk_draw_key(x0 + c * (kw + gap), y0, kw, kh, (g_osk_row == 0 && g_osk_col == c), r0[c], NULL, COL_TEXT);

    int n1 = 0;
    const char *const *r1 = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 1, &n1);
    int x1 = (UI_W - (n1 * kw + (n1 - 1) * gap)) / 2;
    int y1 = y0 + kh + 10;
    for (int c = 0; c < n1; c++)
        osk_draw_key(x1 + c * (kw + gap), y1, kw, kh, (g_osk_row == 1 && g_osk_col == c), r1[c], NULL, COL_TEXT);

    int n2 = 0;
    const char *const *r2 = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n2);
    int x2 = x0;
    int y2 = y1 + kh + 10;
    /* Shift key ALWAYS keeps the Shift icon */
    {
        bool sh_sel = (g_osk_row == 2 && g_osk_col == 0);
        uint32_t sh_bg = sh_sel ? COL_SEL_BG : (g_osk_shift > 0 ? COL_ACCENT : COL_KEY_BG);
        gfx_fill_round_rect(x2, y2, 50, kh, 10, sh_bg);
        if (sh_sel) gfx_stroke_round_rect(x2, y2, 50, kh, 10, 3, COL_BORDER_HI);
        uint32_t sh_fg = sh_sel ? COL_SEL_TEXT : (g_osk_shift > 0 ? COL_ACCENT_TEXT : COL_TEXT);
        bool locked = (g_osk_page == 0 && g_osk_shift == 2);
        gfx_draw_icon("arrow-big-up", x2 + (50 - 20) / 2, y2 + (locked ? 7 : 11), 20, sh_fg);
        if (locked)
            gfx_fill_rect(x2 + 17, y2 + 31, 16, 2, sh_fg);
    }
    int r2_mid_w = n2 * kw + (n2 - 1) * gap;
    int cx = (UI_W - r2_mid_w) / 2;
    for (int c = 0; c < n2; c++) {
        osk_draw_key(cx, y2, kw, kh, (g_osk_row == 2 && g_osk_col == c + 1), r2[c], NULL, COL_TEXT);
        cx += kw + gap;
    }
    osk_draw_key(x0 + (n0 * kw + (n0 - 1) * gap) - 50, y2, 50, kh, (g_osk_row == 2 && g_osk_col == n2 + 1), NULL, "delete", COL_TEXT);

    int y3 = y2 + kh + 10;
    int x3 = 20;
    const char *mode_lbl = (g_osk_page == 1) ? inni_kbd_lang_short(g_osk_lang) : "123";
    if (has_globe) {
        int r3_w[6]          = { 42, 50, 30, 30, 177, 81 };
        const char *r3_ic[6] = { "globe", NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[6] = { NULL, mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 6; c++) {
            osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    } else {
        int r3_w[5]          = { 50, 30, 30, 225, 81 };
        const char *r3_ic[5] = { NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[5] = { mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 5; c++) {
            osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    }
}

static int osk_row_len(int row)
{
    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    int n = 0;
    if (row == 0 || row == 1) {
        inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, row, &n);
        return n;
    }
    if (row == 2) {
        inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n);
        return n + 2;
    }
    return (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1) ? 6 : 5;
}

static void osk_commit_and_close(void)
{
    hime_commit(&g_osk_ime, g_osk_buf);
    g_osk_len = (int)strlen(g_osk_buf);
    g_osk_active = false;
    if (g_osk_for_mod) {
        mod_ui_on_osk_commit(g_osk_buf);
    } else {
        inni_wifi_connect(g_osk_ssid, g_osk_buf);
        show_toast(TR_ID(STR_CONNECTING), 1500);
    }
}

static void osk_insert_text(const char *s)
{
    if (!s || !s[0]) return;
    if (g_osk_cursor == g_osk_len) {
        hime_input_key(&g_osk_ime, s, g_osk_buf, sizeof(g_osk_buf));
        g_osk_len = (int)strlen(g_osk_buf);
        g_osk_cursor = g_osk_len;
    } else {
        hime_commit(&g_osk_ime, g_osk_buf);
        g_osk_len = (int)strlen(g_osk_buf);
        int sl = (int)strlen(s);
        if (g_osk_len + sl < (int)sizeof(g_osk_buf)) {
            memmove(g_osk_buf + g_osk_cursor + sl, g_osk_buf + g_osk_cursor, (size_t)(g_osk_len - g_osk_cursor + 1));
            memcpy(g_osk_buf + g_osk_cursor, s, (size_t)sl);
            g_osk_cursor += sl;
            g_osk_len += sl;
        }
    }
}

static void osk_backspace_at_cursor(void)
{
    if (g_osk_cursor == g_osk_len) {
        hime_backspace(&g_osk_ime, g_osk_buf);
        g_osk_len = (int)strlen(g_osk_buf);
        g_osk_cursor = g_osk_len;
    } else if (g_osk_cursor > 0) {
        hime_commit(&g_osk_ime, g_osk_buf);
        g_osk_len = (int)strlen(g_osk_buf);
        int prev = g_osk_cursor - 1;
        while (prev > 0 && ((unsigned char)g_osk_buf[prev] & 0xC0) == 0x80) prev--;
        memmove(g_osk_buf + prev, g_osk_buf + g_osk_cursor, (size_t)(g_osk_len - g_osk_cursor + 1));
        g_osk_len -= (g_osk_cursor - prev);
        g_osk_cursor = prev;
    }
}

static void handle_osk_button(uint32_t btn)
{
    if (btn == INNI_BTN_MENU) {
        g_osk_active = false;
        return;
    }
    if (btn == INNI_BTN_PLAY) {
        osk_commit_and_close();
        return;
    }
    int rlen = osk_row_len(g_osk_row);
    if (btn == INNI_BTN_SCROLL_FWD) {
        g_osk_row = (g_osk_row + 1) % 4;
        int nl = osk_row_len(g_osk_row);
        if (g_osk_col >= nl) g_osk_col = nl - 1;
    } else if (btn == INNI_BTN_SCROLL_BACK) {
        g_osk_row = (g_osk_row + 3) % 4;
        int nl = osk_row_len(g_osk_row);
        if (g_osk_col >= nl) g_osk_col = nl - 1;
    } else if (btn == INNI_BTN_RIGHT) {
        g_osk_col = (g_osk_col + 1) % rlen;
    } else if (btn == INNI_BTN_LEFT) {
        g_osk_col = (g_osk_col + rlen - 1) % rlen;
    } else if (btn == INNI_BTN_SELECT) {
        struct inni_kbd_config kcfg;
        inni_kbd_get(&kcfg);
        bool has_globe = (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);
        if (g_osk_row == 0 || g_osk_row == 1) {
            int n = 0;
            const char *const *rk = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, g_osk_row, &n);
            if (g_osk_col >= 0 && g_osk_col < n) {
                osk_insert_text(rk[g_osk_col]);
                if (g_osk_page == 0 && g_osk_shift == 1) g_osk_shift = 0;
            }
        } else if (g_osk_row == 2) {
            int n = 0;
            const char *const *rk = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n);
            if (g_osk_col == 0) {
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                if (g_osk_cursor > g_osk_len) g_osk_cursor = g_osk_len;
                if (g_osk_page == 1)
                    g_osk_shift = g_osk_shift ? 0 : 1;
                else
                    g_osk_shift = (g_osk_shift + 1) % 3; /* 0 -> one-shot -> lock -> 0 */
            } else if (g_osk_col == n + 1) {
                osk_backspace_at_cursor();
            } else if (g_osk_col >= 1 && g_osk_col <= n) {
                osk_insert_text(rk[g_osk_col - 1]);
                if (g_osk_page == 0 && g_osk_shift == 1) g_osk_shift = 0;
            }
        } else if (g_osk_row == 3) {
            int adj_col = has_globe ? g_osk_col : (g_osk_col + 1);
            if (adj_col == 0) { /* Globe: cycle enabled languages */
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                g_osk_cursor = g_osk_len;
                g_osk_lang = inni_kbd_next_enabled_lang(kcfg.enabled_langs_mask, g_osk_lang);
                g_osk_page = 0;
                g_osk_shift = 0;
            } else if (adj_col == 1) { /* 123 / ABC: ONLY toggle typing <-> symbols */
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                g_osk_page = g_osk_page ? 0 : 1;
                g_osk_shift = 0;
            } else if (adj_col == 2) { /* Cursor left */
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                if (g_osk_cursor > 0) {
                    g_osk_cursor--;
                    while (g_osk_cursor > 0 && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                        g_osk_cursor--;
                }
            } else if (adj_col == 3) { /* Cursor right */
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                if (g_osk_cursor < g_osk_len) {
                    g_osk_cursor++;
                    while (g_osk_cursor < g_osk_len && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                        g_osk_cursor++;
                }
            } else if (adj_col == 4) { /* Space */
                osk_insert_text(" ");
            } else if (adj_col == 5) { /* Return */
                osk_commit_and_close();
            }
        }
    }
}

static void render_wp_picker(void)
{
    const char *picker_title = (g_picker_mode == 1) ? TR_ID(STR_FONT)
                             : (g_picker_mode == 2) ? (g_cfg.lang ? "부팅 화면 이미지" : "Boot Screen Image")
                             : TR_ID(STR_WALLPAPER);
    draw_header(picker_title, (g_picker_mode == 1) ? "sliders" : "image");
    int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    if (g_wp_sel < g_wp_scroll) g_wp_scroll = g_wp_sel;
    if (g_wp_sel >= g_wp_scroll + visible) g_wp_scroll = g_wp_sel - visible + 1;
    if (g_wp_scroll < 0) g_wp_scroll = 0;

    int x = 10, w = UI_W - 30;
    int first_idx = (int)floorf(g_wp_scroll_anim) - 1;
    if (first_idx < 0) first_idx = 0;
    int last_idx = first_idx + visible + 3;
    if (last_idx > g_wp_count) last_idx = g_wp_count;

    gfx_set_clip_y(58, UI_H - 4);
    uint64_t tnow = cfg_now_ms();
    for (int idx = first_idx; idx < last_idx; idx++) {
        int y = list_top + (int)roundf(((float)idx - g_wp_scroll_anim) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (idx == g_wp_sel);
        float t = cfg_item_pill_get(100, idx, sel, tnow);
        int r = (int)roundf(18.0f + t * (float)(row_h / 2 - 18));
        uint32_t bg = cfg_lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(x, y, w, row_h, r, bg);
        if (sel)
            gfx_stroke_round_rect(x, y, w, row_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast())
            gfx_stroke_round_rect(x, y, w, row_h, r, 1, COL_BORDER);
        gfx_set_marquee_active(sel);

        const struct cfg_wp_entry *we = &g_wp_items[idx];
        const char *wic = we->is_clear ? "trash-2" : (we->is_dir ? "folder" : ((g_picker_mode == 1) ? "sliders" : "image"));
        uint32_t wcol = we->is_clear ? COL_DANGER : COL_TEXT;
        gfx_draw_icon(wic, x + 14, y + 20, 28, wcol);
        gfx_draw_text_ellipsize(x + 52, y + 19, w - 98, we->name, 24.0f, UI_FONT_SEMIBOLD, wcol);
        if (we->is_dir) gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, list_top, visible * step - gap, g_wp_scroll_anim, visible, g_wp_count);
}

/* =========================================================================
 * In-Process SimpleApplet Plugin Host (dlopen .so)
 * ========================================================================= */
static void                       *g_plugin_dl = NULL;
static const struct sa_applet_desc *g_plugin_desc = NULL;
static bool                        g_plugin_close_req = false;
static char                        g_plugin_hdr[96] = "Applet";
static char                        g_plugin_hdr_ko[96] = "애플릿";
static char                        g_plugin_icon[48] = "layout-grid-circles";

static bool        sa_host_is_ko(void)   { return g_cfg.lang == 1; }
static bool        sa_host_is_dark(void) { return g_cfg.dark_mode != 0; }
static uint64_t    sa_host_now_ms(void)  { return cfg_now_ms(); }
static const char *sa_host_sd_root(void)
{
    const char *emu = getenv("Y1_EMU_SDCARD");
    return (emu && emu[0]) ? emu : "/mnt/sdcard";
}

static void sa_host_set_header(const char *t, const char *tko, const char *ic)
{
    if (t)   snprintf(g_plugin_hdr, sizeof(g_plugin_hdr), "%s", t);
    if (tko) snprintf(g_plugin_hdr_ko, sizeof(g_plugin_hdr_ko), "%s", tko);
    else if (t) snprintf(g_plugin_hdr_ko, sizeof(g_plugin_hdr_ko), "%s", t);
    if (ic && ic[0]) snprintf(g_plugin_icon, sizeof(g_plugin_icon), "%s", ic);
}

static void sa_host_toast(const char *msg, int duration_ms)
{
    show_toast(msg, duration_ms > 0 ? duration_ms : 1200);
}

static void sa_host_request_close(void)
{
    g_plugin_close_req = true;
}

static void sa_host_list_clamp(struct sa_list *list, int total)
{
    if (!list) return;
    if (total <= 0) {
        list->sel = 0;
        list->scroll = 0;
        list->scroll_anim = 0.0f;
        return;
    }
    if (list->sel >= total) list->sel = total - 1;
    if (list->sel < 0) list->sel = 0;
}

static bool sa_host_list_scroll(struct sa_list *list, uint32_t btn, int total)
{
    if (!list || total <= 0) return false;
    if (btn == SA_BTN_SCROLL_FWD) {
        bool wrap = cfg_wheel_allow_wrap(list->sel, total, 1, 200);
        int next = list->sel + 1;
        if (next >= total) next = wrap ? 0 : (total - 1);
        list->sel = next;
        return true;
    }
    if (btn == SA_BTN_SCROLL_BACK) {
        bool wrap = cfg_wheel_allow_wrap(list->sel, total, -1, 200);
        int next = list->sel - 1;
        if (next < 0) next = wrap ? (total - 1) : 0;
        list->sel = next;
        return true;
    }
    return false;
}

static void sa_host_list_draw(struct sa_list *list, const struct sa_row *rows, int count, int ox)
{
    if (!list || !rows || count <= 0) return;
    sa_host_list_clamp(list, count);

    int top_y = 60, row_h = 68, gap = 6, step = row_h + gap, vis = 4;
    if (list->sel < list->scroll) list->scroll = list->sel;
    if (list->sel >= list->scroll + vis) list->scroll = list->sel - vis + 1;
    if (list->scroll > count - vis && count >= vis) list->scroll = count - vis;
    if (list->scroll < 0) list->scroll = 0;

    list->scroll_anim += ((float)list->scroll - list->scroll_anim) * 0.35f;
    if (fabsf((float)list->scroll - list->scroll_anim) < 0.02f)
        list->scroll_anim = (float)list->scroll;

    int x = 10 + ox;
    int w = UI_W - 30;
    gfx_set_clip_y(top_y - 2, UI_H - 4);
    uint64_t tnow = cfg_now_ms();

    int first = (int)floorf(list->scroll_anim) - 1;
    if (first < 0) first = 0;
    int last = first + vis + 3;
    if (last > count) last = count;

    for (int i = first; i < last; i++) {
        int y = top_y + (int)roundf(((float)i - list->scroll_anim) * (float)step);
        if (y + row_h < top_y - 2 || y > UI_H) continue;
        bool sel = (i == list->sel);
        float t = cfg_item_pill_get(200, i, sel, tnow);
        int r = (int)roundf(18.0f + t * (float)(row_h / 2 - 18));
        uint32_t bg = cfg_lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(x, y, w, row_h, r, bg);
        if (sel)
            gfx_stroke_round_rect(x, y, w, row_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast())
            gfx_stroke_round_rect(x, y, w, row_h, r, 1, COL_BORDER);
        gfx_set_marquee_active(sel);

        const struct sa_row *row = &rows[i];
        gfx_draw_icon(row->icon ? row->icon : "file", x + 14, y + 20, 28, COL_TEXT);

        int max_tw = (row->type == SA_ROW_ACTION) ? (w - 96) : 230;
        int title_y = row->subtitle ? (y + 7) : (y + 20);
        gfx_draw_text_ellipsize(x + 52, title_y, max_tw, row->title ? row->title : "",
                                23.5f, UI_FONT_SEMIBOLD, sel ? COL_SEL_TEXT : COL_TEXT);
        if (row->subtitle) {
            gfx_draw_text_ellipsize(x + 52, y + 38, max_tw, row->subtitle,
                                    18.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        }

        if (row->type == SA_ROW_TOGGLE) {
            float st = cfg_sw_get(200, i, row->toggle_on ? 1.0f : 0.0f, tnow);
            int pw = 58, ph = 34;
            int px = x + w - 16 - pw;
            int py = y + (row_h - ph) / 2;
            gfx_fill_round_rect(px, py, pw, ph, 17, sel ? COL_SURFACE : COL_SURFACE_HI);
            int tx = px + (int)roundf(st * (float)(pw - 34));
            uint32_t thumb = cfg_lerp_argb(COL_WARN, COL_SUCCESS, st);
            gfx_fill_round_rect(tx, py, 34, 34, 14, thumb);
            gfx_draw_icon(st >= 0.5f ? "check" : "x", tx + 7, py + 7, 20, COL_SWITCH_ICON);
        } else if (row->type == SA_ROW_BADGE && row->value) {
            int bw = gfx_text_width(row->value, 19.0f, UI_FONT_SEMIBOLD) + 26;
            int bx = x + w - 14 - bw;
            gfx_fill_round_rect(bx, y + 15, bw, 38, 19, COL_ACCENT);
            gfx_draw_text(bx + 13, y + 21, row->value, 19.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
        } else if (row->type == SA_ROW_INFO && row->value) {
            int max_iw = 165;
            int iw = gfx_text_width(row->value, 19.0f, UI_FONT_SEMIBOLD);
            if (iw > max_iw) iw = max_iw;
            gfx_draw_text_ellipsize(x + w - 16 - iw, y + 22, max_iw, row->value,
                                    19.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        } else {
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        }
    }

    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, top_y, vis * step - gap, list->scroll_anim, vis, count);
}

static uint32_t sa_host_poll_blocking(int timeout_ms)
{
    struct inni_input_event ev;
    if (inni_input_poll(&ev, timeout_ms) > 0) {
        if (ev.value >= 1 && ev.button != INNI_BTN_NONE && inni_wheel_button_allowed(ev.button))
            return ev.button;
    }
    return INNI_BTN_NONE;
}

static int sa_host_modal_menu(const char *title, const char *const *items, int count)
{
    if (!items || count <= 0) return -1;
    int sel = 0;
    int vis = (count > 5) ? 5 : count;
    int row_h = 44, gap = 6;
    int mw = 380;
    int mh = 68 + vis * (row_h + gap) + 12;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2;

    for (;;) {
        gfx_reset_clip();
        gfx_fill_round_rect(mx, my, mw, mh, 28, COL_MODAL_BG);
        gfx_stroke_round_rect(mx, my, mw, mh, 28, 2, COL_BORDER_HI);
        gfx_draw_text_ellipsize(mx + 22, my + 16, mw - 44, title ? title : "",
                                22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

        int scroll = 0;
        if (sel >= vis) scroll = sel - vis + 1;
        if (scroll > count - vis) scroll = count - vis;
        if (scroll < 0) scroll = 0;

        for (int i = 0; i < vis; i++) {
            int ci = scroll + i;
            int ry = my + 56 + i * (row_h + gap);
            bool s = (ci == sel);
            gfx_fill_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2,
                                s ? COL_SEL_BG : COL_MODAL_HI);
            if (s)
                gfx_stroke_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2, 2, COL_BORDER_HI);
            gfx_draw_text_ellipsize(mx + 32, ry + 10, mw - 64, items[ci],
                                    21.0f, UI_FONT_SEMIBOLD, s ? COL_SEL_TEXT : COL_TEXT);
        }
        gfx_present();

        uint32_t btn = sa_host_poll_blocking(50);
        if (btn == INNI_BTN_SCROLL_FWD) sel = (sel + 1) % count;
        else if (btn == INNI_BTN_SCROLL_BACK) sel = (sel + count - 1) % count;
        else if (btn == INNI_BTN_SELECT) return sel;
        else if (btn == INNI_BTN_MENU) return -1;
    }
}

static bool sa_host_modal_confirm(const char *title, const char *body,
                                  const char *yes_lbl, const char *no_lbl)
{
    int sel = 0;
    int mw = 410, mh = 190;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2;
    if (!yes_lbl) yes_lbl = TR_ID(STR_YES);
    if (!no_lbl)  no_lbl  = TR_ID(STR_NO);

    for (;;) {
        gfx_reset_clip();
        gfx_fill_round_rect(mx, my, mw, mh, 28, COL_MODAL_BG);
        gfx_stroke_round_rect(mx, my, mw, mh, 28, 2, COL_BORDER_HI);
        gfx_draw_text_ellipsize(mx + 24, my + 20, mw - 48, title ? title : "",
                                23.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        if (body)
            gfx_draw_text_ellipsize(mx + 24, my + 62, mw - 48, body,
                                    19.5f, UI_FONT_REGULAR, COL_TEXT_DIM);

        int bw = (mw - 60) / 2, bh = 48;
        int by = my + mh - bh - 20;
        int bx0 = mx + 22, bx1 = bx0 + bw + 16;

        gfx_fill_round_rect(bx0, by, bw, bh, bh / 2, sel == 0 ? COL_SEL_BG : COL_MODAL_HI);
        if (sel == 0) gfx_stroke_round_rect(bx0, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
        int nw = gfx_text_width(no_lbl, 21.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text(bx0 + (bw - nw) / 2, by + 12, no_lbl, 21.0f, UI_FONT_SEMIBOLD,
                      sel == 0 ? COL_SEL_TEXT : COL_TEXT);

        gfx_fill_round_rect(bx1, by, bw, bh, bh / 2, sel == 1 ? COL_ACCENT : COL_MODAL_HI);
        if (sel == 1) gfx_stroke_round_rect(bx1, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
        int yw = gfx_text_width(yes_lbl, 21.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text(bx1 + (bw - yw) / 2, by + 12, yes_lbl, 21.0f, UI_FONT_SEMIBOLD,
                      sel == 1 ? COL_ACCENT_TEXT : COL_TEXT);
        gfx_present();

        uint32_t btn = sa_host_poll_blocking(50);
        if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK) sel = sel ? 0 : 1;
        else if (btn == INNI_BTN_SELECT) return (sel == 1);
        else if (btn == INNI_BTN_MENU) return false;
    }
}

static void sa_host_view_text(const char *title, const char *text)
{
    if (!text) return;
    int cap = 256;
    const char **lines = malloc(sizeof(*lines) * (size_t)cap);
    int *lens = malloc(sizeof(*lens) * (size_t)cap);
    if (!lines || !lens) {
        free(lines);
        free(lens);
        return;
    }
    int nlines = 0;
    const char *p = text;
    while (*p && nlines < 16384) {
        if (nlines >= cap) {
            int nc = cap * 2;
            const char **nl_arr = realloc(lines, sizeof(*lines) * (size_t)nc);
            int *ln_arr = realloc(lens, sizeof(*lens) * (size_t)nc);
            if (!nl_arr || !ln_arr) {
                if (nl_arr) lines = nl_arr;
                if (ln_arr) lens = ln_arr;
                break;
            }
            lines = nl_arr;
            lens = ln_arr;
            cap = nc;
        }
        lines[nlines] = p;
        const char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        lens[nlines++] = len;
        if (!nl) break;
        p = nl + 1;
    }
    if (nlines == 0) { lines[0] = ""; lens[0] = 0; nlines = 1; }

    int scroll = 0;
    const int vis = 12, line_h = 22;
    for (;;) {
        gfx_reset_clip();
        gfx_draw_wallpaper(g_bg_blur_anim);
        draw_header(title ? title : "Text", "file-text");
        gfx_fill_round_rect(10, 60, UI_W - 28, UI_H - 70, 18, COL_SURFACE);
        gfx_set_clip_y(66, UI_H - 16);
        char lbuf[160];
        for (int i = 0; i < vis && (scroll + i) < nlines; i++) {
            int l = lens[scroll + i];
            if (l >= (int)sizeof(lbuf)) l = (int)sizeof(lbuf) - 1;
            memcpy(lbuf, lines[scroll + i], (size_t)l);
            lbuf[l] = '\0';
            gfx_draw_text_ellipsize(20, 70 + i * line_h, UI_W - 48, lbuf,
                                    17.5f, UI_FONT_REGULAR, COL_TEXT);
        }
        gfx_reset_clip();
        gfx_draw_scrollbar(UI_W - 12, 64, UI_H - 78, (float)scroll, vis, nlines);
        gfx_present();

        uint32_t btn = sa_host_poll_blocking(50);
        if (btn == INNI_BTN_SCROLL_FWD) { if (scroll + vis < nlines) scroll++; }
        else if (btn == INNI_BTN_SCROLL_BACK) { if (scroll > 0) scroll--; }
        else if (btn == INNI_BTN_MENU) break;
    }
    free(lines);
    free(lens);
}

static void sa_host_view_image(const char *title, const char *image_path)
{
    gfx_reset_clip();
    gfx_draw_wallpaper(g_bg_blur_anim);
    draw_header(title ? title : "Image", "image");
    if (!gfx_draw_image_fit(image_path, 10, 62, UI_W - 20, UI_H - 72)) {
        show_toast(TR("Failed to open image", "이미지를 열 수 없음"), 1400);
        return;
    }
    gfx_present();
    for (;;) {
        uint32_t btn = sa_host_poll_blocking(50);
        if (btn == INNI_BTN_MENU || btn == INNI_BTN_SELECT) break;
    }
}

static const struct sa_host_api g_sa_host = {
    .api_version   = SA_API_VERSION,
    .is_ko         = sa_host_is_ko,
    .is_dark       = sa_host_is_dark,
    .sdcard_root   = sa_host_sd_root,
    .now_ms        = sa_host_now_ms,
    .set_header    = sa_host_set_header,
    .toast         = sa_host_toast,
    .request_close = sa_host_request_close,
    .list_clamp    = sa_host_list_clamp,
    .list_scroll   = sa_host_list_scroll,
    .list_draw     = sa_host_list_draw,
    .modal_menu    = sa_host_modal_menu,
    .modal_confirm = sa_host_modal_confirm,
    .view_text     = sa_host_view_text,
    .view_image    = sa_host_view_image,
};

static void close_active_plugin(void)
{
    if (g_plugin_desc && g_plugin_desc->on_close)
        g_plugin_desc->on_close();
    g_plugin_desc = NULL;
    g_plugin_close_req = false;
    if (g_plugin_dl) {
        dlclose(g_plugin_dl);
        g_plugin_dl = NULL;
    }
    g_trans_x = -90.0f;
}

static bool open_plugin_applet(const struct launch_entry *ae)
{
    if (!ae || !ae->plugin_path[0]) return false;
    close_active_plugin();

    void *dl = dlopen(ae->plugin_path, RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        show_toast(TR("Failed to load applet", "애플릿 로드 실패"), 1500);
        return false;
    }
    sa_register_fn reg = (sa_register_fn)dlsym(dl, "y1_applet_register");
    if (!reg) {
        dlclose(dl);
        show_toast(TR("Invalid applet plugin", "잘못된 애플릿 플러그인"), 1500);
        return false;
    }
    const struct sa_applet_desc *desc = reg(&g_sa_host);
    if (!desc || desc->api_version != SA_API_VERSION) {
        dlclose(dl);
        show_toast(TR("Incompatible applet API", "호환되지 않는 애플릿 버전"), 1500);
        return false;
    }

    sa_host_set_header(ae->name, ae->name_ko[0] ? ae->name_ko : ae->name, "layout-grid-circles");
    g_plugin_dl = dl;
    g_plugin_desc = desc;
    g_plugin_close_req = false;
    cfg_item_pill_clear_scope(200);

    if (desc->on_open && !desc->on_open()) {
        close_active_plugin();
        return false;
    }
    g_trans_x = 90.0f;
    return true;
}

static uint32_t y1_btn_to_sa_btn(uint32_t btn)
{
    switch (btn) {
    case INNI_BTN_MENU:        return SA_BTN_MENU;
    case INNI_BTN_SELECT:      return SA_BTN_SELECT;
    case INNI_BTN_LEFT:        return SA_BTN_LEFT;
    case INNI_BTN_RIGHT:       return SA_BTN_RIGHT;
    case INNI_BTN_PLAY:        return SA_BTN_PLAY;
    case INNI_BTN_SCROLL_FWD:  return SA_BTN_SCROLL_FWD;
    case INNI_BTN_SCROLL_BACK: return SA_BTN_SCROLL_BACK;
    default:                 return SA_BTN_NONE;
    }
}

static void render_frame(void)
{
    gfx_refresh_a11y_palette();
    gfx_marquee_begin_frame();
    int ox = (int)roundf(g_trans_x);
    gfx_draw_wallpaper(g_bg_blur_anim);
    if (g_plugin_desc) {
        gfx_reset_clip();
        draw_header(TR(g_plugin_hdr, g_plugin_hdr_ko), g_plugin_icon);
        if (g_plugin_desc->on_render)
            g_plugin_desc->on_render(ox);
    } else if (g_wp_open)
        render_wp_picker();
    else if (mod_ui_is_open())
        mod_ui_render();
    else if (g_active_page < 0)
        render_home(ox);
    else
        render_page(ox);
    if (g_osk_active)
        render_osk_modal();
    draw_abc_badge();
    draw_toast_overlay();
    gfx_present();
}

static void handle_button(uint32_t btn)
{
    gfx_marquee_reset();
    if (g_plugin_desc) {
        if (g_plugin_desc->on_button)
            g_plugin_desc->on_button(y1_btn_to_sa_btn(btn));
        if (g_plugin_close_req)
            close_active_plugin();
        return;
    }
    if (g_wp_open) {
        if (btn == INNI_BTN_MENU) { g_wp_open = false; return; }
        if (g_wp_count <= 0) return;
        if (btn == INNI_BTN_SCROLL_FWD) g_wp_sel = (g_wp_sel + 1) % g_wp_count;
        else if (btn == INNI_BTN_SCROLL_BACK) g_wp_sel = (g_wp_sel + g_wp_count - 1) % g_wp_count;
        else if (btn == INNI_BTN_SELECT) {
            const struct cfg_wp_entry *we = &g_wp_items[g_wp_sel];
            if (we->is_clear) {
                if (g_picker_mode == 1) {
                    gfx_reset_default_font();
                    show_toast(TR_ID(STR_DEFAULT_FONT_RESTORED), 1200);
                } else if (g_picker_mode == 2) {
                    gfx_clear_boot_screen();
                    show_toast(g_cfg.lang ? "기본 부팅 화면 복원됨" : "Default boot screen restored", 1200);
                } else {
                    gfx_clear_wallpaper();
                    show_toast(TR_ID(STR_WALLPAPER_CLEARED), 1200);
                }
                g_wp_open = false;
            } else if (we->is_dir) {
                cfg_scan_wp_dir(we->path);
            } else if (g_picker_mode == 1) {
                if (gfx_set_custom_font(we->path)) {
                    g_wp_open = false;
                    show_toast(TR_ID(STR_FONT_APPLIED), 1400);
                } else {
                    show_toast(TR_ID(STR_FAILED_TO_LOAD_FONT), 1400);
                }
            } else if (g_picker_mode == 2) {
                show_toast(g_cfg.lang ? "부팅 화면 적용 중..." : "Applying boot screen...", 1000);
                render_frame();
                if (gfx_set_boot_screen_from_image(we->path)) {
                    g_wp_open = false;
                    show_toast(g_cfg.lang ? "부팅 화면 적용됨" : "Boot screen applied", 1400);
                } else {
                    show_toast(TR_ID(STR_FAILED_TO_LOAD_IMAGE), 1400);
                }
            } else {
                show_toast(TR_ID(STR_APPLYING_WALLPAPER), 1000);
                render_frame();
                if (gfx_set_wallpaper_from_image(we->path)) {
                    g_wp_open = false;
                    show_toast(TR_ID(STR_WALLPAPER_APPLIED), 1400);
                } else {
                    show_toast(TR_ID(STR_FAILED_TO_LOAD_IMAGE), 1400);
                }
            }
        }
        return;
    }
    if (g_osk_active) {
        handle_osk_button(btn);
        return;
    }
    if (mod_ui_is_open()) {
        mod_ui_handle_btn(btn);
        return;
    }
    if (g_active_page < 0) {
        int vis_n = visible_page_count();
        if (btn == INNI_BTN_SCROLL_FWD) {
            bool allow_wrap = cfg_wheel_allow_wrap(g_home_sel, vis_n, 1, -1);
            int next = g_home_sel + 1;
            if (next >= vis_n) next = allow_wrap ? 0 : (vis_n - 1);
            g_home_sel = next;
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            bool allow_wrap = cfg_wheel_allow_wrap(g_home_sel, vis_n, -1, -1);
            int next = g_home_sel - 1;
            if (next < 0) next = allow_wrap ? (vis_n - 1) : 0;
            g_home_sel = next;
        } else if (btn == INNI_BTN_SELECT) {
            g_return_page = -1;
            g_active_page = visible_page_at(g_home_sel);
            if (inni_a11y_reduce_motion()) { g_trans_x = 0.0f; gfx_crossfade_start(); }
            else g_trans_x = 90.0f;
            g_item_sel = 0;
            g_item_scroll = 0;
            g_item_scroll_anim = 0.0f;
            cfg_item_pill_clear_scope(g_active_page);
            g_editing_slider = false;
            g_editing_choice = false;
            g_switch_open = false;
            g_switch_is_quit = false;
            if (strcmp(g_pages[g_active_page].id, "datetime") == 0)
                load_datetime_from_sys();
            if (g_pages[g_active_page].is_bt_page) {
                refresh_ext_radio_owners();
                if (!g_bt_ext_owner[0])
                    inni_bt_init();
            }
            if (g_pages[g_active_page].is_wifi_page) {
                refresh_ext_radio_owners();
                if (!g_wifi_ext_owner[0])
                    inni_wifi_init();
            }
            if (g_pages[g_active_page].is_favorites_page) {
                scan_launch_apps();
                scan_applets();
                load_favorites();
            }
            if (g_pages[g_active_page].is_launch_page)
                scan_launch_apps();
            if (g_pages[g_active_page].is_applet_page)
                scan_applets();
            if (g_pages[g_active_page].is_modules_page)
                mod_ui_scan();
            if (g_pages[g_active_page].is_debug_page)
                refresh_debug_info();
        } else if (btn == INNI_BTN_MENU) {
            g_should_exit = true;
        }
        return;
    }

    const struct cfg_page *pg = &g_pages[g_active_page];

    if (g_switch_open) {
        if (btn == INNI_BTN_MENU) {
            g_switch_open = false;
            g_switch_is_quit = false;
        } else if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK) {
            g_switch_sel = g_switch_sel ? 0 : 1;
        } else if (btn == INNI_BTN_SELECT) {
            if (g_switch_sel == 1 && g_switch_is_quit) {
                if (g_switch_pid == getppid()) {
                    const char *cfg_self = (access("/mnt/sdcard/.system/configapp/configapp", X_OK) == 0)
                                               ? "/mnt/sdcard/.system/configapp/configapp"
                                               : "/.system/configapp/configapp";
                    execute_app_switch(cfg_self, g_switch_pid);
                } else if (g_switch_pid > 0) {
                    kill(g_switch_pid, SIGTERM);
                    char ppath[64];
                    snprintf(ppath, sizeof(ppath), "/proc/%d", (int)g_switch_pid);
                    for (int i = 0; i < 30; i++) {
                        if (access(ppath, F_OK) != 0) break;
                        usleep(50000);
                    }
                    if (access(ppath, F_OK) == 0)
                        kill(g_switch_pid, SIGKILL);
                    refresh_ext_radio_owners();
                    char msg[96];
                    snprintf(msg, sizeof(msg), TR("Closed %s", "%s 종료됨"),
                             g_switch_cur_name[0] ? g_switch_cur_name : "App");
                    show_toast(msg, 1400);
                }
            } else if (g_switch_sel == 1 && g_switch_target_idx >= 0 && g_switch_target_idx < g_launch_count) {
                execute_app_switch(g_launch_apps[g_switch_target_idx].exec_path, g_switch_pid);
            }
            g_switch_open = false;
            g_switch_is_quit = false;
        }
        return;
    }

    const struct cfg_item *sel_it = cfg_item_for_row(pg, g_item_sel);
    if (g_editing_choice && sel_it) {
        const struct cfg_item *it = sel_it;
        int n = it->num_choices;
        if (n > 0) {
            if (btn == INNI_BTN_SCROLL_FWD) {
                g_choice_sel = (g_choice_sel + 1) % n;
            } else if (btn == INNI_BTN_SCROLL_BACK) {
                g_choice_sel = (g_choice_sel + n - 1) % n;
            } else if (btn == INNI_BTN_SELECT) {
                if (it->set_int) it->set_int(g_choice_sel);
                g_editing_choice = false;
            } else if (btn == INNI_BTN_MENU) {
                g_editing_choice = false;
            }
        } else {
            g_editing_choice = false;
        }
        return;
    }

    if (g_editing_slider && sel_it) {
        const struct cfg_item *it = sel_it;
        int val = it->get_int ? it->get_int() : it->min_val;
        if (btn == INNI_BTN_SCROLL_FWD) {
            val += it->step;
            if (val > it->max_val) val = it->max_val;
            if (it->set_int) it->set_int(val);
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            val -= it->step;
            if (val < it->min_val) val = it->min_val;
            if (it->set_int) it->set_int(val);
        } else if (btn == INNI_BTN_SELECT) {
            g_editing_slider = false;
            g_editing_choice = false;
            g_switch_open = false;
        } else if (btn == INNI_BTN_MENU) {
            if (it->set_int) it->set_int(g_slider_orig_val);
            g_editing_slider = false;
            g_editing_choice = false;
            g_switch_open = false;
        }
        return;
    }

    if (pg->is_bt_page || pg->is_wifi_page)
        refresh_ext_radio_owners();
    bool page_locked = (pg->is_bt_page && g_bt_ext_owner[0]) ||
                       (pg->is_wifi_page && g_wifi_ext_owner[0]);

    int extra_rows = 0;
    if (pg->is_favorites_page) extra_rows = g_fav_count;
    else if (pg->is_bt_page && !page_locked) extra_rows = g_bt_dev_count + g_ble_dev_count;
    else if (pg->is_wifi_page && !page_locked) extra_rows = g_wifi_net_count;
    else if (pg->is_launch_page) extra_rows = g_launch_count;
    else if (pg->is_applet_page) extra_rows = g_applet_count;
    else if (pg->is_modules_page) extra_rows = mod_ui_count();
    else if (pg->is_settings_hub) extra_rows = settings_list_count();
    else if (pg->is_debug_page) extra_rows = g_dbg_count;
    int total_rows = pg->num_items + extra_rows;
    if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK) {
        if (total_rows > 0) {
            int dir = (btn == INNI_BTN_SCROLL_FWD) ? 1 : -1;
            uint64_t tnow = cfg_now_ms();
            bool smooth = inni_wheel_pads_is_enabled();
            uint64_t fast_win_ms = 95;
            uint64_t elapsed_ms = tnow - g_scroll_last_ms;
            bool same_dir = dir == g_scroll_last_dir && g_scroll_last_ms != 0;
            bool fast_by_velocity = smooth && inni_wheel_pads_is_fast_scroll();
            if (!smooth && same_dir && elapsed_ms <= fast_win_ms)
                g_scroll_fast_streak++;
            else if (!smooth)
                g_scroll_fast_streak = 1;
            else
                g_scroll_fast_streak = 0;
            g_scroll_last_dir = dir;
            g_scroll_last_ms = tnow;

            static int s_abc_div = 0;
            static uint64_t s_abc_ignore_until_ms = 0;
            if (!g_abc_active || !same_dir) s_abc_div = 0;
            int abc_thresh = 20;
            bool want_abc = total_rows >= 8 &&
                (g_abc_active ||
                 (smooth ? fast_by_velocity : g_scroll_fast_streak >= abc_thresh));
            if (want_abc && !g_abc_active) {
                int step = (total_rows > 64) ? (total_rows / 64) : 1;
                int prev = -1, transitions = 0, inversions = 0, distinct = 0;
                char tmp_l[8];
                for (int i = 0; i < total_rows; i += step) {
                    int b = cfg_abc_bucket(cfg_row_label(pg, i), tmp_l, sizeof(tmp_l));
                    if (prev >= 0 && b != prev) {
                        transitions++;
                        if (b < prev) inversions++;
                        else distinct++;
                    } else if (prev < 0) {
                        distinct = 1;
                    }
                    prev = b;
                }
                if (distinct < 3 || (inversions > 1 && inversions * 10 > transitions))
                    want_abc = false;
            }
            if (want_abc) {
                bool was_active = g_abc_active;
                g_abc_active = true;
                g_abc_until_ms = tnow + 500;
                if (!was_active) {
                    /* On activation: show current letter and ignore leftover activation spin inputs */
                    cfg_abc_bucket(cfg_row_label(pg, g_item_sel), g_abc_label, sizeof(g_abc_label));
                    s_abc_div = 0;
                    s_abc_ignore_until_ms = tnow + 180;
                    inni_wheel_pads_flush_pending();
                    return;
                }
                if (tnow < s_abc_ignore_until_ms)
                    return;
                if (smooth) {
                    int div = inni_wheel_pads_abc_step_divider();
                    if (++s_abc_div < div) return;
                    s_abc_div = 0;
                }
                bool allow_wrap = cfg_wheel_allow_wrap(g_item_sel, total_rows, dir, g_active_page);
                char cur_l[8] = "";
                int cur_b = cfg_abc_bucket(cfg_row_label(pg, g_item_sel), cur_l, sizeof(cur_l));
                int next_idx = g_item_sel;
                for (int step = 1; step < total_rows; step++) {
                    int cand = g_item_sel + dir * step;
                    if (cand < 0 || cand >= total_rows) {
                        if (!allow_wrap) {
                            next_idx = (dir < 0) ? 0 : (total_rows - 1);
                            break;
                        }
                        cand = (cand + total_rows) % total_rows;
                    }
                    char cl[8] = "";
                    int cb = cfg_abc_bucket(cfg_row_label(pg, cand), cl, sizeof(cl));
                    if (cb != cur_b) {
                        next_idx = cand;
                        snprintf(g_abc_label, sizeof(g_abc_label), "%s", cl);
                        break;
                    }
                }
                g_item_sel = next_idx;
                if (!g_abc_label[0])
                    cfg_abc_bucket(cfg_row_label(pg, g_item_sel), g_abc_label, sizeof(g_abc_label));
            } else {
                bool allow_wrap = cfg_wheel_allow_wrap(g_item_sel, total_rows, dir, g_active_page);
                int next = g_item_sel + dir;
                if (next < 0) {
                    next = allow_wrap ? (total_rows - 1) : 0;
                    inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
                } else if (next >= total_rows) {
                    next = allow_wrap ? 0 : (total_rows - 1);
                    inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
                } else {
                    inni_sfx_play(INNI_SFX_CLICK);
                }
                g_item_sel = next;
            }
        }
    } else if (btn == INNI_BTN_MENU) {
        if (g_return_page >= 0) {
            g_active_page = g_return_page;
            g_return_page = -1;
            g_item_sel = g_return_sel;
            g_item_scroll = g_return_scroll;
            g_item_scroll_anim = (float)g_return_scroll;
        } else {
            g_active_page = -1;
        }
        if (inni_a11y_reduce_motion()) { g_trans_x = 0.0f; gfx_crossfade_start(); }
        else g_trans_x = -90.0f;
    } else if (btn == INNI_BTN_SELECT) {
        if (page_locked) {
            const char *owner = pg->is_bt_page ? g_bt_ext_owner : g_wifi_ext_owner;
            char msg[128];
            snprintf(msg, sizeof(msg), TR("Controlled by %s (quit it first)", "%s에서 제어 중 (먼저 종료하세요)"), owner);
            show_toast(msg, 1600);
            return;
        }
        if (sel_it) {
            const struct cfg_item *it = sel_it;
            if (it->type == CFG_TYPE_TOGGLE && it->get_int && it->set_int) {
                it->set_int(!it->get_int());
            } else if (it->type == CFG_TYPE_TRISTATE && it->get_int && it->set_int) {
                int st = it->get_int();
                if (st < 0 || st > 2) st = 1;
                it->set_int((st + 1) % 3);
            } else if (it->type == CFG_TYPE_CHOICE && it->get_int && it->set_int && it->num_choices > 0) {
                if (it->num_choices >= 2) {
                    g_choice_sel = it->get_int();
                    if (g_choice_sel < 0 || g_choice_sel >= it->num_choices) g_choice_sel = 0;
                    g_editing_choice = true;
                }
            } else if (it->type == CFG_TYPE_INT) {
                g_slider_orig_val = it->get_int ? it->get_int() : it->min_val;
                g_editing_slider = true;
            } else if (it->type == CFG_TYPE_ACTION && it->on_action) {
                it->on_action();
            }
        } else if (pg->is_favorites_page && g_item_sel >= 0 && g_item_sel < g_fav_count) {
            const struct fav_entry *fe = &g_favs[g_item_sel];
            if (fe->kind == FAV_APP) {
                int l_idx = fav_resolve_app(fe);
                if (l_idx >= 0) {
                    pid_t run_pid = !g_boot_mode ? find_running_app_pid(g_switch_cur_name, sizeof(g_switch_cur_name)) : 0;
                    if (run_pid > 0) {
                        g_switch_pid = run_pid;
                        g_switch_is_quit = false;
                        g_switch_target_idx = l_idx;
                        g_switch_sel = 1;
                        g_switch_open = true;
                    } else {
                        FILE *lf = fopen("/tmp/configapp_launch", "w");
                        if (lf) {
                            fprintf(lf, "%s\n", g_launch_apps[l_idx].exec_path);
                            fclose(lf);
                        }
                        if (g_boot_mode) {
                            g_should_exit = true;
                        } else if (strcmp(g_launch_apps[l_idx].exec_path, "__ANDROID__") == 0) {
                            show_toast(TR_ID(STR_REBOOT_TO_ANDROID_FROM_BOOT), 1500);
                        } else {
                            FILE *sf = fopen("/tmp/configapp_switching", "w");
                            if (sf) { fprintf(sf, "1\n"); fclose(sf); }
                            sync();
                            show_toast(TR_ID(STR_LAUNCHING), 1000);
                            g_should_exit = true;
                        }
                    }
                }
            } else if (fe->kind == FAV_APPLET) {
                int a_idx = fav_resolve_applet(fe);
                if (a_idx >= 0)
                    launch_applet(&g_applets[a_idx]);
            } else if (fe->kind == FAV_PAGE) {
                int target_pg = fav_resolve_page(fe);
                if (target_pg >= 0) {
                    g_return_page = g_active_page;
                    g_return_sel = g_item_sel;
                    g_return_scroll = g_item_scroll;
                    g_active_page = target_pg;
                    if (inni_a11y_reduce_motion()) { g_trans_x = 0.0f; gfx_crossfade_start(); }
                    else g_trans_x = 90.0f;
                    g_item_sel = 0;
                    g_item_scroll = 0;
                    g_item_scroll_anim = 0.0f;
                    cfg_item_pill_clear_scope(g_active_page);
                    g_editing_slider = false;
                    g_editing_choice = false;
                    g_switch_open = false;
                    g_switch_is_quit = false;
                    if (strcmp(g_pages[g_active_page].id, "datetime") == 0)
                        load_datetime_from_sys();
                    if (g_pages[g_active_page].is_bt_page) {
                        refresh_ext_radio_owners();
                        if (!g_bt_ext_owner[0]) inni_bt_init();
                    }
                    if (g_pages[g_active_page].is_wifi_page) {
                        refresh_ext_radio_owners();
                        if (!g_wifi_ext_owner[0]) inni_wifi_init();
                    }
                    if (g_pages[g_active_page].is_debug_page)
                        refresh_debug_info();
                }
            }
        } else if (pg->is_settings_hub) {
            int s_idx = g_item_sel - pg->num_items;
            int target_pg = settings_list_page_at(s_idx);
            if (target_pg >= 0) {
                g_return_page = g_active_page;
                g_return_sel = g_item_sel;
                g_return_scroll = g_item_scroll;
                g_active_page = target_pg;
                if (inni_a11y_reduce_motion()) { g_trans_x = 0.0f; gfx_crossfade_start(); }
                else g_trans_x = 90.0f;
                g_item_sel = 0;
                g_item_scroll = 0;
                g_item_scroll_anim = 0.0f;
                cfg_item_pill_clear_scope(g_active_page);
                g_editing_slider = false;
                g_editing_choice = false;
                g_switch_open = false;
                g_switch_is_quit = false;
                if (strcmp(g_pages[g_active_page].id, "datetime") == 0)
                    load_datetime_from_sys();
                if (g_pages[g_active_page].is_bt_page) {
                    refresh_ext_radio_owners();
                    if (!g_bt_ext_owner[0])
                        inni_bt_init();
                }
                if (g_pages[g_active_page].is_wifi_page) {
                    refresh_ext_radio_owners();
                    if (!g_wifi_ext_owner[0])
                        inni_wifi_init();
                }
                if (g_pages[g_active_page].is_debug_page)
                    refresh_debug_info();
            }
        } else if (pg->is_applet_page && btn == INNI_BTN_SELECT) {
            int a_idx = g_item_sel;
            if (a_idx >= 0 && a_idx < g_applet_count) {
                launch_applet(&g_applets[a_idx]);
            }
        } else if (pg->is_modules_page && btn == INNI_BTN_SELECT) {
            int m_idx = g_item_sel;
            if (m_idx >= 0 && m_idx < mod_ui_count()) {
                mod_ui_open(m_idx);
            }
        } else if (pg->is_launch_page && btn == INNI_BTN_SELECT) {
            int l_idx = g_item_sel;
            if (l_idx >= 0 && l_idx < g_launch_count) {
                pid_t run_pid = !g_boot_mode ? find_running_app_pid(g_switch_cur_name, sizeof(g_switch_cur_name)) : 0;
                if (run_pid > 0) {
                    g_switch_pid = run_pid;
                    g_switch_is_quit = false;
                    g_switch_target_idx = l_idx;
                    g_switch_sel = 1;
                    g_switch_open = true;
                } else {
                    FILE *lf = fopen("/tmp/configapp_launch", "w");
                    if (lf) {
                        fprintf(lf, "%s\n", g_launch_apps[l_idx].exec_path);
                        fclose(lf);
                    }
                    if (g_boot_mode) {
                        g_should_exit = true;
                    } else if (strcmp(g_launch_apps[l_idx].exec_path, "__ANDROID__") == 0) {
                        show_toast(TR_ID(STR_REBOOT_TO_ANDROID_FROM_BOOT), 1500);
                    } else {
                        FILE *sf = fopen("/tmp/configapp_switching", "w");
                        if (sf) {
                            fprintf(sf, "1\n");
                            fclose(sf);
                        }
                        sync();
                        show_toast(TR_ID(STR_LAUNCHING), 1000);
                        g_should_exit = true;
                    }
                }
            }
        } else if (pg->is_wifi_page) {
            int w_idx = g_item_sel - pg->num_items;
            if (w_idx >= 0 && w_idx < g_wifi_net_count) {
                if (btn == INNI_BTN_RIGHT && g_wifi_nets[w_idx].saved) {
                    inni_wifi_forget(g_wifi_nets[w_idx].ssid);
                    show_toast(TR_ID(STR_NETWORK_FORGOTTEN), 1200);
                } else if (btn == INNI_BTN_LEFT && g_wifi_nets[w_idx].secured) {
                    open_wifi_osk(g_wifi_nets[w_idx].ssid);
                } else if (btn == INNI_BTN_SELECT) {
                    if (g_wifi_nets[w_idx].connected) {
                        inni_wifi_disconnect();
                        show_toast(TR_ID(STR_DISCONNECTING), 1200);
                    } else if (!g_wifi_nets[w_idx].secured || g_wifi_nets[w_idx].saved) {
                        inni_wifi_connect(g_wifi_nets[w_idx].ssid, NULL);
                        show_toast(TR_ID(STR_CONNECTING), 1500);
                    } else {
                        open_wifi_osk(g_wifi_nets[w_idx].ssid);
                    }
                }
            }
        } else if (pg->is_bt_page) {
            int d_idx = g_item_sel - pg->num_items;
            if (d_idx >= 0 && d_idx < g_bt_dev_count) {
                if (btn == INNI_BTN_RIGHT && g_bt_devs[d_idx].paired) {
                    inni_bt_forget_device(g_bt_devs[d_idx].bdaddr);
                    show_toast(TR_ID(STR_DEVICE_FORGOTTEN), 1200);
                } else if (btn == INNI_BTN_SELECT) {
                    if (g_bt_devs[d_idx].connected) {
                        inni_bt_disconnect_device(g_bt_devs[d_idx].bdaddr);
                        show_toast(TR_ID(STR_DISCONNECTING), 1200);
                    } else {
                        inni_bt_connect_device(g_bt_devs[d_idx].bdaddr);
                        show_toast(TR_ID(STR_CONNECTING), 1500);
                    }
                }
            } else if (d_idx >= g_bt_dev_count && (d_idx - g_bt_dev_count) < g_ble_dev_count) {
                int b_idx = d_idx - g_bt_dev_count;
                if (btn == INNI_BTN_SELECT) {
                    if (g_ble_devs[b_idx].connected) {
                        inni_bt_ble_disconnect(g_ble_devs[b_idx].bdaddr);
                        show_toast(TR_ID(STR_DISCONNECTING), 1200);
                    } else {
                        inni_bt_ble_connect(g_ble_devs[b_idx].bdaddr, g_ble_devs[b_idx].addr_type);
                        show_toast(TR_ID(STR_CONNECTING), 1500);
                    }
                }
            }
        }
    }
}

static void handle_long_press_favorite(void)
{
    if (g_active_page < 0 || g_active_page >= NUM_PAGES) return;
    const struct cfg_page *pg = &g_pages[g_active_page];
    bool added = false;
    bool handled = false;

    if (pg->is_favorites_page) {
        if (g_item_sel >= 0 && g_item_sel < g_fav_count) {
            for (int i = g_item_sel; i + 1 < g_fav_count; i++)
                g_favs[i] = g_favs[i + 1];
            g_fav_count--;
            if (g_item_sel >= g_fav_count && g_item_sel > 0)
                g_item_sel = g_fav_count - 1;
            save_favorites();
            added = false;
            handled = true;
        }
    } else {
        int it_idx = cfg_item_index_for_row(pg, g_item_sel);
        if (it_idx >= 0) {
            const struct cfg_item *it = &pg->items[it_idx];
            const char *key = (it->id && it->id[0]) ? it->id : it->label;
            if (key && key[0]) {
                added = fav_toggle(FAV_ITEM, pg->id, key);
                handled = true;
            }
        } else if (pg->is_settings_hub) {
            int s_idx = g_item_sel - pg->num_items;
            int tp = settings_list_page_at(s_idx);
            if (tp >= 0) {
                added = fav_toggle(FAV_PAGE, NULL, g_pages[tp].id);
                handled = true;
            }
        } else if (pg->is_launch_page && g_item_sel >= 0 && g_item_sel < g_launch_count) {
            added = fav_toggle(FAV_APP, NULL, g_launch_apps[g_item_sel].exec_path);
            handled = true;
        } else if (pg->is_applet_page && g_item_sel >= 0 && g_item_sel < g_applet_count) {
            added = fav_toggle(FAV_APPLET, NULL, g_applets[g_item_sel].folder);
            handled = true;
        }
    }

    if (handled) {
        if (g_cfg.vibrate_ms > 0)
            inni_vibrate(g_cfg.vibrate_ms);
        show_toast(added ? TR("Added to Favorites", "즐겨찾기에 추가됨")
                         : TR("Removed from Favorites", "즐겨찾기에서 제거됨"), 1200);
    }
}

static int cli_launch_bg(const char *exec_path, const char *log_name)
{
    if (!exec_path || !exec_path[0]) return 1;
    if (strcmp(exec_path, "__ANDROID__") == 0) {
        printf("Rebooting to Android...\n");
        save_settings_conf();
        inni_sys_reboot();
        return 0;
    }
    if (access(exec_path, X_OK) != 0) {
        fprintf(stderr, "Not executable: %s\n", exec_path);
        return 1;
    }

    /* If ConfigApp GUI is currently running in the player, ask init to switch cleanly
     * without tearing down active Serial/ADB sessions. */
    DIR *d = opendir("/proc");
    pid_t gui_pid = 0;
    if (d) {
        pid_t self = getpid();
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            pid_t pid = (pid_t)atoi(de->d_name);
            if (pid <= 1 || pid == self) continue;
            char cpath[64], comm[64] = "";
            snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)pid);
            FILE *f = fopen(cpath, "r");
            if (!f) continue;
            if (fgets(comm, sizeof(comm), f)) {
                char *nl = strchr(comm, '\n');
                if (nl) *nl = '\0';
                if (strcmp(comm, "configapp") == 0) {
                    gui_pid = pid;
                    fclose(f);
                    break;
                }
            }
            fclose(f);
        }
        closedir(d);
    }
    if (gui_pid > 0) {
        FILE *lf = fopen("/tmp/configapp_launch", "w");
        if (lf) { fprintf(lf, "%s\n", exec_path); fclose(lf); }
        FILE *sf = fopen("/tmp/configapp_switching", "w");
        if (sf) { fprintf(sf, "1\n"); fclose(sf); }
        kill(gui_pid, SIGTERM);
        printf("Switching from ConfigApp GUI (PID %d) to %s (serial/ADB kept active)\n",
               (int)gui_pid, exec_path);
        return 0;
    }

    char log_path[128];
    snprintf(log_path, sizeof(log_path), "/tmp/%s.log", log_name && log_name[0] ? log_name : "app");
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, 0); if (devnull > 2) close(devnull); }
        int lfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lfd >= 0) { dup2(lfd, 1); dup2(lfd, 2); if (lfd > 2) close(lfd); }
        execl(exec_path, exec_path, (char *)NULL);
        _exit(127);
    }
    printf("Started %s in background (PID %d, log: %s)\n", exec_path, (int)pid, log_path);
    return 0;
}

static void fb_read_rgb(const uint8_t *fb, int bpp, int stride, int xoff, int yoff,
                        int x, int y, uint8_t *r, uint8_t *g, uint8_t *b)
{
    const uint8_t *src = fb + (size_t)(y + yoff) * (size_t)stride;
    if (bpp == 32) {
        uint32_t c = ((const uint32_t *)src + xoff)[x];
        *b = (uint8_t)(c & 0xFF);
        *g = (uint8_t)((c >> 8) & 0xFF);
        *r = (uint8_t)((c >> 16) & 0xFF);
    } else if (bpp == 16) {
        uint16_t c = ((const uint16_t *)src + xoff)[x];
        *b = (uint8_t)((c & 0x1F) << 3);
        *g = (uint8_t)(((c >> 5) & 0x3F) << 2);
        *r = (uint8_t)(((c >> 11) & 0x1F) << 3);
    } else {
        *r = *g = *b = 0;
    }
}

static void write_base64_ascii(const uint8_t *data, size_t len)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int col = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)data[i] << 16);
        if (i + 1 < len) v |= ((uint32_t)data[i + 1] << 8);
        if (i + 2 < len) v |= (uint32_t)data[i + 2];

        putchar(b64[(v >> 18) & 0x3F]);
        putchar(b64[(v >> 12) & 0x3F]);
        putchar((i + 1 < len) ? b64[(v >> 6) & 0x3F] : '=');
        putchar((i + 2 < len) ? b64[v & 0x3F] : '=');
        col += 4;
        if (col >= 76) {
            putchar('\n');
            col = 0;
        }
    }
    if (col > 0) putchar('\n');
}

static int cli_take_screenshot(const char *out_path)
{
    int fd = open("/dev/graphics/fb0", O_RDONLY);
    if (fd < 0) fd = open("/dev/fb0", O_RDONLY);
    if (fd < 0) {
        perror("open fb0");
        return 1;
    }
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        perror("ioctl fb");
        close(fd);
        return 1;
    }

    int w = (int)vinfo.xres;
    int h = (int)vinfo.yres;
    int bpp = (int)vinfo.bits_per_pixel;
    int stride = (int)finfo.line_length;
    int xoff = (int)vinfo.xoffset;
    int yoff = (int)vinfo.yoffset;
    size_t map_sz = (size_t)finfo.smem_len;
    if (map_sz == 0) map_sz = (size_t)vinfo.yres_virtual * (size_t)stride;

    const uint8_t *fb = (const uint8_t *)mmap(NULL, map_sz, PROT_READ, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) {
        perror("mmap fb");
        close(fd);
        return 1;
    }

    int row_bytes = w * 3;
    int pad = (4 - (row_bytes % 4)) % 4;
    uint32_t img_sz = (uint32_t)((row_bytes + pad) * h);
    uint32_t file_sz = 54U + img_sz;

    uint8_t *bmp = (uint8_t *)calloc(1, file_sz);
    if (!bmp) {
        fprintf(stderr, "Out of memory\n");
        munmap((void *)fb, map_sz);
        close(fd);
        return 1;
    }

    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = (uint8_t)(file_sz);       bmp[3] = (uint8_t)(file_sz >> 8);
    bmp[4] = (uint8_t)(file_sz >> 16); bmp[5] = (uint8_t)(file_sz >> 24);
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = (uint8_t)(w);       bmp[19] = (uint8_t)(w >> 8);
    bmp[20] = (uint8_t)(w >> 16); bmp[21] = (uint8_t)(w >> 24);
    bmp[22] = (uint8_t)(h);       bmp[23] = (uint8_t)(h >> 8);
    bmp[24] = (uint8_t)(h >> 16); bmp[25] = (uint8_t)(h >> 24);
    bmp[26] = 1;
    bmp[28] = 24;
    bmp[34] = (uint8_t)(img_sz);       bmp[35] = (uint8_t)(img_sz >> 8);
    bmp[36] = (uint8_t)(img_sz >> 16); bmp[37] = (uint8_t)(img_sz >> 24);

    uint8_t *dst = bmp + 54;
    int row_stride = row_bytes + pad;
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint8_t r, g, b;
            fb_read_rgb(fb, bpp, stride, xoff, yoff, x, y, &r, &g, &b);
            dst[x * 3 + 0] = b;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = r;
        }
        dst += row_stride;
    }

    munmap((void *)fb, map_sz);
    close(fd);

    if (!out_path || strcmp(out_path, "-") == 0) {
        printf("-----BEGIN BMP BASE64 (%dx%d)-----\n", w, h);
        write_base64_ascii(bmp, file_sz);
        printf("-----END BMP BASE64-----\n");
        fflush(stdout);
    } else if (strcmp(out_path, "--zmodem") == 0 || strcmp(out_path, "-z") == 0) {
        char zname[64];
        time_t now = (time_t)inni_rtc_get_time();
        struct tm *tm = localtime(&now);
        if (tm) {
            snprintf(zname, sizeof(zname), "shot_%04d%02d%02d_%02d%02d%02d.bmp",
                     tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                     tm->tm_hour, tm->tm_min, tm->tm_sec);
        } else {
            snprintf(zname, sizeof(zname), "screenshot.bmp");
        }
        int zrc = zmodem_send_buf(zname, bmp, file_sz);
        free(bmp);
        return zrc;
    } else {
        FILE *f = fopen(out_path, "wb");
        if (!f) {
            perror("fopen screenshot");
            free(bmp);
            return 1;
        }
        fwrite(bmp, 1, file_sz, f);
        fclose(f);
        printf("Saved screenshot to %s (%dx%d %dbpp)\n", out_path, w, h, bpp);
    }

    free(bmp);
    return 0;
}

static void cli_print_help(void)
{
    printf(
        "Usage: configapp <command> [args]\n"
        "  status                       Show battery, CPU, RAM, storage, kernel, uptime\n"
        "  list                         List all settings and launchable apps\n"
        "  get <key>                    Get a setting value (or default_player)\n"
        "  set <key> <val>              Set a setting value and apply immediately\n"
        "  launch [app|path]            Launch app in background (terminal stays free)\n"
        "  gui                          Launch ConfigApp GUI in background\n"
        "  stop <proc_name>             Stop a running app (e.g. rockbox, meui)\n"
        "  log <name>                   Tail /tmp/<name>.log\n"
        "  screenshot [--zmodem|out.bmp] Capture framebuffer (Base64 / ZMODEM / BMP)\n"
        "  sz <file>                    Send file over ZMODEM\n"
        "  rz [dir]                     Receive file(s) over ZMODEM\n"
        "  adb <on|off|status>          Enable/disable USB ADB daemon\n"
        "  bt <on|off|rx|rx_off|scan|status|disconnect>\n"
        "  wifi <on|off|scan|status|disconnect|connect <ssid> [pass]>\n"
        "  action <sync|drop_caches|clear_log|reset|debuginfo|vibrate|reboot|poweroff>\n"
    );
}

static int run_configapp_cli(int argc, char **argv)
{
    load_settings_conf();
    const char *cmd = argv[1];

    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        cli_print_help();
        return 0;
    }
    if (strcmp(cmd, "status") == 0 || strcmp(cmd, "info") == 0) {
        char buf[128];
        info_battery(buf, sizeof(buf)); printf("Battery:  %s\n", buf);
        info_current(buf, sizeof(buf)); printf("Power:    %s\n", buf);
        info_cpu(buf, sizeof(buf));     printf("CPU:      %s\n", buf);
        info_memory(buf, sizeof(buf));  printf("Memory:   %s\n", buf);
        info_storage(buf, sizeof(buf)); printf("Storage:  %s\n", buf);
        info_kernel(buf, sizeof(buf));  printf("Kernel:   %s\n", buf);
        info_uptime(buf, sizeof(buf));  printf("Uptime:   %s\n", buf);
        scan_launch_apps();
        printf("Default:  %s\n", g_boot_choice_ptrs[get_default_player()]);
        return 0;
    }
    if (strcmp(cmd, "list") == 0) {
        scan_launch_apps();
        printf("Settings:\n");
        printf("  lang=%d dark_mode=%d brightness_pct=%d eco_mode=%d touch_scan=%d vibrate_ms=%d\n",
               g_cfg.lang, g_cfg.dark_mode, g_cfg.brightness_pct, g_cfg.eco_mode,
               g_cfg.touch_scan, g_cfg.vibrate_ms);
        printf("  cpu_mode=%d dual_core=%d screen_off_clamp=%d usb_ipod_mode=%d usb_perf_tune=%d\n",
               g_cfg.cpu_mode, g_cfg.dual_core, g_cfg.screen_off_clamp,
               g_cfg.usb_ipod_mode, g_cfg.usb_perf_tune);
        printf("  debug_log=%d bt_codec=%d screenshot=%d default_player=%s\n",
               g_cfg.debug_log, g_cfg.bt_codec, g_cfg.screenshot,
               g_boot_choice_ptrs[get_default_player()]);
        printf("Launchable apps (%d):\n", g_launch_count);
        for (int i = 0; i < g_launch_count; i++)
            printf("  %-14s -> %s\n", g_launch_apps[i].name, g_launch_apps[i].exec_path);
        return 0;
    }
    if (strcmp(cmd, "get") == 0 && argc >= 3) {
        const char *k = argv[2];
        if (strcmp(k, "default_player") == 0) { scan_launch_apps(); printf("%s\n", g_boot_choice_ptrs[get_default_player()]); }
        else if (strcmp(k, "lang") == 0) printf("%d\n", g_cfg.lang);
        else if (strcmp(k, "dark_mode") == 0) printf("%d\n", g_cfg.dark_mode);
        else if (strcmp(k, "brightness_pct") == 0) printf("%d\n", g_cfg.brightness_pct);
        else if (strcmp(k, "eco_mode") == 0) printf("%d\n", g_cfg.eco_mode);
        else if (strcmp(k, "touch_scan") == 0) printf("%d\n", g_cfg.touch_scan);
        else if (strcmp(k, "vibrate_ms") == 0) printf("%d\n", g_cfg.vibrate_ms);
        else if (strcmp(k, "cpu_mode") == 0) printf("%d\n", g_cfg.cpu_mode);
        else if (strcmp(k, "dual_core") == 0) printf("%d\n", g_cfg.dual_core);
        else if (strcmp(k, "screen_off_clamp") == 0) printf("%d\n", g_cfg.screen_off_clamp);
        else if (strcmp(k, "usb_ipod_mode") == 0) printf("%d\n", g_cfg.usb_ipod_mode);
        else if (strcmp(k, "usb_perf_tune") == 0) printf("%d\n", g_cfg.usb_perf_tune);
        else if (strcmp(k, "debug_log") == 0) printf("%d\n", g_cfg.debug_log);
        else if (strcmp(k, "bt_codec") == 0) printf("%d\n", g_cfg.bt_codec);
        else if (strcmp(k, "screenshot") == 0) printf("%d\n", g_cfg.screenshot);
        else { fprintf(stderr, "Unknown key: %s\n", k); return 1; }
        return 0;
    }
    if (strcmp(cmd, "set") == 0 && argc >= 4) {
        const char *k = argv[2];
        const char *vs = argv[3];
        int v = atoi(vs);
        if (strcmp(k, "default_player") == 0) {
            scan_launch_apps();
            int found = -1;
            for (int i = 0; i < g_boot_choice_count; i++) {
                if (strcmp(vs, g_boot_choice_vals[i]) == 0 ||
                    strcasecmp(vs, g_boot_choice_ids[i]) == 0 ||
                    strcasecmp(vs, g_boot_choice_names[i]) == 0) {
                    found = i;
                    break;
                }
            }
            if (found >= 0) {
                set_default_player(found);
            } else {
                mkdir("/mnt/sdcard/.system", 0777);
                FILE *df = fopen("/mnt/sdcard/.system/default_player", "w");
                if (df) { fprintf(df, "%s\n", vs); fclose(df); sync(); }
            }
            return 0;
        }
        if (strcmp(k, "lang") == 0) g_cfg.lang = (v == 1) ? 1 : 0;
        else if (strcmp(k, "dark_mode") == 0) g_cfg.dark_mode = v ? 1 : 0;
        else if (strcmp(k, "brightness_pct") == 0) { g_cfg.brightness_pct = (v < 1) ? 1 : (v > 100 ? 100 : v); inni_backlight_set_percent(g_cfg.brightness_pct); }
        else if (strcmp(k, "eco_mode") == 0) { g_cfg.eco_mode = v ? 1 : 0; inni_fb_set_eco_mode(g_cfg.eco_mode != 0); }
        else if (strcmp(k, "touch_scan") == 0) { g_cfg.touch_scan = v ? 1 : 0; inni_input_set_touch_scanning(g_cfg.touch_scan != 0); }
        else if (strcmp(k, "vibrate_ms") == 0) g_cfg.vibrate_ms = (v < 5) ? 5 : (v > 100 ? 100 : v);
        else if (strcmp(k, "cpu_mode") == 0) { g_cfg.cpu_mode = (v < -1) ? -1 : (v > 4 ? 4 : v); if (g_cfg.cpu_mode >= 0) inni_cpu_set_mode(g_cfg.cpu_mode); }
        else if (strcmp(k, "dual_core") == 0) { g_cfg.dual_core = (v < 0) ? 0 : (v > 2 ? 2 : v); if (g_cfg.dual_core != 1) inni_cpu_set_dual_core(g_cfg.dual_core == 2); }
        else if (strcmp(k, "screen_off_clamp") == 0) { g_cfg.screen_off_clamp = (v < 0) ? 0 : (v > 2 ? 2 : v); if (g_cfg.screen_off_clamp != 1) inni_cpu_set_screen_off_clamp(g_cfg.screen_off_clamp == 2); }
        else if (strcmp(k, "usb_ipod_mode") == 0) { g_cfg.usb_ipod_mode = (v < 0) ? 0 : (v > 2 ? 2 : v); if (g_cfg.usb_ipod_mode != 1) inni_usb_set_ipod_mode(g_cfg.usb_ipod_mode == 2); }
        else if (strcmp(k, "usb_perf_tune") == 0) { g_cfg.usb_perf_tune = v ? 1 : 0; if (inni_usb_is_storage_attached()) inni_usb_tune_performance(g_cfg.usb_perf_tune != 0); }
        else if (strcmp(k, "debug_log") == 0) { g_cfg.debug_log = v ? 1 : 0; inni_log_set_enabled(g_cfg.debug_log != 0); }
        else if (strcmp(k, "bt_codec") == 0) { g_cfg.bt_codec = (v < 0) ? 0 : (v > 2 ? 2 : v); inni_bt_set_active_device_codec(g_cfg.bt_codec); }
        else if (strcmp(k, "screenshot") == 0) g_cfg.screenshot = v ? 1 : 0;
        else { fprintf(stderr, "Unknown key: %s\n", k); return 1; }
        save_settings_conf();
        printf("Updated %s=%s\n", k, vs);
        return 0;
    }
    if (strcmp(cmd, "gui") == 0) {
        const char *exe = access("/mnt/sdcard/.system/configapp/configapp", X_OK) == 0
                        ? "/mnt/sdcard/.system/configapp/configapp"
                        : "/.system/configapp/configapp";
        return cli_launch_bg(exe, "configapp");
    }
    if (strcmp(cmd, "launch") == 0) {
        scan_launch_apps();
        if (argc < 3) {
            for (int i = 0; i < g_launch_count; i++)
                printf("%s (%s)\n", g_launch_apps[i].name, g_launch_apps[i].exec_path);
            return 0;
        }
        const char *target = argv[2];
        for (int i = 0; i < g_launch_count; i++) {
            if (strcasecmp(target, g_launch_apps[i].name) == 0 ||
                strcasecmp(target, g_launch_apps[i].folder) == 0 ||
                strcmp(target, g_launch_apps[i].exec_path) == 0) {
                return cli_launch_bg(g_launch_apps[i].exec_path, g_launch_apps[i].name);
            }
        }
        if (target[0] == '/')
            return cli_launch_bg(target, "custom");
        fprintf(stderr, "App not found: %s\n", target);
        return 1;
    }
    if (strcmp(cmd, "stop") == 0 && argc >= 3) {
        char pcmd[128];
        snprintf(pcmd, sizeof(pcmd), "killall '%s' 2>/dev/null; sleep 1; killall -9 '%s' 2>/dev/null", argv[2], argv[2]);
        (void)!system(pcmd);
        return 0;
    }
    if (strcmp(cmd, "log") == 0 && argc >= 3) {
        char pcmd[128];
        snprintf(pcmd, sizeof(pcmd), "tail -f '/tmp/%s.log'", argv[2]);
        return system(pcmd);
    }
    if (strcmp(cmd, "screenshot") == 0) {
        return cli_take_screenshot(argc >= 3 ? argv[2] : NULL);
    }
    if (strcmp(cmd, "sz") == 0 && argc >= 3) {
        return zmodem_send_file(argv[2]);
    }
    if (strcmp(cmd, "rz") == 0) {
        return zmodem_recv_dir(argc >= 3 ? argv[2] : ".");
    }
    if (strcmp(cmd, "adb") == 0 && argc >= 3) {
        const char *sub = argv[2];
        char cur_fn[64] = "";
        if (inni_sysfs_read("/sys/class/android_usb/android0/functions", cur_fn, sizeof(cur_fn))) {
            g_serial_active = (strstr(cur_fn, "acm") != NULL);
            g_adb_active = (strstr(cur_fn, "adb") != NULL);
        }
        if (strcmp(sub, "on") == 0) { set_adb_active(1); printf("ADB enabled\n"); }
        else if (strcmp(sub, "off") == 0) { set_adb_active(0); printf("ADB disabled\n"); }
        else if (strcmp(sub, "status") == 0) { printf("ADB: %s (functions: %s)\n", g_adb_active ? "active" : "off", cur_fn); }
        else { fprintf(stderr, "Unknown adb subcommand: %s\n", sub); return 1; }
        return 0;
    }
    if (strcmp(cmd, "bt") == 0 && argc >= 3) {
        const char *sub = argv[2];
        char owner[64] = "";
        if (strcmp(sub, "status") != 0 && bt_external_owner(owner, sizeof(owner))) {
            fprintf(stderr, "Bluetooth is controlled by %s (quit it first)\n", owner);
            return 1;
        }
        inni_bt_init();
        if (strcmp(sub, "on") == 0) inni_bt_set_enabled(true);
        else if (strcmp(sub, "off") == 0) inni_bt_set_enabled(false);
        else if (strcmp(sub, "rx") == 0) inni_bt_set_receiver_mode(true);
        else if (strcmp(sub, "rx_off") == 0) inni_bt_set_receiver_mode(false);
        else if (strcmp(sub, "scan") == 0) { inni_bt_start_scan(); inni_bt_ble_start_scan(); }
        else if (strcmp(sub, "ble_scan") == 0) inni_bt_ble_start_scan();
        else if (strcmp(sub, "ble_stop") == 0) inni_bt_ble_stop_scan();
        else if (strcmp(sub, "vol") == 0 && argc >= 4) inni_bt_set_absolute_volume((uint8_t)atoi(argv[3]));
        else if (strcmp(sub, "connected") == 0) printf("%d\n", inni_bt_get_connected_count());
        else if (strcmp(sub, "disconnect") == 0) inni_bt_disconnect();
        else if (strcmp(sub, "status") == 0) printf("%s\n", inni_bt_get_status_str());
        else { fprintf(stderr, "Unknown bt subcommand: %s\n", sub); return 1; }
        return 0;
    }
    if (strcmp(cmd, "wifi") == 0 && argc >= 3) {
        const char *sub = argv[2];
        char owner[64] = "";
        if (strcmp(sub, "status") != 0 && wifi_external_owner(owner, sizeof(owner))) {
            fprintf(stderr, "Wi-Fi is controlled by %s (quit it first)\n", owner);
            return 1;
        }
        inni_wifi_init();
        if (strcmp(sub, "on") == 0) inni_wifi_set_enabled(true);
        else if (strcmp(sub, "off") == 0) inni_wifi_set_enabled(false);
        else if (strcmp(sub, "scan") == 0) inni_wifi_start_scan();
        else if (strcmp(sub, "disconnect") == 0) inni_wifi_disconnect();
        else if (strcmp(sub, "connect") == 0 && argc >= 4) inni_wifi_connect(argv[3], argc >= 5 ? argv[4] : NULL);
        else if (strcmp(sub, "status") == 0) {
            char ip[32] = ""; inni_wifi_get_ip(ip, sizeof(ip));
            printf("%s (IP: %s)\n", inni_wifi_get_status_str(), ip[0] ? ip : "None");
        } else { fprintf(stderr, "Unknown wifi subcommand: %s\n", sub); return 1; }
        return 0;
    }
    if (strcmp(cmd, "action") == 0 && argc >= 3) {
        const char *sub = argv[2];
        if (strcmp(sub, "sync") == 0) act_sync_disks();
        else if (strcmp(sub, "drop_caches") == 0) act_drop_caches();
        else if (strcmp(sub, "clear_log") == 0) act_clear_log();
        else if (strcmp(sub, "reset") == 0) act_reset_settings();
        else if (strcmp(sub, "debuginfo") == 0) act_save_debug_info();
        else if (strcmp(sub, "vibrate") == 0) act_vibrate_test();
        else if (strcmp(sub, "reboot") == 0) act_reboot();
        else if (strcmp(sub, "poweroff") == 0) act_poweroff();
        else { fprintf(stderr, "Unknown action: %s\n", sub); return 1; }
        return 0;
    }

    cli_print_help();
    return 1;
}

static bool mod_host_is_korean(void) { return g_cfg.lang != 0; }
static void mod_host_show_toast(const char *msg, int ms) { show_toast(msg, ms); }
static void mod_host_open_osk(const char *title, const char *initial) { open_mod_osk(title, initial); }
static void mod_host_draw_header(const char *title, const char *icon) { draw_header(title, icon); }

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bootmenu") == 0)
            g_boot_mode = true;
    }
    if (argc > 1 && !g_boot_mode)
        return run_configapp_cli(argc, argv);

    inni_fb_init();
    inni_input_set_touch_scanning(true);
    inni_input_init();
    {
        /* Flush any residual key events from parent caller (e.g. MeUI) */
        struct inni_input_event flush_ev;
        while (inni_input_poll(&flush_ev, 0) > 0) {}
    }

    load_settings_conf();
    apply_all_settings();
    scan_launch_apps();
    scan_applets();
    load_favorites();
    if (g_cfg.smooth_wheel && inni_wheel_pads_available())
        inni_wheel_pads_set_enabled(true);

    gfx_init();
    {
        struct mod_ui_host mh = {
            .is_korean = mod_host_is_korean,
            .show_toast = mod_host_show_toast,
            .open_osk = mod_host_open_osk,
            .draw_header = mod_host_draw_header,
        };
        mod_ui_init(&mh);
        inni_mod_ensure_daemon();
        inni_mod_init("configapp");
    }
    g_cached_cpu_mhz = inni_cpu_get_freq_mhz();
    g_cached_bat_pct = inni_battery_percent();
    g_cached_bat_chg = inni_battery_is_charging();
    render_frame();

    struct timespec last_refresh;
    clock_gettime(CLOCK_MONOTONIC, &last_refresh);
    uint64_t last_hw_ms = cfg_now_ms();
    uint64_t last_usb_keep_ms = last_hw_ms;
    uint64_t last_frame_start_ms = last_hw_ms;
    uint64_t anim_prev_ms = last_hw_ms;
    bool dirty = true;

    while (!g_should_exit) {
        if (inni_mod_is_screen_taken()) {
            inni_mod_ack_takeover();
            while (inni_mod_is_screen_taken() && !g_should_exit)
                usleep(40000);
            struct inni_input_event fl;
            while (inni_input_poll(&fl, 0) > 0) {}
            dirty = true;
            continue;
        }
        uint64_t tnow = cfg_now_ms();
        if (inni_usb_is_storage_attached() && (tnow - last_usb_keep_ms >= 500)) {
            last_usb_keep_ms = tnow;
            inni_usb_reattach_if_ejected();
        }
        if (tnow - last_hw_ms >= 5000) {
            last_hw_ms = tnow;
            int nc = inni_cpu_get_freq_mhz();
            int nb = inni_battery_percent();
            bool nchg = inni_battery_is_charging();
            if (nc != g_cached_cpu_mhz || nb != g_cached_bat_pct || nchg != g_cached_bat_chg) {
                g_cached_cpu_mhz = nc;
                g_cached_bat_pct = nb;
                g_cached_bat_chg = nchg;
                dirty = true;
            }
        }

        float target_blur = (g_active_page < 0 && !g_wp_open) ? 0.0f : 1.0f;
        float modal_target = (g_editing_slider || g_editing_choice || g_switch_open) ? 1.0f : 0.0f;
        float slider_target = g_slider_anim_ratio;
        if (g_editing_slider && g_slider_anim_item && g_slider_anim_item->get_int) {
            int range = g_slider_anim_item->max_val - g_slider_anim_item->min_val;
            if (range > 0)
                slider_target = (float)(g_slider_anim_item->get_int() - g_slider_anim_item->min_val) / (float)range;
        }
        bool anim_pending = (fabsf(g_trans_x) > 0.5f ||
                             fabsf(g_bg_blur_anim - target_blur) > 0.02f ||
                             fabsf(g_wp_scroll_anim - (float)g_wp_scroll) > 0.02f ||
                             fabsf(g_home_row_scroll_anim - (float)g_home_row_scroll) > 0.02f ||
                             fabsf(g_item_scroll_anim - (float)g_item_scroll) > 0.02f ||
                             fabsf(g_modal_anim - modal_target) > 0.02f ||
                             fabsf(g_slider_anim_ratio - slider_target) > 0.01f ||
                             (g_osk_active && g_osk_anim < 0.99f) ||
                             toast_anim_active() ||
                             cfg_item_pill_any_active() ||
                             cfg_sw_any_active() ||
                             gfx_marquee_needs_redraw() ||
                             gfx_crossfade_active());
        int wait_ms;
        if (dirty) {
            wait_ms = 0;
        } else if (anim_pending) {
            uint64_t since_f = (tnow >= last_frame_start_ms) ? (tnow - last_frame_start_ms) : 16;
            wait_ms = (since_f < 12) ? (int)(12 - since_f) : 0;
        } else {
            wait_ms = inni_usb_is_storage_attached() ? 500 : 2000;
        }
        if (g_abc_active && g_abc_until_ms > tnow) {
            int rem = (int)(g_abc_until_ms - tnow);
            if (rem < wait_ms) wait_ms = rem;
        }

        static uint64_t last_activity_ms = 0;
        static uint64_t last_chg_poll_ms = 0;
        static bool cfg_screen_sleeping = false;
        static bool select_down = false;
        static bool select_long_fired = false;
        static uint64_t select_down_ms = 0;
        if (last_activity_ms == 0)
            last_activity_ms = tnow;
        if (select_down && !select_long_fired && wait_ms > 50)
            wait_ms = 50;

        bool can_long_fav = (g_active_page >= 0 && !g_editing_slider && !g_editing_choice &&
                             !g_switch_open && !g_osk_active && !g_wp_open && !mod_ui_is_open());

        struct inni_input_event ev;
        if (inni_input_poll(&ev, wait_ms) > 0) {
            do {
                if ((ev.button == INNI_BTN_SELECT || ev.button == INNI_BTN_POWER) && ev.value == 0) {
                    if (cfg_screen_sleeping) {
                        cfg_screen_sleeping = false;
                        select_down = false;
                        select_long_fired = false;
                        last_activity_ms = cfg_now_ms();
                        inni_power_set_idle_sleep(false);
                        inni_display_exit_early_suspend();
                        inni_backlight_set_percent(g_cfg.brightness_pct);
                        dirty = true;
                        continue;
                    }
                    if (ev.button == INNI_BTN_SELECT && select_down) {
                        bool was_long = select_long_fired;
                        select_down = false;
                        select_long_fired = false;
                        if (!was_long && !cfg_screen_sleeping) {
                            last_activity_ms = cfg_now_ms();
                            g_abc_active = false;
                            handle_button(INNI_BTN_SELECT);
                            dirty = true;
                        }
                    }
                    continue;
                }
                if ((ev.value == 1 || ev.value == 2) && ev.button != INNI_BTN_NONE) {
                    if (cfg_screen_sleeping) {
                        if (ev.button == INNI_BTN_SELECT || ev.button == INNI_BTN_POWER) {
                            cfg_screen_sleeping = false;
                            select_down = false;
                            select_long_fired = false;
                            last_activity_ms = cfg_now_ms();
                            inni_power_set_idle_sleep(false);
                            inni_display_exit_early_suspend();
                            inni_backlight_set_percent(g_cfg.brightness_pct);
                            dirty = true;
                        }
                        continue;
                    }
                    last_activity_ms = cfg_now_ms();
                    if (ev.button == INNI_BTN_SELECT && ev.value == 1 && can_long_fav) {
                        select_down = true;
                        select_long_fired = false;
                        select_down_ms = last_activity_ms;
                        continue;
                    }
                    if (ev.button != INNI_BTN_SELECT) {
                        select_down = false;
                        select_long_fired = false;
                    }
                    if (ev.button == INNI_BTN_SELECT || ev.button == INNI_BTN_MENU)
                        g_abc_active = false;
                    handle_button(ev.button);
                    dirty = true;
                }
            } while (inni_input_poll(&ev, 0) > 0);
        }

        tnow = cfg_now_ms();
        if (select_down && !select_long_fired) {
            uint64_t lp_ms = (uint64_t)inni_a11y_long_press_ms();
            if (lp_ms < 300) lp_ms = 600;
            if (tnow >= select_down_ms && (tnow - select_down_ms) >= lp_ms) {
                select_long_fired = true;
                last_activity_ms = tnow;
                handle_long_press_favorite();
                dirty = true;
            }
        }
        if (last_chg_poll_ms == 0 || tnow - last_chg_poll_ms >= 15000ULL) {
            last_chg_poll_ms = tnow;
            inni_power_apply_charge_policy();
        }
        if (!cfg_screen_sleeping && g_cfg.screen_timeout &&
            !inni_usb_is_storage_attached() && (tnow - last_activity_ms) >= 60000ULL) {
            cfg_screen_sleeping = true;
            inni_display_enter_early_suspend();
            {
                struct inni_input_event fl;
                while (inni_input_poll(&fl, 0) > 0) {}
            }
            inni_power_set_idle_sleep(true);
        }
        if (g_abc_active) {
            if (inni_wheel_pads_is_enabled() && inni_wheel_pads_read_mask() > 0) {
                g_abc_until_ms = tnow + 500;
            } else if (tnow >= g_abc_until_ms) {
                g_abc_active = false;
                dirty = true;
            }
        }
        float dt_sec = 0.016667f;
        if (tnow >= anim_prev_ms) {
            uint64_t dms = tnow - anim_prev_ms;
            if (dms == 0) dt_sec = 0.001f;
            else if (dms > 50) dt_sec = 0.050f;
            else dt_sec = (float)dms * 0.001f;
        }
        anim_prev_ms = tnow;

        bool animating = false;
        /* Always update toggle switches & pills so controls visually respond even in Reduce Motion */
        if (cfg_item_pill_update_all(tnow)) animating = true;
        if (cfg_sw_update_all(tnow)) animating = true;
        if (gfx_crossfade_active()) animating = true;
        if (inni_a11y_reduce_motion()) {
            g_trans_x = 0.0f;
            g_home_row_scroll_anim = (float)g_home_row_scroll;
            g_bg_blur_anim = target_blur;
            g_wp_scroll_anim = (float)g_wp_scroll;
            g_item_scroll_anim = (float)g_item_scroll;
            g_modal_anim = modal_target;
            g_slider_anim_ratio = slider_target;
            if (g_osk_active) g_osk_anim = 1.0f;
        } else {
            float k_trans  = anim_damp(0.24f, dt_sec);
            float k_scroll = anim_damp(0.28f, dt_sec);
            float k_blur   = anim_damp(0.22f, dt_sec);
            float k_modal  = anim_damp(0.26f, dt_sec);
            float k_slider = anim_damp(0.32f, dt_sec);
            float mdiff = modal_target - g_modal_anim;
            if (fabsf(mdiff) > 0.02f) {
                g_modal_anim += mdiff * k_modal;
                animating = true;
            } else {
                g_modal_anim = modal_target;
            }
            float sdiff = slider_target - g_slider_anim_ratio;
            if (fabsf(sdiff) > 0.008f) {
                g_slider_anim_ratio += sdiff * k_slider;
                animating = true;
            } else {
                g_slider_anim_ratio = slider_target;
            }
            if (g_osk_active && g_osk_anim < 0.99f) {
                g_osk_anim += (1.0f - g_osk_anim) * k_modal;
                if (g_osk_anim > 0.985f) g_osk_anim = 1.0f;
                animating = true;
            }
            if (fabsf(g_trans_x) > 0.5f) {
                g_trans_x *= (1.0f - k_trans);
                if (fabsf(g_trans_x) < 1.0f) g_trans_x = 0.0f;
                animating = true;
            }
            float hdiff = (float)g_home_row_scroll - g_home_row_scroll_anim;
            if (fabsf(hdiff) > 0.015f) {
                g_home_row_scroll_anim += hdiff * k_scroll;
                animating = true;
            } else {
                g_home_row_scroll_anim = (float)g_home_row_scroll;
            }
            float bdiff = target_blur - g_bg_blur_anim;
            if (fabsf(bdiff) > 0.02f) {
                g_bg_blur_anim += bdiff * k_blur;
                animating = true;
            } else {
                g_bg_blur_anim = target_blur;
            }
            float wdiff = (float)g_wp_scroll - g_wp_scroll_anim;
            if (fabsf(wdiff) > 0.015f) {
                g_wp_scroll_anim += wdiff * k_scroll;
                animating = true;
            } else {
                g_wp_scroll_anim = (float)g_wp_scroll;
            }
            float idiff = (float)g_item_scroll - g_item_scroll_anim;
            if (fabsf(idiff) > 0.015f) {
                g_item_scroll_anim += idiff * k_scroll;
                animating = true;
            } else {
                g_item_scroll_anim = (float)g_item_scroll;
            }
        }
        if (gfx_marquee_needs_redraw() || toast_anim_active())
            animating = true;

        if (dirty || animating) {
            last_frame_start_ms = cfg_now_ms();
            render_frame();
            clock_gettime(CLOCK_MONOTONIC, &last_refresh);
            dirty = false;
        }
    }

    stop_serial_terminal();
    save_settings_conf();
    gfx_shutdown();
    inni_input_close();
    inni_fb_close();
    return 0;
}
