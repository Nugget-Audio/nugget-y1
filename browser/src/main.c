#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "innilib.h"
#include "ui_gfx.h"
#include "hangul_ime.h"
#include "wpe_host.h"
#include "wpe_backend_y1.h"

/* =========================================================================
 * System Preferences & Korean i18n (reads ConfigApp settings.conf)
 * ========================================================================= */
#define SYSTEM_CONF_PATH     "/mnt/sdcard/.system/configapp/settings.conf"
#define SYSTEM_CONF_FALLBACK "/.system/configapp/settings.conf"

static int  g_lang = 0;       /* 0 = English, 1 = Korean */
static bool g_time_24h = false;

#define TR(en, ko) ((g_lang == 1) ? (ko) : (en))

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void format_sys_clock(char *buf, size_t len)
{
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);
    if (!tm_now) {
        snprintf(buf, len, "--:--");
        return;
    }
    if (g_time_24h) {
        snprintf(buf, len, "%02d:%02d", tm_now->tm_hour, tm_now->tm_min);
        return;
    }
    int h12 = tm_now->tm_hour % 12;
    if (h12 == 0) h12 = 12;
    bool is_pm = (tm_now->tm_hour >= 12);
    if (g_lang == 1)
        snprintf(buf, len, "%s %d:%02d", is_pm ? "오후" : "오전", h12, tm_now->tm_min);
    else
        snprintf(buf, len, "%d:%02d %s", h12, tm_now->tm_min, is_pm ? "PM" : "AM");
}

/* =========================================================================
 * UI Modes & Scrollable Browser Menu Focus Items
 * ========================================================================= */
enum ui_mode {
    MODE_PAGE = 0,
    MODE_MENU,
    MODE_URL_KB,
    MODE_HISTORY,
    MODE_SETTINGS,
    MODE_WIFI,
    MODE_BT,
    MODE_PERMS,
    MODE_A11Y
};

enum osk_purpose {
    OSK_URL = 0,
    OSK_WIFI_PSK,
    OSK_WEB_INPUT,
    OSK_HOMEPAGE
};

/*
 * Menu focus order:
 *   0..5                       : Top 6 icon buttons
 *   6                          : Current Page card
 *   7                          : Search or URL pill
 *   8                          : Add Current Page to Favorites
 *   9 .. 9+g_bookmark_count-1  : Favorites list
 *   9 + g_bookmark_count       : History button (at bottom of menu)
 */
enum menu_fixed_idx {
    MITEM_BACK = 0,
    MITEM_FORWARD,
    MITEM_RELOAD,
    MITEM_HOME,
    MITEM_PRIVATE,
    MITEM_SETTINGS,
    MITEM_PAGE_CARD,
    MITEM_SEARCH_PILL,
    MITEM_ADD_FAV,
    MITEM_FAV_BASE
};

static const char *k_action_icons[6] = {
    "arrow-left",
    "arrow-right",
    "refresh-cw",
    "house",
    "hat-glasses",
    "settings"
};

/* =========================================================================
 * Toast Notification (MeUI pill style)
 * ========================================================================= */
static char     g_toast_msg[96] = "";
static uint64_t g_toast_until = 0;

static void show_toast(const char *msg, uint32_t ms)
{
    snprintf(g_toast_msg, sizeof(g_toast_msg), "%.*s", (int)sizeof(g_toast_msg) - 1, msg);
    g_toast_until = now_ms() + ms;
}

/* =========================================================================
 * Favorites & History Persistence
 * ========================================================================= */
#define MAX_BOOKMARKS  32
#define MAX_HISTORY    64
#define BOOKMARKS_PATH "/mnt/sdcard/.applet/browser/bookmarks.txt"
#define HISTORY_PATH   "/mnt/sdcard/.applet/browser/history.txt"
#define BROWSER_CONF_PATH "/mnt/sdcard/.applet/browser/browser.conf"
#define DEFAULT_HOME_URL  "https://lite.duckduckgo.com/lite/"

enum search_engine_id {
    SE_GOOGLE = 0,
    SE_DDG_LITE,
    SE_DDG,
    SE_BING,
    SE_NAVER,
    SE_COUNT
};

static const char *const k_se_names_en[SE_COUNT] = {
    "Google", "DuckDuckGo Lite", "DuckDuckGo", "Bing", "Naver"
};
static const char *const k_se_names_ko[SE_COUNT] = {
    "Google", "DuckDuckGo Lite", "DuckDuckGo", "Bing", "네이버"
};
static const char *const k_se_urls[SE_COUNT] = {
    "https://www.google.com/search?q=",
    "https://lite.duckduckgo.com/lite/?q=",
    "https://duckduckgo.com/?q=",
    "https://www.bing.com/search?q=",
    "https://m.search.naver.com/search.naver?query="
};

static int  g_search_engine = SE_DDG_LITE;
static char g_home_url[256] = DEFAULT_HOME_URL;
static char g_last_url[512] = "";
static int  g_saved_zoom_pct = 100;

struct page_entry {
    char title[64];
    char url[256];
};

static struct page_entry g_bookmarks[MAX_BOOKMARKS];
static int g_bookmark_count = 0;

static struct page_entry g_history[MAX_HISTORY];
static int g_history_count = 0;
static int g_history_sel = 0;

static void browser_data_path(char *buf, size_t sz, const char *filename)
{
    const char *emu_sd = getenv("Y1_EMU_SDCARD");
    const char *sd_root = (emu_sd && emu_sd[0]) ? emu_sd : "/mnt/sdcard";
    snprintf(buf, sz, "%s/.applet/browser/%s", sd_root, filename);
}

static void bookmarks_save(void)
{
    char path[256];
    browser_data_path(path, sizeof(path), "bookmarks.txt");
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < g_bookmark_count; i++)
        fprintf(f, "%s|%s\n", g_bookmarks[i].title, g_bookmarks[i].url);
    fclose(f);
}

static void bookmarks_load(void)
{
    g_bookmark_count = 0;
    char path[256];
    browser_data_path(path, sizeof(path), "bookmarks.txt");
    FILE *f = fopen(path, "r");
    if (f) {
        char line[384];
        while (g_bookmark_count < MAX_BOOKMARKS && fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            char *sep = strchr(line, '|');
            if (!sep) continue;
            *sep = '\0';
            snprintf(g_bookmarks[g_bookmark_count].title, sizeof(g_bookmarks[0].title),
                     "%.*s", (int)sizeof(g_bookmarks[0].title) - 1, line);
            snprintf(g_bookmarks[g_bookmark_count].url, sizeof(g_bookmarks[0].url),
                     "%.*s", (int)sizeof(g_bookmarks[0].url) - 1, sep + 1);
            g_bookmark_count++;
        }
        fclose(f);
    }

    if (g_bookmark_count == 0) {
        static const struct page_entry defaults[] = {
            { "NAVER", "https://naver.com" },
            { "YouTube", "https://youtube.com" },
            { "YouTube Music", "https://music.youtube.com" },
            { "나무위키", "https://namu.wiki/w/%EB%82%98%EB%AC%B4%EC%9C%84%ED%82%A4:%EB%8C%80%EB%AC%B8" },
            { "디시인사이드", "https://www.dcinside.com" },
            { "Nugget for Y1", "https://nugget-audio.github.io/y1" },
            { "Google", "https://www.google.com/" },
            { "DuckDuckGo Lite", "https://lite.duckduckgo.com/lite/" },
            { "Wikipedia", "https://en.m.wikipedia.org/" },
        };
        int n = (int)(sizeof(defaults) / sizeof(defaults[0]));
        for (int i = 0; i < n && i < MAX_BOOKMARKS; i++)
            g_bookmarks[g_bookmark_count++] = defaults[i];
    }
}

static void bookmarks_add_current(void)
{
    const struct y1_browser_state *st = y1_wpe_host_get_state();
    for (int i = 0; i < g_bookmark_count; i++) {
        if (strcmp(g_bookmarks[i].url, st->url) == 0) {
            show_toast(TR("Already in Favorites", "이미 즐겨찾기에 있습니다"), 1400);
            return;
        }
    }
    if (g_bookmark_count >= MAX_BOOKMARKS) {
        show_toast(TR("Favorites full", "즐겨찾기가 가득 찼습니다"), 1400);
        return;
    }
    const char *title = st->title[0] ? st->title : st->url;
    snprintf(g_bookmarks[g_bookmark_count].title, sizeof(g_bookmarks[0].title),
             "%.*s", (int)sizeof(g_bookmarks[0].title) - 1, title);
    snprintf(g_bookmarks[g_bookmark_count].url, sizeof(g_bookmarks[0].url),
             "%.*s", (int)sizeof(g_bookmarks[0].url) - 1, st->url);
    g_bookmark_count++;
    bookmarks_save();
    show_toast(TR("Added to Favorites", "즐겨찾기에 추가됨"), 1400);
}

static void bookmarks_remove(int idx)
{
    if (idx < 0 || idx >= g_bookmark_count)
        return;
    for (int i = idx; i < g_bookmark_count - 1; i++)
        g_bookmarks[i] = g_bookmarks[i + 1];
    g_bookmark_count--;
    bookmarks_save();
    show_toast(TR("Removed from Favorites", "즐겨찾기에서 삭제됨"), 1400);
}

static void history_save(void)
{
    char path[256];
    browser_data_path(path, sizeof(path), "history.txt");
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < g_history_count; i++)
        fprintf(f, "%s|%s\n", g_history[i].title, g_history[i].url);
    fclose(f);
}

static void history_load(void)
{
    g_history_count = 0;
    char path[256];
    browser_data_path(path, sizeof(path), "history.txt");
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[384];
    while (g_history_count < MAX_HISTORY && fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        char *sep = strchr(line, '|');
        if (!sep) continue;
        *sep = '\0';
        snprintf(g_history[g_history_count].title, sizeof(g_history[0].title),
                 "%.*s", (int)sizeof(g_history[0].title) - 1, line);
        snprintf(g_history[g_history_count].url, sizeof(g_history[0].url),
                 "%.*s", (int)sizeof(g_history[0].url) - 1, sep + 1);
        g_history_count++;
    }
    fclose(f);
}

static bool g_private_mode = false;

static void browser_conf_save(void);

static void history_record(const char *title, const char *url)
{
    if (g_private_mode || !url || !url[0] || strncmp(url, "about:", 6) == 0 || strncmp(url, "data:", 5) == 0)
        return;
    snprintf(g_last_url, sizeof(g_last_url), "%.*s", (int)sizeof(g_last_url) - 1, url);
    browser_conf_save();
    /* Deduplicate if same URL already at top */
    if (g_history_count > 0 && strcmp(g_history[0].url, url) == 0)
        return;
    int shift = (g_history_count < MAX_HISTORY) ? g_history_count : (MAX_HISTORY - 1);
    for (int i = shift; i > 0; i--)
        g_history[i] = g_history[i - 1];
    snprintf(g_history[0].title, sizeof(g_history[0].title),
             "%.*s", (int)sizeof(g_history[0].title) - 1, (title && title[0]) ? title : url);
    snprintf(g_history[0].url, sizeof(g_history[0].url),
             "%.*s", (int)sizeof(g_history[0].url) - 1, url);
    if (g_history_count < MAX_HISTORY)
        g_history_count++;
    history_save();
}

static void history_remove(int idx)
{
    if (idx < 0 || idx >= g_history_count)
        return;
    for (int i = idx; i < g_history_count - 1; i++)
        g_history[i] = g_history[i + 1];
    g_history_count--;
    history_save();
    show_toast(TR("Removed from History", "방문 기록에서 삭제됨"), 1200);
}

static void history_clear(void)
{
    g_history_count = 0;
    history_save();
    show_toast(TR("History cleared", "방문 기록을 모두 지웠습니다"), 1400);
}

static const char *strip_scheme(const char *url)
{
    if (!url) return "";
    if (strncmp(url, "https://", 8) == 0) return url + 8;
    if (strncmp(url, "http://", 7) == 0) return url + 7;
    return url;
}

/* =========================================================================
 * Audio Output (0-100%, exact MeUI mapping), Brightness, Theme, Perms, A11y
 * ========================================================================= */
static int  g_audio_vol = 70;  /* 0..100 % */
static int  g_brightness = 70; /* 10..100 % */
static bool g_dark_mode = false;
static bool g_power_save = false; /* false = Auto Boost (1.3 GHz) & Auto Power Save; true = Force Power Save */

static struct y1_browser_perms g_perms = {
    .allow_js = true,
    .allow_popups = false,
    .allow_geolocation = false,
    .allow_media = false,
    .allow_notifications = false
};

static struct y1_browser_a11y g_a11y = {
    .min_font_size = 0,
    .high_contrast = false,
    .force_dark_pages = false,
    .spatial_nav = true
};

/* Dynamic CPU Governor (Auto Boost up to 1.3 GHz -> Balanced -> 390 MHz Power Save) */
static int      g_cur_cpu_mode = -1;
static int      g_cur_dual_core = -1;
static uint64_t g_last_load_ms = 0;

static void update_browser_cpu_governor(uint64_t t, bool active_now)
{
    if (active_now)
        g_last_load_ms = t;

    int target_mode;
    int target_dual;
    if (g_power_save) {
        target_mode = INNI_CPU_MODE_POWERSAVE;
        target_dual = 0;
    } else if (active_now || (t >= g_last_load_ms && (t - g_last_load_ms) < 1800ULL)) {
        target_mode = INNI_CPU_MODE_TURBO; /* 1.3 GHz max boost */
        target_dual = 1;
    } else if (t >= g_last_load_ms && (t - g_last_load_ms) < 3800ULL) {
        target_mode = INNI_CPU_MODE_BALANCED; /* 1001 MHz cooldown */
        target_dual = 1;
    } else {
        target_mode = INNI_CPU_MODE_POWERSAVE; /* 390 MHz idle power save */
        target_dual = 0;
    }

    if (target_dual != g_cur_dual_core) {
        g_cur_dual_core = target_dual;
        inni_cpu_set_dual_core(target_dual != 0);
    }
    if (target_mode != g_cur_cpu_mode) {
        g_cur_cpu_mode = target_mode;
        inni_cpu_set_mode(target_mode);
    }
}

static void browser_conf_save(void)
{
    char path[256];
    browser_data_path(path, sizeof(path), "browser.conf");
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "search_engine=%d\n", g_search_engine);
    fprintf(f, "home_url=%s\n", g_home_url);
    fprintf(f, "last_url=%s\n", g_last_url);
    fprintf(f, "audio_vol=%d\n", g_audio_vol);
    fprintf(f, "brightness=%d\n", g_brightness);
    fprintf(f, "zoom_pct=%d\n", g_saved_zoom_pct);
    fprintf(f, "dark_mode=%d\n", g_dark_mode ? 1 : 0);
    fprintf(f, "power_save=%d\n", g_power_save ? 1 : 0);
    fprintf(f, "min_font_size=%d\n", g_a11y.min_font_size);
    fprintf(f, "high_contrast=%d\n", g_a11y.high_contrast ? 1 : 0);
    fprintf(f, "force_dark_pages=%d\n", g_a11y.force_dark_pages ? 1 : 0);
    fprintf(f, "spatial_nav=%d\n", g_a11y.spatial_nav ? 1 : 0);
    fprintf(f, "allow_js=%d\n", g_perms.allow_js ? 1 : 0);
    fprintf(f, "allow_popups=%d\n", g_perms.allow_popups ? 1 : 0);
    fprintf(f, "allow_geolocation=%d\n", g_perms.allow_geolocation ? 1 : 0);
    fprintf(f, "allow_media=%d\n", g_perms.allow_media ? 1 : 0);
    fprintf(f, "allow_notifications=%d\n", g_perms.allow_notifications ? 1 : 0);
    fclose(f);
}

