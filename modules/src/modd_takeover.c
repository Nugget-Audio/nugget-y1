#define _GNU_SOURCE
#include "modd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#define TO_W 480
#define TO_H 360

static bool     g_screen_owned = false;
static char     g_screen_owner[64] = "";
static uint32_t g_canvas[TO_W * TO_H];
static int      g_fb_fd = -1;
static void    *g_fb_map = NULL;
static size_t   g_fb_map_sz = 0;
static int      g_fb_bpp = 32;
static int      g_fb_stride = TO_W * 4;
static bool     g_fb_is_emu = false;

static int      g_in_fds[8];
static int      g_in_cnt = 0;

static bool     g_audio_owned = false;
static char     g_audio_owner[64] = "";
static int      g_audio_fd = -1;

/* ConfigApp / MeUI exact palette */
struct to_pal {
    uint32_t bg, surface, surface_hi, border, border_hi;
    uint32_t accent, accent_text, sel_bg, sel_text;
    uint32_t text, text_dim, text_muted;
};

static const struct to_pal k_pal_light = {
    0xFFB6F1FAU, 0xFFEAFAFAU, 0xFFCCEBEBU, 0xFF89B6BCU, 0xFF303F42U,
    0xFFE8B6FBU, 0xFF3E2F42U, 0xFFCCEBEBU, 0xFF303F42U,
    0xFF303F42U, 0xFF4B6166U, 0xFF5D767BU
};
static const struct to_pal k_pal_dark = {
    0xFF1E292BU, 0xFF28373AU, 0xFF34474BU, 0xFF4E666BU, 0xFFEAF7F9U,
    0xFF9C7BA8U, 0xFFFADFFFU, 0xFF34474BU, 0xFFEAF7F9U,
    0xFFEAF7F9U, 0xFFB5CBD0U, 0xFF95B0B6U
};
static const struct to_pal k_pal_light_hc = {
    0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFE5E7EBU, 0xFF000000U, 0xFF000000U,
    0xFF000000U, 0xFFFFFFFFU, 0xFFFDE047U, 0xFF000000U,
    0xFF000000U, 0xFF111827U, 0xFF1F2937U
};
static const struct to_pal k_pal_dark_hc = {
    0xFF000000U, 0xFF000000U, 0xFF1F2937U, 0xFFFFFFFFU, 0xFFFFFF00U,
    0xFFFFFF00U, 0xFF000000U, 0xFF1D4ED8U, 0xFFFFFFFFU,
    0xFFFFFFFFU, 0xFFF3F4F6U, 0xFFE5E7EBU
};
static const struct to_pal k_pal_amber_hc = {
    0xFF000000U, 0xFF0A0800U, 0xFF261C00U, 0xFFFFB000U, 0xFFFFD000U,
    0xFFFFB000U, 0xFF000000U, 0xFF332200U, 0xFFFFD000U,
    0xFFFFB000U, 0xFFFFC840U, 0xFFE09800U
};
static const struct to_pal k_pal_mono_hc = {
    0xFF000000U, 0xFF000000U, 0xFF262626U, 0xFFFFFFFFU, 0xFFFFFFFFU,
    0xFFFFFFFFU, 0xFF000000U, 0xFF262626U, 0xFFFFFFFFU,
    0xFFFFFFFFU, 0xFFE5E5E5U, 0xFFD4D4D4U
};

static const struct to_pal *get_active_pal(void)
{
    int hc = 0, dark = 0;
    char p[320];
    snprintf(p, sizeof(p), "%s/.system/accessibility.conf", modd_get_sdcard_root());
    FILE *f = fopen(p, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "high_contrast=", 14) == 0) hc = atoi(line + 14);
        }
        fclose(f);
    }
    if (hc == 1) return &k_pal_light_hc;
    if (hc == 2) return &k_pal_dark_hc;
    if (hc == 3) return &k_pal_amber_hc;
    if (hc == 4) return &k_pal_mono_hc;

    snprintf(p, sizeof(p), "%s/.system/configapp/settings.conf", modd_get_sdcard_root());
    f = fopen(p, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "dark_mode=", 10) == 0) dark = atoi(line + 10);
        }
        fclose(f);
    }
    return dark ? &k_pal_dark : &k_pal_light;
}

/* TTF Font loader (loads ConfigApp's WantedSans / Inter / Pretendard TTF) */
static unsigned char *g_ttf_buf = NULL;
static stbtt_fontinfo g_ttf_info;
static bool           g_ttf_loaded = false;

