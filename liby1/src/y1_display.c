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
#include <linux/fb.h>

#include "liby1.h"

/* MediaTek Hardware Framebuffer IOCTLs */
#ifndef MTKFB_POWERON
#define MTKFB_POWERON  0x4f48
#endif
#ifndef MTKFB_POWEROFF
#define MTKFB_POWEROFF 0x4f49
#endif

#define Y1_BL_SYSFS_PATH "/sys/class/leds/lcd-backlight/brightness"

static int fb_fd = -1;
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static uint8_t *mapped_fb = NULL;

static int red_shift = 16;
static int green_shift = 8;
static int blue_shift = 0;

static uint32_t rgb565_lut[65536] __attribute__((aligned(64)));
static bool lut_inited = false;
static uint32_t sw_backbuf[Y1_FB_WIDTH * Y1_FB_HEIGHT] __attribute__((aligned(64)));
static bool sw_backbuf_valid = false;

static int  bl_fd = -1;
static int  last_bl_hw_val = -1;
static volatile bool early_suspended = false;
static bool mem_suspend_entered = false;
static bool g_pads_restore_on_wake = false;
static pthread_mutex_t disp_pwr_mtx = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t rgb565_to_xrgb8888_calc(uint32_t px)
{
    uint32_t r = (px >> 11) & 0x1F;
    uint32_t g = (px >> 5) & 0x3F;
    uint32_t b = px & 0x1F;

    uint32_t r8 = (r << 3) | (r >> 2);
    uint32_t g8 = (g << 2) | (g >> 4);
    uint32_t b8 = (b << 3) | (b >> 2);

    return 0xFF000000U | (r8 << red_shift) | (g8 << green_shift) | (b8 << blue_shift);
}

static void init_rgb565_lut(void)
{
    for (uint32_t i = 0; i < 65536; i++) {
        rgb565_lut[i] = rgb565_to_xrgb8888_calc(i);
    }
    lut_inited = true;
}

uint32_t y1_fb_rgb565_to_xrgb8888(uint16_t px)
{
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

int y1_fb_init(void)
{
    if (fb_fd >= 0 && mapped_fb)
        return 0;

    const char *devs[] = {"/dev/graphics/fb0", "/dev/fb0", NULL};
    for (int i = 0; devs[i]; i++) {
        fb_fd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fb_fd >= 0) {
            y1_logf("[liby1-fb] Opened %s (fd=%d)\n", devs[i], fb_fd);
            break;
        }
    }

    if (fb_fd < 0) {
        y1_log("[liby1-fb] ERROR: Failed to open /dev/graphics/fb0 or /dev/fb0!\n");
        return -1;
    }

    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        y1_log("[liby1-fb] ERROR: FBIOGET_FSCREENINFO failed\n");
    }
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        y1_log("[liby1-fb] ERROR: FBIOGET_VSCREENINFO failed\n");
    }

    y1_logf("[liby1-fb] Hardware FB: %ux%u, %u bpp, line_len=%u, smem_len=%u\n",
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

    /* Ensure kernel requested_suspend_state is PM_SUSPEND_ON (0) before
     * powering on MTKFB. If a previous app left /sys/power/state in "mem" (3),
     * MTKFB_POWERON re-enables CG_MMSYS1 clocks while later "mem" writes become
     * a 3->3 no-op, preventing mtkfb_early_suspend() from gating CG_MMSYS1 and
     * permanently blocking SPM Deep Idle. */
    y1_sysfs_write("/sys/power/wake_lock", "rockbox_active\n");
    y1_sysfs_write("/sys/power/state", "on\n");
    early_suspended = false;

    /* Power on MT6572 display controller */
    int r_pon = ioctl(fb_fd, MTKFB_POWERON);
    y1_logf("[liby1-fb] MTKFB_POWERON ret=%d (errno=%d)\n", r_pon, errno);

    size_t map_size = finfo.smem_len ? finfo.smem_len : (vinfo.xres * vinfo.yres * (vinfo.bits_per_pixel / 8));
    mapped_fb = (uint8_t *)mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (mapped_fb == MAP_FAILED) {
        mapped_fb = NULL;
        close(fb_fd);
        fb_fd = -1;
        y1_log("[liby1-fb] ERROR: mmap framebuffer failed!\n");
        return -1;
    }

    y1_fb_flip();
    return 0;
}