static void browser_conf_load(void)
{
    char path[256];
    browser_data_path(path, sizeof(path), "browser.conf");
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        int val = 0;
        if (sscanf(line, "search_engine=%d", &val) == 1 && val >= 0 && val < SE_COUNT)
            g_search_engine = val;
        else if (strncmp(line, "home_url=", 9) == 0 && line[9])
            snprintf(g_home_url, sizeof(g_home_url), "%.*s", (int)sizeof(g_home_url) - 1, line + 9);
        else if (strncmp(line, "last_url=", 9) == 0 && line[9])
            snprintf(g_last_url, sizeof(g_last_url), "%.*s", (int)sizeof(g_last_url) - 1, line + 9);
        else if (sscanf(line, "audio_vol=%d", &val) == 1 && val >= 0 && val <= 100)
            g_audio_vol = val;
        else if (sscanf(line, "brightness=%d", &val) == 1 && val >= 1 && val <= 100)
            g_brightness = val;
        else if (sscanf(line, "zoom_pct=%d", &val) == 1 && val >= 50 && val <= 150)
            g_saved_zoom_pct = val;
        else if (sscanf(line, "dark_mode=%d", &val) == 1)
            g_dark_mode = (val != 0);
        else if (sscanf(line, "power_save=%d", &val) == 1)
            g_power_save = (val != 0);
        else if (sscanf(line, "min_font_size=%d", &val) == 1 && val >= 0 && val <= 24)
            g_a11y.min_font_size = val;
        else if (sscanf(line, "high_contrast=%d", &val) == 1)
            g_a11y.high_contrast = (val != 0);
        else if (sscanf(line, "force_dark_pages=%d", &val) == 1)
            g_a11y.force_dark_pages = (val != 0);
        else if (sscanf(line, "spatial_nav=%d", &val) == 1)
            g_a11y.spatial_nav = (val != 0);
        else if (sscanf(line, "allow_js=%d", &val) == 1)
            g_perms.allow_js = (val != 0);
        else if (sscanf(line, "allow_popups=%d", &val) == 1)
            g_perms.allow_popups = (val != 0);
        else if (sscanf(line, "allow_geolocation=%d", &val) == 1)
            g_perms.allow_geolocation = (val != 0);
        else if (sscanf(line, "allow_media=%d", &val) == 1)
            g_perms.allow_media = (val != 0);
        else if (sscanf(line, "allow_notifications=%d", &val) == 1)
            g_perms.allow_notifications = (val != 0);
    }
    fclose(f);
}

static void load_system_conf(void)
{
    FILE *f = fopen(SYSTEM_CONF_PATH, "r");
    if (!f) f = fopen(SYSTEM_CONF_FALLBACK, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int val = 0;
        if (sscanf(line, "lang=%d", &val) == 1) g_lang = (val == 1) ? 1 : 0;
        else if (sscanf(line, "dark_mode=%d", &val) == 1) g_dark_mode = (val != 0);
        else if (sscanf(line, "brightness_pct=%d", &val) == 1 && val >= 1 && val <= 100) g_brightness = val;
        else if (sscanf(line, "time_24h=%d", &val) == 1 || sscanf(line, "clock_24h=%d", &val) == 1) g_time_24h = (val != 0);
    }
    fclose(f);
}

static void apply_brightness(int pct)
{
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    g_brightness = pct;
    inni_backlight_set_percent(g_brightness);
}

static int volume_pct_to_cb(int vol_pct)
{
    if (vol_pct <= 0) return -740;
    if (vol_pct >= 100) return 60;
    return -740 + (vol_pct * 800) / 100;
}

static int volume_pct_to_hp_idx(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    int vol_cb = volume_pct_to_cb(vol_pct);
    if (vol_cb >= 40) return 7;
    if (vol_cb > 0)   return 6;
    int idx = ((vol_cb + 740) * 5) / 740;
    if (idx < 0) idx = 0;
    if (idx > 5) idx = 5;
    return idx;
}

static void apply_audio_volume(int vol_pct)
{
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    g_audio_vol = vol_pct;
    int gain = volume_pct_to_hp_idx(vol_pct);
    inni_audio_set_hp_analog_gain(gain, gain);
    inni_audio_set_fm_volume_cb(volume_pct_to_cb(vol_pct));
    if (inni_bt_is_connected()) {
        uint8_t avrcp_vol = (uint8_t)((vol_pct * 127) / 100);
        inni_bt_set_absolute_volume(avrcp_vol);
    }
}

static void apply_theme(bool dark)
{
    g_dark_mode = dark;
    gfx_set_dark_mode(g_dark_mode);
    y1_wpe_host_set_dark_theme(g_dark_mode);
}

/* =========================================================================
 * Thread-Safe Bluetooth HID Mouse + Full Keyboard Queue & Software Cursor
 * ========================================================================= */
#define HID_Q_SIZE 64
struct hid_pkt {
    uint8_t data[16];
    uint8_t len;
};
static pthread_mutex_t g_hid_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct hid_pkt  g_hid_q[HID_Q_SIZE];
static int             g_hid_q_head = 0;
static int             g_hid_q_tail = 0;

static int      g_mouse_x = UI_W / 2;
static int      g_mouse_y = UI_H / 2;
static uint8_t  g_mouse_buttons = 0;
static bool     g_mouse_visible = false;
static uint64_t g_mouse_last_ms = 0;
static uint8_t  g_hid_prev_keys[6] = { 0 };

static void on_ble_hid_notify(const uint8_t bdaddr[6], uint16_t handle,
                              const uint8_t *data, size_t len)
{
    (void)bdaddr;
    (void)handle;
    if (!data || len < 3) return;
    pthread_mutex_lock(&g_hid_mtx);
    int next = (g_hid_q_head + 1) % HID_Q_SIZE;
    if (next != g_hid_q_tail) {
        size_t clen = (len > sizeof(g_hid_q[0].data)) ? sizeof(g_hid_q[0].data) : len;
        memcpy(g_hid_q[g_hid_q_head].data, data, clen);
        g_hid_q[g_hid_q_head].len = (uint8_t)clen;
        g_hid_q_head = next;
    }
    pthread_mutex_unlock(&g_hid_mtx);
}

static void draw_mouse_cursor(int x, int y)
{
    static const char *const k_cur[14] = {
        "X           ",
        "XX          ",
        "X.X         ",
        "X..X        ",
        "X...X       ",
        "X....X      ",
        "X.....X     ",
        "X......X    ",
        "X.......X   ",
        "X....XXXX   ",
        "X..X.X      ",
        "X.X X.X     ",
        "XX  X.X     ",
        "X    XX     "
    };
    for (int r = 0; r < 14; r++) {
        for (int c = 0; c < 12; c++) {
            char ch = k_cur[r][c];
            if (ch == ' ') continue;
            int px = x + c, py = y + r;
            if (px >= 0 && px < UI_W && py >= 20 && py < UI_H)
                gfx_fill_rect(px, py, 1, 1, (ch == 'X') ? 0xFF000000u : 0xFFFFFFFFu);
        }
    }
}

static uint32_t hid_keycode_to_ascii(uint8_t kc, bool shift)
{
    if (kc >= 0x04 && kc <= 0x1D)
        return (uint32_t)((shift ? 'A' : 'a') + (kc - 0x04));
    if (kc >= 0x1E && kc <= 0x27) {
        static const char *lo = "1234567890";
        static const char *hi = "!@#$%^&*()";
        return (uint32_t)(shift ? hi[kc - 0x1E] : lo[kc - 0x1E]);
    }
    switch (kc) {
    case 0x2C: return ' ';
    case 0x2D: return shift ? '_' : '-';
    case 0x2E: return shift ? '+' : '=';
    case 0x2F: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
    }
}

/* =========================================================================
 * MeUI On-Screen Keyboard (exact ConfigApp/MeUI component)
 * ========================================================================= */
static enum ui_mode     g_mode = MODE_PAGE;
static enum osk_purpose g_osk_purpose = OSK_URL;
static char g_osk_target_ssid[64] = "";
static char g_osk_buf[256] = "";
static int  g_osk_len = 0;
static int  g_osk_cursor = 0;
static int  g_osk_lang = INNI_KBD_LANG_ID_EN;
static int  g_osk_page = 0;
static int  g_osk_shift = 0;
static int  g_osk_row = 0;
static int  g_osk_col = 0;
static struct hangul_ime g_osk_ime = { -1, -1, -1, 0 };

static void open_osk(enum osk_purpose purpose, const char *initial, const char *ssid)
{
    g_osk_purpose = purpose;
    snprintf(g_osk_target_ssid, sizeof(g_osk_target_ssid), "%.*s",
             (int)sizeof(g_osk_target_ssid) - 1, ssid ? ssid : "");
    snprintf(g_osk_buf, sizeof(g_osk_buf), "%.*s",
             (int)sizeof(g_osk_buf) - 1, initial ? initial : "");
    g_osk_len = (int)strlen(g_osk_buf);
    g_osk_cursor = g_osk_len;
    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    g_osk_lang = inni_kbd_first_enabled_lang(kcfg.enabled_langs_mask);
    g_osk_page = 0;
    g_osk_shift = 0;
    g_osk_row = 0;
    g_osk_col = 0;
    hime_reset(&g_osk_ime);
}

static void on_web_text_input_detected(const char *current_value)
{
    if (g_mode != MODE_PAGE)
        return;
    open_osk(OSK_WEB_INPUT, current_value ? current_value : "", NULL);
    g_mode = MODE_URL_KB;
}

static void url_encode_query(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 4 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[j++] = (char)c;
        } else if (c == ' ') {
            dst[j++] = '+';
        } else {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0xF];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

static void normalize_url_or_search(const char *input, bool allow_search, char *out, size_t out_sz)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%.*s", (int)sizeof(tmp) - 1, input ? input : "");
    char *s = tmp;
    while (*s == ' ' || *s == '\t') s++;
    size_t slen = strlen(s);
    while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t')) s[--slen] = '\0';
    if (slen == 0) {
        out[0] = '\0';
        return;
    }

    if (strncmp(s, "http://", 7) == 0 || strncmp(s, "https://", 8) == 0 ||
        strncmp(s, "about:", 6) == 0 || strncmp(s, "data:", 5) == 0) {
        snprintf(out, out_sz, "%s", s);
    } else if (strchr(s, ' ') == NULL &&
               (strncmp(s, "localhost", 9) == 0 || strncmp(s, "127.", 4) == 0 ||
                strncmp(s, "192.168.", 8) == 0 || strncmp(s, "10.", 3) == 0)) {
        snprintf(out, out_sz, "http://%s", s);
    } else if (!allow_search || (strchr(s, ' ') == NULL && strchr(s, '.') != NULL)) {
        snprintf(out, out_sz, "https://%s", s);
    } else {
        char enc[384];
        url_encode_query(s, enc, sizeof(enc));
        int se = (g_search_engine >= 0 && g_search_engine < SE_COUNT) ? g_search_engine : SE_GOOGLE;
        snprintf(out, out_sz, "%s%s", k_se_urls[se], enc);
    }
}

static void submit_osk(void)
{
    hime_commit(&g_osk_ime, g_osk_buf);
    g_osk_len = (int)strlen(g_osk_buf);

    if (g_osk_purpose == OSK_WIFI_PSK) {
        inni_wifi_connect(g_osk_target_ssid, g_osk_buf);
        show_toast(TR("Connecting to Wi-Fi...", "Wi-Fi 연결 중..."), 1800);
        return;
    }
    if (g_osk_purpose == OSK_WEB_INPUT) {
        y1_wpe_host_commit_text_input(g_osk_buf, true);
        return;
    }
    if (g_osk_purpose == OSK_HOMEPAGE) {
        if (g_osk_len > 0) {
            char norm[256];
            normalize_url_or_search(g_osk_buf, false, norm, sizeof(norm));
            if (norm[0]) {
                snprintf(g_home_url, sizeof(g_home_url), "%s", norm);
                browser_conf_save();
                show_toast(TR("Home page updated", "홈페이지가 변경되었습니다"), 1400);
            }
        }
        return;
    }
    if (g_osk_len == 0)
        return;

    char final_url[512];
    normalize_url_or_search(g_osk_buf, true, final_url, sizeof(final_url));
    if (final_url[0])
        y1_wpe_host_load_url(final_url);
}

