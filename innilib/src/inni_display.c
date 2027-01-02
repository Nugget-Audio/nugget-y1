/***************************************************************************
 * liby1 - Framebuffer Display, Backlight & Early-Suspend Driver (MT6572)
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/fb.h>

#include "innilib.h"
#include "inni_backend.h"

/* MediaTek Hardware Framebuffer IOCTLs */
#ifndef MTKFB_POWERON
#define MTKFB_POWERON  0x4f48
#endif
#ifndef MTKFB_POWEROFF
#define MTKFB_POWEROFF 0x4f49
#endif
#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, uint32_t)
#endif

#define INNI_BL_SYSFS_PATH "/sys/class/leds/lcd-backlight/brightness"

static int fb_fd = -1;
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static uint8_t *mapped_fb = NULL;
static int fb_num_pages = 1;
static int fb_front_page = 0;
static size_t fb_page_bytes = 0;
static int fb_vsync_supported = -1;

static int red_shift = 16;
static int green_shift = 8;
static int blue_shift = 0;

static uint32_t rgb565_lut[65536] __attribute__((aligned(64)));
static uint16_t rgb565_fx_lut16[65536] __attribute__((aligned(64)));
static uint32_t fx_r_lut[256] __attribute__((aligned(64)));
static uint32_t fx_g_lut[256] __attribute__((aligned(64)));
static uint32_t fx_b_lut[256] __attribute__((aligned(64)));
static uint8_t  fx_r8_lut[256] __attribute__((aligned(64)));
static uint8_t  fx_g8_lut[256] __attribute__((aligned(64)));
static uint8_t  fx_b8_lut[256] __attribute__((aligned(64)));
static uint16_t fx_r565_lut[256] __attribute__((aligned(64)));
static uint16_t fx_g565_lut[256] __attribute__((aligned(64)));
static uint16_t fx_b565_lut[256] __attribute__((aligned(64)));
static bool lut_inited = false;
static bool fx_lut_inited = false;
static time_t   g_disp_conf_mtime = 0;
static uint64_t g_disp_conf_last_check_ms = 0;
static uint32_t sw_backbuf[INNI_FB_WIDTH * INNI_FB_HEIGHT] __attribute__((aligned(64)));
static bool sw_backbuf_valid = false;

static int  bl_fd = -1;
static int  last_bl_hw_val = -1;
static volatile bool early_suspended = false;
static bool mem_suspend_entered = false;
static bool g_pads_restore_on_wake = false;
static pthread_mutex_t disp_pwr_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Night Shift, Extra Dim (lower brightness), and FPS Cap state */
static int  g_ns_mode = 0;         /* 0=Off, 1=On, 2=Auto */
static int  g_ns_intensity = 50;   /* 0..100% */
static int  g_ns_start_hour = 22;  /* 0..23 */
static int  g_ns_end_hour = 7;     /* 0..23 */
static int  g_extra_dim_pct = 0;   /* 0..80% */
static int  g_invert_colors = 0;   /* 0=Off, 1=On */
static int  g_color_filter = 0;    /* 0=Off, 1=Gray, 2=Protan, 3=Deutan, 4=Tritan */
static int  g_overlay_mode = 0;    /* 0=Off, 1=Red, 2=Amber, 3=Green, 4=Blue, 5=Sepia */
static int  g_overlay_opacity = 0; /* 0..80% */
static int  g_sw_contrast = 100;   /* 50..200% */
static int  g_sw_brightness = 0;   /* -50..+50 */
static int  g_fps_cap = -1;        /* <0=uncapped, 0=0 FPS (static), 1..60=cap */
static uint64_t g_last_flip_us = 0;
static bool g_disp_conf_loaded = false;

/* Dynamic Refresh Rate (resolved via HAL backend->refresh_proc) */
#define INNI_DYN_RR_ACTIVE_HZ   60
#define INNI_DYN_RR_IDLE_HZ     30
#define INNI_DYN_RR_IDLE_MS     1500ULL

static volatile int g_dyn_refresh = 0;
static int g_dyn_rr_cur_hz = 0;       /* 0 = stock default */
static uint64_t g_dyn_rr_last_ms = 0;
static uint64_t g_dyn_rr_last_flip_ms = 0;
static int g_rr_fd = -1;
static bool g_rr_avail_checked = false;
static bool g_rr_thread_started = false;
static volatile bool g_rr_thread_stop = false;
static pthread_t g_rr_thread;
static pthread_mutex_t g_rr_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rr_cond;
static bool g_rr_cond_inited = false;

static uint64_t rr_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void rr_write_cmd_locked(const char *cmd)
{
    if (g_rr_fd < 0) {
        if (g_rr_avail_checked)
            return;
        g_rr_avail_checked = true;
        const char *rr_path = inni_backend_get()->refresh_proc;
        if (!rr_path)
            return;
        g_rr_fd = open(rr_path, O_WRONLY | O_CLOEXEC);
        if (g_rr_fd < 0)
            return;
    }
    ssize_t w = write(g_rr_fd, cmd, strlen(cmd));
    (void)w;
}

static void rr_apply_hz_locked(int hz)
{
    if (hz == g_dyn_rr_cur_hz)
        return;
    if (hz <= 0) {
        rr_write_cmd_locked("default\n");
        g_dyn_rr_cur_hz = 0;
    } else {
        char buf[24];
        snprintf(buf, sizeof(buf), "hz %d\n", hz);
        rr_write_cmd_locked(buf);
        g_dyn_rr_cur_hz = hz;
    }
}

static void *dyn_rr_worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_rr_mtx);
    while (!g_rr_thread_stop) {
        if (!g_dyn_refresh || early_suspended || g_dyn_rr_cur_hz == INNI_DYN_RR_IDLE_HZ) {
            pthread_cond_wait(&g_rr_cond, &g_rr_mtx);
            continue;
        }
        uint64_t now = rr_now_ms();
        uint64_t target = g_dyn_rr_last_ms + INNI_DYN_RR_IDLE_MS;
        if (now >= target) {
            rr_apply_hz_locked(INNI_DYN_RR_IDLE_HZ);
            continue;
        }
        struct timespec ts;
        ts.tv_sec  = (time_t)(target / 1000ULL);
        ts.tv_nsec = (long)((target % 1000ULL) * 1000000ULL);
        pthread_cond_timedwait(&g_rr_cond, &g_rr_mtx, &ts);
    }
    pthread_mutex_unlock(&g_rr_mtx);
    return NULL;
}

static void rr_ensure_thread_locked(void)
{
    if (g_rr_thread_started)
        return;
    if (!g_rr_cond_inited) {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&g_rr_cond, &attr);
        pthread_condattr_destroy(&attr);
        g_rr_cond_inited = true;
    }
    g_rr_thread_stop = false;
    if (pthread_create(&g_rr_thread, NULL, dyn_rr_worker, NULL) == 0)
        g_rr_thread_started = true;
}

void inni_display_set_refresh_hz(int hz)
{
    pthread_mutex_lock(&g_rr_mtx);
    g_rr_avail_checked = false;
    rr_apply_hz_locked(hz);
    pthread_mutex_unlock(&g_rr_mtx);
}

void inni_display_notify_activity(void)
{
    if (!g_dyn_refresh || early_suspended)
        return;
    uint64_t now = rr_now_ms();
    if (g_dyn_rr_cur_hz == INNI_DYN_RR_ACTIVE_HZ && (now - g_dyn_rr_last_ms) < 250ULL)
        return;

    pthread_mutex_lock(&g_rr_mtx);
    if (g_dyn_refresh && !early_suspended) {
        g_dyn_rr_last_ms = now;
        bool need_sig = (g_dyn_rr_cur_hz != INNI_DYN_RR_ACTIVE_HZ);
        rr_ensure_thread_locked();
        rr_apply_hz_locked(INNI_DYN_RR_ACTIVE_HZ);
        if (need_sig && g_rr_cond_inited)
            pthread_cond_signal(&g_rr_cond);
    }
    pthread_mutex_unlock(&g_rr_mtx);
}

void inni_display_set_dynamic_refresh(bool enabled)
{
    g_disp_conf_loaded = true;
    pthread_mutex_lock(&g_rr_mtx);
    g_dyn_refresh = enabled ? 1 : 0;
    g_rr_avail_checked = false;
    if (enabled) {
        g_dyn_rr_last_ms = rr_now_ms();
        rr_ensure_thread_locked();
        if (!early_suspended)
            rr_apply_hz_locked(INNI_DYN_RR_ACTIVE_HZ);
        if (g_rr_cond_inited)
            pthread_cond_signal(&g_rr_cond);
    } else {
        rr_apply_hz_locked(0);
        if (g_rr_cond_inited)
            pthread_cond_signal(&g_rr_cond);
    }
    pthread_mutex_unlock(&g_rr_mtx);
}

static void display_load_conf_once(void);

bool inni_display_get_dynamic_refresh(void)
{
    display_load_conf_once();
    return g_dyn_refresh != 0;
}

static bool night_shift_is_active_now(void)
{
    if (g_ns_mode == 1) return g_ns_intensity > 0;
    if (g_ns_mode != 2 || g_ns_intensity <= 0) return false;
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv))
        return false;
    int h = tmv.tm_hour;
    if (g_ns_start_hour == g_ns_end_hour)
        return true;
    if (g_ns_start_hour < g_ns_end_hour)
        return (h >= g_ns_start_hour && h < g_ns_end_hour);
    return (h >= g_ns_start_hour || h < g_ns_end_hour);
}

static void display_get_rgb_scales(uint32_t *r_scale, uint32_t *g_scale, uint32_t *b_scale)
{
    uint32_t dim = (uint32_t)(100 - g_extra_dim_pct); /* 20..100 */
    uint32_t rs = dim * 256U / 100U;
    uint32_t gs = rs;
    uint32_t bs = rs;
    if (night_shift_is_active_now()) {
        uint32_t inten = (uint32_t)g_ns_intensity;
        gs = (gs * (1000U - inten * 22U / 10U)) / 1000U; /* up to -22% green */
        bs = (bs * (1000U - inten * 55U / 10U)) / 1000U; /* up to -55% blue */
    }
    *r_scale = rs;
    *g_scale = gs;
    *b_scale = bs;
}