void y1_fb_close(void)
{
    if (mapped_fb && fb_fd >= 0) {
        size_t map_size = finfo.smem_len ? finfo.smem_len : (vinfo.xres * vinfo.yres * 4);
        munmap(mapped_fb, map_size);
        mapped_fb = NULL;
    }
    if (fb_fd >= 0) {
        close(fb_fd);
        fb_fd = -1;
    }
    if (bl_fd >= 0) {
        close(bl_fd);
        bl_fd = -1;
    }
}

bool y1_fb_is_ready(void)
{
    return (fb_fd >= 0 && mapped_fb != NULL);
}

int y1_fb_width(void)
{
    return (fb_fd >= 0 && vinfo.xres) ? (int)vinfo.xres : Y1_FB_WIDTH;
}

int y1_fb_height(void)
{
    return (fb_fd >= 0 && vinfo.yres) ? (int)vinfo.yres : Y1_FB_HEIGHT;
}

int y1_fb_bpp(void)
{
    return (fb_fd >= 0 && vinfo.bits_per_pixel) ? (int)vinfo.bits_per_pixel : 32;
}

int y1_fb_stride(void)
{
    if (fb_fd >= 0 && finfo.line_length > 0)
        return (int)finfo.line_length;
    return y1_fb_width() * (y1_fb_bpp() / 8);
}

uint8_t *y1_fb_mmap_ptr(void)
{
    return mapped_fb;
}

void y1_fb_flip(void)
{
    if (fb_fd < 0)
        return;
    for (int attempt = 0; attempt < 8; attempt++) {
        vinfo.yoffset = 0;
        vinfo.xoffset = 0;
        vinfo.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
        if (ioctl(fb_fd, FBIOPAN_DISPLAY, &vinfo) == 0)
            return;
        if (errno != EBUSY && errno != EAGAIN && errno != EINTR) {
            y1_logf("[liby1-fb] FBIOPAN_DISPLAY failed (errno=%d)\n", errno);
            return;
        }
        usleep(15000);
    }
    y1_logf("[liby1-fb] FBIOPAN_DISPLAY timed out (errno=%d)\n", errno);
}

void y1_fb_set_eco_mode(bool eco_on)
{
    y1_sysfs_write("/proc/dispsys/eco_mode", eco_on ? "1\n" : "0\n");
}

void y1_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px,
                            int x, int y, int width, int height,
                            y1_pixel_blend_fn blend_cb, void *blend_user)
{
    if (fb_fd < 0 || !mapped_fb || !src_base)
        return;

    if (!lut_inited)
        init_rgb565_lut();

    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > Y1_FB_WIDTH) width = Y1_FB_WIDTH - x;
    if (y + height > Y1_FB_HEIGHT) height = Y1_FB_HEIGHT - y;
    if (width <= 0 || height <= 0)
        return;

    int stride = y1_fb_stride();

    if (vinfo.bits_per_pixel == 32) {
        for (int r = y; r < y + height; r++) {
            const uint16_t *src_row = src_base + r * src_stride_px + x;
            uint32_t *dst_row = &sw_backbuf[r * Y1_FB_WIDTH + x];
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
        if (x == 0 && width == Y1_FB_WIDTH && stride == Y1_FB_WIDTH * 4) {
            memcpy(mapped_fb + y * stride,
                   &sw_backbuf[y * Y1_FB_WIDTH],
                   (size_t)height * (Y1_FB_WIDTH * 4));
        } else {
            for (int r = y; r < y + height; r++) {
                memcpy(mapped_fb + r * stride + x * 4,
                       &sw_backbuf[r * Y1_FB_WIDTH + x],
                       (size_t)width * 4);
            }
        }
        sw_backbuf_valid = true;
    } else {
        for (int r = y; r < y + height; r++) {
            const uint16_t *src_row = src_base + r * src_stride_px + x;
            uint16_t *dst_row = (uint16_t *)(mapped_fb + r * stride + x * 2);
            if (blend_cb) {
                for (int c = 0; c < width; c++) {
                    dst_row[c] = blend_cb(x + c, r, src_row[c], blend_user);
                }
            } else {
                memcpy(dst_row, src_row, (size_t)width * 2);
            }
        }
    }

    y1_fb_flip();
}