static void br_osk_draw_key(int x, int y, int w, int h, bool sel,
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

static int br_osk_row_len(int row)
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

static void br_osk_draw_wrapped_text(int tx, int y0, int line0_w, int full_w,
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
        int ls = pos, le = pos, cur_w = 0;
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
        if (le == ls) {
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
        if (cursor <= line_end[i]) { cur_line = i; break; }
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

static void render_meui_osk(void)
{
    gfx_set_text_shadow(false);
    gfx_fill_rect(0, 0, UI_W, UI_H, COL_BG);

    char clk[24];
    time_t now = (time_t)inni_rtc_get_time();
    struct tm *tm = localtime(&now);
    if (tm) {
        int h12 = tm->tm_hour % 12; if (h12 == 0) h12 = 12;
        snprintf(clk, sizeof(clk), "%d:%02d %s", h12, tm->tm_min, tm->tm_hour >= 12 ? "PM" : "AM");
    } else {
        snprintf(clk, sizeof(clk), "--:--");
    }
    int cw = gfx_text_width(clk, 22.0f, UI_FONT_SEMIBOLD);
    int pill_w = 14 + 58 + 10 + cw + 14;
    int px = UI_W - 8 - pill_w;

    const char *placeholder = (g_osk_purpose == OSK_WIFI_PSK) ? TR("Password...", "비밀번호...")
                            : (g_osk_purpose == OSK_WEB_INPUT) ? TR("Type text...", "텍스트 입력...")
                            : TR("Search or URL...", "검색어 또는 URL...");
    br_osk_draw_wrapped_text(24, 20, px - 38, UI_W - 48, g_osk_buf, g_osk_len, g_osk_cursor, placeholder);

    gfx_fill_round_rect(px, 6, pill_w, 48, 24, COL_SURFACE);
    gfx_draw_battery_icon(px + 14, 14, inni_battery_percent(), inni_battery_is_charging(), 0);
    gfx_draw_text(px + 82, 17, clk, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int sy = 128;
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
        br_osk_draw_key(x0 + c * (kw + gap), y0, kw, kh, (g_osk_row == 0 && g_osk_col == c), r0[c], NULL, COL_TEXT);

    int n1 = 0;
    const char *const *r1 = inni_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 1, &n1);
    int x1 = (UI_W - (n1 * kw + (n1 - 1) * gap)) / 2;
    int y1 = y0 + kh + 10;
    for (int c = 0; c < n1; c++)
        br_osk_draw_key(x1 + c * (kw + gap), y1, kw, kh, (g_osk_row == 1 && g_osk_col == c), r1[c], NULL, COL_TEXT);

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
        br_osk_draw_key(cx, y2, kw, kh, (g_osk_row == 2 && g_osk_col == c + 1), r2[c], NULL, COL_TEXT);
        cx += kw + gap;
    }
    br_osk_draw_key(x0 + (n0 * kw + (n0 - 1) * gap) - 50, y2, 50, kh, (g_osk_row == 2 && g_osk_col == n2 + 1), NULL, "delete", COL_TEXT);

    int y3 = y2 + kh + 10;
    int x3 = 20;
    const char *mode_lbl = (g_osk_page == 1) ? inni_kbd_lang_short(g_osk_lang) : "123";
    if (has_globe) {
        int r3_w[6]          = { 42, 50, 30, 30, 177, 81 };
        const char *r3_ic[6] = { "globe", NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[6] = { NULL, mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 6; c++) {
            br_osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    } else {
        int r3_w[5]          = { 50, 30, 30, 225, 81 };
        const char *r3_ic[5] = { NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[5] = { mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 5; c++) {
            br_osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    }
}

/* =========================================================================
 * MeUI Reusable Primitives & Exact MeUI Animations (cubic ease-out)
 * ========================================================================= */
#define MAX_ITEM_PILLS 24
struct item_pill_anim {
    int      scope;
    int      idx;
    float    cur;
    float    start;
    float    target;
    uint64_t start_ms;
    bool     active;
    bool     valid;
};
static struct item_pill_anim g_item_pills[MAX_ITEM_PILLS];
static int g_item_pill_next = 0;

static float item_pill_get(int scope, int idx, bool sel, uint64_t tnow)
{
    float want = sel ? 1.0f : 0.0f;
    struct item_pill_anim *a = NULL;
    for (int i = 0; i < MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].scope == scope && g_item_pills[i].idx == idx) {
            a = &g_item_pills[i];
            break;
        }
    }
    if (!a) {
        a = &g_item_pills[g_item_pill_next];
        g_item_pill_next = (g_item_pill_next + 1) % MAX_ITEM_PILLS;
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

static bool item_pill_update_all(uint64_t tnow)
{
    bool any = false;
    for (int i = 0; i < MAX_ITEM_PILLS; i++) {
        struct item_pill_anim *a = &g_item_pills[i];
        if (!a->valid || !a->active) continue;
        uint64_t el = (tnow >= a->start_ms) ? (tnow - a->start_ms) : 0;
        if (el >= 400) {
            a->cur = a->target;
            a->active = false;
            any = true;
        } else {
            float t = (float)el / 400.0f;
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv; /* MeUI 0.4s cubic ease-out */
            a->cur = a->start + (a->target - a->start) * ease;
            any = true;
        }
    }
    return any;
}

#define MAX_SW_ANIMS 16
struct switch_anim {
    int      scope;
    int      idx;
    float    cur;
    float    start;
    float    target;
    uint64_t start_ms;
    bool     active;
    bool     valid;
};
static struct switch_anim g_sw_anims[MAX_SW_ANIMS];
static int g_sw_anim_next = 0;

static float sw_anim_get(int scope, int idx, bool on, uint64_t tnow)
{
    float want = on ? 1.0f : 0.0f;
    struct switch_anim *sw = NULL;
    for (int i = 0; i < MAX_SW_ANIMS; i++) {
        if (g_sw_anims[i].valid && g_sw_anims[i].scope == scope && g_sw_anims[i].idx == idx) {
            sw = &g_sw_anims[i];
            break;
        }
    }
    if (!sw) {
        sw = &g_sw_anims[g_sw_anim_next];
        g_sw_anim_next = (g_sw_anim_next + 1) % MAX_SW_ANIMS;
        sw->scope = scope;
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

static bool sw_anim_update_all(uint64_t tnow)
{
    bool any = false;
    for (int i = 0; i < MAX_SW_ANIMS; i++) {
        struct switch_anim *sw = &g_sw_anims[i];
        if (!sw->valid || !sw->active) continue;
        uint64_t el = (tnow >= sw->start_ms) ? (tnow - sw->start_ms) : 0;
        if (el >= 260) {
            sw->cur = sw->target;
            sw->active = false;
            any = true;
        } else {
            float t = (float)el / 260.0f;
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv; /* MeUI 0.26s cubic ease-out */
            sw->cur = sw->start + (sw->target - sw->start) * ease;
            any = true;
        }
    }
    return any;
}

static uint32_t lerp_argb(uint32_t c0, uint32_t c1, float t)
{
    if (t <= 0.0f) return c0;
    if (t >= 1.0f) return c1;
    uint32_t a0 = (c0 >> 24) & 0xFFu, r0 = (c0 >> 16) & 0xFFu, g0 = (c0 >> 8) & 0xFFu, b0 = c0 & 0xFFu;
    uint32_t a1 = (c1 >> 24) & 0xFFu, r1 = (c1 >> 16) & 0xFFu, g1 = (c1 >> 8) & 0xFFu, b1 = c1 & 0xFFu;
    uint32_t a = (uint32_t)((float)a0 + ((float)a1 - (float)a0) * t + 0.5f);
    uint32_t r = (uint32_t)((float)r0 + ((float)r1 - (float)r0) * t + 0.5f);
    uint32_t g = (uint32_t)((float)g0 + ((float)g1 - (float)g0) * t + 0.5f);
    uint32_t b = (uint32_t)((float)b0 + ((float)b1 - (float)b0) * t + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static float    g_menu_scroll_target = 0.0f;
static float    g_menu_scroll_anim   = 0.0f;
static int      g_list_scroll        = 0;
static float    g_list_scroll_anim   = 0.0f;
static int      g_list_scroll_mode   = -1;

/* Exact MeUI edge-stop / touch-gen wrap behavior for smooth clickwheel */
static bool meui_wheel_allow_wrap(int cur, int total, int dir, int tag)
{
    if (total <= 1 || !inni_wheel_pads_is_enabled())
        return true;

    static uint32_t s_wrap_gen = 0;
    static int      s_wrap_tag = -1;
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

static void step_list_sel(int *sel, int total, int dir, int tag)
{
    if (!sel || total <= 1) return;
    bool allow_wrap = meui_wheel_allow_wrap(*sel, total, dir, tag);
    int next = *sel + dir;
    if (next < 0) next = allow_wrap ? (total - 1) : 0;
    else if (next >= total) next = allow_wrap ? 0 : (total - 1);
    *sel = next;
}

static bool step_animations(void)
{
    uint64_t tnow = now_ms();
    bool active = false;

    /* Exact MeUI scroll lerp (0.38f, snap 0.015f) */
    float dm = g_menu_scroll_target - g_menu_scroll_anim;
    if (fabsf(dm) > 0.5f) {
        g_menu_scroll_anim += dm * 0.38f;
        active = true;
    } else if (dm != 0.0f) {
        g_menu_scroll_anim = g_menu_scroll_target;
        active = true;
    }

    float dl = (float)g_list_scroll - g_list_scroll_anim;
    if (fabsf(dl) > 0.015f) {
        g_list_scroll_anim += dl * 0.38f;
        active = true;
    } else if (dl != 0.0f) {
        g_list_scroll_anim = (float)g_list_scroll;
        active = true;
    }

    if (item_pill_update_all(tnow))
        active = true;
    if (sw_anim_update_all(tnow))
        active = true;

    return active;
}

static void draw_meui_header(const char *title, const char *icon_name)
{
    gfx_reset_clip();
    gfx_set_text_shadow(false);
    gfx_clear(COL_BG);
    gfx_fill_round_rect(8, 6, UI_W - 16, 48, 24, COL_SURFACE);

    char time_str[24];
    format_sys_clock(time_str, sizeof(time_str));
    int time_w = gfx_text_width(time_str, 22.0f, UI_FONT_SEMIBOLD);

    int rx = UI_W - 22 - time_w;
    gfx_draw_text(rx, 17, time_str, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    rx -= 58 + 10;
    gfx_draw_battery_icon(rx, 14, inni_battery_percent(), inni_battery_is_charging(), 0);

    int max_pill_w = rx - 18;
    int title_w = gfx_text_width(title ? title : "", 23.5f, UI_FONT_SEMIBOLD);
    int pill_w = 40 + title_w + 16;
    if (pill_w > max_pill_w) pill_w = max_pill_w;
    if (pill_w < 80) pill_w = 80;
    gfx_fill_round_rect(12, 10, pill_w, 40, 20, COL_ACCENT);
    gfx_draw_icon(icon_name ? icon_name : "settings", 21, 18, 24, COL_ACCENT_TEXT);
    gfx_draw_text_ellipsize(52, 17, pill_w - 52, title ? title : "", 23.5f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
}

static void draw_meui_row_base_anim(int scope, int idx, int x, int y, int w, int h, bool sel,
                                    const char *icon, const char *label, const char *sub)
{
    /* MeUI pill-morphing animation: unselected r=18 -> selected full pill r=h/2 over 0.4s cubic ease-out */
    float t = item_pill_get(scope, idx, sel, now_ms());
    int r = (int)roundf(18.0f + ((float)(h / 2) - 18.0f) * t);
    uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);
    gfx_fill_round_rect(x, y, w, h, r, bg);
    if (t > 0.05f) {
        uint32_t bcol = lerp_argb(bg, COL_BORDER_HI, t);
        gfx_stroke_round_rect(x, y, w, h, r, 2, bcol);
    }
    gfx_draw_icon(icon ? icon : "sliders", x + 14, y + 20, 28, COL_TEXT);
    gfx_draw_text_ellipsize(x + 52, y + 7, 232, label ? label : "", 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
    if (sub && sub[0])
        gfx_draw_text_ellipsize(x + 52, y + 38, 232, sub, 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
}

static void draw_meui_toggle_anim(int scope, int idx, int x, int y, int w, int h, bool sel, bool on)
{
    float t = sw_anim_get(scope, idx, on, now_ms());
    int pw = 58, ph = 34;
    int px = x + w - 16 - pw;
    int py = y + (h - ph) / 2;
    gfx_fill_round_rect(px, py, pw, ph, 17, sel ? COL_SURFACE : COL_SURFACE_HI);
    int tx = px + (int)roundf((float)(pw - 34) * t);
    uint32_t thumb_col = lerp_argb(COL_WARN, COL_ACCENT, t);
    gfx_fill_round_rect(tx, py, 34, 34, 14, thumb_col);
    gfx_draw_icon(t >= 0.5f ? "check" : "x", tx + 7, py + 7, 20, t >= 0.5f ? COL_ACCENT_TEXT : COL_TEXT);
}

#define draw_meui_row_base(x, y, w, h, sel, icon, label, sub) \
    draw_meui_row_base_anim((int)g_mode, i, (x), (y), (w), (h), (sel), (icon), (label), (sub))
#define draw_meui_toggle(x, y, w, h, sel, on) \
    draw_meui_toggle_anim((int)g_mode, i, (x), (y), (w), (h), (sel), (on))

static void draw_meui_value_pill(int x, int y, int w, int h, bool sel, const char *val, bool accent)
{
    int vw = gfx_text_width(val, 18.5f, UI_FONT_SEMIBOLD);
    int bw = vw + 26;
    int bx = x + w - 16 - bw;
    uint32_t bg = accent ? COL_ACCENT : (sel ? COL_SURFACE : COL_SURFACE_HI);
    uint32_t fg = accent ? COL_ACCENT_TEXT : COL_TEXT;
    gfx_fill_round_rect(bx, y + (h - 36) / 2, bw, 36, 18, bg);
    gfx_draw_text(bx + 13, y + (h - 36) / 2 + 6, val, 18.5f, UI_FONT_SEMIBOLD, fg);
}

static float get_smooth_list_scroll(int mode, int sel, int total, int visible)
{
    if (g_list_scroll_mode != mode) {
        g_list_scroll_mode = mode;
        g_list_scroll = 0;
        if (sel >= g_list_scroll + visible) g_list_scroll = sel - visible + 1;
        if (g_list_scroll < 0) g_list_scroll = 0;
        g_list_scroll_anim = (float)g_list_scroll;
    } else {
        /* Exact MeUI list viewport windowing */
        if (sel < g_list_scroll) g_list_scroll = sel;
        if (sel >= g_list_scroll + visible) g_list_scroll = sel - visible + 1;
        if (g_list_scroll > total - visible) g_list_scroll = total - visible;
        if (g_list_scroll < 0) g_list_scroll = 0;
    }
    return g_list_scroll_anim;
}

/* =========================================================================
 * MeUI Modals: Slider, Choice Dropdown, Confirm Popup, Toast
 * ========================================================================= */
enum modal_kind {
    MODAL_NONE = 0,
    MODAL_SLIDER_VOL,
    MODAL_SLIDER_BRIGHT,
    MODAL_CHOICE_FONT,
    MODAL_CHOICE_SEARCH,
    MODAL_CONFIRM_CLEAR_HIST,
    MODAL_CONFIRM_CLEAR_CACHE,
    MODAL_CONFIRM_EXIT
};

static enum modal_kind g_modal = MODAL_NONE;
static int             g_choice_sel = 0;
static int             g_confirm_sel = 0;

static void open_modal(enum modal_kind mk)
{
    g_modal = mk;
}

static const int k_font_sizes[] = { 0, 10, 12, 14, 16, 18, 20 };
static const char *const k_font_labels_en[] = { "Auto", "10px", "12px", "14px", "16px", "18px", "20px" };
static const char *const k_font_labels_ko[] = { "자동", "10px", "12px", "14px", "16px", "18px", "20px" };

static void render_meui_slider_modal(const char *label, int val, int min_v, int max_v, const char *unit)
{
    gfx_dim_screen(100);
    gfx_set_text_shadow(false);
    int mw = 420, mh = 156;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2;

    gfx_fill_round_rect(mx, my, mw, mh, 36, COL_MODAL_BG);

    gfx_draw_text(mx + 24, my + 22, label, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    char vbuf[32];
    snprintf(vbuf, sizeof(vbuf), "%d%s", val, unit ? unit : "");
    int vw = gfx_text_width(vbuf, 24.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(mx + mw - 24 - vw, my + 22, vbuf, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int range = max_v - min_v;
    float ratio = (range > 0) ? (float)(val - min_v) / (float)range : 0.0f;
    gfx_draw_figma_slider(mx + 24, my + 74, mw - 48, 60, ratio, (min_v < 0), false);
}

static void render_meui_choice_modal(const char *label, int cur_idx, int n,
                                     const char *const *en_lbls, const char *const *ko_lbls)
{
    gfx_dim_screen(100);
    gfx_set_text_shadow(false);
    int vis = (n > 4) ? 4 : n;
    int row_h = 46, gap = 6;
    int mw = 380;
    int mh = 72 + vis * (row_h + gap) + 12;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2;

    gfx_fill_round_rect(mx, my, mw, mh, 30, COL_MODAL_BG);
    gfx_draw_text_ellipsize(mx + 22, my + 18, mw - 44, label, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int scroll = 0;
    if (g_choice_sel >= vis) scroll = g_choice_sel - vis + 1;
    if (scroll > n - vis) scroll = n - vis;
    if (scroll < 0) scroll = 0;

    for (int i = 0; i < vis; i++) {
        int ci = scroll + i;
        int ry = my + 58 + i * (row_h + gap);
        bool sel = (ci == g_choice_sel);
        gfx_fill_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2, sel ? COL_SEL_BG : COL_MODAL_HI);
        if (sel) gfx_stroke_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2, 2, COL_BORDER_HI);
        const char *lbl = (g_lang == 1 && ko_lbls) ? ko_lbls[ci] : en_lbls[ci];
        gfx_draw_text_ellipsize(mx + 34, ry + 11, mw - 92, lbl, 21.5f, UI_FONT_SEMIBOLD,
                                sel ? COL_SEL_TEXT : COL_TEXT);
        if (ci == cur_idx)
            gfx_draw_icon("check", mx + mw - 50, ry + 13, 20, sel ? COL_SEL_TEXT : COL_ACCENT);
    }
}

static void render_meui_confirm_modal(const char *title, const char *body)
{
    gfx_dim_screen(100);
    gfx_set_text_shadow(false);
    int mw = 410, mh = 196;
    int mx = (UI_W - mw) / 2;
    int my = (UI_H - mh) / 2;

    gfx_fill_round_rect(mx, my, mw, mh, 30, COL_MODAL_BG);
    gfx_draw_text_ellipsize(mx + 24, my + 22, mw - 48, title, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
    gfx_draw_text_ellipsize(mx + 24, my + 66, mw - 48, body, 20.0f, UI_FONT_REGULAR, COL_TEXT_DIM);

    int bw = (mw - 60) / 2, bh = 50;
    int by = my + mh - bh - 20;
    int bx0 = mx + 22, bx1 = bx0 + bw + 16;

    gfx_fill_round_rect(bx0, by, bw, bh, bh / 2, g_confirm_sel == 0 ? COL_SEL_BG : COL_MODAL_HI);
    if (g_confirm_sel == 0) gfx_stroke_round_rect(bx0, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *no_lbl = TR("Cancel", "취소");
    int nw = gfx_text_width(no_lbl, 22.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx0 + (bw - nw) / 2, by + 13, no_lbl, 22.0f, UI_FONT_SEMIBOLD,
                  g_confirm_sel == 0 ? COL_SEL_TEXT : COL_TEXT);

    gfx_fill_round_rect(bx1, by, bw, bh, bh / 2, g_confirm_sel == 1 ? COL_ACCENT : COL_MODAL_HI);
    if (g_confirm_sel == 1) gfx_stroke_round_rect(bx1, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *yes_lbl = TR("Confirm", "확인");
    int yw = gfx_text_width(yes_lbl, 22.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx1 + (bw - yw) / 2, by + 13, yes_lbl, 22.0f, UI_FONT_SEMIBOLD,
                  g_confirm_sel == 1 ? COL_ACCENT_TEXT : COL_TEXT);
}

static void draw_meui_toast_overlay(void)
{
    if (!g_toast_msg[0] || now_ms() >= g_toast_until)
        return;
    gfx_set_text_shadow(false);
    int tw = gfx_text_width(g_toast_msg, 19.5f, UI_FONT_SEMIBOLD);
    int pw = tw + 40;
    if (pw > UI_W - 24) pw = UI_W - 24;
    int px = (UI_W - pw) / 2;
    int py = UI_H - 58;
    gfx_fill_round_rect(px, py, pw, 44, 22, COL_MODAL_BG);
    gfx_draw_text_ellipsize(px + 20, py + 11, pw - 40, g_toast_msg,
                            19.5f, UI_FONT_SEMIBOLD, COL_TEXT);
}

/* =========================================================================
 * App State & Sub-Page Selection Indices
 * ========================================================================= */
static bool g_running = true;
static int  g_menu_sel = MITEM_BACK;

static bool     g_select_held = false;
static bool     g_select_long_fired = false;
static uint64_t g_select_down_ms = 0;

/* Menu double-click -> Go Back; single click -> Escape */
static uint64_t g_last_menu_click_ms = 0;

/* Real hardware sleep state (Center hold 1s -> sleep, Center press -> wake) */
static bool     g_sleeping = false;
static bool     g_sleep_wait_release = false;

/* Cached frosted-glass backdrop for 60 FPS menu scrolling */
static bool     g_menu_frost_ready = false;

static void enter_sleep_mode(void)
{
    if (g_sleeping) return;
    g_sleeping = true;
    g_sleep_wait_release = true;
    browser_conf_save();
    y1_wpe_host_sync_storage();
    inni_backlight_set_percent(0);
    inni_display_enter_early_suspend();
    inni_input_set_touch_scanning(false);
    inni_cpu_set_screen_off_clamp(true);
    inni_power_set_idle_sleep(true);
}

static void exit_sleep_mode(void)
{
    if (!g_sleeping) return;
    g_sleeping = false;
    g_sleep_wait_release = false;
    inni_power_set_idle_sleep(false);
    inni_cpu_set_screen_off_clamp(false);
    g_cur_cpu_mode = -1;
    g_cur_dual_core = -1;
    update_browser_cpu_governor(now_ms(), true);
    inni_display_exit_early_suspend();
    inni_input_set_touch_scanning(true);
    inni_backlight_set_percent(g_brightness);
}

enum settings_row {
    SET_THEME = 0,
    SET_SEARCH_ENGINE,
    SET_HOMEPAGE,
    SET_WIFI,
    SET_BT,
    SET_VOLUME,
    SET_BRIGHTNESS,
    SET_PERMS,
    SET_A11Y,
    SET_POWERSAVE,
    SET_CLEAR_CACHE,
    SET_EXIT,
    SET_COUNT
};
static int g_set_sel = 0;

enum perms_row {
    PERM_JS = 0,
    PERM_POPUPS,
    PERM_GEO,
    PERM_MEDIA,
    PERM_NOTIF,
    PERM_COUNT
};
static int g_perms_sel = 0;

enum a11y_row {
    A11Y_MIN_FONT = 0,
    A11Y_HIGH_CONTRAST,
    A11Y_FORCE_DARK,
    A11Y_SPATIAL_NAV,
    A11Y_COUNT
};
static int g_a11y_sel = 0;

static struct inni_wifi_network g_wifi_nets[INNI_WIFI_MAX_NETWORKS];
static int g_wifi_net_count = 0;
static int g_wifi_sel = 0;

struct bt_ui_item {
    bool    is_ble;
    bool    has_hid;
    bool    connected;
    uint8_t bdaddr[6];
    uint8_t addr_type;
    char    name[64];
};
static struct bt_ui_item g_bt_items[32];
static int g_bt_item_count = 0;
static int g_bt_sel = 0;

static void refresh_wifi_list(void)
{
    g_wifi_net_count = inni_wifi_get_networks(g_wifi_nets, INNI_WIFI_MAX_NETWORKS);
    if (g_wifi_net_count < 0) g_wifi_net_count = 0;
}

static void refresh_bt_list(void)
{
    g_bt_item_count = 0;
    struct inni_bt_device cdevs[16];
    int nc = inni_bt_get_devices(cdevs, 16);
    for (int i = 0; i < nc && g_bt_item_count < 32; i++) {
        struct bt_ui_item *it = &g_bt_items[g_bt_item_count++];
        memset(it, 0, sizeof(*it));
        it->is_ble = false;
        it->connected = cdevs[i].connected;
        memcpy(it->bdaddr, cdevs[i].bdaddr, 6);
        snprintf(it->name, sizeof(it->name), "%.*s", (int)sizeof(it->name) - 1,
                 cdevs[i].name[0] ? cdevs[i].name : TR("Bluetooth Audio", "블루투스 오디오"));
    }
    struct inni_bt_ble_device bdevs[16];
    int nb = inni_bt_ble_get_devices(bdevs, 16);
    for (int i = 0; i < nb && g_bt_item_count < 32; i++) {
        struct bt_ui_item *it = &g_bt_items[g_bt_item_count++];
        memset(it, 0, sizeof(*it));
        it->is_ble = true;
        it->has_hid = bdevs[i].has_hid;
        it->connected = bdevs[i].connected;
        it->addr_type = bdevs[i].addr_type;
        memcpy(it->bdaddr, bdevs[i].bdaddr, 6);
        snprintf(it->name, sizeof(it->name), "%.*s", (int)sizeof(it->name) - 1,
                 bdevs[i].name[0] ? bdevs[i].name : TR("BLE HID Device", "BLE HID 장치"));
    }
}

/* =========================================================================
 * Scrollable Browser Menu Layout (Colorless MeUI + Scrollbar + History)
 * ========================================================================= */
static int menu_history_item_idx(void)
{
    return MITEM_FAV_BASE + g_bookmark_count;
}

static int menu_clear_cookies_item_idx(void)
{
    return MITEM_FAV_BASE + g_bookmark_count + 1;
}

static int menu_total_items(void)
{
    return MITEM_FAV_BASE + g_bookmark_count + 2; /* History + Clear Page Cookies */
}

static void get_menu_item_y_bounds(int item, int *out_y0, int *out_y1)
{
    if (item >= MITEM_BACK && item <= MITEM_SETTINGS) {
        *out_y0 = 38; *out_y1 = 72;
    } else if (item == MITEM_PAGE_CARD) {
        *out_y0 = 82; *out_y1 = 134;
    } else if (item == MITEM_SEARCH_PILL) {
        *out_y0 = 195; *out_y1 = 236;
    } else if (item == MITEM_ADD_FAV) {
        *out_y0 = 278; *out_y1 = 318;
    } else if (item == menu_history_item_idx()) {
        int y0 = 336 + g_bookmark_count * 74;
        *out_y0 = y0; *out_y1 = y0 + 52;
    } else if (item == menu_clear_cookies_item_idx()) {
        int y0 = 398 + g_bookmark_count * 74;
        *out_y0 = y0; *out_y1 = y0 + 52;
    } else {
        int fi = item - MITEM_FAV_BASE;
        int y0 = 328 + fi * 74;
        *out_y0 = y0; *out_y1 = y0 + 64;
    }
}

static void ensure_menu_sel_visible(void)
{
    int y0 = 0, y1 = 0;
    get_menu_item_y_bounds(g_menu_sel, &y0, &y1);
    int top_vis = 28 + (int)g_menu_scroll_target;
    int bot_vis = UI_H - 14 + (int)g_menu_scroll_target;
    if (y0 < top_vis)
        g_menu_scroll_target = (float)(y0 - 28);
    else if (y1 > bot_vis)
        g_menu_scroll_target = (float)(y1 - (UI_H - 14));
    if (g_menu_scroll_target < 0.0f)
        g_menu_scroll_target = 0.0f;
}

static void render_status_bar(const struct y1_browser_state *st)
{
    gfx_fill_rect(0, 0, UI_W, 20, COL_SURFACE);

    char clk[20];
    format_sys_clock(clk, sizeof(clk));
    gfx_draw_text(10, 4, clk, 12.0f, UI_FONT_SEMIBOLD, COL_TEXT);
    int left_x = 10 + gfx_text_width(clk, 12.0f, UI_FONT_SEMIBOLD) + 8;

    /* Compact MeUI battery icon (22x14 + 1px + 8px battery-nub SVG) */
    int bat_x = UI_W - 10 - 30;
    gfx_draw_battery_icon_compact(bat_x, 3, inni_battery_percent(), inni_battery_is_charging());

    int rx = bat_x - 4 - 12;
    bool wifi_conn = (inni_wifi_get_state() == INNI_WIFI_STATE_CONNECTED);
    gfx_draw_icon("wifi", rx, 4, 12, wifi_conn ? COL_TEXT : COL_TEXT_MUTED);
    rx -= (4 + 12);
    bool bt_on = inni_bt_is_enabled();
    bool bt_conn = inni_bt_is_connected();
    gfx_draw_icon(bt_conn ? "bluetooth-connected" : "bluetooth", rx, 4, 12,
                  bt_on ? COL_TEXT : COL_TEXT_MUTED);

    if (g_power_save || g_cur_cpu_mode == INNI_CPU_MODE_POWERSAVE) {
        rx -= (4 + 22);
        gfx_draw_text(rx, 3, TR("Power", "절전"), 6.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        if (g_lang == 0)
            gfx_draw_text(rx + 2, 10, "save", 6.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        else
            gfx_draw_text(rx, 10, "모드", 6.5f, UI_FONT_SEMIBOLD, COL_TEXT);
    }

    int max_url_w = rx - 10 - (left_x + 16);
    if (max_url_w < 40) max_url_w = 40;

    if (g_mode == MODE_MENU) {
        gfx_draw_icon("menu", left_x, 4, 12, COL_TEXT);
        gfx_draw_text(left_x + 16, 5, TR("Menu", "메뉴"), 10.5f, UI_FONT_REGULAR, COL_TEXT);
    } else {
        bool is_https = (strncmp(st->url, "https://", 8) == 0);
        gfx_draw_icon(is_https ? "lock" : "globe", left_x, 4, 12, COL_TEXT);
        gfx_draw_text_ellipsize(left_x + 16, 5, max_url_w, strip_scheme(st->url),
                                10.5f, UI_FONT_REGULAR, COL_TEXT);
    }

    if (st->is_loading && st->load_pct > 0 && st->load_pct < 100) {
        int bar_w = (UI_W * st->load_pct) / 100;
        gfx_fill_rect(0, 18, bar_w, 2, COL_ACCENT);
    }
}

static void render_menu_overlay(const struct y1_browser_state *st)
{
    if (!g_menu_frost_ready) {
        if (g_dark_mode)
            gfx_frost_cache_capture(20, UI_H, 8, 15, 155);
        else
            gfx_frost_cache_capture(20, UI_H, 8, 155, 0);
        g_menu_frost_ready = true;
    } else {
        gfx_frost_cache_blit(20, UI_H);
    }
    gfx_set_clip_y(20, UI_H);

    int sy = (int)roundf(g_menu_scroll_anim);
    const int x = 16, w = UI_W - 40; /* Leave room for MeUI scrollbar on right */

    /* 1. Top 6 icon buttons (MeUI rounding: selected = full pill r=17, unselected = r=14) */
    int btn_y = 36 - sy;
    if (btn_y + 34 >= 20 && btn_y < UI_H) {
        int gap = 8;
        int bw = (w - 5 * gap) / 6;
        for (int i = 0; i < 6; i++) {
            int bx = x + i * (bw + gap);
            bool sel = (g_menu_sel == i);
            int r = sel ? 17 : 12;
            uint32_t bg = sel ? COL_SEL_BG : ((i == MITEM_PRIVATE && g_private_mode) ? COL_ACCENT : COL_SURFACE);
            uint32_t fg = (i == MITEM_PRIVATE && g_private_mode && !sel) ? COL_ACCENT_TEXT : COL_TEXT;
            gfx_fill_round_rect(bx, btn_y, bw, 34, r, bg);
            if (sel)
                gfx_stroke_round_rect(bx, btn_y, bw, 34, r, 2, COL_BORDER_HI);
            gfx_draw_icon(k_action_icons[i], bx + (bw - 18) / 2, btn_y + (34 - 18) / 2, 18, fg);
        }
    }

    /* 2. Current Page Card */
    int card_y = 80 - sy;
    if (card_y + 52 >= 20 && card_y < UI_H) {
        bool sel = (g_menu_sel == MITEM_PAGE_CARD);
        int r = sel ? 26 : 16;
        gfx_fill_round_rect(x, card_y, w, 52, r, sel ? COL_SEL_BG : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, card_y, w, 52, r, 2, COL_BORDER_HI);
        gfx_draw_text_ellipsize(x + 14, card_y + 8, w - 52,
                                st->title[0] ? st->title : TR("Y1 Browser", "Y1 브라우저"),
                                14.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        gfx_draw_text_ellipsize(x + 14, card_y + 28, w - 52, st->url, 12.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        gfx_draw_icon("pen", x + w - 12 - 18, card_y + (52 - 18) / 2, 18, COL_TEXT);
    }

    /* 3. Zoom Row */
    int zoom_y = 142 - sy;
    if (zoom_y + 35 >= 20 && zoom_y < UI_H) {
        gfx_fill_round_rect(x, zoom_y, w, 35, 14, COL_SURFACE);
        gfx_draw_text(x + 14, zoom_y + 9, TR("Zoom", "확대/축소"), 15.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        char zbuf[16];
        snprintf(zbuf, sizeof(zbuf), "%d%%", (int)(st->zoom * 100.0f + 0.5f));
        int zw = gfx_text_width(zbuf, 15.0f, UI_FONT_REGULAR);
        gfx_draw_text(x + (w - zw) / 2 - 18, zoom_y + 9, zbuf, 15.0f, UI_FONT_REGULAR, COL_TEXT);
        const char *adj = TR("Adjust using", "조절:");
        int aw = gfx_text_width(adj, 14.0f, UI_FONT_REGULAR);
        gfx_draw_text(x + w - 50 - aw, zoom_y + 9, adj, 14.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        gfx_draw_icon("rewind", x + w - 44, zoom_y + 8, 18, COL_TEXT);
        gfx_draw_icon("fast-forward", x + w - 22, zoom_y + 8, 18, COL_TEXT);
    }

    /* 4. Centered Search or URL Pill */
    int pill_w = 276, pill_h = 41;
    int pill_x = x + (w - pill_w) / 2;
    int pill_y = 193 - sy;
    if (pill_y + pill_h >= 20 && pill_y < UI_H) {
        bool sel = (g_menu_sel == MITEM_SEARCH_PILL);
        float t = item_pill_get(MODE_MENU, MITEM_SEARCH_PILL, sel, now_ms());
        uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(pill_x, pill_y, pill_w, pill_h, 20, bg);
        if (t > 0.05f) gfx_stroke_round_rect(pill_x, pill_y, pill_w, pill_h, 20, 2, lerp_argb(bg, COL_BORDER_HI, t));
        gfx_draw_icon("search", pill_x + 18, pill_y + 11, 18, COL_TEXT);
        int se = (g_search_engine >= 0 && g_search_engine < SE_COUNT) ? g_search_engine : SE_GOOGLE;
        char sp_lbl[64];
        snprintf(sp_lbl, sizeof(sp_lbl), "%s %s",
                 (g_lang == 1) ? k_se_names_ko[se] : k_se_names_en[se],
                 TR("Search or URL", "검색 또는 URL"));
        gfx_draw_text_ellipsize(pill_x + 44, pill_y + 11, pill_w - 56, sp_lbl,
                                16.5f, UI_FONT_REGULAR, COL_TEXT);
    }

    /* 5. Favorites Header + Add button + Colorless MeUI Favorites cards */
    int fav_hdr_y = 248 - sy;
    if (fav_hdr_y + 24 >= 20 && fav_hdr_y < UI_H) {
        gfx_draw_text(x, fav_hdr_y, TR("Favorites", "즐겨찾기"), 17.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        const char *hint = TR("Hold Center to remove", "길게 눌러 삭제");
        int hw = gfx_text_width(hint, 11.5f, UI_FONT_REGULAR);
        gfx_draw_text(x + w - hw, fav_hdr_y + 4, hint, 11.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
    }

    int add_y = 276 - sy;
    if (add_y + 40 >= 20 && add_y < UI_H) {
        bool sel = (g_menu_sel == MITEM_ADD_FAV);
        int r = sel ? 20 : 14;
        gfx_fill_round_rect(x, add_y, w, 40, r, sel ? COL_SEL_BG : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, add_y, w, 40, r, 2, COL_BORDER_HI);
        gfx_draw_icon("plus", x + 14, add_y + 11, 18, COL_TEXT);
        gfx_draw_text(x + 40, add_y + 11, TR("Add Current Page to Favorites", "현재 페이지를 즐겨찾기에 추가"),
                      14.5f, UI_FONT_SEMIBOLD, COL_TEXT);
    }

    for (int i = 0; i < g_bookmark_count; i++) {
        int fy = 326 + i * 74 - sy;
        if (fy + 64 < 20 || fy >= UI_H) continue;
        bool sel = (g_menu_sel == MITEM_FAV_BASE + i);
        int r = sel ? 32 : 18;
        gfx_fill_round_rect(x, fy, w, 64, r, sel ? COL_SEL_BG : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, fy, w, 64, r, 2, COL_BORDER_HI);

        /* Colorless MeUI monogram badge (UTF-8 aware for Hangul/Unicode titles) */
        gfx_fill_round_rect(x + 8, fy + 8, 48, 48, sel ? 24 : 14, COL_SURFACE_HI);
        char init_ch[8] = "W";
        if (g_bookmarks[i].title[0]) {
            unsigned char c0 = (unsigned char)g_bookmarks[i].title[0];
            int clen = (c0 < 0x80) ? 1 : ((c0 & 0xE0) == 0xC0) ? 2 : ((c0 & 0xF0) == 0xE0) ? 3 : 4;
            int k = 0;
            for (; k < clen && g_bookmarks[i].title[k]; k++) init_ch[k] = g_bookmarks[i].title[k];
            init_ch[k] = '\0';
        }
        int iw = gfx_text_width(init_ch, 24.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text(x + 8 + (48 - iw) / 2, fy + 16, init_ch, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

        gfx_draw_text_ellipsize(x + 70, fy + 13, w - 86, g_bookmarks[i].title, 16.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        gfx_draw_text_ellipsize(x + 70, fy + 36, w - 86, strip_scheme(g_bookmarks[i].url), 13.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
    }

    /* 6. History button & Clear Page Cookies button at bottom of menu */
    int hist_y = 334 + g_bookmark_count * 74 - sy;
    if (hist_y + 52 >= 20 && hist_y < UI_H) {
        bool sel = (g_menu_sel == menu_history_item_idx());
        int r = sel ? 26 : 18;
        gfx_fill_round_rect(x, hist_y, w, 52, r, sel ? COL_SEL_BG : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, hist_y, w, 52, r, 2, COL_BORDER_HI);
        gfx_draw_icon("clock", x + 16, hist_y + 15, 22, COL_TEXT);
        gfx_draw_text(x + 48, hist_y + 16, TR("History", "방문 기록"), 16.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        char hcnt[16];
        snprintf(hcnt, sizeof(hcnt), "%d", g_history_count);
        draw_meui_value_pill(x, hist_y, w, 52, sel, hcnt, false);
    }

    int ck_y = 396 + g_bookmark_count * 74 - sy;
    if (ck_y + 52 >= 20 && ck_y < UI_H) {
        bool sel = (g_menu_sel == menu_clear_cookies_item_idx());
        int r = sel ? 26 : 18;
        gfx_fill_round_rect(x, ck_y, w, 52, r, sel ? COL_SEL_BG : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, ck_y, w, 52, r, 2, COL_BORDER_HI);
        gfx_draw_icon("trash-2", x + 16, ck_y + 15, 22, COL_TEXT);
        gfx_draw_text(x + 48, ck_y + 16, TR("Clear Page Cookies", "이 페이지 쿠키 삭제"), 16.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        draw_meui_value_pill(x, ck_y, w, 52, sel, TR("Clear", "삭제"), false);
    }

    gfx_reset_clip();

    /* MeUI Scrollbar on right edge of Browser Menu */
    int content_h = 396 + g_bookmark_count * 74 + 68;
    int view_h = UI_H - 20;
    if (content_h > view_h) {
        gfx_draw_scrollbar(UI_W - 12, 26, UI_H - 34, g_menu_scroll_anim, view_h, content_h);
    }
}

/* =========================================================================
 * MeUI Pages: History, Settings, Wi-Fi, Bluetooth, Permissions, Accessibility
 * ========================================================================= */
static void render_meui_history_page(void)
{
    draw_meui_header(TR("History", "방문 기록"), "clock");
    int total = 1 + g_history_count;
    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_HISTORY, g_history_sel, total, visible);
    int first = (int)floorf(sc) - 1; if (first < 0) first = 0;
    int last = first + visible + 3; if (last > total) last = total;

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = first; i < last; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (i == g_history_sel);
        if (i == 0) {
            draw_meui_row_base(x, y, w, row_h, sel, "trash-2",
                               TR("Clear History", "방문 기록 지우기"),
                               TR("Remove all visited pages", "모든 방문 기록 삭제"));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Clear", "삭제"), false);
        } else {
            struct page_entry *h = &g_history[i - 1];
            draw_meui_row_base(x, y, w, row_h, sel, "clock", h->title, strip_scheme(h->url));
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, 62, UI_H - 72, sc, visible, total);
}

static void render_meui_settings_page(void)
{
    draw_meui_header(TR("Settings", "설정"), "settings");

    char wifi_sub[64];
    snprintf(wifi_sub, sizeof(wifi_sub), "%s", TR("Off", "꺼짐"));
    if (inni_wifi_get_state() == INNI_WIFI_STATE_CONNECTED)
        inni_wifi_get_connected_ssid(wifi_sub, sizeof(wifi_sub));
    else if (inni_wifi_is_enabled())
        snprintf(wifi_sub, sizeof(wifi_sub), "%s", inni_wifi_get_status_str());

    char bt_sub[64];
    snprintf(bt_sub, sizeof(bt_sub), "%s", TR("Off", "꺼짐"));
    if (inni_bt_is_connected())
        snprintf(bt_sub, sizeof(bt_sub), "%s", inni_bt_get_connected_name());
    else if (inni_bt_is_enabled())
        snprintf(bt_sub, sizeof(bt_sub), "%s", inni_bt_get_status_str());

    char vol_val[16], br_val[16];
    snprintf(vol_val, sizeof(vol_val), "%d%%", g_audio_vol);
    snprintf(br_val, sizeof(br_val), "%d%%", g_brightness);

    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_SETTINGS, g_set_sel, SET_COUNT, visible);
    int first = (int)floorf(sc) - 1; if (first < 0) first = 0;
    int last = first + visible + 3; if (last > SET_COUNT) last = SET_COUNT;

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = first; i < last; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (i == g_set_sel);
        switch (i) {
        case SET_THEME:
            draw_meui_row_base(x, y, w, row_h, sel, "sun",
                               TR("Dark Theme", "다크 테마"),
                               TR("Syncs browser & webpages", "브라우저 및 웹페이지 동기화"));
            draw_meui_toggle(x, y, w, row_h, sel, g_dark_mode);
            break;
        case SET_SEARCH_ENGINE: {
            int se = (g_search_engine >= 0 && g_search_engine < SE_COUNT) ? g_search_engine : SE_GOOGLE;
            draw_meui_row_base(x, y, w, row_h, sel, "search",
                               TR("Search Engine", "검색 엔진"),
                               TR("Default web search provider", "기본 웹 검색 엔진"));
            draw_meui_value_pill(x, y, w, row_h, sel,
                                 (g_lang == 1) ? k_se_names_ko[se] : k_se_names_en[se], true);
            break;
        }
        case SET_HOMEPAGE:
            draw_meui_row_base(x, y, w, row_h, sel, "house",
                               TR("Home Page", "홈페이지"),
                               strip_scheme(g_home_url));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Edit", "편집"), false);
            break;
        case SET_WIFI:
            draw_meui_row_base(x, y, w, row_h, sel, "wifi", TR("Wi-Fi", "Wi-Fi"), wifi_sub);
            draw_meui_value_pill(x, y, w, row_h, sel, inni_wifi_is_enabled() ? TR("On", "켜짐") : TR("Off", "꺼짐"), false);
            break;
        case SET_BT:
            draw_meui_row_base(x, y, w, row_h, sel, "bluetooth", TR("Bluetooth", "블루투스"), bt_sub);
            draw_meui_value_pill(x, y, w, row_h, sel, inni_bt_is_enabled() ? TR("On", "켜짐") : TR("Off", "꺼짐"), false);
            break;
        case SET_VOLUME:
            draw_meui_row_base(x, y, w, row_h, sel, "radio", TR("Volume", "음량"),
                               TR("Audio output level", "오디오 출력 음량"));
            draw_meui_value_pill(x, y, w, row_h, sel, vol_val, true);
            break;
        case SET_BRIGHTNESS:
            draw_meui_row_base(x, y, w, row_h, sel, "sun", TR("Brightness", "화면 밝기"),
                               TR("LCD backlight level", "화면 백라이트 밝기"));
            draw_meui_value_pill(x, y, w, row_h, sel, br_val, true);
            break;
        case SET_PERMS:
            draw_meui_row_base(x, y, w, row_h, sel, "lock", TR("Permissions", "권한"),
                               TR("JS, Popups, Location, Media", "JS, 팝업, 위치, 미디어"));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Open", "열기"), false);
            break;
        case SET_A11Y:
            draw_meui_row_base(x, y, w, row_h, sel, "sliders", TR("Accessibility", "접근성"),
                               TR("Font size, Contrast, Dark web", "글꼴 크기, 고대비, 다크 웹"));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Open", "열기"), false);
            break;
        case SET_POWERSAVE:
            draw_meui_row_base(x, y, w, row_h, sel, "cpu", TR("Power Save", "절전 모드"),
                               TR("Lower CPU clock & battery use", "CPU 클럭 및 배터리 절약"));
            draw_meui_toggle(x, y, w, row_h, sel, g_power_save);
            break;
        case SET_CLEAR_CACHE:
            draw_meui_row_base(x, y, w, row_h, sel, "trash-2", TR("Clear Cache", "캐시 삭제"),
                               TR("Delete cached web files", "캐시된 웹 파일 삭제"));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Clear", "삭제"), false);
            break;
        case SET_EXIT:
            draw_meui_row_base(x, y, w, row_h, sel, "power", TR("Exit Browser", "브라우저 종료"),
                               TR("Return to launcher", "런처로 돌아가기"));
            draw_meui_value_pill(x, y, w, row_h, sel, TR("Quit", "종료"), false);
            break;
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, 62, UI_H - 72, sc, visible, SET_COUNT);
}

static void render_meui_wifi_page(void)
{
    draw_meui_header("Wi-Fi", "wifi");
    int total = 2 + g_wifi_net_count;
    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_WIFI, g_wifi_sel, total, visible);
    int first = (int)floorf(sc) - 1; if (first < 0) first = 0;
    int last = first + visible + 3; if (last > total) last = total;

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = first; i < last; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (i == g_wifi_sel);
        if (i == 0) {
            draw_meui_row_base(x, y, w, row_h, sel, "wifi", TR("Wi-Fi Radio", "Wi-Fi 전원"), inni_wifi_get_status_str());
            draw_meui_toggle(x, y, w, row_h, sel, inni_wifi_is_enabled());
        } else if (i == 1) {
            draw_meui_row_base(x, y, w, row_h, sel, "refresh-cw", TR("Scan Networks", "네트워크 검색"),
                               inni_wifi_is_scanning() ? TR("Scanning...", "검색 중...") : TR("Find nearby access points", "주변 Wi-Fi 찾기"));
            draw_meui_value_pill(x, y, w, row_h, sel, inni_wifi_is_scanning() ? "..." : TR("Scan", "검색"), true);
        } else {
            struct inni_wifi_network *n = &g_wifi_nets[i - 2];
            char sub[64];
            snprintf(sub, sizeof(sub), "%s  |  %d dBm", n->secured ? TR("Secured", "보안") : TR("Open", "개방"), n->rssi);
            draw_meui_row_base(x, y, w, row_h, sel, n->secured ? "lock" : "wifi", n->ssid, sub);
            draw_meui_value_pill(x, y, w, row_h, sel,
                                 n->connected ? TR("Connected", "연결됨") : (n->saved ? TR("Saved", "저장됨") : TR("Join", "연결")),
                                 n->connected);
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, 62, UI_H - 72, sc, visible, total);
}

static void render_meui_bt_page(void)
{
    draw_meui_header(TR("Bluetooth", "블루투스"), "bluetooth");
    int total = 2 + g_bt_item_count;
    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_BT, g_bt_sel, total, visible);
    int first = (int)floorf(sc) - 1; if (first < 0) first = 0;
    int last = first + visible + 3; if (last > total) last = total;

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = first; i < last; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (i == g_bt_sel);
        if (i == 0) {
            draw_meui_row_base(x, y, w, row_h, sel, "bluetooth", TR("Bluetooth", "블루투스"), inni_bt_get_status_str());
            draw_meui_toggle(x, y, w, row_h, sel, inni_bt_is_enabled());
        } else if (i == 1) {
            bool sc_on = inni_bt_is_scanning() || inni_bt_ble_is_scanning();
            draw_meui_row_base(x, y, w, row_h, sel, "refresh-cw", TR("Scan Devices", "장치 검색"),
                               sc_on ? TR("Scanning Audio & BLE HID...", "오디오 및 BLE HID 검색 중...") : TR("Classic A2DP + BLE Keyboards", "A2DP 오디오 및 BLE 키보드"));
            draw_meui_value_pill(x, y, w, row_h, sel, sc_on ? "..." : TR("Scan", "검색"), true);
        } else {
            struct bt_ui_item *d = &g_bt_items[i - 2];
            const char *sub = d->is_ble
                ? (d->has_hid ? TR("BLE HID Keyboard/Mouse", "BLE HID 키보드/마우스") : TR("BLE Device", "BLE 장치"))
                : TR("Classic A2DP Audio", "A2DP 오디오");
            draw_meui_row_base(x, y, w, row_h, sel, d->connected ? "bluetooth-connected" : "bluetooth", d->name, sub);
            draw_meui_value_pill(x, y, w, row_h, sel, d->connected ? TR("Connected", "연결됨") : TR("Pair", "연결"), d->connected);
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, 62, UI_H - 72, sc, visible, total);
}

static void render_meui_perms_page(void)
{
    draw_meui_header(TR("Permissions", "권한"), "lock");
    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_PERMS, g_perms_sel, PERM_COUNT, visible);
    int first = (int)floorf(sc) - 1; if (first < 0) first = 0;
    int last = first + visible + 3; if (last > PERM_COUNT) last = PERM_COUNT;

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = first; i < last; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (i == g_perms_sel);
        switch (i) {
        case PERM_JS:
            draw_meui_row_base(x, y, w, row_h, sel, "terminal", "JavaScript", TR("Run webpage scripts", "웹페이지 스크립트 실행"));
            draw_meui_toggle(x, y, w, row_h, sel, g_perms.allow_js);
            break;
        case PERM_POPUPS:
            draw_meui_row_base(x, y, w, row_h, sel, "globe", TR("Pop-ups", "팝업"), TR("Allow automatic new windows", "자동 새 창 열기 허용"));
            draw_meui_toggle(x, y, w, row_h, sel, g_perms.allow_popups);
            break;
        case PERM_GEO:
            draw_meui_row_base(x, y, w, row_h, sel, "globe", TR("Location", "위치"), TR("Allow geolocation requests", "위치 정보 요청 허용"));
            draw_meui_toggle(x, y, w, row_h, sel, g_perms.allow_geolocation);
            break;
        case PERM_MEDIA:
            draw_meui_row_base(x, y, w, row_h, sel, "camera", TR("Camera & Mic", "카메라 및 마이크"), TR("Allow WebRTC media access", "WebRTC 미디어 접근 허용"));
            draw_meui_toggle(x, y, w, row_h, sel, g_perms.allow_media);
            break;
        case PERM_NOTIF:
            draw_meui_row_base(x, y, w, row_h, sel, "info", TR("Notifications", "알림"), TR("Allow site notification prompts", "웹사이트 알림 허용"));
            draw_meui_toggle(x, y, w, row_h, sel, g_perms.allow_notifications);
            break;
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, 62, UI_H - 72, sc, visible, PERM_COUNT);
}

static void render_meui_a11y_page(void)
{
    draw_meui_header(TR("Accessibility", "접근성"), "sliders");
    const int list_top = 60, row_h = 68, gap = 6, step = row_h + gap, visible = 4;
    float sc = get_smooth_list_scroll(MODE_A11Y, g_a11y_sel, A11Y_COUNT, visible);

    gfx_set_clip_y(58, UI_H - 4);
    const int x = 10, w = UI_W - 30;
    for (int i = 0; i < A11Y_COUNT; i++) {
        int y = list_top + (int)roundf(((float)i - sc) * (float)step);
        bool sel = (i == g_a11y_sel);
        switch (i) {
        case A11Y_MIN_FONT: {
            char fbuf[16];
            if (g_a11y.min_font_size == 0) snprintf(fbuf, sizeof(fbuf), "%s", TR("Auto", "자동"));
            else snprintf(fbuf, sizeof(fbuf), "%dpx", g_a11y.min_font_size);
            draw_meui_row_base(x, y, w, row_h, sel, "type", TR("Minimum Font Size", "최소 글꼴 크기"),
                               TR("Smallest allowed webpage text", "웹페이지 최소 글꼴 크기"));
            draw_meui_value_pill(x, y, w, row_h, sel, fbuf, true);
            break;
        }
        case A11Y_HIGH_CONTRAST:
            draw_meui_row_base(x, y, w, row_h, sel, "sun", TR("High Contrast", "고대비"),
                               TR("Boost contrast & focus ring", "대비 및 포커스 테두리 강화"));
            draw_meui_toggle(x, y, w, row_h, sel, g_a11y.high_contrast);
            break;
        case A11Y_FORCE_DARK:
            draw_meui_row_base(x, y, w, row_h, sel, "sun", TR("Force Dark Web", "강제 다크 웹"),
                               TR("Invert light-only webpages", "밝은 웹페이지 반전"));
            draw_meui_toggle(x, y, w, row_h, sel, g_a11y.force_dark_pages);
            break;
        case A11Y_SPATIAL_NAV:
            draw_meui_row_base(x, y, w, row_h, sel, "sliders", TR("Spatial Focus Nav", "공간 포커스 탐색"),
                               TR("Clickwheel link navigation", "클릭휠 링크 탐색"));
            draw_meui_toggle(x, y, w, row_h, sel, g_a11y.spatial_nav);
            break;
        }
    }
    gfx_reset_clip();
}

static void render_browser_screen(void)
{
    gfx_refresh_a11y_palette();
    gfx_marquee_begin_frame();
    gfx_set_marquee_active(true);
    const struct y1_browser_state *st = y1_wpe_host_get_state();

    if (g_mode == MODE_HISTORY) render_meui_history_page();
    else if (g_mode == MODE_SETTINGS) render_meui_settings_page();
    else if (g_mode == MODE_WIFI) render_meui_wifi_page();
    else if (g_mode == MODE_BT) render_meui_bt_page();
    else if (g_mode == MODE_PERMS) render_meui_perms_page();
    else if (g_mode == MODE_A11Y) render_meui_a11y_page();
    else {
#ifdef HAVE_WPE_WEBKIT
        bool dirty = false;
        const uint32_t *page_fb = y1_wpe_backend_get_frame(&dirty);
        (void)dirty;
        gfx_blit_xrgb8888(page_fb);
#else
        gfx_clear(COL_SURFACE);
#endif
        render_status_bar(st);
        if (g_mode == MODE_PAGE && g_mouse_visible && (now_ms() - g_mouse_last_ms) < 6000ULL) {
            draw_mouse_cursor(g_mouse_x, g_mouse_y);
        } else if (g_mode == MODE_MENU) {
            render_menu_overlay(st);
        } else if (g_mode == MODE_URL_KB) {
            gfx_frost_region(20, UI_H, 8, 120);
            render_meui_osk();
        }
    }

    if (g_modal == MODAL_SLIDER_VOL) {
        render_meui_slider_modal(TR("Volume", "음량"), g_audio_vol, 0, 100, "%");
    } else if (g_modal == MODAL_SLIDER_BRIGHT) {
        render_meui_slider_modal(TR("Brightness", "화면 밝기"), g_brightness, 1, 100, "%");
    } else if (g_modal == MODAL_CHOICE_FONT) {
        int cur = 0;
        int nf = (int)(sizeof(k_font_sizes) / sizeof(k_font_sizes[0]));
        for (int i = 0; i < nf; i++) if (k_font_sizes[i] == g_a11y.min_font_size) cur = i;
        render_meui_choice_modal(TR("Minimum Font Size", "최소 글꼴 크기"), cur, nf,
                                 k_font_labels_en, k_font_labels_ko);
    } else if (g_modal == MODAL_CHOICE_SEARCH) {
        render_meui_choice_modal(TR("Search Engine", "검색 엔진"), g_search_engine, SE_COUNT,
                                 k_se_names_en, k_se_names_ko);
    } else if (g_modal == MODAL_CONFIRM_CLEAR_HIST) {
        render_meui_confirm_modal(TR("Clear History?", "방문 기록을 지울까요?"),
                                  TR("All browsing history will be removed.", "모든 방문 기록이 삭제됩니다."));
    } else if (g_modal == MODAL_CONFIRM_CLEAR_CACHE) {
        render_meui_confirm_modal(TR("Clear Cache?", "캐시를 삭제할까요?"),
                                  TR("Cached web files will be deleted.", "캐시된 웹 파일이 삭제됩니다."));
    } else if (g_modal == MODAL_CONFIRM_EXIT) {
        render_meui_confirm_modal(TR("Exit Browser?", "브라우저를 종료할까요?"),
                                  TR("Return to the Y1 launcher.", "Y1 런처로 돌아갑니다."));
    }

    draw_meui_toast_overlay();

    gfx_present();
    y1_wpe_backend_mark_presented();
}

/* =========================================================================
 * Input Handling (FWD=Down/+1, BACK=Up/-1)
 * ========================================================================= */
static void handle_menu_select(void)
{
    if (g_menu_sel == MITEM_BACK) {
        y1_wpe_host_go_back();
        g_mode = MODE_PAGE;
    } else if (g_menu_sel == MITEM_FORWARD) {
        y1_wpe_host_go_forward();
        g_mode = MODE_PAGE;
    } else if (g_menu_sel == MITEM_RELOAD) {
        y1_wpe_host_reload();
        g_mode = MODE_PAGE;
    } else if (g_menu_sel == MITEM_HOME) {
        y1_wpe_host_load_url(g_home_url);
        g_mode = MODE_PAGE;
    } else if (g_menu_sel == MITEM_PRIVATE) {
        g_private_mode = !g_private_mode;
        show_toast(g_private_mode ? TR("Private Mode: ON", "시크릿 모드: 켜짐")
                                  : TR("Private Mode: OFF", "시크릿 모드: 꺼짐"), 1200);
    } else if (g_menu_sel == MITEM_SETTINGS) {
        g_set_sel = 0;
        g_mode = MODE_SETTINGS;
    } else if (g_menu_sel == MITEM_PAGE_CARD) {
        open_osk(OSK_URL, y1_wpe_host_get_state()->url, NULL);
        g_mode = MODE_URL_KB;
    } else if (g_menu_sel == MITEM_SEARCH_PILL) {
        open_osk(OSK_URL, "", NULL);
        g_mode = MODE_URL_KB;
    } else if (g_menu_sel == MITEM_ADD_FAV) {
        bookmarks_add_current();
    } else if (g_menu_sel == menu_history_item_idx()) {
        g_history_sel = 0;
        g_mode = MODE_HISTORY;
    } else if (g_menu_sel == menu_clear_cookies_item_idx()) {
        y1_wpe_host_clear_page_cookies();
        show_toast(TR("Page cookies cleared", "이 페이지 쿠키가 삭제되었습니다"), 1500);
    } else if (g_menu_sel >= MITEM_FAV_BASE) {
        int fi = g_menu_sel - MITEM_FAV_BASE;
        if (fi >= 0 && fi < g_bookmark_count) {
            y1_wpe_host_load_url(g_bookmarks[fi].url);
            g_mode = MODE_PAGE;
        }
    }
}

static void handle_select_long_press(void)
{
    if (g_mode == MODE_PAGE) {
        enter_sleep_mode();
        return;
    }
    if (g_mode == MODE_MENU && g_menu_sel >= MITEM_FAV_BASE && g_menu_sel < menu_history_item_idx()) {
        int fi = g_menu_sel - MITEM_FAV_BASE;
        if (fi >= 0 && fi < g_bookmark_count) {
            bookmarks_remove(fi);
            int total = menu_total_items();
            if (g_menu_sel >= total) g_menu_sel = total - 1;
            ensure_menu_sel_visible();
        }
    } else if (g_mode == MODE_HISTORY && g_history_sel >= 1) {
        int hi = g_history_sel - 1;
        if (hi >= 0 && hi < g_history_count) {
            history_remove(hi);
            if (g_history_sel > g_history_count) g_history_sel = g_history_count;
        }
    } else if (g_mode == MODE_WIFI && g_wifi_sel >= 2) {
        int ni = g_wifi_sel - 2;
        if (ni >= 0 && ni < g_wifi_net_count) {
            inni_wifi_forget(g_wifi_nets[ni].ssid);
            show_toast(TR("Forgot Wi-Fi network", "Wi-Fi 네트워크 삭제됨"), 1400);
            refresh_wifi_list();
        }
    }
}

static void br_osk_insert_text(const char *s)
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

static void br_osk_backspace_at_cursor(void)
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
        g_mode = (g_osk_purpose == OSK_WIFI_PSK) ? MODE_WIFI
               : (g_osk_purpose == OSK_HOMEPAGE) ? MODE_SETTINGS
               : (g_osk_purpose == OSK_WEB_INPUT) ? MODE_PAGE : MODE_MENU;
        return;
    }
    if (btn == INNI_BTN_PLAY) {
        submit_osk();
        g_mode = (g_osk_purpose == OSK_WIFI_PSK) ? MODE_WIFI
               : (g_osk_purpose == OSK_HOMEPAGE) ? MODE_SETTINGS : MODE_PAGE;
        return;
    }
    int rlen = br_osk_row_len(g_osk_row);
    if (btn == INNI_BTN_SCROLL_FWD) {
        g_osk_row = (g_osk_row + 1) % 4;
        int nl = br_osk_row_len(g_osk_row);
        if (g_osk_col >= nl) g_osk_col = nl - 1;
    } else if (btn == INNI_BTN_SCROLL_BACK) {
        g_osk_row = (g_osk_row + 3) % 4;
        int nl = br_osk_row_len(g_osk_row);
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
                br_osk_insert_text(rk[g_osk_col]);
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
                    g_osk_shift = (g_osk_shift + 1) % 3;
            } else if (g_osk_col == n + 1) {
                br_osk_backspace_at_cursor();
            } else if (g_osk_col >= 1 && g_osk_col <= n) {
                br_osk_insert_text(rk[g_osk_col - 1]);
                if (g_osk_page == 0 && g_osk_shift == 1) g_osk_shift = 0;
            }
        } else if (g_osk_row == 3) {
            int adj_col = has_globe ? g_osk_col : (g_osk_col + 1);
            if (adj_col == 0) {
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                g_osk_cursor = g_osk_len;
                g_osk_lang = inni_kbd_next_enabled_lang(kcfg.enabled_langs_mask, g_osk_lang);
                g_osk_page = 0;
                g_osk_shift = 0;
            } else if (adj_col == 1) {
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                g_osk_page = g_osk_page ? 0 : 1;
                g_osk_shift = 0;
            } else if (adj_col == 2) {
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                if (g_osk_cursor > 0) {
                    g_osk_cursor--;
                    while (g_osk_cursor > 0 && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                        g_osk_cursor--;
                }
            } else if (adj_col == 3) {
                hime_commit(&g_osk_ime, g_osk_buf);
                g_osk_len = (int)strlen(g_osk_buf);
                if (g_osk_cursor < g_osk_len) {
                    g_osk_cursor++;
                    while (g_osk_cursor < g_osk_len && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                        g_osk_cursor++;
                }
            } else if (adj_col == 4) {
                br_osk_insert_text(" ");
            } else if (adj_col == 5) {
                submit_osk();
                g_mode = (g_osk_purpose == OSK_WIFI_PSK) ? MODE_WIFI
                       : (g_osk_purpose == OSK_HOMEPAGE) ? MODE_SETTINGS : MODE_PAGE;
            }
        }
    }
}

static void handle_modal_button(uint32_t btn)
{
    if (g_modal == MODAL_SLIDER_VOL) {
        if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_RIGHT) apply_audio_volume(g_audio_vol + 5);
        else if (btn == INNI_BTN_SCROLL_BACK || btn == INNI_BTN_LEFT) apply_audio_volume(g_audio_vol - 5);
        else if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU) { browser_conf_save(); g_modal = MODAL_NONE; }
        return;
    }
    if (g_modal == MODAL_SLIDER_BRIGHT) {
        if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_RIGHT) apply_brightness(g_brightness + 5);
        else if (btn == INNI_BTN_SCROLL_BACK || btn == INNI_BTN_LEFT) apply_brightness(g_brightness - 5);
        else if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU) { browser_conf_save(); g_modal = MODAL_NONE; }
        return;
    }
    if (g_modal == MODAL_CHOICE_FONT) {
        int nf = (int)(sizeof(k_font_sizes) / sizeof(k_font_sizes[0]));
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_choice_sel, nf, +1, 100 + g_modal);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_choice_sel, nf, -1, 100 + g_modal);
        else if (btn == INNI_BTN_MENU) g_modal = MODAL_NONE;
        else if (btn == INNI_BTN_SELECT) {
            g_a11y.min_font_size = k_font_sizes[g_choice_sel];
            y1_wpe_host_apply_a11y(&g_a11y);
            browser_conf_save();
            g_modal = MODAL_NONE;
        }
        return;
    }
    if (g_modal == MODAL_CHOICE_SEARCH) {
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_choice_sel, SE_COUNT, +1, 100 + g_modal);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_choice_sel, SE_COUNT, -1, 100 + g_modal);
        else if (btn == INNI_BTN_MENU) g_modal = MODAL_NONE;
        else if (btn == INNI_BTN_SELECT) {
            g_search_engine = g_choice_sel;
            browser_conf_save();
            show_toast(TR("Search engine updated", "검색 엔진이 변경되었습니다"), 1400);
            g_modal = MODAL_NONE;
        }
        return;
    }
    if (g_modal == MODAL_CONFIRM_CLEAR_HIST || g_modal == MODAL_CONFIRM_CLEAR_CACHE ||
        g_modal == MODAL_CONFIRM_EXIT) {
        if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK ||
            btn == INNI_BTN_LEFT || btn == INNI_BTN_RIGHT) {
            g_confirm_sel = 1 - g_confirm_sel;
        } else if (btn == INNI_BTN_MENU) {
            g_modal = MODAL_NONE;
        } else if (btn == INNI_BTN_SELECT) {
            enum modal_kind mk = g_modal;
            g_modal = MODAL_NONE;
            if (g_confirm_sel == 1) {
                if (mk == MODAL_CONFIRM_CLEAR_HIST) history_clear();
                else if (mk == MODAL_CONFIRM_CLEAR_CACHE) {
                    y1_wpe_host_clear_cache();
                    show_toast(TR("Cache cleared", "캐시가 삭제되었습니다"), 1500);
                } else if (mk == MODAL_CONFIRM_EXIT) g_running = false;
            }
        }
    }
}

static void handle_button_press(uint32_t btn)
{
    gfx_marquee_reset();
    if (g_modal != MODAL_NONE) {
        handle_modal_button(btn);
        return;
    }
    if (g_mode == MODE_MENU) {
        int total = menu_total_items();
        if (btn == INNI_BTN_SCROLL_FWD) {
            step_list_sel(&g_menu_sel, total, +1, MODE_MENU);
            ensure_menu_sel_visible();
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            step_list_sel(&g_menu_sel, total, -1, MODE_MENU);
            ensure_menu_sel_visible();
        } else if (btn == INNI_BTN_LEFT) {
            y1_wpe_host_adjust_zoom(-0.10f);
            g_saved_zoom_pct = (int)(y1_wpe_host_get_state()->zoom * 100.0f + 0.5f);
            browser_conf_save();
        } else if (btn == INNI_BTN_RIGHT) {
            y1_wpe_host_adjust_zoom(+0.10f);
            g_saved_zoom_pct = (int)(y1_wpe_host_get_state()->zoom * 100.0f + 0.5f);
            browser_conf_save();
        } else if (btn == INNI_BTN_MENU) {
            g_mode = MODE_PAGE;
        } else if (btn == INNI_BTN_PLAY) {
            y1_wpe_host_go_forward();
            g_mode = MODE_PAGE;
        }
        return;
    }

    if (g_mode == MODE_HISTORY) {
        int total = 1 + g_history_count;
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_history_sel, total, +1, MODE_HISTORY);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_history_sel, total, -1, MODE_HISTORY);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_MENU;
        return;
    }

    if (g_mode == MODE_SETTINGS) {
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_set_sel, SET_COUNT, +1, MODE_SETTINGS);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_set_sel, SET_COUNT, -1, MODE_SETTINGS);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_MENU;
        else if (btn == INNI_BTN_SELECT) {
            if (g_set_sel == SET_THEME) { apply_theme(!g_dark_mode); browser_conf_save(); }
            else if (g_set_sel == SET_SEARCH_ENGINE) {
                g_choice_sel = g_search_engine;
                open_modal(MODAL_CHOICE_SEARCH);
            } else if (g_set_sel == SET_HOMEPAGE) {
                open_osk(OSK_HOMEPAGE, g_home_url, NULL);
                g_mode = MODE_URL_KB;
            } else if (g_set_sel == SET_WIFI) { refresh_wifi_list(); g_wifi_sel = 0; g_mode = MODE_WIFI; }
            else if (g_set_sel == SET_BT) { refresh_bt_list(); g_bt_sel = 0; g_mode = MODE_BT; }
            else if (g_set_sel == SET_VOLUME) open_modal(MODAL_SLIDER_VOL);
            else if (g_set_sel == SET_BRIGHTNESS) open_modal(MODAL_SLIDER_BRIGHT);
            else if (g_set_sel == SET_PERMS) { g_perms_sel = 0; g_mode = MODE_PERMS; }
            else if (g_set_sel == SET_A11Y) { g_a11y_sel = 0; g_mode = MODE_A11Y; }
            else if (g_set_sel == SET_POWERSAVE) {
                g_power_save = !g_power_save;
                browser_conf_save();
                update_browser_cpu_governor(now_ms(), true);
            } else if (g_set_sel == SET_CLEAR_CACHE) {
                g_confirm_sel = 0;
                open_modal(MODAL_CONFIRM_CLEAR_CACHE);
            } else if (g_set_sel == SET_EXIT) {
                g_confirm_sel = 0;
                open_modal(MODAL_CONFIRM_EXIT);
            }
        }
        return;
    }

    if (g_mode == MODE_PERMS) {
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_perms_sel, PERM_COUNT, +1, MODE_PERMS);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_perms_sel, PERM_COUNT, -1, MODE_PERMS);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_SETTINGS;
        else if (btn == INNI_BTN_SELECT) {
            if (g_perms_sel == PERM_JS) g_perms.allow_js = !g_perms.allow_js;
            else if (g_perms_sel == PERM_POPUPS) g_perms.allow_popups = !g_perms.allow_popups;
            else if (g_perms_sel == PERM_GEO) g_perms.allow_geolocation = !g_perms.allow_geolocation;
            else if (g_perms_sel == PERM_MEDIA) g_perms.allow_media = !g_perms.allow_media;
            else if (g_perms_sel == PERM_NOTIF) g_perms.allow_notifications = !g_perms.allow_notifications;
            y1_wpe_host_apply_perms(&g_perms);
            browser_conf_save();
        }
        return;
    }

    if (g_mode == MODE_A11Y) {
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_a11y_sel, A11Y_COUNT, +1, MODE_A11Y);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_a11y_sel, A11Y_COUNT, -1, MODE_A11Y);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_SETTINGS;
        else if (btn == INNI_BTN_SELECT) {
            if (g_a11y_sel == A11Y_MIN_FONT) {
                int nf = (int)(sizeof(k_font_sizes) / sizeof(k_font_sizes[0]));
                g_choice_sel = 0;
                for (int i = 0; i < nf; i++) if (k_font_sizes[i] == g_a11y.min_font_size) g_choice_sel = i;
                open_modal(MODAL_CHOICE_FONT);
            } else if (g_a11y_sel == A11Y_HIGH_CONTRAST) {
                g_a11y.high_contrast = !g_a11y.high_contrast;
                y1_wpe_host_apply_a11y(&g_a11y);
                browser_conf_save();
            } else if (g_a11y_sel == A11Y_FORCE_DARK) {
                g_a11y.force_dark_pages = !g_a11y.force_dark_pages;
                y1_wpe_host_apply_a11y(&g_a11y);
                browser_conf_save();
            } else if (g_a11y_sel == A11Y_SPATIAL_NAV) {
                g_a11y.spatial_nav = !g_a11y.spatial_nav;
                y1_wpe_host_apply_a11y(&g_a11y);
                browser_conf_save();
            }
        }
        return;
    }

    if (g_mode == MODE_WIFI) {
        int total = 2 + g_wifi_net_count;
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_wifi_sel, total, +1, MODE_WIFI);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_wifi_sel, total, -1, MODE_WIFI);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_SETTINGS;
        return;
    }

    if (g_mode == MODE_BT) {
        int total = 2 + g_bt_item_count;
        if (btn == INNI_BTN_SCROLL_FWD) step_list_sel(&g_bt_sel, total, +1, MODE_BT);
        else if (btn == INNI_BTN_SCROLL_BACK) step_list_sel(&g_bt_sel, total, -1, MODE_BT);
        else if (btn == INNI_BTN_MENU) g_mode = MODE_SETTINGS;
        else if (btn == INNI_BTN_SELECT) {
            if (g_bt_sel == 0) {
                inni_bt_set_enabled(!inni_bt_is_enabled());
                show_toast(inni_bt_is_enabled() ? TR("Bluetooth Enabled", "블루투스 켜짐")
                                              : TR("Bluetooth Disabled", "블루투스 꺼짐"), 1200);
            } else if (g_bt_sel == 1) {
                inni_bt_start_scan();
                inni_bt_ble_start_scan();
                show_toast(TR("Scanning Audio & BLE HID...", "오디오 및 BLE HID 검색 중..."), 1500);
                refresh_bt_list();
            } else {
                int di = g_bt_sel - 2;
                if (di >= 0 && di < g_bt_item_count) {
                    struct bt_ui_item *d = &g_bt_items[di];
                    if (d->is_ble) {
                        if (d->connected) inni_bt_ble_disconnect(d->bdaddr);
                        else inni_bt_ble_connect(d->bdaddr, d->addr_type);
                    } else {
                        if (d->connected) inni_bt_disconnect();
                        else inni_bt_connect_device(d->bdaddr);
                    }
                    show_toast(d->connected ? TR("Disconnecting...", "연결 해제 중...")
                                            : TR("Connecting...", "연결 중..."), 1400);
                }
            }
        }
        return;
    }

    if (g_mode == MODE_URL_KB) {
        handle_osk_button(btn);
        return;
    }

    /* MODE_PAGE: Spatial focus nav; Menu = Escape, Double-click Menu = Go Back */
    if (btn == INNI_BTN_SCROLL_FWD) y1_wpe_host_send_key(Y1_BKEY_DOWN);
    else if (btn == INNI_BTN_SCROLL_BACK) y1_wpe_host_send_key(Y1_BKEY_UP);
    else if (btn == INNI_BTN_LEFT) y1_wpe_host_send_key(Y1_BKEY_LEFT);
    else if (btn == INNI_BTN_RIGHT) y1_wpe_host_send_key(Y1_BKEY_RIGHT);
    else if (btn == INNI_BTN_MENU) {
        uint64_t t = now_ms();
        if ((t - g_last_menu_click_ms) <= 380) {
            g_last_menu_click_ms = 0;
            y1_wpe_host_go_back();
        } else {
            g_last_menu_click_ms = t;
            y1_wpe_host_send_keysym(0xff1bu /* WPE_KEY_Escape */, 1);
        }
    } else if (btn == INNI_BTN_PLAY) {
        /* Reset focus to top iconic row whenever opening menu */
        g_menu_sel = MITEM_BACK;
        g_menu_scroll_target = 0.0f;
        g_menu_scroll_anim = 0.0f;
        g_menu_frost_ready = false;
        g_mode = MODE_MENU;
    }
}

static void handle_select_short_release(void)
{
    if (g_mode == MODE_PAGE) {
        y1_wpe_host_send_key(Y1_BKEY_OK);
        y1_wpe_host_probe_text_input();
        return;
    }
    if (g_mode == MODE_MENU) {
        handle_menu_select();
    } else if (g_mode == MODE_HISTORY) {
        if (g_history_sel == 0) {
            g_confirm_sel = 0;
            open_modal(MODAL_CONFIRM_CLEAR_HIST);
        } else {
            int hi = g_history_sel - 1;
            if (hi >= 0 && hi < g_history_count) {
                y1_wpe_host_load_url(g_history[hi].url);
                g_mode = MODE_PAGE;
            }
        }
    } else if (g_mode == MODE_WIFI) {
        if (g_wifi_sel == 0) {
            inni_wifi_set_enabled(!inni_wifi_is_enabled());
            show_toast(inni_wifi_is_enabled() ? TR("Wi-Fi Enabled", "Wi-Fi 켜짐")
                                            : TR("Wi-Fi Disabled", "Wi-Fi 꺼짐"), 1200);
        } else if (g_wifi_sel == 1) {
            inni_wifi_start_scan();
            show_toast(TR("Scanning Wi-Fi...", "Wi-Fi 검색 중..."), 1500);
            refresh_wifi_list();
        } else {
            int ni = g_wifi_sel - 2;
            if (ni >= 0 && ni < g_wifi_net_count) {
                struct inni_wifi_network *n = &g_wifi_nets[ni];
                if (n->connected) {
                    inni_wifi_disconnect();
                    show_toast(TR("Disconnecting Wi-Fi...", "Wi-Fi 연결 해제 중..."), 1200);
                } else if (n->secured && !n->saved) {
                    open_osk(OSK_WIFI_PSK, "", n->ssid);
                    g_mode = MODE_URL_KB;
                } else {
                    inni_wifi_connect(n->ssid, n->psk);
                    show_toast(TR("Connecting...", "연결 중..."), 1500);
                }
            }
        }
    }
}

static bool process_ble_hid_events(void)
{
    bool any = false;
    for (;;) {
        struct hid_pkt pkt;
        pthread_mutex_lock(&g_hid_mtx);
        if (g_hid_q_tail == g_hid_q_head) {
            pthread_mutex_unlock(&g_hid_mtx);
            break;
        }
        pkt = g_hid_q[g_hid_q_tail];
        g_hid_q_tail = (g_hid_q_tail + 1) % HID_Q_SIZE;
        pthread_mutex_unlock(&g_hid_mtx);

        any = true;
        if (pkt.len == 8) {
            /* Standard 8-byte HID Boot Keyboard Report: [mod, reserved, k0..k5] */
            bool shift = (pkt.data[0] & 0x22u) != 0;
            for (int i = 2; i < 8; i++) {
                uint8_t kc = pkt.data[i];
                if (kc == 0 || kc == 1) continue;
                bool already = false;
                for (int j = 0; j < 6; j++) if (g_hid_prev_keys[j] == kc) { already = true; break; }
                if (already) continue;

                if (g_mode == MODE_URL_KB) {
                    if (kc == 0x28) { /* Enter */
                        submit_osk();
                        g_mode = (g_osk_purpose == OSK_WIFI_PSK) ? MODE_WIFI
                               : (g_osk_purpose == OSK_HOMEPAGE) ? MODE_SETTINGS : MODE_PAGE;
                    } else if (kc == 0x29) { /* Escape */
                        g_mode = (g_osk_purpose == OSK_WIFI_PSK) ? MODE_WIFI
                               : (g_osk_purpose == OSK_HOMEPAGE) ? MODE_SETTINGS
                               : (g_osk_purpose == OSK_WEB_INPUT) ? MODE_PAGE : MODE_MENU;
                    } else if (kc == 0x2A) { /* Backspace */
                        hime_backspace(&g_osk_ime, g_osk_buf);
                        g_osk_len = (int)strlen(g_osk_buf);
                    } else {
                        uint32_t ch = hid_keycode_to_ascii(kc, shift);
                        if (ch >= 0x20 && ch < 0x7F && g_osk_len < (int)sizeof(g_osk_buf) - 1) {
                            hime_commit(&g_osk_ime, g_osk_buf);
                            g_osk_len = (int)strlen(g_osk_buf);
                            if (g_osk_len < (int)sizeof(g_osk_buf) - 1) {
                                g_osk_buf[g_osk_len++] = (char)ch;
                                g_osk_buf[g_osk_len] = '\0';
                            }
                        }
                    }
                } else if (g_mode == MODE_PAGE) {
                    uint32_t ch = hid_keycode_to_ascii(kc, shift);
                    if (ch) y1_wpe_host_send_keysym(ch, kc);
                    else if (kc == 0x28) y1_wpe_host_send_key(Y1_BKEY_OK);
                    else if (kc == 0x29) y1_wpe_host_send_keysym(0xff1bu /* Escape */, 1);
                    else if (kc == 0x2A) y1_wpe_host_send_keysym(0xff08u /* BackSpace */, 14);
                    else if (kc == 0x2B) y1_wpe_host_send_keysym(0xff09u /* Tab */, 15);
                    else if (kc == 0x4A) y1_wpe_host_send_keysym(0xff50u /* Home */, 102);
                    else if (kc == 0x4B) y1_wpe_host_send_keysym(0xff55u /* Page_Up */, 104);
                    else if (kc == 0x4C) y1_wpe_host_send_keysym(0xffffu /* Delete */, 111);
                    else if (kc == 0x4D) y1_wpe_host_send_keysym(0xff57u /* End */, 107);
                    else if (kc == 0x4E) y1_wpe_host_send_keysym(0xff56u /* Page_Down */, 109);
                    else if (kc == 0x4F) y1_wpe_host_send_key(Y1_BKEY_RIGHT);
                    else if (kc == 0x50) y1_wpe_host_send_key(Y1_BKEY_LEFT);
                    else if (kc == 0x51) y1_wpe_host_send_key(Y1_BKEY_DOWN);
                    else if (kc == 0x52) y1_wpe_host_send_key(Y1_BKEY_UP);
                }
            }
            memcpy(g_hid_prev_keys, &pkt.data[2], 6);
        } else if (pkt.len >= 3 && pkt.len <= 6) {
            /* Standard BLE HOGP Boot Mouse Report: [buttons, dx, dy, (wheel)] */
            uint8_t btns = pkt.data[0] & 0x07u;
            int dx = (int)(int8_t)pkt.data[1];
            int dy = (int)(int8_t)pkt.data[2];
            int wheel = (pkt.len >= 4) ? (int)(int8_t)pkt.data[3] : 0;

            g_mouse_x += dx;
            g_mouse_y += dy;
            if (g_mouse_x < 0) g_mouse_x = 0;
            if (g_mouse_x >= UI_W) g_mouse_x = UI_W - 1;
            if (g_mouse_y < 20) g_mouse_y = 20;
            if (g_mouse_y >= UI_H) g_mouse_y = UI_H - 1;
            g_mouse_visible = true;
            g_mouse_last_ms = now_ms();

            int wx = g_mouse_x;
            int wy = g_mouse_y - 20;
            if (g_mode == MODE_PAGE) {
                if (dx != 0 || dy != 0)
                    y1_wpe_host_send_pointer_move(wx, wy, btns);
                uint8_t diff = btns ^ g_mouse_buttons;
                if (diff & 1u)
                    y1_wpe_host_send_pointer_button(wx, wy, 1, (btns & 1u) != 0, btns);
                if (diff & 2u)
                    y1_wpe_host_send_pointer_button(wx, wy, 3, (btns & 2u) != 0, btns);
                if (diff & 4u)
                    y1_wpe_host_send_pointer_button(wx, wy, 2, (btns & 4u) != 0, btns);
                if (wheel != 0)
                    y1_wpe_host_send_pointer_wheel(wx, wy, wheel);
            }
            g_mouse_buttons = btns;
        }
    }
    return any;
}

int main(int argc, char **argv)
{
    load_system_conf();
    browser_conf_load();

    const char *start_url = g_last_url[0] ? g_last_url : g_home_url;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--menu") == 0) g_mode = MODE_MENU;
        else if (strcmp(argv[i], "--settings") == 0) g_mode = MODE_SETTINGS;
        else if (strcmp(argv[i], "--history") == 0) g_mode = MODE_HISTORY;
        else if (strcmp(argv[i], "--dark") == 0) g_dark_mode = true;
        else if (strcmp(argv[i], "--ko") == 0) g_lang = 1;
        else start_url = argv[i];
    }

    if (inni_init() != 0)
        return 1;

    /* Enable Smooth Clickwheel identically to MeUI when configured in ConfigApp */
    {
        struct inni_wheel_config wcfg;
        inni_wheel_reload_config();
        inni_wheel_get_config(&wcfg);
        if (wcfg.smooth_enabled && inni_wheel_pads_available())
            inni_wheel_pads_set_enabled(true);
    }

    update_browser_cpu_governor(now_ms(), true);

    inni_wifi_init();
    inni_bt_init();
    inni_mod_ensure_daemon();
    inni_mod_init("browser");
    inni_bt_set_ble_notify_callback(on_ble_hid_notify);
    if (inni_audio_open(44100) == 0)
        apply_audio_volume(g_audio_vol);
    apply_brightness(g_brightness);

    if (!gfx_init()) {
        inni_log("[browser] gfx_init() failed");
        inni_shutdown();
        return 1;
    }
    gfx_set_dark_mode(g_dark_mode);
    bookmarks_load();
    history_load();
    y1_wpe_host_set_callbacks(on_web_text_input_detected, history_record);
    render_browser_screen();

    if (!y1_wpe_host_init(start_url)) {
        inni_log("[browser] y1_wpe_host_init() failed");
        gfx_shutdown();
        inni_shutdown();
        return 1;
    }
    apply_theme(g_dark_mode);
    y1_wpe_host_apply_perms(&g_perms);
    y1_wpe_host_apply_a11y(&g_a11y);
    y1_wpe_host_set_zoom((float)g_saved_zoom_pct / 100.0f);

    render_browser_screen();
    uint64_t last_refresh_ms = now_ms();

    while (g_running) {
        if (inni_mod_is_screen_taken()) {
            inni_mod_ack_takeover();
            while (inni_mod_is_screen_taken() && g_running)
                usleep(40000);
            struct inni_input_event fl;
            while (inni_input_poll(&fl, 0) > 0) {}
            render_browser_screen();
            continue;
        }
        if (g_sleeping) {
            struct inni_input_event sev;
            if (inni_input_poll(&sev, 250) > 0 && sev.button == INNI_BTN_SELECT) {
                if (g_sleep_wait_release) {
                    if (sev.value == 0) g_sleep_wait_release = false;
                } else if (sev.value == 1) {
                    exit_sleep_mode();
                    render_browser_screen();
                }
            }
            continue;
        }

        y1_wpe_host_step();

        bool hid_active = process_ble_hid_events();
        bool frame_dirty = false;
        (void)y1_wpe_backend_get_frame(&frame_dirty);
        bool anim_active = inni_a11y_reduce_motion() ? false : step_animations();
        bool need_redraw = frame_dirty || anim_active || hid_active || gfx_marquee_needs_redraw();

        uint64_t t = now_ms();
        uint64_t hold_thresh = (g_mode == MODE_PAGE) ? 1000ULL : (uint64_t)inni_a11y_long_press_ms();
        if (g_select_held && !g_select_long_fired && (t - g_select_down_ms) >= hold_thresh) {
            g_select_long_fired = true;
            handle_select_long_press();
            if (!g_sleeping)
                need_redraw = true;
        }
        if ((t - last_refresh_ms) >= 500) {
            last_refresh_ms = t;
            if (g_mode == MODE_WIFI) { refresh_wifi_list(); need_redraw = true; }
            else if (g_mode == MODE_BT) { refresh_bt_list(); need_redraw = true; }
            else if (g_toast_msg[0] && t >= g_toast_until) { g_toast_msg[0] = '\0'; need_redraw = true; }
        }

        const struct y1_browser_state *st = y1_wpe_host_get_state();
        {
            static char s_mod_last_url[256] = "";
            if (st->url[0] && strcmp(st->url, s_mod_last_url) != 0) {
                snprintf(s_mod_last_url, sizeof(s_mod_last_url), "%s", st->url);
                inni_mod_publish_kv("page.load", "url", s_mod_last_url);
            }
            struct inni_mod_cmd mcmd;
            while (inni_mod_poll_cmd(&mcmd)) {
                if (strcmp(mcmd.cmd, "open_url") == 0 && mcmd.arg[0]) {
                    y1_wpe_host_load_url(mcmd.arg);
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "set_theme") == 0) {
                    bool dark = (strcasecmp(mcmd.arg, "dark") == 0 ||
                                 strcasecmp(mcmd.arg, "night") == 0 ||
                                 strcmp(mcmd.arg, "1") == 0 || mcmd.ival != 0);
                    apply_theme(dark);
                    browser_conf_save();
                    inni_mod_publish_kv("theme.change", "theme", dark ? "dark" : "light");
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "set_zoom") == 0 && mcmd.ival >= 50 && mcmd.ival <= 200) {
                    g_saved_zoom_pct = mcmd.ival;
                    y1_wpe_host_set_zoom((float)mcmd.ival / 100.0f);
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "set_brightness") == 0) {
                    apply_brightness(mcmd.ival);
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "volume") == 0) {
                    apply_audio_volume(mcmd.ival);
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "reload") == 0) {
                    y1_wpe_host_reload();
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "back") == 0) {
                    y1_wpe_host_go_back();
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "forward") == 0) {
                    y1_wpe_host_go_forward();
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "home") == 0) {
                    y1_wpe_host_load_url(g_home_url);
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "clear_cache") == 0) {
                    y1_wpe_host_clear_cache();
                    need_redraw = true;
                } else if (strcmp(mcmd.cmd, "toast") == 0 && mcmd.arg[0]) {
                    show_toast(mcmd.arg, 1800);
                    need_redraw = true;
                }
            }
        }
        bool busy = frame_dirty || anim_active || st->is_loading;
        bool had_input = false;

        /* Poll & drain ALL queued input events per frame (exact MeUI behavior) */
        struct inni_input_event ev;
        int poll_ms = (busy || (t - g_last_load_ms) < 500ULL) ? 2 : 16;
        if (inni_input_poll(&ev, poll_ms) > 0) {
            do {
                if (ev.button == INNI_BTN_NONE)
                    continue;
                had_input = true;
                bool supports_hold = (g_modal == MODAL_NONE) &&
                                     (g_mode == MODE_PAGE || g_mode == MODE_MENU ||
                                      g_mode == MODE_WIFI || g_mode == MODE_HISTORY);
                if (supports_hold && ev.button == INNI_BTN_SELECT) {
                    if (ev.value == 1) {
                        g_select_held = true;
                        g_select_long_fired = false;
                        g_select_down_ms = now_ms();
                    } else if (ev.value == 0) {
                        if (g_select_held && !g_select_long_fired) {
                            handle_select_short_release();
                            need_redraw = true;
                        }
                        g_select_held = false;
                    }
                } else if (ev.value >= 1 && inni_wheel_button_allowed(ev.button)) {
                    handle_button_press(ev.button);
                    need_redraw = true;
                }
            } while (inni_input_poll(&ev, 0) > 0);
        }

        update_browser_cpu_governor(t, busy || had_input);

        if (need_redraw && !g_sleeping)
            render_browser_screen();
    }

    browser_conf_save();
    inni_mod_shutdown();
    y1_wpe_host_shutdown();
    gfx_shutdown();
    inni_shutdown();

    /* Exit cleanly back to parent ConfigApp when launched as an Applet;
     * only execv ConfigApp when launched standalone on the Y1 device. */
    if (!getenv("Y1_EMU_DIR") && !getenv("Y1_APPLET_HOST")) {
        setenv("LD_LIBRARY_PATH", "/mnt/sdcard/.system/lib:/.system/lib:/lib", 1);
        const char *cfg_paths[] = {
            "/mnt/sdcard/.system/configapp/configapp",
            "/.system/configapp/configapp",
            NULL
        };
        for (int i = 0; cfg_paths[i]; i++) {
            if (access(cfg_paths[i], X_OK) == 0) {
                char *const argv_cfg[] = { (char *)cfg_paths[i], NULL };
                execv(cfg_paths[i], argv_cfg);
            }
        }
    }
    return 0;
}