static void display_load_conf_once(void)
{
    uint64_t now_ms = rr_now_ms();
    if (g_disp_conf_loaded && (now_ms - g_disp_conf_last_check_ms) < 500ULL)
        return;
    g_disp_conf_last_check_ms = now_ms;

    struct stat st;
    if (stat("/mnt/sdcard/.system/configapp/settings.conf", &st) != 0) {
        g_disp_conf_loaded = true;
        return;
    }
    if (g_disp_conf_loaded && st.st_mtime == g_disp_conf_mtime)
        return;
    g_disp_conf_mtime = st.st_mtime;
    g_disp_conf_loaded = true;

    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (!f)
        return;
    int ns_mode = 0, ns_int = 50, ns_sh = 22, ns_eh = 7;
    int edim = 0, inv = 0, cfilt = 0, omode = 0, oopac = 0, swc = 100, swb = 0;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char k[64];
        int v = 0;
        if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
            if (strcmp(k, "night_shift_mode") == 0) ns_mode = (v < 0 ? 0 : (v > 2 ? 2 : v));
            else if (strcmp(k, "night_shift_intensity") == 0) ns_int = (v < 0 ? 0 : (v > 100 ? 100 : v));
            else if (strcmp(k, "night_shift_start") == 0) ns_sh = (v < 0 ? 0 : (v > 23 ? 23 : v));
            else if (strcmp(k, "night_shift_end") == 0) ns_eh = (v < 0 ? 0 : (v > 23 ? 23 : v));
            else if (strcmp(k, "extra_dim_pct") == 0) edim = (v < 0 ? 0 : (v > 80 ? 80 : v));
            else if (strcmp(k, "invert_colors") == 0) inv = (v != 0) ? 1 : 0;
            else if (strcmp(k, "color_filter") == 0) cfilt = (v < 0 ? 0 : (v > 4 ? 4 : v));
            else if (strcmp(k, "color_overlay_mode") == 0) omode = (v < 0 ? 0 : (v > 5 ? 5 : v));
            else if (strcmp(k, "color_overlay_opacity") == 0) oopac = (v < 0 ? 0 : (v > 80 ? 80 : v));
            else if (strcmp(k, "sw_contrast") == 0) swc = (v < 50 ? 50 : (v > 200 ? 200 : v));
            else if (strcmp(k, "sw_brightness") == 0) swb = (v < -50 ? -50 : (v > 50 ? 50 : v));
            else if (strcmp(k, "dynamic_refresh_rate") == 0) g_dyn_refresh = (v != 0) ? 1 : 0;
        }
    }
    fclose(f);
    if (g_ns_mode != ns_mode || g_ns_intensity != ns_int ||
        g_ns_start_hour != ns_sh || g_ns_end_hour != ns_eh ||
        g_extra_dim_pct != edim || g_invert_colors != inv ||
        g_color_filter != cfilt || g_overlay_mode != omode ||
        g_overlay_opacity != oopac || g_sw_contrast != swc ||
        g_sw_brightness != swb) {
        g_ns_mode = ns_mode;
        g_ns_intensity = ns_int;
        g_ns_start_hour = ns_sh;
        g_ns_end_hour = ns_eh;
        g_extra_dim_pct = edim;
        g_invert_colors = inv;
        g_color_filter = cfilt;
        g_overlay_mode = omode;
        g_overlay_opacity = oopac;
        g_sw_contrast = swc;
        g_sw_brightness = swb;
        lut_inited = false;
        fx_lut_inited = false;
    }
}

static inline int clamp255(int v)
{
    return (v < 0) ? 0 : (v > 255 ? 255 : v);
}

static bool display_has_active_fx(uint32_t rs, uint32_t gs, uint32_t bs)
{
    return (rs != 256 || gs != 256 || bs != 256 ||
            g_invert_colors != 0 || g_color_filter != 0 ||
            (g_overlay_mode != 0 && g_overlay_opacity > 0) ||
            g_sw_contrast != 100 || g_sw_brightness != 0);
}

static inline void display_apply_fx_rgb8(int *pr, int *pg, int *pb,
                                         uint32_t rs, uint32_t gs, uint32_t bs)
{
    int r = *pr, g = *pg, b = *pb;

    /* 1. Software Contrast & Brightness */
    if (g_sw_contrast != 100 || g_sw_brightness != 0) {
        int b_off = (g_sw_brightness * 255) / 100;
        r = clamp255(((r - 128) * g_sw_contrast) / 100 + 128 + b_off);
        g = clamp255(((g - 128) * g_sw_contrast) / 100 + 128 + b_off);
        b = clamp255(((b - 128) * g_sw_contrast) / 100 + 128 + b_off);
    }

    /* 2. Color Blindness Filter (fixed-point /256) */
    if (g_color_filter == 1) { /* Grayscale */
        int y = (r * 77 + g * 150 + b * 29) >> 8;
        r = g = b = y;
    } else if (g_color_filter == 2) { /* Protanopia (red-green shift) */
        int nr = (r * 145 + g * 111) >> 8;
        int ng = (r * 143 + g * 113) >> 8;
        int nb = (g * 62 + b * 194) >> 8;
        r = clamp255(nr); g = clamp255(ng); b = clamp255(nb);
    } else if (g_color_filter == 3) { /* Deuteranopia (green-red shift) */
        int nr = (r * 160 + g * 96) >> 8;
        int ng = (r * 77 + g * 179) >> 8;
        int nb = (g * 77 + b * 179) >> 8;
        r = clamp255(nr); g = clamp255(ng); b = clamp255(nb);
    } else if (g_color_filter == 4) { /* Tritanopia (blue-yellow shift) */
        int nr = (r * 243 + g * 13) >> 8;
        int ng = (g * 111 + b * 145) >> 8;
        int nb = (g * 121 + b * 135) >> 8;
        r = clamp255(nr); g = clamp255(ng); b = clamp255(nb);
    }

    /* 3. Color Overlay */
    if (g_overlay_mode != 0 && g_overlay_opacity > 0) {
        static const uint8_t ov_rgb[6][3] = {
            {0, 0, 0}, {255, 48, 48}, {255, 176, 48},
            {48, 224, 96}, {64, 144, 255}, {210, 170, 120}
        };
        int a = (g_overlay_opacity * 256) / 100;
        int ia = 256 - a;
        r = (r * ia + ov_rgb[g_overlay_mode][0] * a) >> 8;
        g = (g * ia + ov_rgb[g_overlay_mode][1] * a) >> 8;
        b = (b * ia + ov_rgb[g_overlay_mode][2] * a) >> 8;
    }

    /* 4. Screen Inversion */
    if (g_invert_colors) {
        r = 255 - r;
        g = 255 - g;
        b = 255 - b;
    }

    /* 5. Night Shift + Extra Dim */
    *pr = (int)(((uint32_t)r * rs) >> 8);
    *pg = (int)(((uint32_t)g * gs) >> 8);
    *pb = (int)(((uint32_t)b * bs) >> 8);
}

static inline uint32_t rgb565_to_xrgb8888_calc(uint32_t px, uint32_t rs, uint32_t gs, uint32_t bs)
{
    uint32_t r = (px >> 11) & 0x1F;
    uint32_t g = (px >> 5) & 0x3F;
    uint32_t b = px & 0x1F;

    int r8 = (int)((r << 3) | (r >> 2));
    int g8 = (int)((g << 2) | (g >> 4));
    int b8 = (int)((b << 3) | (b >> 2));
    display_apply_fx_rgb8(&r8, &g8, &b8, rs, gs, bs);

    return 0xFF000000U | ((uint32_t)r8 << red_shift) | ((uint32_t)g8 << green_shift) | ((uint32_t)b8 << blue_shift);
}

/* Ultra-fast 256-entry per-channel LUT (<5us) for XRGB8888 / RGB888 / RGB565 FX */
static void init_fx_rgb8_lut(void)
{
    uint32_t rs, gs, bs;
    display_get_rgb_scales(&rs, &gs, &bs);
    int saved_filter = g_color_filter;
    g_color_filter = 0;
    for (int i = 0; i < 256; i++) {
        int r = i, g = i, b = i;
        display_apply_fx_rgb8(&r, &g, &b, rs, gs, bs);
        fx_r8_lut[i] = (uint8_t)r;
        fx_g8_lut[i] = (uint8_t)g;
        fx_b8_lut[i] = (uint8_t)b;
        fx_r565_lut[i] = (uint16_t)((r & 0xF8) << 8);
        fx_g565_lut[i] = (uint16_t)((g & 0xFC) << 3);
        fx_b565_lut[i] = (uint16_t)(b >> 3);
        fx_r_lut[i] = (uint32_t)r << red_shift;
        fx_g_lut[i] = (uint32_t)g << green_shift;
        fx_b_lut[i] = (uint32_t)b << blue_shift;
    }
    g_color_filter = saved_filter;
    fx_lut_inited = true;
}

static void init_rgb565_lut(void)
{
    display_load_conf_once();
    init_fx_rgb8_lut();
    uint32_t rs, gs, bs;
    display_get_rgb_scales(&rs, &gs, &bs);
    for (uint32_t i = 0; i < 65536; i++) {
        uint32_t px32 = rgb565_to_xrgb8888_calc(i, rs, gs, bs);
        rgb565_lut[i] = px32;
        uint32_t r8 = (px32 >> red_shift) & 0xFFU;
        uint32_t g8 = (px32 >> green_shift) & 0xFFU;
        uint32_t b8 = (px32 >> blue_shift) & 0xFFU;
        rgb565_fx_lut16[i] = (uint16_t)(((r8 & 0xF8U) << 8) | ((g8 & 0xFCU) << 3) | (b8 >> 3));
    }
    lut_inited = true;
}

void inni_display_set_night_shift(int mode, int intensity_pct, int start_hour, int end_hour)
{
    g_disp_conf_loaded = true;
    g_ns_mode       = (mode < 0) ? 0 : (mode > 2 ? 2 : mode);
    g_ns_intensity  = (intensity_pct < 0) ? 0 : (intensity_pct > 100 ? 100 : intensity_pct);
    g_ns_start_hour = (start_hour < 0) ? 0 : (start_hour > 23 ? 23 : start_hour);
    g_ns_end_hour   = (end_hour < 0) ? 0 : (end_hour > 23 ? 23 : end_hour);
    lut_inited = false;
    fx_lut_inited = false;
}