static void ensure_ttf_loaded(void)
{
    if (g_ttf_loaded) return;
    const char *sd = modd_get_sdcard_root();
    const char *cands[] = {
        ".system/configapp/fonts/Pretendard-SemiBold.ttf",
        ".system/configapp/fonts/WantedSans-SemiBold.ttf",
        ".system/configapp/fonts/Inter-SemiBold.ttf",
        ".meui/fonts/Pretendard-SemiBold.ttf",
        ".meui/fonts/WantedSans-SemiBold.ttf",
        NULL
    };
    for (int i = 0; cands[i]; i++) {
        char p[384];
        snprintf(p, sizeof(p), "%s/%s", sd, cands[i]);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 1024 && sz < 16 * 1024 * 1024) {
            g_ttf_buf = (unsigned char *)malloc((size_t)sz);
            if (g_ttf_buf && fread(g_ttf_buf, 1, (size_t)sz, f) == (size_t)sz) {
                if (stbtt_InitFont(&g_ttf_info, g_ttf_buf, stbtt_GetFontOffsetForIndex(g_ttf_buf, 0))) {
                    g_ttf_loaded = true;
                    fclose(f);
                    return;
                }
            }
            free(g_ttf_buf);
            g_ttf_buf = NULL;
        }
        fclose(f);
    }
}

static inline void to_blend_px(int x, int y, uint32_t col, uint8_t alpha)
{
    if ((unsigned)x >= TO_W || (unsigned)y >= TO_H || alpha == 0) return;
    if (alpha == 255) { g_canvas[y * TO_W + x] = col | 0xFF000000U; return; }
    uint32_t dst = g_canvas[y * TO_W + x];
    uint32_t inv = 255U - alpha;
    uint32_t r = ((((col >> 16) & 0xFF) * alpha) + (((dst >> 16) & 0xFF) * inv)) / 255U;
    uint32_t g = ((((col >> 8)  & 0xFF) * alpha) + (((dst >> 8)  & 0xFF) * inv)) / 255U;
    uint32_t b = (((col & 0xFF)         * alpha) + ((dst & 0xFF)         * inv)) / 255U;
    g_canvas[y * TO_W + x] = 0xFF000000U | (r << 16) | (g << 8) | b;
}

static uint32_t to_next_utf8(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    if (!*s) return 0;
    if (*s < 0x80) { (*p)++; return *s; }
    if ((*s & 0xE0) == 0xC0 && s[1]) { uint32_t cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); (*p) += 2; return cp; }
    if ((*s & 0xF0) == 0xE0 && s[1] && s[2]) { uint32_t cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); (*p) += 3; return cp; }
    if ((*s & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { uint32_t cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); (*p) += 4; return cp; }
    (*p)++;
    return '?';
}

static int to_text_width(const char *utf8, float size_px)
{
    ensure_ttf_loaded();
    if (!utf8 || !*utf8) return 0;
    if (!g_ttf_loaded) return (int)strlen(utf8) * (int)(size_px * 0.6f);
    float scale = stbtt_ScaleForPixelHeight(&g_ttf_info, size_px);
    float w = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = to_next_utf8(&p);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&g_ttf_info, (int)cp, &adv, &lsb);
        w += adv * scale;
    }
    return (int)roundf(w);
}

static void to_draw_text(int x, int y, const char *utf8, float size_px, uint32_t col)
{
    ensure_ttf_loaded();
    if (!utf8 || !*utf8 || !g_ttf_loaded) return;
    float scale = stbtt_ScaleForPixelHeight(&g_ttf_info, size_px);
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&g_ttf_info, &ascent, &descent, &gap);
    int baseline = y + (int)roundf((float)ascent * scale);
    float pen = (float)x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = to_next_utf8(&p);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&g_ttf_info, (int)cp, &adv, &lsb);
        int gw = 0, gh = 0, xoff = 0, yoff = 0;
        unsigned char *bmp = stbtt_GetCodepointBitmap(&g_ttf_info, scale, scale, (int)cp, &gw, &gh, &xoff, &yoff);
        if (bmp) {
            int gx0 = (int)roundf(pen) + xoff;
            int gy0 = baseline + yoff;
            for (int r = 0; r < gh; r++) {
                for (int c = 0; c < gw; c++) {
                    uint8_t a = bmp[r * gw + c];
                    if (a) to_blend_px(gx0 + c, gy0 + r, col, a);
                }
            }
            stbtt_FreeBitmap(bmp, NULL);
        }
        pen += (float)adv * scale;
    }
}