void y1_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px,
                                      int x, int y, int width, int height,
                                      y1_pixel_blend_fn blend_cb, void *blend_user)
{
    if (fb_fd < 0 || !mapped_fb || !src_base)
        return;

    if (!lut_inited)
        init_rgb565_lut();

    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > Y1_CLASSIC_WIDTH) width = Y1_CLASSIC_WIDTH - x;
    if (y + height > Y1_CLASSIC_HEIGHT) height = Y1_CLASSIC_HEIGHT - y;
    if (width <= 0 || height <= 0)
        return;

    int sy0 = (y / 2) * 2;
    int sy1 = ((y + height + 1) / 2) * 2;
    if (sy1 > Y1_CLASSIC_HEIGHT) sy1 = Y1_CLASSIC_HEIGHT;
    int dy0 = (sy0 * 3) / 2;
    int dy1 = (sy1 * 3) / 2;

    int stride = y1_fb_stride();

    if (vinfo.bits_per_pixel == 32) {
        for (int sy = sy0, dy = dy0; sy < sy1; sy += 2, dy += 3) {
            const uint16_t *srow0 = src_base + sy * src_stride_px;
            const uint16_t *srow1 = src_base + (sy + 1) * src_stride_px;
            uint32_t *drow0 = &sw_backbuf[dy * Y1_FB_WIDTH];
            uint32_t *drow1 = &sw_backbuf[(dy + 1) * Y1_FB_WIDTH];
            uint32_t *drow2 = &sw_backbuf[(dy + 2) * Y1_FB_WIDTH];

            for (int sx = 0, dx = 0; sx < Y1_CLASSIC_WIDTH; sx += 2, dx += 3) {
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

        if (stride == Y1_FB_WIDTH * 4) {
            memcpy(mapped_fb + dy0 * stride,
                   &sw_backbuf[dy0 * Y1_FB_WIDTH],
                   (size_t)(dy1 - dy0) * (Y1_FB_WIDTH * 4));
        } else {
            for (int r = dy0; r < dy1; r++) {
                memcpy(mapped_fb + r * stride, &sw_backbuf[r * Y1_FB_WIDTH], Y1_FB_WIDTH * 4);
            }
        }
    } else {
        uint16_t *sw_backbuf16 = (uint16_t *)sw_backbuf;
        for (int sy = sy0, dy = dy0; sy < sy1; sy += 2, dy += 3) {
            const uint16_t *srow0 = src_base + sy * src_stride_px;
            const uint16_t *srow1 = src_base + (sy + 1) * src_stride_px;
            uint16_t *drow0 = &sw_backbuf16[dy * Y1_FB_WIDTH];
            uint16_t *drow1 = &sw_backbuf16[(dy + 1) * Y1_FB_WIDTH];
            uint16_t *drow2 = &sw_backbuf16[(dy + 2) * Y1_FB_WIDTH];

            for (int sx = 0, dx = 0; sx < Y1_CLASSIC_WIDTH; sx += 2, dx += 3) {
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
        for (int r = dy0; r < dy1; r++) {
            memcpy(mapped_fb + r * stride, &sw_backbuf16[r * Y1_FB_WIDTH], Y1_FB_WIDTH * 2);
        }
    }

    y1_fb_flip();
}

void y1_fb_present_rgb565(const uint16_t *pixels_480x360)
{
    y1_fb_blit_rgb565_rect(pixels_480x360, Y1_FB_WIDTH, 0, 0, Y1_FB_WIDTH, Y1_FB_HEIGHT, NULL, NULL);
}

void y1_fb_present_xrgb8888(const uint32_t *pixels_480x360)
{
    if (fb_fd < 0 || !mapped_fb || !pixels_480x360)
        return;

    int stride = y1_fb_stride();
    if (vinfo.bits_per_pixel == 32) {
        memcpy(sw_backbuf, pixels_480x360, Y1_FB_WIDTH * Y1_FB_HEIGHT * 4);
        sw_backbuf_valid = true;
        if (stride == Y1_FB_WIDTH * 4) {
            memcpy(mapped_fb, pixels_480x360, Y1_FB_WIDTH * Y1_FB_HEIGHT * 4);
        } else {
            for (int r = 0; r < Y1_FB_HEIGHT; r++) {
                memcpy(mapped_fb + r * stride, pixels_480x360 + r * Y1_FB_WIDTH, Y1_FB_WIDTH * 4);
            }
        }
        y1_fb_flip();
    }
}

bool y1_fb_display_raw_screen(const char *name, uint16_t *out_fb16,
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
        y1_logf("[liby1-fb] Screen '%s.raw' not found\n", name);
        return false;
    }

    if (fb_fd < 0 || !mapped_fb) {
        y1_fb_init();
    }
    if (fb_fd < 0 || !mapped_fb) {
        close(img_fd);
        return false;
    }

    int stride = y1_fb_stride();
    int w = y1_fb_width();
    int h = y1_fb_height();
    if (fb16_stride_px <= 0)
        fb16_stride_px = Y1_FB_WIDTH;

    if (vinfo.bits_per_pixel == 32) {
        if (stride == w * 4) {
            ssize_t rb = read(img_fd, mapped_fb, (size_t)(w * h * 4));
            (void)rb;
        } else {
            for (int r = 0; r < h; r++) {
                ssize_t rb = read(img_fd, mapped_fb + r * stride, (size_t)(w * 4));
                if (rb <= 0)
                    break;
            }
        }
        if (out_fb16) {
            if (classic_320x240) {
                for (int r = 0; r < Y1_CLASSIC_HEIGHT; r++) {
                    int sr = (r * 3) / 2;
                    uint32_t *row32 = (uint32_t *)(mapped_fb + sr * stride);
                    for (int c = 0; c < Y1_CLASSIC_WIDTH; c++) {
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
                    uint32_t *row32 = (uint32_t *)(mapped_fb + r * stride);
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
        uint32_t line_buf[Y1_FB_WIDTH];
        for (int r = 0; r < h; r++) {
            ssize_t rb = read(img_fd, line_buf, sizeof(line_buf));
            if (rb <= 0)
                break;
            uint16_t *row16 = (uint16_t *)(mapped_fb + r * stride);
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
    y1_fb_flip();
    return true;
}

static pthread_mutex_t bl_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct timespec last_bl_write_ts = {0, 0};

static int last_k_val = -1;
static int last_isink_step = -1;
static int last_isink_duty = -1;

static void y1_pmic_set_isink_backlight(int step, int duty, bool force_step)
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
        y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        snprintf(cmd, sizeof(cmd), "033c %x\n", con2);
        y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        last_isink_step = step;
    }
    if (force_step || duty != last_isink_duty) {
        unsigned int con0 = (unsigned int)(duty << 8);
        snprintf(cmd, sizeof(cmd), "0330 %x\n", con0);
        y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        snprintf(cmd, sizeof(cmd), "0338 %x\n", con0);
        y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        last_isink_duty = duty;
    }
}

void y1_backlight_set_raw(int val)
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

    /* Map extended 1..255 range onto stock kernel + MT6323 ISINK0/ISINK1:
     *   0       : OFF
     *   1..15   : Ultra-low (ISINK 4 mA, duty 0..5 -> 6x dimmer than stock min)
     *   16..220 : Standard kernel curve (mapped cleanly across 1..255)
     *   221..255: High-brightness boost (ISINK 20..24 mA, duty 24..31) */
    int k_val = val;
    if (val >= 1 && val <= 15) {
        k_val = 1;
    } else if (val >= 16 && val <= 220) {
        k_val = 1 + ((val - 16) * 254) / 204;
    } else if (val >= 221) {
        k_val = 255;
    }

    if (bl_fd < 0) {
        bl_fd = open(Y1_BL_SYSFS_PATH, O_WRONLY | O_CLOEXEC);
    }
    if (bl_fd >= 0) {
        bool k_changed = (k_val != last_k_val || val == 0 || last_bl_hw_val <= 0);
        ssize_t w = 0;
        if (k_changed) {
            char buf[16];
            int len = snprintf(buf, sizeof(buf), "%d\n", k_val);
            lseek(bl_fd, 0, SEEK_SET);
            w = write(bl_fd, buf, (size_t)len);
            if (w < 0) {
                close(bl_fd);
                bl_fd = open(Y1_BL_SYSFS_PATH, O_WRONLY | O_CLOEXEC);
                if (bl_fd >= 0)
                    w = write(bl_fd, buf, (size_t)len);
            }
            if (w >= 0) {
                last_k_val = k_val;
                if (val == 0 || (val >= 16 && val <= 220)) {
                    last_isink_step = -1;
                    last_isink_duty = -1;
                }
            }
        }
        if (w >= 0) {
            if (val >= 1 && val <= 15) {
                int duty = ((val - 1) * 5) / 14; /* 0..5 at 4 mA */
                if (k_changed)
                    usleep(2000);
                y1_pmic_set_isink_backlight(0, duty, k_changed);
            } else if (val >= 221) {
                int step = (val >= 240) ? 5 : 4; /* 20 mA -> 24 mA */
                int duty = (val >= 240) ? (24 + ((val - 240) * 7) / 15)
                                        : (26 + ((val - 221) * 5) / 18);
                if (k_changed)
                    usleep(2000);
                y1_pmic_set_isink_backlight(step, duty, k_changed);
            }
            last_bl_hw_val = val;
            clock_gettime(CLOCK_MONOTONIC, &last_bl_write_ts);
        }
    } else {
        y1_logf("[liby1-bl] ERROR: failed to open %s (errno=%d)\n", Y1_BL_SYSFS_PATH, errno);
    }

    pthread_mutex_unlock(&bl_mutex);
}

void y1_backlight_set_percent(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    y1_backlight_set_raw((pct * 255) / 100);
}

int y1_backlight_get_raw(void)
{
    return last_bl_hw_val;
}

void y1_display_enter_early_suspend(void)
{
    /* Do not enter early_suspend or gate INFRA clocks if USB storage is attached */
    if (y1_usb_is_storage_attached()) {
        y1_log("[liby1-bl] early_suspend skipped: USB mass storage is active\n");
        return;
    }

    pthread_mutex_lock(&disp_pwr_mtx);
    if (early_suspended) {
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }

    /* Always blank backlight and disable raw 8-pad wheel polling before suspend.
     * Keep /proc/tpd_keys_enable=1 so 3.1.2 mtk-tpd does not lock out physical
     * clickwheel buttons (e.g. double-click MENU to unhold) during suspend. */
    y1_backlight_set_raw(0);
    g_pads_restore_on_wake = y1_wheel_pads_is_enabled();
    y1_wheel_pads_set_enabled(false);

    /* Hold userspace wakelock so kernel autosleep does not freeze userspace
     * threads while writing 'mem' to /sys/power/state to run early_suspend:
     * - mtkfb_early_suspend: powers off LCD panel, display engine, 60Hz VSync,
     *   and gates off all 25 MMSYS0/MMSYS1/DBI display clocks
     * - tpd_suspend: puts APT32F touch controller into low-power sleep
     * - mali_early_suspend_handler: powers off Mali-400 GPU */
    y1_sysfs_write("/sys/power/wake_lock", "rockbox_active\n");

    if (!y1_bt_is_receiver_mode()) {
        y1_sysfs_write("/proc/spm_fs/dpidle", "1 infra_pdn\n");
        y1_sysfs_write("/sys/power/dpidle_state", "cpupdn 1\n");
        y1_sysfs_write("/sys/power/dpidle_state", "time 0\n");
        y1_sysfs_write("/sys/power/dpidle_state", "dpidle 1\n");
        y1_sysfs_write("/sys/power/rgidle_state", "rgidle 1\n");
    }

    if (y1_sysfs_write("/sys/power/state", "mem\n")) {
        early_suspended = true;
        pthread_mutex_lock(&bl_mutex);
        last_bl_hw_val = -1;
        pthread_mutex_unlock(&bl_mutex);
        y1_audio_mark_suspended(false);
        y1_log("[liby1-bl] entered kernel early_suspend ('mem' -> /sys/power/state)\n");
    }
    pthread_mutex_unlock(&disp_pwr_mtx);
}

void y1_display_exit_early_suspend(void)
{
    pthread_mutex_lock(&disp_pwr_mtx);
    bool was_suspended = early_suspended;
    bool was_mem_suspend = mem_suspend_entered;
    mem_suspend_entered = false;

    y1_sysfs_write("/sys/power/autosleep", "off\n");
    y1_sysfs_write("/sys/power/wake_lock", "rockbox_active\n");
    y1_cpu_set_screen_off_clamp(false);

    if (y1_sysfs_write("/sys/power/state", "on\n")) {
        y1_log("[liby1-bl] wrote 'on' to /sys/power/state\n");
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

        /* Re-copy last frame from sw_backbuf into mapped_fb in case panel reset
         * cleared display memory, then pan with retry until accepted. */
        if (was_suspended && sw_backbuf_valid && mapped_fb && vinfo.bits_per_pixel == 32) {
            int stride = y1_fb_stride();
            if (stride == Y1_FB_WIDTH * 4) {
                memcpy(mapped_fb, sw_backbuf, Y1_FB_WIDTH * Y1_FB_HEIGHT * 4);
            } else {
                for (int r = 0; r < Y1_FB_HEIGHT; r++) {
                    memcpy(mapped_fb + r * stride, &sw_backbuf[r * Y1_FB_WIDTH], Y1_FB_WIDTH * 4);
                }
            }
        }
    }
    y1_fb_flip();
    if (was_suspended)
        y1_backlight_set_raw(0);
    y1_input_set_touch_scanning(true);
    if (g_pads_restore_on_wake) {
        y1_wheel_pads_set_enabled(true);
        g_pads_restore_on_wake = false;
    }
    pthread_mutex_unlock(&disp_pwr_mtx);

    if (was_suspended && was_mem_suspend) {
        y1_audio_reinit_if_open();
    }
}

bool y1_display_is_early_suspended(void)
{
    return early_suspended;
}

void y1_power_set_idle_sleep(bool allow_suspend)
{
    if (!allow_suspend) {
        /* Never block on disp_pwr_mtx when waking (may be called from tick_worker
         * IRQ context while backlight_thread holds disp_pwr_mtx in early_suspend). */
        y1_sysfs_write("/sys/power/autosleep", "off\n");
        y1_sysfs_write("/sys/power/wake_lock", "rockbox_active\n");
        if (pthread_mutex_trylock(&disp_pwr_mtx) == 0) {
            bool was_mem = mem_suspend_entered;
            mem_suspend_entered = false;
            pthread_mutex_unlock(&disp_pwr_mtx);
            if (was_mem) {
                y1_audio_reinit_if_open();
            }
        } else {
            mem_suspend_entered = false;
        }
        return;
    }

    pthread_mutex_lock(&disp_pwr_mtx);
    if (y1_usb_is_storage_attached() || y1_bt_is_receiver_mode() || !early_suspended) {
        pthread_mutex_unlock(&disp_pwr_mtx);
        return;
    }
    y1_audio_mark_suspended(true);
    y1_sysfs_write("/sys/power/wake_unlock", "rockbox_active\n");
    y1_sysfs_write("/sys/power/wake_unlock", "y1play\n");
    mem_suspend_entered = true;
    /* Enable kernel autosleep so if a transient kernel wakelock (PMIC/battery/MMC)
     * blocks the immediate /sys/power/state write, the kernel still enters true
     * mem suspend automatically as soon as that wakelock drops. */
    y1_sysfs_write("/sys/power/autosleep", "mem\n");
    y1_sysfs_write("/sys/power/state", "mem\n");
    y1_log("[liby1-pwr] Released wakelocks for true mem suspend\n");
    pthread_mutex_unlock(&disp_pwr_mtx);
}