void inni_display_get_night_shift(int *mode, int *intensity_pct, int *start_hour, int *end_hour)
{
    display_load_conf_once();
    if (mode) *mode = g_ns_mode;
    if (intensity_pct) *intensity_pct = g_ns_intensity;
    if (start_hour) *start_hour = g_ns_start_hour;
    if (end_hour) *end_hour = g_ns_end_hour;
}

void inni_display_set_extra_dim(int pct)
{
    g_disp_conf_loaded = true;
    g_extra_dim_pct = (pct < 0) ? 0 : (pct > 80 ? 80 : pct);
    lut_inited = false;
    fx_lut_inited = false;
}

int inni_display_get_extra_dim(void)
{
    display_load_conf_once();
    return g_extra_dim_pct;
}

void inni_display_set_color_fx(int invert, int color_filter, int overlay_mode,
                             int overlay_opacity, int sw_contrast, int sw_brightness)
{
    g_disp_conf_loaded = true;
    g_invert_colors   = (invert != 0) ? 1 : 0;
    g_color_filter    = (color_filter < 0) ? 0 : (color_filter > 4 ? 4 : color_filter);
    g_overlay_mode    = (overlay_mode < 0) ? 0 : (overlay_mode > 5 ? 5 : overlay_mode);
    g_overlay_opacity = (overlay_opacity < 0) ? 0 : (overlay_opacity > 80 ? 80 : overlay_opacity);
    g_sw_contrast     = (sw_contrast < 50) ? 50 : (sw_contrast > 200 ? 200 : sw_contrast);
    g_sw_brightness   = (sw_brightness < -50) ? -50 : (sw_brightness > 50 ? 50 : sw_brightness);
    lut_inited = false;
    fx_lut_inited = false;
}

void inni_display_get_color_fx(int *invert, int *color_filter, int *overlay_mode,
                             int *overlay_opacity, int *sw_contrast, int *sw_brightness)
{
    display_load_conf_once();
    if (invert) *invert = g_invert_colors;
    if (color_filter) *color_filter = g_color_filter;
    if (overlay_mode) *overlay_mode = g_overlay_mode;
    if (overlay_opacity) *overlay_opacity = g_overlay_opacity;
    if (sw_contrast) *sw_contrast = g_sw_contrast;
    if (sw_brightness) *sw_brightness = g_sw_brightness;
}

void inni_fb_set_fps_cap(int fps)
{
    if (fps > 60) fps = 60;
    g_fps_cap = fps;
    if (fps < 0)
        g_last_flip_us = 0;
}

int inni_fb_get_fps_cap(void)
{
    return g_fps_cap;
}

uint32_t inni_fb_rgb565_to_xrgb8888(uint16_t px)
{
    display_load_conf_once();
    if (!lut_inited)
        init_rgb565_lut();
    return rgb565_lut[px];
}

/* Fast SWAR 24-bit RGB888 50/50 pixel average */
static inline uint32_t avg_xrgb8888(uint32_t a, uint32_t b)
{
    return (a & b) + (((a ^ b) & 0xFEFEFEFEU) >> 1);
}

/* Fast SWAR 16-bit RGB565 50/50 pixel average */
static inline uint16_t avg_rgb565(uint16_t a, uint16_t b)
{
    return (uint16_t)((a & b) + (((a ^ b) & 0xF7DEU) >> 1));
}

int inni_fb_init(void)
{
    if (fb_fd >= 0 && mapped_fb)
        return 0;

    const struct inni_hal_backend *b = inni_backend_get();
    const char *devs[] = {
        b->fb_dev ? b->fb_dev : "/dev/fb0",
        "/dev/fb0",
        "/dev/graphics/fb0",
        NULL
    };
    for (int i = 0; devs[i]; i++) {
        fb_fd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fb_fd >= 0) {
            inni_logf("[innilib-fb] Opened %s (fd=%d, backend=%s)\n",
                      devs[i], fb_fd, b->backend_name);
            break;
        }
    }

    if (fb_fd < 0) {
        inni_log("[liby1-fb] ERROR: Failed to open /dev/graphics/fb0 or /dev/fb0!\n");
        return -1;
    }

    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        inni_log("[liby1-fb] ERROR: FBIOGET_FSCREENINFO failed\n");
    }
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        inni_log("[liby1-fb] ERROR: FBIOGET_VSCREENINFO failed\n");
    }

    inni_logf("[liby1-fb] Hardware FB: %ux%u, %u bpp, line_len=%u, smem_len=%u\n",
            vinfo.xres, vinfo.yres, vinfo.bits_per_pixel, finfo.line_length, finfo.smem_len);

    if (vinfo.bits_per_pixel == 32) {
        if (vinfo.red.length > 0) {
            red_shift = vinfo.red.offset;
            green_shift = vinfo.green.offset;
            blue_shift = vinfo.blue.offset;
        } else {
            red_shift = 16;
            green_shift = 8;
            blue_shift = 0;
        }
    }

    init_rgb565_lut();

    early_suspended = false;

    /* Power on display controller:
     * - Legacy 3.4: clear early_suspend state + MTKFB_POWERON
     * - Nugget 6.18: unblank simplefb/DRM fbdev */
    if (!inni_kernel_is_nugget()) {
        inni_sysfs_write("/sys/power/wake_lock", "nugget_active\n");
        inni_sysfs_write("/sys/power/state", "on\n");
        int r_pon = ioctl(fb_fd, MTKFB_POWERON);
        inni_logf("[innilib-fb] MTKFB_POWERON ret=%d (errno=%d)\n", r_pon, errno);
    } else {
        (void)ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
    }

    size_t map_size = finfo.smem_len ? finfo.smem_len : (vinfo.xres * vinfo.yres * (vinfo.bits_per_pixel / 8));
    mapped_fb = (uint8_t *)mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (mapped_fb == MAP_FAILED) {
        mapped_fb = NULL;
        close(fb_fd);
        fb_fd = -1;
        inni_log("[liby1-fb] ERROR: mmap framebuffer failed!\n");
        return -1;
    }

    size_t stride_bytes = finfo.line_length ? (size_t)finfo.line_length
                                            : (size_t)vinfo.xres * (size_t)(vinfo.bits_per_pixel / 8);
    fb_page_bytes = (size_t)vinfo.yres * stride_bytes;
    fb_num_pages = 1;
    if (fb_page_bytes > 0 && vinfo.yres > 0 &&
        vinfo.yres_virtual >= vinfo.yres * 2 &&
        map_size >= fb_page_bytes * 2) {
        int pages_virt = (int)(vinfo.yres_virtual / vinfo.yres);
        int pages_mem  = (int)(map_size / fb_page_bytes);
        fb_num_pages = (pages_virt < pages_mem) ? pages_virt : pages_mem;
        if (fb_num_pages > 2)
            fb_num_pages = 2; /* Double-buffering: tear-free with minimal input latency */
    }
    fb_front_page = (vinfo.yres > 0) ? (int)(vinfo.yoffset / vinfo.yres) : 0;
    if (fb_front_page < 0 || fb_front_page >= fb_num_pages)
        fb_front_page = 0;
    fb_vsync_supported = -1;
    inni_logf("[liby1-fb] Page flipping: %d pages (yres=%u, yres_virtual=%u, page_bytes=%zu, front=%d)\n",
            fb_num_pages, vinfo.yres, vinfo.yres_virtual, fb_page_bytes, fb_front_page);

    inni_fb_flip();
    return 0;
}

void inni_fb_close(void)
{
    if (g_rr_thread_started) {
        pthread_mutex_lock(&g_rr_mtx);
        g_rr_thread_stop = true;
        if (g_rr_cond_inited)
            pthread_cond_signal(&g_rr_cond);
        pthread_mutex_unlock(&g_rr_mtx);
        pthread_join(g_rr_thread, NULL);
        g_rr_thread_started = false;
    }
    if (g_rr_fd >= 0) {
        close(g_rr_fd);
        g_rr_fd = -1;
    }
    if (mapped_fb && fb_fd >= 0) {
        size_t map_size = finfo.smem_len ? finfo.smem_len : (vinfo.xres * vinfo.yres * 4);
        munmap(mapped_fb, map_size);
        mapped_fb = NULL;
    }
    if (fb_fd >= 0) {
        close(fb_fd);
        fb_fd = -1;
    }
    fb_num_pages = 1;
    fb_front_page = 0;
    fb_page_bytes = 0;
    if (bl_fd >= 0) {
        close(bl_fd);
        bl_fd = -1;
    }
}

bool inni_fb_is_ready(void)
{
    return (fb_fd >= 0 && mapped_fb != NULL);
}

int inni_fb_width(void)
{
    return (fb_fd >= 0 && vinfo.xres) ? (int)vinfo.xres : INNI_FB_WIDTH;
}

int inni_fb_height(void)
{
    return (fb_fd >= 0 && vinfo.yres) ? (int)vinfo.yres : INNI_FB_HEIGHT;
}

int inni_fb_bpp(void)
{
    return (fb_fd >= 0 && vinfo.bits_per_pixel) ? (int)vinfo.bits_per_pixel : 32;
}

int inni_fb_stride(void)
{
    if (fb_fd >= 0 && finfo.line_length > 0)
        return (int)finfo.line_length;
    return inni_fb_width() * (inni_fb_bpp() / 8);
}

static inline int fb_back_page(void)
{
    return (fb_num_pages >= 2) ? ((fb_front_page + 1) % fb_num_pages) : 0;
}

static inline uint8_t *fb_page_ptr(int page)
{
    if (!mapped_fb) return NULL;
    if (page <= 0 || fb_num_pages < 2) return mapped_fb;
    return mapped_fb + (size_t)page * fb_page_bytes;
}

static int fb_vsync_proc_fd = -2;

static inline void fb_wait_vsync_if_single_buffered(void)
{
    if (fb_num_pages >= 2 || fb_fd < 0)
        return;
    if (fb_vsync_supported != 0) {
        uint32_t dummy = 0;
        if (ioctl(fb_fd, FBIO_WAITFORVSYNC, &dummy) == 0) {
            fb_vsync_supported = 1;
            return;
        }
        if (errno == ENOTTY || errno == EINVAL || errno == ENOSYS)
            fb_vsync_supported = 0;
        else
            return;
    }
    /* HAL VBLANK proc fallback (e.g. /proc/y1_vsync on simplefb) */
    if (fb_vsync_proc_fd == -2) {
        const char *vp = inni_backend_get()->vsync_proc;
        fb_vsync_proc_fd = vp ? open(vp, O_RDONLY | O_CLOEXEC) : -1;
    }
    if (fb_vsync_proc_fd >= 0) {
        char tmp[4];
        lseek(fb_vsync_proc_fd, 0, SEEK_SET);
        (void)!read(fb_vsync_proc_fd, tmp, sizeof(tmp));
    }
}