static void to_fill_round_rect(int x, int y, int w, int h, int r, uint32_t col)
{
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    uint8_t a = (uint8_t)((col >> 24) & 0xFF);
    if (a == 0) a = 255;
    for (int py = y; py < y + h; py++) {
        if (py < 0 || py >= TO_H) continue;
        for (int px = x; px < x + w; px++) {
            if (px < 0 || px >= TO_W) continue;
            int dx = 0, dy = 0;
            if (px < x + r) dx = (x + r) - px;
            else if (px >= x + w - r) dx = px - (x + w - r - 1);
            if (py < y + r) dy = (y + r) - py;
            else if (py >= y + h - r) dy = py - (y + h - r - 1);
            if (dx * dx + dy * dy <= r * r)
                to_blend_px(px, py, col, a);
        }
    }
}

static void to_stroke_round_rect(int x, int y, int w, int h, int r, int thick, uint32_t col)
{
    if (w <= 0 || h <= 0 || thick <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    int r_in = r - thick;
    if (r_in < 0) r_in = 0;
    for (int py = y; py < y + h; py++) {
        if (py < 0 || py >= TO_H) continue;
        for (int px = x; px < x + w; px++) {
            if (px < 0 || px >= TO_W) continue;
            int dx = 0, dy = 0;
            if (px < x + r) dx = (x + r) - px;
            else if (px >= x + w - r) dx = px - (x + w - r - 1);
            if (py < y + r) dy = (y + r) - py;
            else if (py >= y + h - r) dy = py - (y + h - r - 1);
            int d2 = dx * dx + dy * dy;
            if (d2 > r * r) continue;
            bool inside_inner = (px >= x + thick && px < x + w - thick &&
                                 py >= y + thick && py < y + h - thick);
            if (inside_inner) {
                int idx = 0, idy = 0;
                if (px < x + thick + r_in) idx = (x + thick + r_in) - px;
                else if (px >= x + w - thick - r_in) idx = px - (x + w - thick - r_in - 1);
                if (py < y + thick + r_in) idy = (y + thick + r_in) - py;
                else if (py >= y + h - thick - r_in) idy = py - (y + h - thick - r_in - 1);
                if (idx * idx + idy * idy <= r_in * r_in) continue;
            }
            to_blend_px(px, py, col, 255);
        }
    }
}

static void broadcast_takeover(const char *from, const char *cmd, const char *arg)
{
    const char *apps[] = { "rockbox", "meui", "ytm", "browser", "configapp", NULL };
    for (int i = 0; apps[i]; i++)
        modd_send_app_cmd(apps[i], from, cmd, arg, 0);
}

static void close_takeover_fb(void)
{
    if (g_fb_map && g_fb_map != MAP_FAILED) {
        munmap(g_fb_map, g_fb_map_sz);
        g_fb_map = NULL;
    }
    if (g_fb_fd >= 0) { close(g_fb_fd); g_fb_fd = -1; }
    for (int i = 0; i < g_in_cnt; i++) {
        if (g_in_fds[i] >= 0) close(g_in_fds[i]);
    }
    g_in_cnt = 0;
}

static bool open_takeover_fb(void)
{
    close_takeover_fb();
    const char *emu = getenv("Y1_EMU_DIR");
    if (emu && emu[0]) {
        char p[256];
        snprintf(p, sizeof(p), "%s/fb0", emu);
        g_fb_fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (g_fb_fd < 0) return false;
        g_fb_map_sz = TO_W * TO_H * 4;
        (void)ftruncate(g_fb_fd, (off_t)g_fb_map_sz);
        g_fb_map = mmap(NULL, g_fb_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
        g_fb_bpp = 32;
        g_fb_stride = TO_W * 4;
        g_fb_is_emu = true;

        char kf[256];
        snprintf(kf, sizeof(kf), "%s/input_fifo", emu);
        int kfd = open(kf, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (kfd >= 0) g_in_fds[g_in_cnt++] = kfd;
        return g_fb_map != MAP_FAILED;
    }

    g_fb_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (g_fb_fd < 0) return false;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        close(g_fb_fd); g_fb_fd = -1;
        return false;
    }
    g_fb_bpp = (int)vinfo.bits_per_pixel;
    g_fb_stride = (int)finfo.line_length;
    g_fb_map_sz = (size_t)finfo.smem_len;
    g_fb_map = mmap(NULL, g_fb_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
    g_fb_is_emu = false;

    for (int i = 0; i < 6 && g_in_cnt < 8; i++) {
        char ep[32];
        snprintf(ep, sizeof(ep), "/dev/input/event%d", i);
        int fd = open(ep, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) g_in_fds[g_in_cnt++] = fd;
    }
    return g_fb_map != MAP_FAILED;
}

bool modd_takeover_acquire_screen(const char *mod_id)
{
    if (g_screen_owned && strcmp(g_screen_owner, mod_id) != 0)
        return false;
    char lockp[256], ackp[256];
    snprintf(lockp, sizeof(lockp), "%s/nugget_takeover.lock", modd_get_sock_dir());
    snprintf(ackp,  sizeof(ackp),  "%s/nugget_takeover.ack",  modd_get_sock_dir());
    unlink(ackp);
    FILE *f = fopen(lockp, "w");
    if (f) { fprintf(f, "%d\n%s\n", (int)getpid(), mod_id ? mod_id : "mod"); fclose(f); }

    broadcast_takeover(mod_id ? mod_id : "mod", "takeover.acquire", "screen");

    for (int i = 0; i < 25; i++) {
        if (access(ackp, F_OK) == 0) break;
        usleep(10000);
    }

    if (!open_takeover_fb()) {
        unlink(lockp);
        broadcast_takeover(mod_id ? mod_id : "mod", "takeover.release", "screen");
        return false;
    }
    g_screen_owned = true;
    snprintf(g_screen_owner, sizeof(g_screen_owner), "%s", mod_id ? mod_id : "mod");
    return true;
}

void modd_takeover_release_screen(const char *mod_id)
{
    if (!g_screen_owned) return;
    if (mod_id && mod_id[0] && strcmp(g_screen_owner, mod_id) != 0) return;
    close_takeover_fb();
    char lockp[256], ackp[256];
    snprintf(lockp, sizeof(lockp), "%s/nugget_takeover.lock", modd_get_sock_dir());
    snprintf(ackp,  sizeof(ackp),  "%s/nugget_takeover.ack",  modd_get_sock_dir());
    unlink(lockp);
    unlink(ackp);
    g_screen_owned = false;
    g_screen_owner[0] = '\0';
    broadcast_takeover(mod_id ? mod_id : "mod", "takeover.release", "screen");
}

bool modd_takeover_acquire_audio(const char *mod_id)
{
    if (g_audio_owned && strcmp(g_audio_owner, mod_id) != 0)
        return false;
    broadcast_takeover(mod_id ? mod_id : "mod", "takeover.acquire", "audio");
    usleep(150000);

    const char *emu = getenv("Y1_EMU_DIR");
    if (emu && emu[0]) {
        char ap[256];
        snprintf(ap, sizeof(ap), "%s/audio_fifo", emu);
        g_audio_fd = open(ap, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    } else {
        g_audio_fd = open("/dev/eac", O_WRONLY | O_CLOEXEC);
    }
    g_audio_owned = true;
    snprintf(g_audio_owner, sizeof(g_audio_owner), "%s", mod_id ? mod_id : "mod");
    return g_audio_fd >= 0;
}

void modd_takeover_release_audio(const char *mod_id)
{
    if (!g_audio_owned) return;
    if (mod_id && mod_id[0] && strcmp(g_audio_owner, mod_id) != 0) return;
    if (g_audio_fd >= 0) { close(g_audio_fd); g_audio_fd = -1; }
    g_audio_owned = false;
    g_audio_owner[0] = '\0';
    broadcast_takeover(mod_id ? mod_id : "mod", "takeover.release", "audio");
}

void modd_takeover_force_release(const char *mod_id)
{
    modd_takeover_release_screen(mod_id);
    modd_takeover_release_audio(mod_id);
}

static void present_internal(void)
{
    if (!g_screen_owned || !g_fb_map || g_fb_map == MAP_FAILED) return;
    if (g_fb_is_emu || g_fb_bpp == 32) {
        uint8_t *dst = (uint8_t *)g_fb_map;
        for (int y = 0; y < TO_H; y++) {
            uint32_t *row = (uint32_t *)(dst + y * g_fb_stride);
            for (int x = 0; x < TO_W; x++) {
                uint32_t c = g_canvas[y * TO_W + x];
                row[x] = 0xFF000000U | (c & 0x00FFFFFFU);
            }
        }
    } else if (g_fb_bpp == 16) {
        uint8_t *dst = (uint8_t *)g_fb_map;
        for (int y = 0; y < TO_H; y++) {
            uint16_t *row = (uint16_t *)(dst + y * g_fb_stride);
            for (int x = 0; x < TO_W; x++) {
                uint32_t c = g_canvas[y * TO_W + x];
                uint16_t r = (uint16_t)((c >> 19) & 0x1F);
                uint16_t g = (uint16_t)((c >> 10) & 0x3F);
                uint16_t b = (uint16_t)((c >> 3)  & 0x1F);
                row[x] = (uint16_t)((r << 11) | (g << 5) | b);
            }
        }
    }
}

static const char *poll_btn_internal(int timeout_ms)
{
    if (!g_screen_owned || g_in_cnt <= 0) {
        usleep((useconds_t)(timeout_ms > 0 ? timeout_ms : 10) * 1000);
        return NULL;
    }
    struct pollfd pfds[8];
    for (int i = 0; i < g_in_cnt; i++) {
        pfds[i].fd = g_in_fds[i];
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }
    int pr = poll(pfds, (nfds_t)g_in_cnt, timeout_ms);
    if (pr > 0) {
        for (int i = 0; i < g_in_cnt; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(g_in_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == KEY_ENTER || ev.code == KEY_KPENTER) return "select";
                    if (ev.code == KEY_ESC || ev.code == KEY_BACKSPACE || ev.code == KEY_MENU) return "menu";
                    if (ev.code == KEY_DOWN || ev.code == KEY_VOLUMEUP) return "scroll_fwd";
                    if (ev.code == KEY_UP || ev.code == KEY_VOLUMEDOWN) return "scroll_back";
                    if (ev.code == KEY_LEFT || ev.code == KEY_PREVIOUSSONG) return "left";
                    if (ev.code == KEY_RIGHT || ev.code == KEY_NEXTSONG) return "right";
                    if (ev.code == KEY_SPACE || ev.code == KEY_PLAYPAUSE) return "play";
                }
            }
        }
        if (timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000);
    }
    return NULL;
}

/* =========================================================================
 * Lua Bindings — High-Level ConfigApp/MeUI Takeover UI API + Low-Level Canvas
 * ========================================================================= */
static const char *get_mod_id_from_lua(lua_State *L)
{
    lua_pushstring(L, "__nugget_mod");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const char *id = lua_islightuserdata(L, -1) ? (const char *)lua_touserdata(L, -1) : "mod";
    lua_pop(L, 1);
    return id;
}

static int l_acquire_screen(lua_State *L) { lua_pushboolean(L, modd_takeover_acquire_screen(get_mod_id_from_lua(L))); return 1; }
static int l_release_screen(lua_State *L) { modd_takeover_release_screen(get_mod_id_from_lua(L)); return 0; }
static int l_acquire_audio(lua_State *L)  { lua_pushboolean(L, modd_takeover_acquire_audio(get_mod_id_from_lua(L))); return 1; }
static int l_release_audio(lua_State *L)  { modd_takeover_release_audio(get_mod_id_from_lua(L)); return 0; }

static int l_play_tone(lua_State *L)
{
    int freq = (int)luaL_optinteger(L, 1, 880);
    int dur_ms = (int)luaL_optinteger(L, 2, 200);
    int vol = (int)luaL_optinteger(L, 3, 50);
    if (!g_audio_owned || g_audio_fd < 0) { lua_pushboolean(L, 0); return 1; }
    if (freq < 60) freq = 60; else if (freq > 8000) freq = 8000;
    if (dur_ms < 20) dur_ms = 20; else if (dur_ms > 5000) dur_ms = 5000;
    if (vol < 1) vol = 1; else if (vol > 100) vol = 100;
    int sr = 44100, total = (sr * dur_ms) / 1000, pos = 0;
    int16_t buf[512];
    double amp = (double)vol * 280.0;
    while (pos < total) {
        int n = total - pos; if (n > 256) n = 256;
        for (int i = 0; i < n; i++) {
            int16_t v = (int16_t)(sin(2.0 * 3.14159265358979 * freq * (pos + i) / sr) * amp);
            buf[i * 2] = v; buf[i * 2 + 1] = v;
        }
        (void)!write(g_audio_fd, buf, (size_t)n * 4);
        pos += n;
    }
    lua_pushboolean(L, 1);
    return 1;
}

/* ConfigApp exact MeUI header bar + background */
static int l_ui_begin(lua_State *L)
{
    const char *title = luaL_optstring(L, 1, "Module");
    const struct to_pal *pal = get_active_pal();
    for (int i = 0; i < TO_W * TO_H; i++) g_canvas[i] = pal->bg;

    /* Top MeUI header bar */
    to_fill_round_rect(8, 6, TO_W - 16, 46, 23, pal->surface);
    int tw = to_text_width(title, 22.0f);
    int pill_w = tw + 34;
    if (pill_w > 240) pill_w = 240;
    to_fill_round_rect(12, 10, pill_w, 38, 19, pal->accent);
    to_draw_text(29, 17, title, 22.0f, pal->accent_text);

    /* Right side: battery pill + clock */
    time_t now = time(NULL);
    struct tm tm_b;
    struct tm *t = localtime_r(&now, &tm_b);
    char clk[16] = "12:00";
    if (t) {
        int h = t->tm_hour % 12; if (h == 0) h = 12;
        snprintf(clk, sizeof(clk), "%d:%02d %s", h, t->tm_min, t->tm_hour >= 12 ? "PM" : "AM");
    }
    int cw = to_text_width(clk, 18.0f);
    to_draw_text(TO_W - 22 - cw, 19, clk, 18.0f, pal->text);

    char bstr[12];
    snprintf(bstr, sizeof(bstr), "%d", modd_get_battery_pct());
    int bx = TO_W - 22 - cw - 54;
    to_fill_round_rect(bx, 15, 44, 28, 14, 0xFF000000U);
    int bw = to_text_width(bstr, 16.0f);
    to_draw_text(bx + (44 - bw) / 2, 20, bstr, 16.0f, 0xFFFFFFFFU);
    return 0;
}

static int l_ui_card(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    bool sel = lua_toboolean(L, 5);
    const struct to_pal *pal = get_active_pal();
    int r = sel ? 28 : 22;
    to_fill_round_rect(x, y, w, h, r, sel ? pal->sel_bg : pal->surface);
    if (sel) to_stroke_round_rect(x, y, w, h, r, 2, pal->border_hi);
    return 0;
}

static int l_ui_list_item(lua_State *L)
{
    int row = (int)luaL_checkinteger(L, 1);
    const char *title = luaL_checkstring(L, 2);
    const char *sub   = luaL_optstring(L, 3, "");
    const char *badge = luaL_optstring(L, 4, "");
    bool sel = lua_toboolean(L, 5);
    const struct to_pal *pal = get_active_pal();

    int x = 10, w = TO_W - 20, h = 68, y = 60 + row * 74;
    int r = sel ? 34 : 18;
    to_fill_round_rect(x, y, w, h, r, sel ? pal->sel_bg : pal->surface);
    if (sel) to_stroke_round_rect(x, y, w, h, r, 2, pal->border_hi);

    int ty = sub[0] ? (y + 10) : (y + 21);
    to_draw_text(x + 20, ty, title, 23.0f, sel ? pal->sel_text : pal->text);
    if (sub[0])
        to_draw_text(x + 20, y + 39, sub, 17.5f, pal->text_muted);

    if (badge[0]) {
        int bw = to_text_width(badge, 18.0f) + 26;
        to_fill_round_rect(x + w - 16 - bw, y + 16, bw, 36, 18, pal->accent);
        to_draw_text(x + w - 16 - bw + 13, y + 23, badge, 18.0f, pal->accent_text);
    }
    return 0;
}

static int l_ui_button(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    const char *lbl = luaL_checkstring(L, 5);
    bool sel = lua_toboolean(L, 6);
    const struct to_pal *pal = get_active_pal();
    int r = h / 2;
    to_fill_round_rect(x, y, w, h, r, sel ? pal->accent : pal->surface_hi);
    if (sel) to_stroke_round_rect(x, y, w, h, r, 2, pal->border_hi);
    int tw = to_text_width(lbl, 20.0f);
    to_draw_text(x + (w - tw) / 2, y + (h - 20) / 2, lbl, 20.0f, sel ? pal->accent_text : pal->text);
    return 0;
}

static int l_ui_dialog(lua_State *L)
{
    const char *title = luaL_checkstring(L, 1);
    const char *body  = luaL_optstring(L, 2, "");
    const char *btn   = luaL_optstring(L, 3, "OK");
    int timeout_s     = (int)luaL_optinteger(L, 4, 8);
    const struct to_pal *pal = get_active_pal();

    /* Draw full ConfigApp-styled modal dialog */
    for (int i = 0; i < TO_W * TO_H; i++) g_canvas[i] = pal->bg;
    to_fill_round_rect(24, 52, TO_W - 48, 256, 32, pal->surface);
    to_stroke_round_rect(24, 52, TO_W - 48, 256, 32, 2, pal->border_hi);

    to_draw_text(48, 78, title, 26.0f, pal->text);
    if (body[0]) to_draw_text(48, 128, body, 20.0f, pal->text_dim);

    int bw = to_text_width(btn, 21.0f) + 56;
    if (bw < 150) bw = 150;
    int bx = (TO_W - bw) / 2;
    to_fill_round_rect(bx, 224, bw, 52, 26, pal->accent);
    to_stroke_round_rect(bx, 224, bw, 52, 26, 2, pal->border_hi);
    int tw = to_text_width(btn, 21.0f);
    to_draw_text(bx + (bw - tw) / 2, 239, btn, 21.0f, pal->accent_text);
    present_internal();

    int ticks = timeout_s * 10;
    const char *pressed = NULL;
    for (int i = 0; i < ticks; i++) {
        pressed = poll_btn_internal(100);
        if (pressed) break;
    }
    if (pressed) lua_pushstring(L, pressed);
    else lua_pushnil(L);
    return 1;
}

static int l_ui_clear(lua_State *L)
{
    uint32_t col = (uint32_t)luaL_optinteger(L, 1, get_active_pal()->bg);
    for (int i = 0; i < TO_W * TO_H; i++) g_canvas[i] = col;
    return 0;
}

static int l_ui_rect(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1), y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3), h = (int)luaL_checkinteger(L, 4);
    uint32_t col = (uint32_t)luaL_checkinteger(L, 5);
    to_fill_round_rect(x, y, w, h, 0, col);
    return 0;
}