static bool fb_fps_cap_should_skip(void)
{
    if (g_fps_cap == 0)
        return true;
    if (g_fps_cap > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_us = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
        uint64_t min_iv_us = 1000000ULL / (uint64_t)g_fps_cap;
        if (g_last_flip_us != 0 && (now_us - g_last_flip_us) < min_iv_us)
            return true;
        g_last_flip_us = now_us;
    }
    return false;
}

static void fb_pan_to_page(int page)
{
    if (fb_fd < 0)
        return;
    if (page < 0 || page >= fb_num_pages)
        page = 0;

    if (g_dyn_refresh) {
        /* Only boost to 60 Hz on continuous animation/video flips (>5 FPS, <200ms apart).
         * Infrequent 1 Hz updates (track duration, clock, battery) stay at idle 20 Hz. */
        uint64_t now = rr_now_ms();
        uint64_t prev = g_dyn_rr_last_flip_ms;
        g_dyn_rr_last_flip_ms = now;
        if (prev != 0 && now >= prev && (now - prev) < 200ULL)
            inni_display_notify_activity();
    }

    if (fb_num_pages <= 1) {
        fb_front_page = 0;
        return;
    }

    for (int attempt = 0; attempt < 30; attempt++) {
        vinfo.yoffset = (uint32_t)(page * (int)vinfo.yres);
        vinfo.xoffset = 0;
        vinfo.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
        if (ioctl(fb_fd, FBIOPAN_DISPLAY, &vinfo) == 0) {
            fb_front_page = page;
            return;
        }
        if (errno != EBUSY && errno != EAGAIN && errno != EINTR) {
            inni_logf("[liby1-fb] FBIOPAN_DISPLAY failed (errno=%d)\n", errno);
            return;
        }
        usleep(1000);
    }
    inni_logf("[liby1-fb] FBIOPAN_DISPLAY timed out (errno=%d)\n", errno);
}

uint8_t *inni_fb_mmap_ptr(void)
{
    return fb_page_ptr(fb_front_page);
}

void inni_fb_flip(void)
{
    if (fb_fd < 0)
        return;
    if (fb_fps_cap_should_skip())
        return;
    fb_pan_to_page(fb_front_page);
}

void inni_fb_set_eco_mode(bool eco_on)
{
    const char *eco_path = inni_backend_get()->eco_mode_proc;
    if (eco_path)
        inni_sysfs_write(eco_path, eco_on ? "1\n" : "0\n");
}

void inni_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px,
                            int x, int y, int width, int height,
                            inni_pixel_blend_fn blend_cb, void *blend_user)
{
    if (fb_fd < 0 || !mapped_fb || !src_base)
        return;

    display_load_conf_once();
    if (!lut_inited)
        init_rgb565_lut();

    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > INNI_FB_WIDTH) width = INNI_FB_WIDTH - x;
    if (y + height > INNI_FB_HEIGHT) height = INNI_FB_HEIGHT - y;
    if (width <= 0 || height <= 0)
        return;

    int stride = inni_fb_stride();
    bool skip_flip = fb_fps_cap_should_skip();

    if (vinfo.bits_per_pixel == 32) {
        for (int r = y; r < y + height; r++) {
            const uint16_t *src_row = src_base + r * src_stride_px + x;
            uint32_t *dst_row = &sw_backbuf[r * INNI_FB_WIDTH + x];
            if (blend_cb) {
                for (int c = 0; c < width; c++) {
                    uint16_t px = blend_cb(x + c, r, src_row[c], blend_user);
                    dst_row[c] = rgb565_lut[px];
                }
            } else {
                for (int c = 0; c < width; c++) {
                    dst_row[c] = rgb565_lut[src_row[c]];
                }
            }
        }
        sw_backbuf_valid = true;
        if (skip_flip)
            return;
        if (fb_num_pages >= 2) {
            int dst_page = fb_back_page();
            uint8_t *dst_fb = fb_page_ptr(dst_page);
            if (stride == INNI_FB_WIDTH * 4) {
                memcpy(dst_fb, sw_backbuf, INNI_FB_WIDTH * INNI_FB_HEIGHT * 4);
            } else {
                for (int r = 0; r < INNI_FB_HEIGHT; r++) {
                    memcpy(dst_fb + r * stride,
                           &sw_backbuf[r * INNI_FB_WIDTH],
                           INNI_FB_WIDTH * 4);
                }
            }
            fb_pan_to_page(dst_page);
        } else {
            fb_wait_vsync_if_single_buffered();
            if (x == 0 && width == INNI_FB_WIDTH && stride == INNI_FB_WIDTH * 4) {
                memcpy(mapped_fb + y * stride,
                       &sw_backbuf[y * INNI_FB_WIDTH],
                       (size_t)height * (INNI_FB_WIDTH * 4));
            } else {
                for (int r = y; r < y + height; r++) {
                    memcpy(mapped_fb + r * stride + x * 4,
                           &sw_backbuf[r * INNI_FB_WIDTH + x],
                           (size_t)width * 4);
                }
            }
            fb_pan_to_page(0);
        }
    } else {
        if (skip_flip)
            return;
        uint32_t rs, gs, bs;
        display_get_rgb_scales(&rs, &gs, &bs);
        bool has_fx = display_has_active_fx(rs, gs, bs);
        fb_wait_vsync_if_single_buffered();
        for (int r = y; r < y + height; r++) {
            const uint16_t *src_row = src_base + r * src_stride_px + x;
            uint16_t *dst_row = (uint16_t *)(mapped_fb + r * stride + x * 2);
            if (blend_cb) {
                for (int c = 0; c < width; c++) {
                    uint16_t px = blend_cb(x + c, r, src_row[c], blend_user);
                    dst_row[c] = has_fx ? rgb565_fx_lut16[px] : px;
                }
            } else if (has_fx) {
                for (int c = 0; c < width; c++) {
                    dst_row[c] = rgb565_fx_lut16[src_row[c]];
                }
            } else {
                /* 32-bit aligned word copy for ARMv7 write-combining simplefb */
                int c = 0;
                if (((uintptr_t)dst_row & 2) && c < width) {
                    dst_row[0] = src_row[0];
                    c++;
                }
                for (; c + 1 < width; c += 2) {
                    uint32_t pair = (uint32_t)src_row[c] | ((uint32_t)src_row[c + 1] << 16);
                    *(uint32_t *)(dst_row + c) = pair;
                }
                if (c < width)
                    dst_row[c] = src_row[c];
            }
        }
        __sync_synchronize();
        fb_pan_to_page(0);
    }
}

void inni_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px,
                                      int x, int y, int width, int height,
                                      inni_pixel_blend_fn blend_cb, void *blend_user)
{
    if (fb_fd < 0 || !mapped_fb || !src_base)
        return;

    display_load_conf_once();
    if (!lut_inited)
        init_rgb565_lut();

    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > INNI_CLASSIC_WIDTH) width = INNI_CLASSIC_WIDTH - x;
    if (y + height > INNI_CLASSIC_HEIGHT) height = INNI_CLASSIC_HEIGHT - y;
    if (width <= 0 || height <= 0)
        return;

    int sy0 = (y / 2) * 2;
    int sy1 = ((y + height + 1) / 2) * 2;
    if (sy1 > INNI_CLASSIC_HEIGHT) sy1 = INNI_CLASSIC_HEIGHT;
    int dy0 = (sy0 * 3) / 2;
    int dy1 = (sy1 * 3) / 2;

    int stride = inni_fb_stride();

    if (vinfo.bits_per_pixel == 32) {
        for (int sy = sy0, dy = dy0; sy < sy1; sy += 2, dy += 3) {
            const uint16_t *srow0 = src_base + sy * src_stride_px;
            const uint16_t *srow1 = src_base + (sy + 1) * src_stride_px;
            uint32_t *drow0 = &sw_backbuf[dy * INNI_FB_WIDTH];
            uint32_t *drow1 = &sw_backbuf[(dy + 1) * INNI_FB_WIDTH];
            uint32_t *drow2 = &sw_backbuf[(dy + 2) * INNI_FB_WIDTH];

            for (int sx = 0, dx = 0; sx < INNI_CLASSIC_WIDTH; sx += 2, dx += 3) {
                uint16_t p_t0 = srow0[sx];
                uint16_t p_t1 = srow0[sx + 1];
                uint16_t p_b0 = srow1[sx];
                uint16_t p_b1 = srow1[sx + 1];
                if (blend_cb) {
                    p_t0 = blend_cb(sx, sy, p_t0, blend_user);
                    p_t1 = blend_cb(sx + 1, sy, p_t1, blend_user);
                    p_b0 = blend_cb(sx, sy + 1, p_b0, blend_user);
                    p_b1 = blend_cb(sx + 1, sy + 1, p_b1, blend_user);
                }
                uint32_t t0 = rgb565_lut[p_t0];
                uint32_t t1 = rgb565_lut[p_t1];
                uint32_t b0 = rgb565_lut[p_b0];
                uint32_t b1 = rgb565_lut[p_b1];

                uint32_t tm = avg_xrgb8888(t0, t1);
                uint32_t bm = avg_xrgb8888(b0, b1);

                drow0[dx]     = t0;
                drow0[dx + 1] = tm;
                drow0[dx + 2] = t1;

                drow1[dx]     = avg_xrgb8888(t0, b0);
                drow1[dx + 1] = avg_xrgb8888(tm, bm);
                drow1[dx + 2] = avg_xrgb8888(t1, b1);

                drow2[dx]     = b0;
                drow2[dx + 1] = bm;
                drow2[dx + 2] = b1;
            }
        }

        sw_backbuf_valid = true;
        if (fb_fps_cap_should_skip())
            return;
        if (fb_num_pages >= 2) {
            int dst_page = fb_back_page();
            uint8_t *dst_fb = fb_page_ptr(dst_page);
            if (stride == INNI_FB_WIDTH * 4) {
                memcpy(dst_fb, sw_backbuf, INNI_FB_WIDTH * INNI_FB_HEIGHT * 4);
            } else {
                for (int r = 0; r < INNI_FB_HEIGHT; r++) {
                    memcpy(dst_fb + r * stride, &sw_backbuf[r * INNI_FB_WIDTH], INNI_FB_WIDTH * 4);
                }
            }
            fb_pan_to_page(dst_page);
        } else {
            fb_wait_vsync_if_single_buffered();
            if (stride == INNI_FB_WIDTH * 4) {
                memcpy(mapped_fb + dy0 * stride,
                       &sw_backbuf[dy0 * INNI_FB_WIDTH],
                       (size_t)(dy1 - dy0) * (INNI_FB_WIDTH * 4));
            } else {
                for (int r = dy0; r < dy1; r++) {
                    memcpy(mapped_fb + r * stride, &sw_backbuf[r * INNI_FB_WIDTH], INNI_FB_WIDTH * 4);
                }
            }
            fb_pan_to_page(0);
        }
    } else {
        uint32_t rs, gs, bs;
        display_get_rgb_scales(&rs, &gs, &bs);
        bool has_fx = display_has_active_fx(rs, gs, bs);
        uint16_t *sw_backbuf16 = (uint16_t *)sw_backbuf;
        for (int sy = sy0, dy = dy0; sy < sy1; sy += 2, dy += 3) {
            const uint16_t *srow0 = src_base + sy * src_stride_px;
            const uint16_t *srow1 = src_base + (sy + 1) * src_stride_px;
            uint16_t *drow0 = &sw_backbuf16[dy * INNI_FB_WIDTH];
            uint16_t *drow1 = &sw_backbuf16[(dy + 1) * INNI_FB_WIDTH];
            uint16_t *drow2 = &sw_backbuf16[(dy + 2) * INNI_FB_WIDTH];

            for (int sx = 0, dx = 0; sx < INNI_CLASSIC_WIDTH; sx += 2, dx += 3) {
                uint16_t t0 = srow0[sx];
                uint16_t t1 = srow0[sx + 1];
                uint16_t b0 = srow1[sx];
                uint16_t b1 = srow1[sx + 1];
                if (blend_cb) {
                    t0 = blend_cb(sx, sy, t0, blend_user);
                    t1 = blend_cb(sx + 1, sy, t1, blend_user);
                    b0 = blend_cb(sx, sy + 1, b0, blend_user);
                    b1 = blend_cb(sx + 1, sy + 1, b1, blend_user);
                }
                if (has_fx) {
                    t0 = rgb565_fx_lut16[t0];
                    t1 = rgb565_fx_lut16[t1];
                    b0 = rgb565_fx_lut16[b0];
                    b1 = rgb565_fx_lut16[b1];
                }

                uint16_t tm = avg_rgb565(t0, t1);
                uint16_t bm = avg_rgb565(b0, b1);

                drow0[dx]     = t0;
                drow0[dx + 1] = tm;
                drow0[dx + 2] = t1;

                drow1[dx]     = avg_rgb565(t0, b0);
                drow1[dx + 1] = avg_rgb565(tm, bm);
                drow1[dx + 2] = avg_rgb565(t1, b1);

                drow2[dx]     = b0;
                drow2[dx + 1] = bm;
                drow2[dx + 2] = b1;
            }
        }
        if (fb_fps_cap_should_skip())
            return;
        fb_wait_vsync_if_single_buffered();
        for (int r = dy0; r < dy1; r++) {
            memcpy(mapped_fb + r * stride, &sw_backbuf16[r * INNI_FB_WIDTH], INNI_FB_WIDTH * 2);
        }
        fb_pan_to_page(0);
    }
}

void inni_fb_present_rgb565(const uint16_t *pixels_480x360)
{
    inni_fb_blit_rgb565_rect(pixels_480x360, INNI_FB_WIDTH, 0, 0, INNI_FB_WIDTH, INNI_FB_HEIGHT, NULL, NULL);
}

void inni_fb_present_xrgb8888(const uint32_t *pixels_480x360)
{
    if (fb_fd < 0 || !mapped_fb || !pixels_480x360)
        return;
    if (vinfo.bits_per_pixel != 32 && vinfo.bits_per_pixel != 16 && vinfo.bits_per_pixel != 24)
        return;
    if (fb_fps_cap_should_skip())
        return;

    display_load_conf_once();
    uint32_t rs, gs, bs;
    display_get_rgb_scales(&rs, &gs, &bs);

    int stride = inni_fb_stride();
    int dst_page = fb_back_page();
    uint8_t *dst_fb = fb_page_ptr(dst_page);
    int max_w = (vinfo.xres > 0 && (int)vinfo.xres < INNI_FB_WIDTH) ? (int)vinfo.xres : INNI_FB_WIDTH;
    int max_h = (vinfo.yres > 0 && (int)vinfo.yres < INNI_FB_HEIGHT) ? (int)vinfo.yres : INNI_FB_HEIGHT;

    if (fb_num_pages == 1)
        fb_wait_vsync_if_single_buffered();

    if (vinfo.bits_per_pixel == 16) {
        bool has_fx = display_has_active_fx(rs, gs, bs);
        if (has_fx && g_color_filter == 0 && !fx_lut_inited)
            init_fx_rgb8_lut();
        for (int row = 0; row < max_h; row++) {
            const uint32_t *src_row = pixels_480x360 + row * INNI_FB_WIDTH;
            uint16_t *dst_row = (uint16_t *)(dst_fb + row * stride);
            if (!has_fx) {
                int c = 0;
                for (; c + 1 < max_w; c += 2) {
                    uint32_t p0 = src_row[c];
                    uint32_t p1 = src_row[c + 1];
                    uint32_t d0 = ((p0 >> 8) & 0xF800U) | ((p0 >> 5) & 0x07E0U) | ((p0 >> 3) & 0x001FU);
                    uint32_t d1 = ((p1 >> 8) & 0xF800U) | ((p1 >> 5) & 0x07E0U) | ((p1 >> 3) & 0x001FU);
                    *(uint32_t *)(dst_row + c) = d0 | (d1 << 16);
                }
                if (c < max_w) {
                    uint32_t p0 = src_row[c];
                    dst_row[c] = (uint16_t)(((p0 >> 8) & 0xF800U) | ((p0 >> 5) & 0x07E0U) | ((p0 >> 3) & 0x001FU));
                }
            } else if (g_color_filter == 0) {
                int c = 0;
                for (; c + 1 < max_w; c += 2) {
                    uint32_t p0 = src_row[c];
                    uint32_t p1 = src_row[c + 1];
                    uint32_t d0 = (uint32_t)(fx_r565_lut[(p0 >> 16) & 0xFFU] |
                                             fx_g565_lut[(p0 >> 8) & 0xFFU] |
                                             fx_b565_lut[p0 & 0xFFU]);
                    uint32_t d1 = (uint32_t)(fx_r565_lut[(p1 >> 16) & 0xFFU] |
                                             fx_g565_lut[(p1 >> 8) & 0xFFU] |
                                             fx_b565_lut[p1 & 0xFFU]);
                    *(uint32_t *)(dst_row + c) = d0 | (d1 << 16);
                }
                if (c < max_w) {
                    uint32_t p0 = src_row[c];
                    dst_row[c] = fx_r565_lut[(p0 >> 16) & 0xFFU] |
                                 fx_g565_lut[(p0 >> 8) & 0xFFU] |
                                 fx_b565_lut[p0 & 0xFFU];
                }
            } else {
                for (int c = 0; c < max_w; c++) {
                    uint32_t px = src_row[c];
                    int r = (int)((px >> 16) & 0xFFU);
                    int g = (int)((px >> 8) & 0xFFU);
                    int b = (int)(px & 0xFFU);
                    display_apply_fx_rgb8(&r, &g, &b, rs, gs, bs);
                    dst_row[c] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
                }
            }
        }
        fb_pan_to_page(dst_page);
        return;
    }

    if (vinfo.bits_per_pixel == 24) {
        bool has_fx = display_has_active_fx(rs, gs, bs);
        bool bgr = (vinfo.blue.offset == 0);
        if (has_fx && g_color_filter == 0 && !fx_lut_inited)
            init_fx_rgb8_lut();
        for (int row = 0; row < max_h; row++) {
            const uint32_t *src_row = pixels_480x360 + row * INNI_FB_WIDTH;
            uint8_t *dst_row = dst_fb + row * stride;
            if (!has_fx) {
                for (int c = 0; c < max_w; c++) {
                    uint32_t px = src_row[c];
                    uint8_t r = (uint8_t)((px >> 16) & 0xFFU);
                    uint8_t g = (uint8_t)((px >> 8) & 0xFFU);
                    uint8_t b = (uint8_t)(px & 0xFFU);
                    if (bgr) { dst_row[c * 3] = b; dst_row[c * 3 + 1] = g; dst_row[c * 3 + 2] = r; }
                    else     { dst_row[c * 3] = r; dst_row[c * 3 + 1] = g; dst_row[c * 3 + 2] = b; }
                }
            } else if (g_color_filter == 0) {
                for (int c = 0; c < max_w; c++) {
                    uint32_t px = src_row[c];
                    uint8_t r = fx_r8_lut[(px >> 16) & 0xFFU];
                    uint8_t g = fx_g8_lut[(px >> 8) & 0xFFU];
                    uint8_t b = fx_b8_lut[px & 0xFFU];
                    if (bgr) { dst_row[c * 3] = b; dst_row[c * 3 + 1] = g; dst_row[c * 3 + 2] = r; }
                    else     { dst_row[c * 3] = r; dst_row[c * 3 + 1] = g; dst_row[c * 3 + 2] = b; }
                }
            } else {
                for (int c = 0; c < max_w; c++) {
                    uint32_t px = src_row[c];
                    int r = (int)((px >> 16) & 0xFFU);
                    int g = (int)((px >> 8) & 0xFFU);
                    int b = (int)(px & 0xFFU);
                    display_apply_fx_rgb8(&r, &g, &b, rs, gs, bs);
                    if (bgr) { dst_row[c * 3] = (uint8_t)b; dst_row[c * 3 + 1] = (uint8_t)g; dst_row[c * 3 + 2] = (uint8_t)r; }
                    else     { dst_row[c * 3] = (uint8_t)r; dst_row[c * 3 + 1] = (uint8_t)g; dst_row[c * 3 + 2] = (uint8_t)b; }
                }
            }
        }
        fb_pan_to_page(dst_page);
        return;
    }

    if (!display_has_active_fx(rs, gs, bs)) {
        /* Zero-FX fast path: copy directly into off-screen hardware page (saves 691KB/frame) */
        if (stride == INNI_FB_WIDTH * 4) {
            memcpy(dst_fb, pixels_480x360, INNI_FB_WIDTH * INNI_FB_HEIGHT * 4);
        } else {
            for (int r = 0; r < INNI_FB_HEIGHT; r++) {
                memcpy(dst_fb + r * stride, pixels_480x360 + r * INNI_FB_WIDTH, INNI_FB_WIDTH * 4);
            }
        }
    } else if (g_color_filter == 0) {
        /* Ultra-fast 3-LUT path: zero branches, zero multiplies, 256-entry LUT only */
        if (!fx_lut_inited)
            init_fx_rgb8_lut();
        const int rsh = red_shift, gsh = green_shift, bsh = blue_shift;
        for (int r = 0; r < INNI_FB_HEIGHT; r++) {
            const uint32_t *src_row = pixels_480x360 + r * INNI_FB_WIDTH;
            uint32_t *dst_row = (uint32_t *)(dst_fb + r * stride);
            for (int c = 0; c < INNI_FB_WIDTH; c++) {
                uint32_t px = src_row[c];
                dst_row[c] = 0xFF000000U |
                             fx_r_lut[(px >> rsh) & 0xFFU] |
                             fx_g_lut[(px >> gsh) & 0xFFU] |
                             fx_b_lut[(px >> bsh) & 0xFFU];
            }
        }
    } else {
        for (int row = 0; row < INNI_FB_HEIGHT; row++) {
            const uint32_t *src_row = pixels_480x360 + row * INNI_FB_WIDTH;
            uint32_t *dst_row = (uint32_t *)(dst_fb + row * stride);
            for (int c = 0; c < INNI_FB_WIDTH; c++) {
                uint32_t px = src_row[c];
                int r = (int)((px >> red_shift) & 0xFFU);
                int g = (int)((px >> green_shift) & 0xFFU);
                int b = (int)((px >> blue_shift) & 0xFFU);
                display_apply_fx_rgb8(&r, &g, &b, rs, gs, bs);
                dst_row[c] = 0xFF000000U | ((uint32_t)r << red_shift) | ((uint32_t)g << green_shift) | ((uint32_t)b << blue_shift);
            }
        }
    }

    fb_pan_to_page(dst_page);
}