static int l_ui_round_rect(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1), y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3), h = (int)luaL_checkinteger(L, 4);
    int r = (int)luaL_checkinteger(L, 5);
    uint32_t col = (uint32_t)luaL_checkinteger(L, 6);
    to_fill_round_rect(x, y, w, h, r, col);
    return 0;
}

static int l_ui_text(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1), y = (int)luaL_checkinteger(L, 2);
    const char *s = luaL_checkstring(L, 3);
    float sz = (float)luaL_optnumber(L, 4, 22.0);
    if (sz < 10.0f) sz *= 8.0f; /* Backwards compat for small scale numbers */
    uint32_t col = (uint32_t)luaL_optinteger(L, 5, get_active_pal()->text);
    to_draw_text(x, y, s, sz, col);
    return 0;
}

static int l_ui_present(lua_State *L)
{
    present_internal();
    lua_pushboolean(L, g_screen_owned ? 1 : 0);
    return 1;
}

static int l_ui_poll_button(lua_State *L)
{
    const char *b = poll_btn_internal((int)luaL_optinteger(L, 1, 50));
    if (b) lua_pushstring(L, b);
    else lua_pushnil(L);
    return 1;
}

void modd_register_takeover_lua(lua_State *L)
{
    static const luaL_Reg funcs[] = {
        { "acquire_screen", l_acquire_screen },
        { "release_screen", l_release_screen },
        { "acquire_audio",  l_acquire_audio  },
        { "release_audio",  l_release_audio  },
        { "play_tone",      l_play_tone      },
        { "ui_begin",       l_ui_begin       },
        { "ui_card",        l_ui_card        },
        { "ui_list_item",   l_ui_list_item   },
        { "ui_button",      l_ui_button      },
        { "ui_dialog",      l_ui_dialog      },
        { "ui_clear",       l_ui_clear       },
        { "ui_rect",        l_ui_rect        },
        { "ui_round_rect",  l_ui_round_rect  },
        { "ui_text",        l_ui_text        },
        { "ui_present",     l_ui_present     },
        { "ui_poll_button", l_ui_poll_button },
        { NULL, NULL }
    };
    luaL_setfuncs(L, funcs, 0);
}