bool inni_fb_display_raw_screen(const char *name, uint16_t *out_fb16,
                              int fb16_stride_px, bool classic_320x240)
{
    if (!name)
        return false;

    char path[160];
    int img_fd = -1;

    const char *dirs[] = {
        "/.system",
        "/mnt/sdcard/.system",
        "/.rockbox",
        "/mnt/sdcard/.rockbox",
        "/mnt/sdcard",
        "/etc",
        NULL
    };

    for (int i = 0; dirs[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s.raw", dirs[i], name);
        img_fd = open(path, O_RDONLY | O_CLOEXEC);
        if (img_fd >= 0)
            break;
    }

    if (img_fd < 0) {
        inni_logf("[liby1-fb] Screen '%s.raw' not found\n", name);
        return false;
    }

    if (fb_fd < 0 || !mapped_fb) {
        inni_fb_init();
    }
    if (fb_fd < 0 || !mapped_fb) {
        close(img_fd);
        return false;
    }

    int stride = inni_fb_stride();
    int w = inni_fb_width();
    int h = inni_fb_height();
    int dst_page = fb_back_page();
    uint8_t *dst_fb = fb_page_ptr(dst_page);
    if (fb16_stride_px <= 0)
        fb16_stride_px = INNI_FB_WIDTH;

    if (fb_num_pages == 1)
        fb_wait_vsync_if_single_buffered();

    if (vinfo.bits_per_pixel == 32) {
        if (stride == w * 4) {
            ssize_t rb = read(img_fd, dst_fb, (size_t)(w * h * 4));
            (void)rb;
        } else {
            for (int r = 0; r < h; r++) {
                ssize_t rb = read(img_fd, dst_fb + r * stride, (size_t)(w * 4));
                if (rb <= 0)
                    break;
            }
        }
        if (out_fb16) {
            if (classic_320x240) {
                for (int r = 0; r < INNI_CLASSIC_HEIGHT; r++) {
                    int sr = (r * 3) / 2;
                    uint32_t *row32 = (uint32_t *)(dst_fb + sr * stride);
                    for (int c = 0; c < INNI_CLASSIC_WIDTH; c++) {
                        int sc = (c * 3) / 2;
                        uint32_t px = row32[sc];
                        uint16_t r5 = (px >> 19) & 0x1F;
                        uint16_t g6 = (px >> 10) & 0x3F;
                        uint16_t b5 = (px >> 3) & 0x1F;
                        out_fb16[r * fb16_stride_px + c] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
                    }
                }
            } else {
                for (int r = 0; r < h; r++) {
                    uint32_t *row32 = (uint32_t *)(dst_fb + r * stride);
                    for (int c = 0; c < w; c++) {
                        uint32_t px = row32[c];
                        uint16_t r5 = (px >> 19) & 0x1F;
                        uint16_t g6 = (px >> 10) & 0x3F;
                        uint16_t b5 = (px >> 3) & 0x1F;
                        out_fb16[r * fb16_stride_px + c] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
                    }
                }
            }
        }
    } else {
        uint32_t line_buf[INNI_FB_WIDTH];
        for (int r = 0; r < h; r++) {
            ssize_t rb = read(img_fd, line_buf, sizeof(line_buf));
            if (rb <= 0)
                break;
            uint16_t *row16 = (uint16_t *)(dst_fb + r * stride);
            for (int c = 0; c < w; c++) {
                uint32_t px = line_buf[c];
                uint16_t r5 = (px >> 19) & 0x1F;
                uint16_t g6 = (px >> 10) & 0x3F;
                uint16_t b5 = (px >> 3) & 0x1F;
                uint16_t val16 = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
                row16[c] = val16;
                if (out_fb16)
                    out_fb16[r * fb16_stride_px + c] = val16;
            }
        }
    }

    close(img_fd);
    fb_pan_to_page(dst_page);
    return true;
}

static pthread_mutex_t bl_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct timespec last_bl_write_ts = {0, 0};

static int last_k_val = -1;
static int last_isink_step = -1;
static int last_isink_duty = -1;

static void inni_pmic_set_isink_backlight(int step, int duty, bool force_step)
{
    /* MT6323 ISINK0 (0x0330/0x0334) + ISINK1 (0x0338/0x033C):
     *   CON0 [12:8]  = DIM_DUTY (0..31 -> 1/32 .. 32/32 PWM duty)
     *   CON2 [14:12] = CH_STEP  (0=4mA, 1=8mA, 2=12mA, 3=16mA, 4=20mA, 5=24mA) */
    if (step < 0) step = 0;
    if (step > 5) step = 5;
    if (duty < 0) duty = 0;
    if (duty > 31) duty = 31;

    char cmd[32];
    if (force_step || step != last_isink_step) {
        unsigned int con2 = (unsigned int)(step << 12);
        snprintf(cmd, sizeof(cmd), "0334 %x\n", con2);
        inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        snprintf(cmd, sizeof(cmd), "033c %x\n", con2);
        inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        last_isink_step = step;
    }
    if (force_step || duty != last_isink_duty) {
        unsigned int con0 = (unsigned int)(duty << 8);
        snprintf(cmd, sizeof(cmd), "0330 %x\n", con0);
        inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        snprintf(cmd, sizeof(cmd), "0338 %x\n", con0);
        inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        last_isink_duty = duty;
    }
}

void inni_backlight_set_raw(int val)
{
    if (val < 0) val = 0;
    if (val > 255) val = 255;

    pthread_mutex_lock(&bl_mutex);

    if (val == last_bl_hw_val && bl_fd >= 0) {
        pthread_mutex_unlock(&bl_mutex);
        return;
    }

    /* Rate-limit consecutive non-zero writes (25 ms) so rapid wheel adjustments
     * in Quick Screen never overwhelm the MT6572 PMIC/PWRAP SPI bus. */
    if (val > 0 && last_bl_hw_val > 0 && last_bl_write_ts.tv_sec != 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long elapsed_us =
            (long long)(now.tv_sec - last_bl_write_ts.tv_sec) * 1000000LL +
            (long long)(now.tv_nsec - last_bl_write_ts.tv_nsec) / 1000LL;
        if (elapsed_us >= 0 && elapsed_us < 25000LL) {
            usleep((useconds_t)(25000LL - elapsed_us));
        }
    }

    /* On Nugget 6.18, y1-backlight/y2-backlight already implements the full
     * 0..255 extended ISINK curve in kernel; pass val directly without remapping.
     * On legacy 3.4, remap 1..15 / 16..220 / 221..255 + pmic_access ISINK writes. */
    int k_val = val;
    if (!inni_kernel_is_nugget()) {
        if (val >= 1 && val <= 15) {
            k_val = 1;
        } else if (val >= 16 && val <= 220) {
            k_val = 1 + ((val - 16) * 254) / 204;
        } else if (val >= 221) {
            k_val = 255;
        }
    }

    static char bl_path[160] = {0};
    static int  bl_max_hw = 255;
    if (bl_path[0] == '\0') {
        const struct inni_hal_backend *b = inni_backend_get();
        const char *dir = b->backlight_dir ? b->backlight_dir : "/sys/class/leds/lcd-backlight";
        snprintf(bl_path, sizeof(bl_path), "%s/brightness", dir);
        char max_path[160];
        snprintf(max_path, sizeof(max_path), "%s/max_brightness", dir);
        int mv = 255;
        if (inni_sysfs_read_int(max_path, &mv) && mv > 0)
            bl_max_hw = mv;
    }

    int hw_val = (bl_max_hw == 255) ? k_val : ((k_val * bl_max_hw + 127) / 255);
    if (k_val > 0 && hw_val == 0) hw_val = 1;

    if (bl_fd < 0) {
        bl_fd = open(bl_path, O_WRONLY | O_CLOEXEC);
    }
    if (bl_fd >= 0) {
        bool k_changed = (hw_val != last_k_val || val == 0 || last_bl_hw_val <= 0);
        ssize_t w = 0;
        if (k_changed) {
            char buf[16];
            int len = snprintf(buf, sizeof(buf), "%d\n", hw_val);
            lseek(bl_fd, 0, SEEK_SET);
            w = write(bl_fd, buf, (size_t)len);
            if (w < 0) {
                close(bl_fd);
                bl_fd = open(bl_path, O_WRONLY | O_CLOEXEC);
                if (bl_fd >= 0)
                    w = write(bl_fd, buf, (size_t)len);
            }
            if (w >= 0) {
                last_k_val = hw_val;
                if (val == 0 || (val >= 16 && val <= 220)) {
                    last_isink_step = -1;
                    last_isink_duty = -1;
                }
            }
        }
        if (w >= 0) {
            if (!inni_kernel_is_nugget()) {
                if (val >= 1 && val <= 15) {
                    int duty = ((val - 1) * 5) / 14; /* 0..5 at 4 mA */
                    if (k_changed)
                        usleep(2000);
                    inni_pmic_set_isink_backlight(0, duty, k_changed);
                } else if (val >= 221) {
                    int step = (val >= 240) ? 5 : 4; /* 20 mA -> 24 mA */
                    int duty = (val >= 240) ? (24 + ((val - 240) * 7) / 15)
                                            : (26 + ((val - 221) * 5) / 18);
                    if (k_changed)
                        usleep(2000);
                    inni_pmic_set_isink_backlight(step, duty, k_changed);
                }
            }
            last_bl_hw_val = val;
            clock_gettime(CLOCK_MONOTONIC, &last_bl_write_ts);
        }
    } else {
        inni_logf("[innilib-bl] ERROR: failed to open %s (errno=%d)\n", bl_path, errno);
    }

    pthread_mutex_unlock(&bl_mutex);
}

void inni_backlight_set_percent(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    inni_backlight_set_raw((pct * 255) / 100);
}

int inni_backlight_get_raw(void)
{
    return last_bl_hw_val;
}

static bool g_bt_idle_suspended = false;

void inni_display_enter_early_suspend(void)
{
    /* Do not enter early_suspend or gate INFRA clocks if USB storage is attached */
    if (inni_usb_is_storage_attached()) {
        inni_log("[liby1-bl] early_suspend skipped: USB mass storage is active\n");
        return;
    }

    pthread_mutex_lock(&disp_pwr_mtx);
    if (early_suspended) {
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }

    /* Restore stock DSI refresh timings before entering early_suspend so
     * mtkfb_early_suspend / late_resume always operate on clean defaults. */
    pthread_mutex_lock(&g_rr_mtx);
    if (g_dyn_rr_cur_hz != 0)
        rr_apply_hz_locked(0);
    pthread_mutex_unlock(&g_rr_mtx);

    /* Snapshot current front buffer once before suspend so exit_early_suspend()
     * can restore it cleanly if panel GRAM is cleared during power-down. */
    if (mapped_fb && vinfo.bits_per_pixel == 32) {
        int stride = inni_fb_stride();
        uint8_t *src_fb = fb_page_ptr(fb_front_page);
        if (stride == INNI_FB_WIDTH * 4) {
            memcpy(sw_backbuf, src_fb, INNI_FB_WIDTH * INNI_FB_HEIGHT * 4);
        } else {
            for (int r = 0; r < INNI_FB_HEIGHT; r++) {
                memcpy(&sw_backbuf[r * INNI_FB_WIDTH], src_fb + r * stride, INNI_FB_WIDTH * 4);
            }
        }
        sw_backbuf_valid = true;
    }

    /* Always blank backlight and stop touch/wheel polling before suspend.
     * On Nugget 6.18, disable touch scanning BEFORE disabling pad_mode so
     * apt32f-wheel stops poll_work before falling back to evdev KEY_UP/DOWN.
     * On Legacy 3.4, keep /proc/tpd_keys_enable=1 so physical buttons work. */
    inni_backlight_set_raw(0);
    g_pads_restore_on_wake = inni_wheel_pads_is_enabled();
    if (inni_kernel_is_nugget())
        inni_input_set_touch_scanning(false);
    inni_wheel_pads_set_enabled(false);

    /* On Nugget Linux 6.18 kernels, there is no Android early_suspend: writing
     * "mem" to /sys/power/state synchronously suspends the entire CPU and halts
     * audio playback. Blank display via FBIOBLANK here and leave full suspend
     * to inni_power_set_idle_sleep(true) when playback is truly idle. */
    if (inni_kernel_is_nugget()) {
        static bool y2_spm_armed = false;
        if (!y2_spm_armed) {
            y2_spm_armed = true;
            /* Arm Y2 MT6582 SPM deep-idle & power-domain gating after first frame */
            inni_sysfs_write("/sys/module/spm/parameters/dis_pdn", "1\n");
            inni_sysfs_write("/sys/module/spm/parameters/md1_gate", "1\n");
            inni_sysfs_write("/sys/module/spm/parameters/pwrap_gate", "1\n");
            inni_sysfs_write("/sys/module/spm/parameters/dormant_budget", "-1\n");
        }
        inni_sysfs_write("/proc/y1_keypad_enable", "0\n");
        inni_wifi_set_power_save(true);
        inni_cpu_set_screen_off_clamp(true);
        if (fb_fd >= 0)
            (void)ioctl(fb_fd, FBIOBLANK, FB_BLANK_POWERDOWN);
        /* Enter hardware DSI panel sleep (OVL/RDMA stop, SLPIN, MIPI PHY off) */
        if (inni_backend_get()->refresh_proc)
            inni_sysfs_write(inni_backend_get()->refresh_proc, "sleep\n");
        /* Auto-sleep idle Bluetooth/CONSYS when screen turns off with no active
         * BT connection/stream/scan so MT6627 radio rails power down completely. */
        inni_bt_ble_stop_scan();
        if (inni_bt_is_enabled() && !inni_bt_is_connected() &&
            !inni_bt_a2dp_is_streaming() && !inni_bt_is_scanning() &&
            !inni_bt_is_receiver_mode()) {
            g_bt_idle_suspended = true;
            inni_bt_set_enabled(false);
        }
        early_suspended = true;
        pthread_mutex_lock(&bl_mutex);
        last_bl_hw_val = 0;
        pthread_mutex_unlock(&bl_mutex);
        inni_log("[innilib-bl] Nugget 6.18 screen-off (backlight=0 + DSI sleep + wheel sleep + cpu clamp)\n");
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }

    /* Legacy Android 3.4 early_suspend path:
     * Hold userspace wakelock so kernel autosleep does not freeze userspace
     * threads while writing 'mem' to /sys/power/state to run early_suspend:
     * - mtkfb_early_suspend: powers off LCD panel, display engine, 60Hz VSync,
     *   and gates off all 25 MMSYS0/MMSYS1/DBI display clocks
     * - tpd_suspend: puts APT32F touch controller into low-power sleep
     * - mali_early_suspend_handler: powers off Mali-400 GPU */
    inni_sysfs_write("/sys/power/wake_lock", "nugget_active\n");

    if (!inni_bt_is_receiver_mode() && !inni_bt_a2dp_is_streaming()) {
        inni_sysfs_write("/proc/spm_fs/dpidle", "1 infra_pdn\n");
        inni_sysfs_write("/sys/power/dpidle_state", "cpupdn 1\n");
        inni_sysfs_write("/sys/power/dpidle_state", "time 0\n");
        inni_sysfs_write("/sys/power/dpidle_state", "dpidle 1\n");
        inni_sysfs_write("/sys/power/rgidle_state", "rgidle 1\n");
    } else {
        /* Keep INFRA/CPU powered while BT audio is streaming so /dev/stpbt
         * never stalls when the screen turns off. */
        inni_sysfs_write("/sys/power/dpidle_state", "dpidle 0\n");
    }

    if (inni_sysfs_write("/sys/power/state", "mem\n")) {
        early_suspended = true;
        pthread_mutex_lock(&bl_mutex);
        last_bl_hw_val = -1;
        pthread_mutex_unlock(&bl_mutex);
        inni_audio_mark_suspended(false);
        inni_log("[liby1-bl] entered kernel early_suspend ('mem' -> /sys/power/state)\n");
    }
    pthread_mutex_unlock(&disp_pwr_mtx);
}

static uint64_t last_suspend_fail_ms = 0;

static uint64_t pwr_boottime_ms(void)
{
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Dedicated non-blocking sleep worker for Nugget 6.18 kernels:
 * Writing "mem" to /sys/power/state is synchronous on mainline Linux 6.18,
 * so running it on a dedicated worker prevents blocking Rockbox's tick_worker
 * (holding sim_irq_mtx), backlight_thread, or MeUI/ConfigApp main input loops. */
static pthread_mutex_t g_pwr_sleep_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pwr_sleep_cond = PTHREAD_COND_INITIALIZER;
static bool            g_pwr_sleep_cond_inited = false;
static pthread_t       g_pwr_sleep_thread;
static bool            g_pwr_sleep_thread_started = false;
static volatile bool   g_idle_sleep_wanted = false;

static void pwr_sleep_wait_ms(unsigned int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000U;
    ts.tv_nsec += (long)(ms % 1000U) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_pwr_sleep_mtx);
    if (g_idle_sleep_wanted && early_suspended)
        pthread_cond_timedwait(&g_pwr_sleep_cond, &g_pwr_sleep_mtx, &ts);
    pthread_mutex_unlock(&g_pwr_sleep_mtx);
}

static void pwr_sleep_signal_cancel(void)
{
    pthread_mutex_lock(&g_pwr_sleep_mtx);
    g_idle_sleep_wanted = false;
    pthread_cond_broadcast(&g_pwr_sleep_cond);
    pthread_mutex_unlock(&g_pwr_sleep_mtx);
}

static bool pwr_sleep_blocked_by_active_audio(void)
{
    return inni_usb_is_storage_attached() ||
           inni_bt_is_receiver_mode() ||
           inni_bt_a2dp_is_streaming() ||
           inni_fm_is_powered() ||
           inni_audio_rec_is_active() ||
           inni_audio_get_transparency();
}

static void *pwr_sleep_worker_fn(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_pwr_sleep_mtx);
        while (!g_idle_sleep_wanted)
            pthread_cond_wait(&g_pwr_sleep_cond, &g_pwr_sleep_mtx);
        pthread_mutex_unlock(&g_pwr_sleep_mtx);

        /* Brief settle window so rapid wake/cancel clears g_idle_sleep_wanted
         * before we freeze userspace. */
        pwr_sleep_wait_ms(120);
        if (!g_idle_sleep_wanted || !early_suspended)
            continue;

        pthread_mutex_lock(&disp_pwr_mtx);
        if (!g_idle_sleep_wanted || !early_suspended) {
            pthread_mutex_unlock(&disp_pwr_mtx);
            continue;
        }
        if (pwr_sleep_blocked_by_active_audio() || inni_power_usb_online()) {
            /* Stay awake while USB/ADB or active audio/BT/FM is running, but keep
             * watching calmly (every 5s via cond_timedwait) so unplugging USB while
             * screen is off enters real sleep automatically with minimal wakeups. */
            pthread_mutex_unlock(&disp_pwr_mtx);
            pwr_sleep_wait_ms(5000);
            continue;
        }

        uint64_t now = pwr_boottime_ms();
        if (last_suspend_fail_ms != 0 && (now - last_suspend_fail_ms) < 60000ULL) {
            uint64_t rem = 60000ULL - (now - last_suspend_fail_ms);
            pthread_mutex_unlock(&disp_pwr_mtx);
            pwr_sleep_wait_ms((unsigned int)(rem > 15000ULL ? 15000ULL : rem));
            continue;
        }

        mem_suspend_entered = true;
        inni_cpu_set_screen_off_clamp(true);
        inni_log("[innilib-pwr] Entering real Linux sleep (wakeup IRQ armed)\n");
        pthread_mutex_unlock(&disp_pwr_mtx);

        uint64_t t0 = pwr_boottime_ms();
        int mem_fd = open("/sys/power/state", O_WRONLY | O_CLOEXEC);
        bool ok = false;
        int mem_err = 0;
        if (mem_fd >= 0) {
            if (write(mem_fd, "mem\n", 4) == 4) {
                ok = true;
            } else {
                mem_err = errno;
                /* Only fall back to s2idle ("freeze") if "mem" is genuinely
                 * unsupported (EINVAL/ENODEV), never on transient EBUSY wakeups. */
                if (mem_err == EINVAL || mem_err == ENODEV) {
                    if (write(mem_fd, "freeze\n", 7) == 7)
                        ok = true;
                }
            }
            close(mem_fd);
        }
        uint64_t elapsed = pwr_boottime_ms() - t0;

        if (!ok || elapsed < 100ULL) {
            last_suspend_fail_ms = pwr_boottime_ms();
        } else {
            last_suspend_fail_ms = 0;
        }
        mem_suspend_entered = false;
        inni_logf("[innilib-pwr] Woke from real Linux sleep (slept %llu ms, ok=%d, err=%d)\n",
                  (unsigned long long)elapsed, ok ? 1 : 0, mem_err);

        /* Give the foreground app 1.5s to read the wake key and call
         * inni_display_exit_early_suspend() / inni_power_set_idle_sleep(false).
         * If neither happens (e.g. spurious IRQ wake), loop back into sleep. */
        pwr_sleep_wait_ms(1500);
    }
    return NULL;
}

void inni_display_exit_early_suspend(void)
{
    pwr_sleep_signal_cancel();
    pthread_mutex_lock(&disp_pwr_mtx);
    bool was_suspended = early_suspended;
    bool was_mem_suspend = mem_suspend_entered;
    mem_suspend_entered = false;
    last_suspend_fail_ms = 0;

    inni_sysfs_write("/sys/power/autosleep", "off\n");
    inni_sysfs_write("/sys/power/wake_lock", "nugget_active\n");
    inni_cpu_set_screen_off_clamp(false);

    if (inni_kernel_is_nugget()) {
        if (was_suspended) {
            early_suspended = false;
            pthread_mutex_lock(&bl_mutex);
            last_bl_hw_val = -1;
            pthread_mutex_unlock(&bl_mutex);
        }
        /* Restore native DSI refresh / wake panel immediately before unblanking */
        if (inni_backend_get()->refresh_proc)
            inni_sysfs_write(inni_backend_get()->refresh_proc, "default\n");
        inni_sysfs_write("/proc/y1_keypad_enable", "1\n");
        inni_wifi_set_power_save(false);
        inni_input_set_touch_scanning(true);
        if (fb_fd >= 0)
            (void)ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
        if (g_pads_restore_on_wake) {
            inni_wheel_pads_set_enabled(true);
            g_pads_restore_on_wake = false;
        }
        if (g_bt_idle_suspended) {
            g_bt_idle_suspended = false;
            inni_bt_set_enabled(true);
        }
        if (g_dyn_refresh)
            inni_display_notify_activity();
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }

    if (inni_sysfs_write("/sys/power/state", "on\n")) {
        inni_log("[liby1-bl] wrote 'on' to /sys/power/state\n");
    }

    if (was_suspended) {
        /* Wait for kernel late_resume workqueue to finish DSI/DBI panel reset & init
         * before unblanking and flipping, so panel GRAM is never left black. */
        usleep(150000);
        early_suspended = false;
        pthread_mutex_lock(&bl_mutex);
        last_bl_hw_val = -1;
        pthread_mutex_unlock(&bl_mutex);
    }

    if (fb_fd >= 0) {
        for (int attempt = 0; attempt < 6; attempt++) {
            (void)ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
            int r = ioctl(fb_fd, MTKFB_POWERON);
            if (r == 0 || (errno != EBUSY && errno != EAGAIN && errno != EINTR))
                break;
            usleep(25000);
        }
        usleep(20000);

        /* Re-copy last frame from sw_backbuf into front page in case panel reset
         * cleared display memory, then pan with retry until accepted. */
        if (was_suspended && sw_backbuf_valid && mapped_fb && vinfo.bits_per_pixel == 32) {
            int stride = inni_fb_stride();
            uint8_t *dst_fb = fb_page_ptr(fb_front_page);
            if (stride == INNI_FB_WIDTH * 4) {
                memcpy(dst_fb, sw_backbuf, INNI_FB_WIDTH * INNI_FB_HEIGHT * 4);
            } else {
                for (int r = 0; r < INNI_FB_HEIGHT; r++) {
                    memcpy(dst_fb + r * stride, &sw_backbuf[r * INNI_FB_WIDTH], INNI_FB_WIDTH * 4);
                }
            }
        }
    }
    fb_pan_to_page(fb_front_page);
    if (g_dyn_refresh)
        inni_display_notify_activity();
    if (was_suspended)
        inni_backlight_set_raw(0);
    inni_input_set_touch_scanning(true);
    if (g_pads_restore_on_wake) {
        inni_wheel_pads_set_enabled(true);
        g_pads_restore_on_wake = false;
    }
    pthread_mutex_unlock(&disp_pwr_mtx);

    if (was_suspended && was_mem_suspend) {
        inni_audio_reinit_if_open();
    }
}

bool inni_display_is_early_suspended(void)
{
    return early_suspended;
}

bool inni_power_is_mem_suspended(void)
{
    return mem_suspend_entered || g_idle_sleep_wanted;
}

void inni_power_set_idle_sleep(bool allow_suspend)
{
    if (!allow_suspend) {
        /* Never block on disp_pwr_mtx when waking (may be called from tick_worker
         * IRQ context while backlight_thread holds disp_pwr_mtx in early_suspend). */
        pwr_sleep_signal_cancel();
        inni_sysfs_write("/sys/power/autosleep", "off\n");
        inni_sysfs_write("/sys/power/wake_lock", "nugget_active\n");
        if (pthread_mutex_trylock(&disp_pwr_mtx) == 0) {
            bool was_mem = mem_suspend_entered;
            mem_suspend_entered = false;
            pthread_mutex_unlock(&disp_pwr_mtx);
            if (was_mem) {
                inni_audio_reinit_if_open();
            }
        } else {
            mem_suspend_entered = false;
        }
        return;
    }

    /* Close keyclick-owned or lingering /dev/eac BEFORE acquiring disp_pwr_mtx and
     * dropping wakelocks so kernel AudDrv_Suspend_Lock never blocks real mem suspend. */
    inni_sfx_release_audio();
    if (!inni_fm_is_powered() && !inni_audio_get_transparency() && !inni_audio_rec_is_active()) {
        if (inni_audio_is_open()) {
            inni_audio_set_dma_running(false);
            inni_audio_close();
        }
        inni_audio_wake_lock(false);
    }

    pthread_mutex_lock(&disp_pwr_mtx);
    if (pwr_sleep_blocked_by_active_audio() || !early_suspended) {
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }
    inni_audio_mark_suspended(true);
    if (inni_kernel_is_nugget()) {
        /* Always arm the dedicated sleep worker (even if USB is currently online
         * or backoff is active); the worker stays awake while USB/ADB is connected
         * and enters real Linux sleep automatically as soon as USB is unplugged. */
        inni_cpu_set_screen_off_clamp(true);
        pthread_mutex_unlock(&disp_pwr_mtx);

        pthread_mutex_lock(&g_pwr_sleep_mtx);
        if (!g_pwr_sleep_cond_inited) {
            pthread_condattr_t cattr;
            pthread_condattr_init(&cattr);
            pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
            pthread_cond_init(&g_pwr_sleep_cond, &cattr);
            pthread_condattr_destroy(&cattr);
            g_pwr_sleep_cond_inited = true;
        }
        if (!g_pwr_sleep_thread_started) {
            if (pthread_create(&g_pwr_sleep_thread, NULL, pwr_sleep_worker_fn, NULL) == 0) {
                pthread_detach(g_pwr_sleep_thread);
                g_pwr_sleep_thread_started = true;
            }
        }
        if (g_pwr_sleep_thread_started) {
            g_idle_sleep_wanted = true;
            pthread_cond_signal(&g_pwr_sleep_cond);
        }
        pthread_mutex_unlock(&g_pwr_sleep_mtx);
        return;
    }
    inni_sysfs_write("/sys/power/wake_unlock", "nugget_active\n");
    inni_sysfs_write("/sys/power/wake_unlock", "rockbox_active\n");
    inni_sysfs_write("/sys/power/wake_unlock", "y1play\n");
    mem_suspend_entered = true;
    /* Enable kernel autosleep so if a transient kernel wakelock (PMIC/battery/MMC)
     * blocks the immediate /sys/power/state write, the kernel still enters true
     * mem suspend automatically as soon as that wakelock drops. */
    inni_sysfs_write("/sys/power/autosleep", "mem\n");
    inni_sysfs_write("/sys/power/state", "mem\n");
    inni_log("[liby1-pwr] Released wakelocks for true mem suspend\n");
    pthread_mutex_unlock(&disp_pwr_mtx);
}

