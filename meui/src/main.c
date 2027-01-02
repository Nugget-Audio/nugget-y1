#include "ui_gfx.h"
#include "ipod_db.h"
#include "audio_player.h"
#include "album_art.h"
#include "photos.h"
#include "video_player.h"
#include "hangul_ime.h"
#include "lyrics.h"
#include "lang.h"
#include "innilib.h"
#include "books_support.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <pthread.h>

#define SHARED_CONF_PATH "/mnt/sdcard/.system/configapp/settings.conf"
#define MEUI_CONF_PATH   "/mnt/sdcard/.meui/meui.conf"
#define RESUME_CONF_PATH "/mnt/sdcard/.meui/resume.conf"
#define SAFE_VOL_LIMIT   60  /* 60 dB real in-ear safe threshold */

enum screen_id {
    SCR_HOME = 0,
    SCR_COVERFLOW,
    SCR_SONGS,
    SCR_ARTISTS,
    SCR_ARTIST_ALBUMS,
    SCR_ALBUMS,
    SCR_PLAYLISTS,
    SCR_FAV_RATINGS,
    SCR_PHOTO_ALBUMS,
    SCR_PHOTOS,
    SCR_PHOTO_VIEW,
    SCR_VIDEOS_MENU,
    SCR_VIDEOS,
    SCR_VIDEO_PLAY,
    SCR_FILTERED_SONGS,
    SCR_QUEUE,
    SCR_NOW_PLAYING,
    SCR_SEARCH,
    SCR_SETTINGS,
    SCR_ADVANCED_SETTINGS,
    SCR_HOLD_SETTINGS,
    SCR_WALLPAPER,
    SCR_FONT_PICKER,
    SCR_BT_MENU,
    SCR_BT_PAIRED,
    SCR_BT_NEW,
    SCR_BT_FORGET,
    SCR_FM_RADIO,
    SCR_VOICE_REC,
    SCR_BOOKS,
    SCR_BOOK_READ,
    SCR_GENRES,
    SCR_YEARS
};

static int  g_lang = 0;
static int  g_dark_mode = 0;
static int  g_brightness = 50;
static int  g_vol_step = 5;            /* 1, 2, 5, 10 */
static int  g_seek_sec = 10;           /* 5, 10, 15, 30 */
static int  g_use_ipod_db = 1;         /* 1 = iPod DB, 0 = Normal Files */
static int  g_screen_timeout_sec = 15; /* 15, 30, 60, 120, 0 (Never) */
static int  g_hold_enabled = 1;        /* 1 = Double-click MENU toggles HOLD */
static int  g_screen_off_media_keys = 1; /* 1 = Play/Next/Prev work while screen off & not HOLD */
static bool g_hold_active = false;
static bool g_menu_pending = false;
static uint64_t g_menu_last_ms = 0;
static int  g_safe_vol_enabled = 1;    /* 1 = Warn > 60 dB, 0 = Off */
static bool g_should_exit = false;

/* Power, CPU, Screen Timeout, Jack, BT & USB state */
static bool     g_screen_off = false;
static bool     g_wake_swallow_select = false;
static uint64_t g_last_activity_ms = 0;
static int      g_cur_cpu_mode = -1;
static bool     g_usb_was_online = false;
static bool     g_usb_active = false;
static bool     g_usb_charge_only = false;
static bool     g_jack_was_inserted = false;

/* FM Radio state (via liby1) */
static int  g_fm_freq_hz = 89100000;
static bool g_fm_muted   = false;
static int  g_fm_rssi    = 0;
static bool g_fm_stereo  = false;

static void fm_enter(void)
{
    if (inni_bt_is_receiver_mode())
        inni_bt_set_receiver_mode(false);
    player_pause();
    player_wait_audio_closed(200);
    g_fm_muted = false;
    inni_fm_power(true);
    inni_fm_set_mute(false);
    inni_fm_tune(g_fm_freq_hz);
    struct player_status pst;
    player_get_status(&pst);
    player_set_volume(pst.volume_pct);
    g_fm_rssi = inni_fm_get_rssi();
    g_fm_stereo = inni_fm_is_stereo();
}

static void fm_exit(void)
{
    if (inni_fm_is_powered()) {
        inni_fm_power(false);
    }
    g_fm_muted = false;
}

/* Voice Recorder state & worker (48 kHz 16-bit stereo WAV via liby1) */
static pthread_t        g_vrec_thread;
static volatile bool    g_vrec_active   = false;
static volatile bool    g_vrec_paused   = false;
static volatile bool    g_vrec_stop_req = false;
static volatile float   g_vrec_level    = 0.0f;
static volatile uint32_t g_vrec_bytes   = 0;
static int              g_vrec_gain_db  = 18;
static char             g_vrec_path[256] = "";
static char             g_vrec_last_name[96] = "";
static bool             g_vrec_using_headset = false;

static void write_wav_header(FILE *fp, uint32_t data_bytes, uint32_t sample_rate)
{
    uint32_t riff_size = 36 + data_bytes;
    uint32_t byte_rate = sample_rate * 4;
    uint16_t channels = 2, block_align = 4, bits = 16, fmt_pcm = 1;
    uint32_t fmt_size = 16;
    fseek(fp, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, fp);
    fwrite(&riff_size, 4, 1, fp);
    fwrite("WAVEfmt ", 1, 8, fp);
    fwrite(&fmt_size, 4, 1, fp);
    fwrite(&fmt_pcm, 2, 1, fp);
    fwrite(&channels, 2, 1, fp);
    fwrite(&sample_rate, 4, 1, fp);
    fwrite(&byte_rate, 4, 1, fp);
    fwrite(&block_align, 2, 1, fp);
    fwrite(&bits, 2, 1, fp);
    fwrite("data", 1, 4, fp);
    fwrite(&data_bytes, 4, 1, fp);
}

static void *vrec_worker_fn(void *arg)
{
    (void)arg;
    FILE *fp = fopen(g_vrec_path, "wb");
    if (!fp) {
        inni_audio_rec_stop();
        g_vrec_active = false;
        return NULL;
    }
    write_wav_header(fp, 0, 48000);

    int16_t buf[2048];
    uint32_t total_bytes = 0;
    while (!g_vrec_stop_req) {
        ssize_t n = inni_audio_rec_read(buf, sizeof(buf));
        if (n <= 0) {
            usleep(2000);
            continue;
        }
        int peak = 0;
        int samples = (int)(n / 2);
        for (int i = 0; i < samples; i += 2) {
            int av = buf[i] < 0 ? -buf[i] : buf[i];
            if (av > peak) peak = av;
        }
        float lvl = (float)peak / 16384.0f;
        if (lvl > 1.0f) lvl = 1.0f;
        g_vrec_level = g_vrec_level * 0.55f + lvl * 0.45f;

        if (!g_vrec_paused) {
            fwrite(buf, 1, (size_t)n, fp);
            total_bytes += (uint32_t)n;
            g_vrec_bytes = total_bytes;
        }
    }

    write_wav_header(fp, total_bytes, 48000);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    inni_audio_rec_stop();
    g_vrec_level = 0.0f;
    g_vrec_active = false;
    return NULL;
}

static void vrec_start(void)
{
    if (g_vrec_active) return;
    if (inni_bt_is_receiver_mode())
        inni_bt_set_receiver_mode(false);
    fm_exit();
    player_pause();
    player_wait_audio_closed(200);

    mkdir("/mnt/sdcard/Recordings", 0777);
    time_t now = (time_t)inni_rtc_get_time();
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(g_vrec_last_name, sizeof(g_vrec_last_name),
             "REC_%04d%02d%02d_%02d%02d%02d.wav",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    snprintf(g_vrec_path, sizeof(g_vrec_path),
             "/mnt/sdcard/Recordings/%s", g_vrec_last_name);

    g_vrec_using_headset = inni_jack_has_mic();
    enum inni_audio_rec_source src = g_vrec_using_headset
        ? INNI_REC_SOURCE_HEADPHONE_MIC
        : INNI_REC_SOURCE_INTERNAL_MIC;

    if (!inni_audio_rec_start(src, 48000)) {
        g_vrec_last_name[0] = '\0';
        return;
    }
    inni_audio_set_recording_pga_db(g_vrec_gain_db);
    g_vrec_bytes = 0;
    g_vrec_level = 0.0f;
    g_vrec_paused = false;
    g_vrec_stop_req = false;
    g_vrec_active = true;
    if (pthread_create(&g_vrec_thread, NULL, vrec_worker_fn, NULL) != 0) {
        inni_audio_rec_stop();
        g_vrec_active = false;
    }
}

static void show_toast(const char *msg, int dur_ms);

static void vrec_stop(bool show_msg)
{
    if (!g_vrec_active) return;
    g_vrec_stop_req = true;
    pthread_join(g_vrec_thread, NULL);
    g_vrec_paused = false;
    g_vrec_level = 0.0f;
    if (show_msg && g_vrec_last_name[0])
        show_toast(TR_ID(STR_REC_SAVED), 1400);
}

/* MFB multi-click state */
static int      g_mfb_clicks = 0;
static uint64_t g_mfb_last_ms = 0;

/* Bluetooth callback flags & device list cache */
static volatile int     g_bt_ev_connected = 0;
static volatile int     g_bt_ev_disconnected = 0;
static volatile uint8_t g_bt_avrcp_op = 0;
static struct inni_bt_device g_bt_devs[INNI_BT_MAX_DEVICES];
static int                 g_bt_dev_count = 0;

/* ABC Fast Scroll state */
static uint64_t g_scroll_last_ms = 0;
static int      g_scroll_fast_streak = 0;
static int      g_scroll_last_dir = 0;
static bool     g_abc_active = false;
static uint64_t g_abc_until_ms = 0;
static char     g_abc_label[8] = "";

/* Safe Volume Warning Modal (> 60 dB) */
static bool     g_vol_warn_open = false;
static int      g_vol_warn_sel = 0; /* 0 = No, 1 = Yes */
static int      g_vol_warn_pending_delta = 0;
static bool     g_safe_vol_acked = false;
static uint64_t g_vol_up_last_ms = 0;
static int      g_vol_up_rapid_count = 0;

/* Slider & Dropdown Modals for Settings */
enum meui_dd_kind {
    DD_REPEAT = 0,
    DD_LANG,
    DD_SOURCE,
    DD_TIMEOUT,
    DD_VOL_STEP,
    DD_SEEK_STEP
};
static bool              g_slider_open = false;
static int               g_slider_orig = 65;
static bool              g_dd_open = false;
static enum meui_dd_kind g_dd_kind = DD_REPEAT;
static int               g_dd_sel = 0;

static struct ipod_db g_db;

/* Navigation Stack */
struct nav_frame {
    enum screen_id screen;
    int            sel;
    int            scroll;
};
#define NAV_STACK_MAX 12
static struct nav_frame g_nav_stack[NAV_STACK_MAX];
static int              g_nav_depth = 0;

static enum screen_id g_screen = SCR_HOME;
static int   g_home_sel = 0;
static int   g_home_scroll = 0;
static float g_home_scroll_anim = 0.0f;
static int   g_list_sel = 0;
static int   g_list_scroll = 0;
static float g_list_scroll_anim = 0.0f;
static float g_trans_x = 0.0f;
static float g_bg_blur_anim = 0.0f; /* 0.0 = sharp (Home/Now Playing), 1.0 = blurred (submenus) */

/* Right-pane iPod-style smooth corner pan state */
static float    g_art_pan_x0 = 0.5f, g_art_pan_y0 = 0.5f;
static float    g_art_pan_x1 = 0.0f, g_art_pan_y1 = 0.0f;
static uint64_t g_art_pan_start_ms = 0;
static uint64_t g_art_pan_dur_ms = 5500;
static bool     g_art_pan_to_corner = true;
static int      g_art_pan_last_corner = -1;
static float    g_art_pan_cur_x = 0.5f, g_art_pan_cur_y = 0.5f;

/* Wallpaper / Font file picker (dynamically grown for large directories) */
#define WP_MAX_ENTRIES 4096
struct wp_entry {
    char name[128];
    char path[384];
    bool is_dir;
    bool is_clear;
    bool is_album_art;
};
static char             g_wp_dir[256] = "/mnt/sdcard";
static struct wp_entry *g_wp_items = NULL;
static int              g_wp_count = 0;
static int              g_wp_cap = 0;
static bool             g_picker_is_font = false;
static int              g_wp_album_art = 0;
static int              g_last_wp_art_track = -2;

static struct wp_entry *wp_push_entry(void)
{
    if (g_wp_count >= WP_MAX_ENTRIES) return NULL;
    if (g_wp_count >= g_wp_cap) {
        int nc = g_wp_cap > 0 ? g_wp_cap * 2 : 64;
        if (nc > WP_MAX_ENTRIES) nc = WP_MAX_ENTRIES;
        struct wp_entry *ni = realloc(g_wp_items, sizeof(*ni) * (size_t)nc);
        if (!ni) return NULL;
        g_wp_items = ni;
        g_wp_cap = nc;
    }
    struct wp_entry *e = &g_wp_items[g_wp_count++];
    memset(e, 0, sizeof(*e));
    return e;
}

/* Play/Pause 1s hold-to-stop */
static bool     g_play_held = false;
static bool     g_play_hold_fired = false;
static uint64_t g_play_press_ms = 0;

/* Filtered song list (dynamically allocated for 100k+ song libraries) */
static char  g_filter_title[96] = "";
static int  *g_filter_indices = NULL;
static int   g_filter_count = 0;
static int   g_filter_cap = 0;
static bool  g_filter_is_album = false;
static struct ipod_group *g_artist_album_groups = NULL;
static int   g_artist_album_count = 0;
static int   g_artist_album_cap = 0;
static char  g_artist_album_artist[96] = "";
static int   g_artist_album_mode = 0; /* 0 = artist, 1 = genre, 2 = year */
static uint16_t g_artist_album_year = 0;

static bool filter_has_track_nums(void)
{
    for (int k = 0; k < g_filter_count; k++)
        if (g_db.tracks[g_filter_indices[k]].track_num > 0) return true;
    return false;
}

static void reset_filter_list(void)
{
    g_filter_count = 0;
    g_filter_is_album = false;
}

static int cmp_filter_track_num(const void *a, const void *b)
{
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    uint16_t ta = g_db.tracks[ia].track_num;
    uint16_t tb = g_db.tracks[ib].track_num;
    if (ta != tb) {
        if (ta == 0) return 1;
        if (tb == 0) return -1;
        return (int)ta - (int)tb;
    }
    return ia - ib;
}

static void format_meta_pair(char *out, size_t sz, const char *a, const char *b)
{
    bool ha = (a && a[0] != '\0');
    bool hb = (b && b[0] != '\0');
    if (ha && hb)
        snprintf(out, sz, "%s \xE2\x80\xA2 %s", a, b);
    else if (ha)
        snprintf(out, sz, "%s", a);
    else if (hb)
        snprintf(out, sz, "%s", b);
    else if (sz > 0)
        out[0] = '\0';
}

static void push_filter_index(int idx)
{
    if (g_filter_count >= g_filter_cap) {
        int nc = g_filter_cap > 0 ? g_filter_cap * 2 : 1024;
        int *ni = realloc(g_filter_indices, sizeof(int) * (size_t)nc);
        if (!ni) return;
        g_filter_indices = ni;
        g_filter_cap = nc;
    }
    g_filter_indices[g_filter_count++] = idx;
}

/* Context Menu overlay */
static bool g_ctx_open = false;
static int  g_ctx_track_idx = -1;
static int  g_ctx_sel = 0;
static int  g_ctx_scroll = 0;
static float g_ctx_scroll_anim = 0.0f;
static bool g_ctx_from_np = false;
static bool g_ctx_from_queue = false;
static int  g_ctx_queue_pos = -1;

/* Playlist Picker modal */
#define PL_PICK_MAX 32
static bool g_pl_pick_open = false;
static int  g_pl_pick_track_idx = -1;
static int  g_pl_pick_sel = 0;
static int  g_pl_pick_scroll = 0;
static int  g_pl_pick_count = 0;
static char g_pl_pick_names[PL_PICK_MAX][96];
static char g_pl_pick_paths[PL_PICK_MAX][256];

/* Photos full-view state */
static int      g_photo_idx = 0;
static float    g_photo_zoom = 1.0f;
static bool     g_photo_slideshow = false;
static uint64_t g_photo_slide_ms = 0;
static uint64_t g_photo_zoom_hud_ms = 0;

static bool g_show_lyrics = false;
static uint32_t lyrics_sync_pos_ms(const struct player_status *st)
{
    int dma_kb = inni_audio_get_dma_buffer_kb();
    if (dma_kb <= 0) dma_kb = 64;
    unsigned long sr = inni_audio_get_sample_rate();
    if (sr < 8000) sr = 44100;
    uint32_t lat_ms = (uint32_t)(((uint64_t)dma_kb * 1024ULL * 1000ULL) / ((uint64_t)sr * 4ULL));
    /* Lead by ~50ms so the slide animation starts slightly before the vocal lands */
    uint32_t lead_ms = 50;
    uint32_t adj_pos = st->pos_ms + lead_ms;
    return (adj_pos > lat_ms) ? (adj_pos - lat_ms) : 0;
}

static struct lyric_doc g_lyrics = { NULL, 0, false, -1 };

static int ctx_item_count(void) { return g_ctx_from_queue ? 6 : (g_ctx_from_np ? 10 : 6); }

/* Long-press detection for Center/Select & Prev/Next seek */
static bool     g_sel_held = false;
static bool     g_sel_long_fired = false;
static uint64_t g_sel_press_ms = 0;

static uint32_t g_media_held_btn = INNI_BTN_NONE;
static bool     g_media_seek_fired = false;
static uint64_t g_media_press_ms = 0;
static uint64_t g_media_last_seek_ms = 0;

/* Favorites bitset (dynamically sized to g_db.track_count) */
static bool *g_fav_flags = NULL;
static int   g_fav_cap = 0;

static bool is_track_fav(int ti)
{
    return (ti >= 0 && ti < g_fav_cap && g_fav_flags) ? g_fav_flags[ti] : false;
}

static void set_track_fav(int ti, bool v)
{
    if (ti >= 0 && ti < g_fav_cap && g_fav_flags) g_fav_flags[ti] = v;
}

static void play_all_tracks(int start_pos)
{
    if (g_db.track_count <= 0) return;
    int *all_idx = malloc(sizeof(int) * (size_t)g_db.track_count);
    if (!all_idx) return;
    for (int i = 0; i < g_db.track_count; i++) all_idx[i] = i;
    player_play_queue(all_idx, g_db.track_count, start_pos);
    free(all_idx);
}

/* Cached hardware telemetry (updated every 1s in poll loop; zero sysfs I/O in render!) */
static int  g_cached_bat_pct = 100;
static bool g_cached_bat_chg = false;
static bool g_cached_bt_conn = false;

/* Search OSK state */
static char g_search_buf[96] = "";
static int  g_search_len = 0;
static int  g_search_cursor = 0;
static int  g_search_lang = INNI_KBD_LANG_ID_EN;
static int  g_search_page = 0;  /* 0 = typing, 1 = symbols/numbers */
static int  g_search_shift = 0; /* page 0: 0=off, 1=one-shot, 2=lock; page 1: 0=nums, 1=more syms */
static int  g_search_row = 0;   /* 0..3 */
static int  g_search_col = 0;
static float g_search_anim = 0.0f;
static struct hangul_ime g_search_ime = { -1, -1, -1, 0 };

/* Toast & Volume HUD */
static char     g_toast[96] = "";
static uint64_t g_toast_start_ms = 0;
static uint64_t g_toast_until_ms = 0;
static int      g_toast_dur_ms = 1200;
static uint64_t g_vol_hud_until_ms = 0;

static float    g_modal_anim = 0.0f;
static int      g_last_modal_kind = 0; /* 1=ctx, 2=pl_pick, 3=vol_warn, 4=slider, 5=dd */
static float    g_slider_anim_ratio = 0.0f;

static inline float anim_damp(float rate_60hz, float dt_sec)
{
    float steps = dt_sec * 60.0f;
    if (steps <= 0.0f) return 0.0f;
    if (steps > 4.0f) steps = 4.0f;
    return 1.0f - powf(1.0f - rate_60hz, steps);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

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

static void item_pill_clear_scope(int scope)
{
    for (int i = 0; i < MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].scope == scope)
            g_item_pills[i].valid = false;
    }
}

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
            float ease = 1.0f - inv * inv * inv; /* Smooth 0.4s cubic ease-out */
            a->cur = a->start + (a->target - a->start) * ease;
            any = true;
        }
    }
    return any;
}

static bool item_pill_any_active(void)
{
    for (int i = 0; i < MAX_ITEM_PILLS; i++) {
        if (g_item_pills[i].valid && g_item_pills[i].active) return true;
    }
    return false;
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
            float ease = 1.0f - inv * inv * inv;
            sw->cur = sw->start + (sw->target - sw->start) * ease;
            any = true;
        }
    }
    return any;
}

static bool sw_anim_any_active(void)
{
    for (int i = 0; i < MAX_SW_ANIMS; i++) {
        if (g_sw_anims[i].valid && g_sw_anims[i].active) return true;
    }
    return false;
}

static uint32_t lerp_argb(uint32_t c0, uint32_t c1, float t)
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

static void update_art_pan(uint64_t tnow)
{
    static const float corners[4][2] = {
        { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f }, { 1.0f, 1.0f }
    };
    if (g_art_pan_start_ms == 0) {
        g_art_pan_start_ms = tnow;
        g_art_pan_x0 = 0.5f; g_art_pan_y0 = 0.5f;
        int c = rand() % 4;
        g_art_pan_last_corner = c;
        g_art_pan_x1 = corners[c][0];
        g_art_pan_y1 = corners[c][1];
        g_art_pan_to_corner = true;
    }
    uint64_t el = (tnow >= g_art_pan_start_ms) ? (tnow - g_art_pan_start_ms) : 0;
    if (el >= g_art_pan_dur_ms) {
        g_art_pan_start_ms = tnow;
        g_art_pan_x0 = g_art_pan_x1;
        g_art_pan_y0 = g_art_pan_y1;
        g_art_pan_to_corner = !g_art_pan_to_corner;
        if (g_art_pan_to_corner) {
            int c = rand() % 4;
            if (c == g_art_pan_last_corner) c = (c + 1 + (rand() % 3)) % 4;
            g_art_pan_last_corner = c;
            g_art_pan_x1 = corners[c][0];
            g_art_pan_y1 = corners[c][1];
        } else {
            g_art_pan_x1 = 0.5f;
            g_art_pan_y1 = 0.5f;
        }
        el = 0;
    }
    float t = (float)el / (float)g_art_pan_dur_ms;
    float e = t * t * (3.0f - 2.0f * t); /* Smoothstep */
    g_art_pan_cur_x = g_art_pan_x0 + (g_art_pan_x1 - g_art_pan_x0) * e;
    g_art_pan_cur_y = g_art_pan_y0 + (g_art_pan_y1 - g_art_pan_y0) * e;
}

static void show_toast(const char *msg, int dur_ms)
{
    snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
    g_toast_start_ms = now_ms();
    g_toast_dur_ms = dur_ms > 0 ? dur_ms : 1200;
    g_toast_until_ms = g_toast_start_ms + (uint64_t)g_toast_dur_ms;
}

static bool toast_anim_active(void)
{
    uint64_t now = now_ms();
    if (!g_toast[0] || now >= g_toast_until_ms) return false;
    return ((now - g_toast_start_ms) < 200ULL || (g_toast_until_ms - now) < 220ULL);
}

static void update_cpu_power_state(bool ui_burst, bool bt_stream)
{
    inni_cpu_set_workload_hint(ui_burst, bt_stream);
}

static bool     g_vol_save_pending = false;
static uint64_t g_vol_save_at_ms = 0;
static bool     g_wp_art_deferred = false;

static void schedule_volume_save(void)
{
    g_vol_save_pending = true;
    g_vol_save_at_ms = now_ms() + 2500ULL;
}

static void invalidate_cpu_cache(void)
{
    g_cur_cpu_mode = -1;
}

static void apply_base_low_power(void)
{
    invalidate_cpu_cache();
    inni_fb_set_eco_mode(true);
    update_cpu_power_state(false, false);
}

static void fade_backlight(int from_pct, int to_pct)
{
    const int steps = 8;
    for (int i = 1; i <= steps; i++) {
        int val = from_pct + ((to_pct - from_pct) * i) / steps;
        if (val < 0) val = 0;
        if (val > 100) val = 100;
        inni_backlight_set_percent(val);
        usleep(18000);
    }
}

/* =========================================================================
 * Bluetooth Callbacks & Submenu Helpers (Auto Best Codec: SBC < SBC-XQ < AAC)
 * ========================================================================= */
static void bt_on_connect(void)
{
    g_bt_ev_connected = 1;
}

static void bt_on_disconnect(void)
{
    player_pause();
    g_bt_ev_disconnected = 1;
}

static void bt_on_avrcp(uint8_t op_id)
{
    g_bt_avrcp_op = op_id;
}

static void bt_on_abs_volume(uint8_t abs_vol)
{
    int pct = ((int)abs_vol * 100 + 63) / 127;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    player_sync_bt_volume(pct);
    g_vol_hud_until_ms = now_ms() + 1500;
}

static void init_bluetooth_callbacks(void)
{
    static const struct inni_bt_callbacks cbs = {
        .on_audio_connect = bt_on_connect,
        .on_audio_disconnect = bt_on_disconnect,
        .on_receiver_stream_state = player_receiver_set_active,
        .on_receiver_pcm = player_receiver_write_pcm,
        .on_avrcp_passthrough = bt_on_avrcp,
    };
    inni_bt_init();
    inni_bt_set_callbacks(&cbs);
    inni_bt_set_volume_callback(bt_on_abs_volume);
}

static void refresh_bt_sublist(void)
{
    if (g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_FORGET)
        g_bt_dev_count = inni_bt_get_paired_devices(g_bt_devs, INNI_BT_MAX_DEVICES);
    else if (g_screen == SCR_BT_NEW)
        g_bt_dev_count = inni_bt_get_new_devices(g_bt_devs, INNI_BT_MAX_DEVICES);
    else
        g_bt_dev_count = 0;
    if (g_list_sel >= g_bt_dev_count && g_bt_dev_count > 0)
        g_list_sel = g_bt_dev_count - 1;
}

static void bt_connect_best_codec(const uint8_t bdaddr[6])
{
    /* liby1 avdtp_configure_best_endpoint negotiates AAC > SBC-XQ > SBC when AAC is preferred */
    inni_bt_set_device_codec(bdaddr, INNI_BT_CODEC_AAC);
    inni_bt_connect_device(bdaddr);
}

/* =========================================================================
 * ABC Fast Scroll Helper (English A-Z + Korean Choseong ㄱ-ㅎ + #)
 * ========================================================================= */
static int meui_abc_bucket(const char *s, char *out_lbl, size_t lbl_sz)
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

static bool screen_is_abc_sortable(enum screen_id scr)
{
    return (scr == SCR_SONGS || scr == SCR_ARTISTS || scr == SCR_ALBUMS ||
            scr == SCR_ARTIST_ALBUMS || scr == SCR_COVERFLOW ||
            scr == SCR_FILTERED_SONGS || scr == SCR_PLAYLISTS);
}

/* Cover Flow album index order sorted alphabetically by Artist, then Album */
static int *g_cf_order = NULL;
static int  g_cf_order_count = 0;

static const char *cf_album_artist(int album_idx)
{
    if (album_idx < 0 || album_idx >= g_db.album_count) return "";
    if (g_db.albums[album_idx].is_compilation) return "Various Artists";
    int ti = g_db.albums[album_idx].first_track_idx;
    if (ti >= 0 && ti < g_db.track_count && g_db.tracks[ti].artist[0])
        return g_db.tracks[ti].artist;
    return "";
}

static int cf_cmp_artist(const void *a, const void *b)
{
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    int c = strcasecmp(cf_album_artist(ia), cf_album_artist(ib));
    if (c != 0) return c;
    return strcasecmp(g_db.albums[ia].name, g_db.albums[ib].name);
}

static void ensure_cf_order(void)
{
    if (g_cf_order_count == g_db.album_count && (g_db.album_count == 0 || g_cf_order != NULL))
        return;
    free(g_cf_order);
    g_cf_order = NULL;
    g_cf_order_count = g_db.album_count;
    if (g_cf_order_count <= 0) return;
    g_cf_order = malloc(sizeof(int) * (size_t)g_cf_order_count);
    if (!g_cf_order) { g_cf_order_count = 0; return; }
    for (int i = 0; i < g_cf_order_count; i++) g_cf_order[i] = i;
    qsort(g_cf_order, (size_t)g_cf_order_count, sizeof(int), cf_cmp_artist);
}

static int cf_album_at(int pos)
{
    ensure_cf_order();
    if (pos >= 0 && pos < g_cf_order_count && g_cf_order) return g_cf_order[pos];
    return pos;
}

static const char *list_item_sort_name(int idx)
{
    if (g_screen == SCR_SONGS && idx >= 0 && idx < g_db.track_count) {
        if (g_db.tracks[idx].is_compilation) return "Various Artists";
        return g_db.tracks[idx].artist[0] ? g_db.tracks[idx].artist : g_db.tracks[idx].title;
    }
    if (g_screen == SCR_FILTERED_SONGS && idx >= 0 && idx < g_filter_count)
        return g_db.tracks[g_filter_indices[idx]].title;
    if (g_screen == SCR_ARTISTS && idx >= 0 && idx < g_db.artist_count)
        return g_db.artists[idx].name;
    if (g_screen == SCR_ARTIST_ALBUMS && idx >= 0 && idx < g_artist_album_count) {
        if (g_artist_album_mode != 0) {
            int ti = g_artist_album_groups[idx].first_track_idx;
            if (ti >= 0 && ti < g_db.track_count && g_db.tracks[ti].artist[0])
                return g_db.tracks[ti].artist;
        }
        return g_artist_album_groups[idx].name;
    }
    if (g_screen == SCR_COVERFLOW && idx >= 0 && idx < g_db.album_count)
        return cf_album_artist(cf_album_at(idx));
    if (g_screen == SCR_ALBUMS && idx >= 0 && idx < g_db.album_count)
        return cf_album_artist(idx);
    if (g_screen == SCR_PLAYLISTS && idx >= 0 && idx < g_db.playlist_count)
        return g_db.playlists[idx].name;
    return "";
}

/* =========================================================================
 * Preferences & Instant Resume Persistence
 * ========================================================================= */
static void load_prefs(void)
{
    FILE *f = fopen(SHARED_CONF_PATH, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char k[64]; int v = 0;
            if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
                if (strcmp(k, "lang") == 0) g_lang = (v == 1) ? 1 : 0;
                else if (strcmp(k, "dark_mode") == 0) g_dark_mode = v ? 1 : 0;
                else if (strcmp(k, "brightness_pct") == 0 && v >= 1 && v <= 100) g_brightness = v;
            }
        }
        fclose(f);
    }
    f = fopen(MEUI_CONF_PATH, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char k[64]; int v = 0;
            if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
                if (strcmp(k, "vol_step") == 0 && v >= 1 && v <= 20) g_vol_step = v;
                else if (strcmp(k, "seek_sec") == 0 && v >= 5 && v <= 60) g_seek_sec = v;
                else if (strcmp(k, "use_ipod_db") == 0) g_use_ipod_db = v ? 1 : 0;
                else if (strcmp(k, "screen_timeout") == 0 && v >= 0 && v <= 600) g_screen_timeout_sec = v;
                else if (strcmp(k, "hold_mode") == 0) g_hold_enabled = (v != 0) ? 1 : 0;
                else if (strcmp(k, "screen_off_media_keys") == 0) g_screen_off_media_keys = (v != 0) ? 1 : 0;
                else if (strcmp(k, "safe_vol") == 0) g_safe_vol_enabled = v ? 1 : 0;
                else if (strcmp(k, "wp_album_art") == 0) g_wp_album_art = v ? 1 : 0;
            }
        }
        fclose(f);
    }
    gfx_set_dark_mode(g_dark_mode != 0);
    inni_usb_set_ipod_mode(g_use_ipod_db != 0);
}

static void save_meui_prefs(void)
{
    mkdir("/mnt/sdcard/.meui", 0777);
    FILE *f = fopen(MEUI_CONF_PATH, "w");
    if (!f) return;
    fprintf(f, "vol_step=%d\nseek_sec=%d\nuse_ipod_db=%d\nscreen_timeout=%d\nsafe_vol=%d\nwp_album_art=%d\nhold_mode=%d\nscreen_off_media_keys=%d\n",
            g_vol_step, g_seek_sec, g_use_ipod_db, g_screen_timeout_sec, g_safe_vol_enabled, g_wp_album_art, g_hold_enabled, g_screen_off_media_keys);
    fclose(f);
}

static void save_resume_state(void)
{
    struct player_status st;
    player_get_status(&st);
    if (!st.has_track || st.track_idx < 0 || st.track_idx >= g_db.track_count)
        return;
    mkdir("/mnt/sdcard/.meui", 0777);
    FILE *f = fopen(RESUME_CONF_PATH, "w");
    if (!f) return;
    fprintf(f, "fs_path=%s\npos_ms=%u\nvol_pct=%d\n",
            g_db.tracks[st.track_idx].fs_path, st.pos_ms, st.volume_pct);
    fclose(f);
    if (ab_is_audiobook(g_db.tracks[st.track_idx].fs_path, g_db.tracks[st.track_idx].genre))
        ab_save_bookmark(g_db.tracks[st.track_idx].fs_path, st.pos_ms);
}

static void load_resume_state(void)
{
    FILE *f = fopen(RESUME_CONF_PATH, "r");
    if (!f) return;
    char saved_path[256] = "";
    uint32_t saved_pos = 0;
    int saved_vol = 50;
    char line[320];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (strncmp(line, "fs_path=", 8) == 0) {
            snprintf(saved_path, sizeof(saved_path), "%.255s", line + 8);
        } else if (strncmp(line, "pos_ms=", 7) == 0) {
            saved_pos = (uint32_t)strtoul(line + 7, NULL, 10);
        } else if (strncmp(line, "vol_pct=", 8) == 0) {
            saved_vol = atoi(line + 8);
        }
    }
    fclose(f);

    if (saved_vol < 0) saved_vol = 0;
    if (saved_vol > 100) saved_vol = 100;
    player_set_volume(saved_vol);
    if (saved_vol > SAFE_VOL_LIMIT) g_safe_vol_acked = true;

    if (!saved_path[0] || g_db.track_count <= 0) return;

    int found = -1;
    for (int i = 0; i < g_db.track_count; i++) {
        if (strcmp(g_db.tracks[i].fs_path, saved_path) == 0) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        int *all_idx = malloc(sizeof(int) * (size_t)g_db.track_count);
        if (all_idx) {
            for (int i = 0; i < g_db.track_count; i++) all_idx[i] = i;
            player_prepare_resume(all_idx, g_db.track_count, found, saved_pos, saved_vol);
            free(all_idx);
        }
    }
}

/* =========================================================================
 * Safe Volume Adjustment (> 60 dB Warning)
 * ========================================================================= */
static void request_volume_delta(int delta)
{
    struct player_status st;
    player_get_status(&st);

    if (delta < 0) {
        g_vol_up_rapid_count = 0;
        player_adjust_volume(delta);
        player_get_status(&st);
        if (st.volume_pct <= SAFE_VOL_LIMIT - 10)
            g_safe_vol_acked = false;
        g_vol_hud_until_ms = now_ms() + 1500;
        schedule_volume_save();
        return;
    }

    uint64_t tnow = now_ms();
    if (tnow - g_vol_up_last_ms <= 650) g_vol_up_rapid_count++;
    else g_vol_up_rapid_count = 1;
    g_vol_up_last_ms = tnow;

    int target = st.volume_pct + delta;
    if (target > 100) target = 100;

    if (g_safe_vol_enabled && !g_safe_vol_acked && target > SAFE_VOL_LIMIT &&
        (g_vol_up_rapid_count >= 2 || st.volume_pct >= SAFE_VOL_LIMIT)) {
        if (st.volume_pct < SAFE_VOL_LIMIT)
            player_set_volume(SAFE_VOL_LIMIT);
        g_vol_warn_open = true;
        inni_sfx_play(INNI_SFX_ALERT);
        g_vol_warn_sel = 0;
        g_vol_warn_pending_delta = delta;
        inni_vibrate(25);
        return;
    }

    player_adjust_volume(delta);
    g_vol_hud_until_ms = now_ms() + 1500;
    schedule_volume_save();
}

static bool has_image_ext(const char *name)
{
    size_t n = strlen(name);
    if (n >= 4 && (strcasecmp(name + n - 4, ".png") == 0 || strcasecmp(name + n - 4, ".jpg") == 0))
        return true;
    if (n >= 5 && strcasecmp(name + n - 5, ".jpeg") == 0)
        return true;
    return false;
}

static bool has_font_ext(const char *name)
{
    size_t n = strlen(name);
    if (n >= 4 && (strcasecmp(name + n - 4, ".ttf") == 0 || strcasecmp(name + n - 4, ".otf") == 0))
        return true;
    return false;
}

static int cmp_wp_entry(const void *a, const void *b)
{
    const struct wp_entry *ea = (const struct wp_entry *)a;
    const struct wp_entry *eb = (const struct wp_entry *)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void sync_album_art_wallpaper(const struct player_status *st, bool crossfade_1s)
{
    if (!g_wp_album_art) return;
    int ti = (st && st->has_track && st->track_idx >= 0 && st->track_idx < g_db.track_count)
             ? st->track_idx : -1;
    if (ti == g_last_wp_art_track) return;
    g_last_wp_art_track = ti;
    const struct art_bitmap *art = (ti >= 0) ? album_art_get_for_track(&g_db.tracks[ti]) : NULL;
    gfx_set_wallpaper_rgb565(art ? art->rgb565 : NULL, art ? art->w : 0, art ? art->h : 0, crossfade_1s);
}

static void scan_picker_dir(const char *dir, bool is_font)
{
    g_picker_is_font = is_font;
    snprintf(g_wp_dir, sizeof(g_wp_dir), "%s", dir);
    g_wp_count = 0;
    if (!is_font && (gfx_has_wallpaper() || g_wp_album_art)) {
        struct wp_entry *e = wp_push_entry();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s", TR_ID(STR_CLEAR_WALLPAPER));
            e->is_clear = true;
        }
    } else if (is_font && gfx_has_custom_font()) {
        struct wp_entry *e = wp_push_entry();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s", TR_ID(STR_RESET_DEFAULT_FONT));
            e->is_clear = true;
        }
    }
    if (!is_font && strcmp(g_wp_dir, "/mnt/sdcard") == 0) {
        struct wp_entry *e = wp_push_entry();
        if (e) {
            snprintf(e->name, sizeof(e->name), "%s", TR_ID(STR_USE_ALBUM_ART));
            e->is_album_art = true;
        }
    }
    if (strcmp(g_wp_dir, "/mnt/sdcard") != 0) {
        struct wp_entry *e = wp_push_entry();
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
    while ((de = readdir(d)) != NULL && g_wp_count < WP_MAX_ENTRIES) {
        if (de->d_name[0] == '.') continue;
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", g_wp_dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        bool match = is_font ? has_font_ext(de->d_name) : has_image_ext(de->d_name);
        if (S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && match)) {
            struct wp_entry *e = wp_push_entry();
            if (!e) break;
            snprintf(e->name, sizeof(e->name), "%.127s", de->d_name);
            snprintf(e->path, sizeof(e->path), "%.383s", full);
            e->is_dir = S_ISDIR(st.st_mode);
        }
    }
    closedir(d);
    if (g_wp_count - sort_start > 1)
        qsort(&g_wp_items[sort_start], (size_t)(g_wp_count - sort_start), sizeof(struct wp_entry), cmp_wp_entry);
}

static uint64_t g_bt_scan_start_ms = 0;

static void push_screen(enum screen_id next)
{
    if (next == g_screen) return;
    int existing = -1;
    for (int i = 0; i < g_nav_depth; i++) {
        if (g_nav_stack[i].screen == next) {
            existing = i;
            break;
        }
    }
    if (existing >= 0) {
        g_nav_depth = existing;
        g_trans_x = -90.0f;
    } else {
        if (g_nav_depth < NAV_STACK_MAX) {
            g_nav_stack[g_nav_depth].screen = g_screen;
            g_nav_stack[g_nav_depth].sel    = (g_screen == SCR_HOME) ? g_home_sel : g_list_sel;
            g_nav_stack[g_nav_depth].scroll = (g_screen == SCR_HOME) ? g_home_scroll : g_list_scroll;
            g_nav_depth++;
        }
        g_trans_x = 90.0f;
    }
    g_screen = next;
    g_abc_active = false;
    g_scroll_fast_streak = 0;
    if (next == SCR_QUEUE) {
        struct player_status st;
        player_get_status(&st);
        int qpos = (st.queue_len > 0 && st.queue_pos >= 0 && st.queue_pos < st.queue_len) ? st.queue_pos : 0;
        g_list_sel = qpos;
        g_list_scroll = qpos > 1 ? qpos - 1 : 0;
        g_list_scroll_anim = (float)g_list_scroll;
        item_pill_clear_scope((int)next);
    } else if (next != SCR_HOME && next != SCR_NOW_PLAYING) {
        g_list_sel = 0;
        g_list_scroll = 0;
        g_list_scroll_anim = 0.0f;
        item_pill_clear_scope((int)next);
    }
    if (next == SCR_BT_NEW) {
        if (!inni_bt_is_enabled()) inni_bt_set_enabled(true);
        g_bt_scan_start_ms = now_ms();
        inni_bt_start_scan();
    }
    if (next == SCR_BT_PAIRED || next == SCR_BT_NEW || next == SCR_BT_FORGET)
        refresh_bt_sublist();
}

static void pop_screen(void)
{
    g_abc_active = false;
    g_scroll_fast_streak = 0;
    if (g_nav_depth > 0) {
        g_nav_depth--;
        struct nav_frame prev = g_nav_stack[g_nav_depth];
        g_trans_x = -90.0f;
        g_screen = prev.screen;
        if (prev.screen == SCR_HOME) {
            g_home_sel = prev.sel;
            g_home_scroll = prev.scroll;
            g_home_scroll_anim = (float)prev.scroll;
            item_pill_clear_scope(SCR_HOME);
        } else {
            g_list_sel = prev.sel;
            g_list_scroll = prev.scroll;
            g_list_scroll_anim = (float)prev.scroll;
            item_pill_clear_scope((int)prev.screen);
        }
    } else if (g_screen != SCR_HOME) {
        g_trans_x = -90.0f;
        g_screen = SCR_HOME;
    }
}

static uint64_t g_scan_last_draw_ms = 0;
static uint64_t g_scan_start_ms = 0;

static void draw_header(const char *title, const char *icon_name, const struct player_status *st);

static void show_loading_fade_in(const char *title, const char *subtitle)
{
    uint64_t t0 = now_ms();
    int frames = inni_a11y_reduce_motion() ? 1 : 7;
    for (int i = 0; i < frames; i++) {
        uint64_t tnow = now_ms();
        if (i == frames - 1 && tnow - t0 < 280)
            tnow = t0 + 280;
        gfx_draw_loading_overlay(title, subtitle, t0, tnow);
        gfx_present();
        if (i + 1 < frames) usleep(25000);
    }
}

static bool db_scan_progress_cb(int tracks_found, int dirs_scanned, const char *cur_path, void *user)
{
    bool *cancelled = (bool *)user;
    struct inni_input_event ev;
    while (inni_input_poll(&ev, 0) > 0) {
        if (ev.button == INNI_BTN_MENU && ev.value == 1) {
            if (cancelled) *cancelled = true;
            return false;
        }
    }

    uint64_t tnow = now_ms();
    if (tnow - g_scan_last_draw_ms < 33)
        return true;
    g_scan_last_draw_ms = tnow;

    gfx_clear(COL_BG);
    draw_header(TR_ID(STR_SCANNING_FILES), "hard-drive", NULL);

    int cw = UI_W - 40, ch = 228;
    int cx = 20, cy = 80;
    gfx_fill_round_rect(cx, cy, cw, ch, 34, COL_SURFACE);

    char msg[96];
    snprintf(msg, sizeof(msg),
             TR_ID(STR_FOUND_SONGS_FOLDERS),
             tracks_found, dirs_scanned);
    int mw = gfx_text_width(msg, 22.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(cx + (cw - mw) / 2, cy + 20, msg, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    if (cur_path && cur_path[0]) {
        const char *short_p = cur_path;
        if (strncmp(short_p, "/mnt/sdcard", 11) == 0) short_p += 11;
        if (!short_p[0]) short_p = "/";
        gfx_draw_text_ellipsize(cx + 24, cy + 52, cw - 48, short_p, 16.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
    }

    float fade = 1.0f;
    if (g_scan_start_ms > 0 && tnow >= g_scan_start_ms) {
        float dt = (float)(tnow - g_scan_start_ms) / 280.0f;
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 1.0f) dt = 1.0f;
        fade = 1.0f - (1.0f - dt) * (1.0f - dt);
    }
    gfx_draw_spinner(cx + cw / 2, cy + 120, 56, COL_ACCENT, tnow, fade);

    const char *cancel_lbl = TR_ID(STR_PRESS_MENU_TO_CANCEL);
    int clw = gfx_text_width(cancel_lbl, 19.0f, UI_FONT_SEMIBOLD);
    int pw = clw + 36;
    if (pw > cw - 40) pw = cw - 40;
    int px = cx + (cw - pw) / 2;
    int py = cy + ch - 56;
    gfx_fill_round_rect(px, py, pw, 40, 20, COL_SURFACE_HI);
    gfx_draw_text_ellipsize(px + 18, py + 9, pw - 36, cancel_lbl, 19.0f, UI_FONT_SEMIBOLD, COL_DANGER);

    gfx_present();
    return true;
}

static void load_library_with_ui(bool initial_boot)
{
    if (!initial_boot) {
        save_resume_state();
        player_stop();
        album_art_shutdown();
        photos_shutdown();
        videos_shutdown();
        album_art_init();
    }
    inni_ipod_native_invalidate();

    free(g_artist_album_groups);
    g_artist_album_groups = NULL;
    g_artist_album_count = 0;
    g_artist_album_cap = 0;
    g_artist_album_artist[0] = '\0';

    bool cancelled = false;
    g_scan_last_draw_ms = 0;
    g_scan_start_ms = now_ms();
    show_loading_fade_in(
        g_use_ipod_db ? TR("Loading Library...", "라이브러리 불러오는 중...")
                      : TR_ID(STR_SCANNING_FILES),
        g_use_ipod_db ? "iTunesDB" : TR("Preparing database...", "데이터베이스 준비 중..."));
    ipod_db_load_ex(&g_db, g_use_ipod_db != 0, !initial_boot,
                    db_scan_progress_cb, &cancelled);
    free(g_fav_flags);
    g_fav_cap = g_db.track_count > 0 ? g_db.track_count : 1;
    g_fav_flags = calloc((size_t)g_fav_cap, sizeof(bool));
    if (g_fav_flags) {
        for (int i = 0; i < g_db.track_count; i++)
            g_fav_flags[i] = g_db.tracks[i].is_favorite;
    }
    if (cancelled)
        show_toast(TR_ID(STR_SCAN_CANCELLED), 1200);
    if (!initial_boot)
        load_resume_state();
}

static void reload_library(void)
{
    load_library_with_ui(false);
}

/* =========================================================================
 * Screen Power Management (Fade In/Out + Keep Audio Playing!) & USB Mode
 * ========================================================================= */
static bool          g_sleep_have_prev_delta = false;
static int64_t       g_sleep_prev_delta_ns = 0;
static bool          g_sleep_have_wake_irqs = false;
static unsigned long g_sleep_prev_wake_irqs = 0;

static void capture_pre_sleep_baseline(void)
{
    struct timespec rt, mt;
    if (clock_gettime(CLOCK_REALTIME, &rt) == 0 &&
        clock_gettime(CLOCK_MONOTONIC, &mt) == 0) {
        g_sleep_prev_delta_ns =
            ((int64_t)rt.tv_sec - (int64_t)mt.tv_sec) * 1000000000LL +
            ((int64_t)rt.tv_nsec - (int64_t)mt.tv_nsec);
        g_sleep_have_prev_delta = true;
    }
    g_sleep_prev_wake_irqs = inni_input_read_wake_irq_count();
    g_sleep_have_wake_irqs = true;
}

static uint64_t g_screen_off_entered_ms = 0;

static uint64_t boot_now_ms(void)
{
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
#endif
    return now_ms();
}

static void enter_screen_off(void)
{
    if (g_screen_off) return;
    inni_mod_publish_int("sleep.enter", "sleeping", 1);
    save_resume_state();
    g_screen_off = true;
    g_screen_off_entered_ms = boot_now_ms();
    g_sel_held = false;
    g_sel_long_fired = false;

    fade_backlight(g_brightness, 0);
    inni_display_enter_early_suspend();
    /* Drain any residual scroll/touch events generated before or during fade_backlight
     * so Now Playing never immediately wakes right after screen timeout. */
    {
        struct inni_input_event fl;
        while (inni_input_poll(&fl, 0) > 0) {}
    }
    g_screen_off_entered_ms = boot_now_ms();

    struct player_status st;
    player_get_status(&st);
    bool keep_awake = st.playing || player_is_rx_active() || inni_fm_is_powered();
    if (keep_awake) {
        /* Keep audio playing smoothly when screen turns off; clamp wired playback to 390MHz single-core */
        inni_power_set_idle_sleep(false);
        inni_audio_wake_lock(true);
        bool bt_stream = inni_bt_a2dp_is_streaming();
        inni_cpu_set_screen_off_clamp(!bt_stream);
        invalidate_cpu_cache();
        if (bt_stream)
            update_cpu_power_state(false, true);
    } else {
        player_wait_audio_closed(500);
        inni_cpu_set_screen_off_clamp(true);
        invalidate_cpu_cache();
        capture_pre_sleep_baseline();
        inni_power_set_idle_sleep(true);
    }
}

static void render_current_frame(const struct player_status *st);

static void exit_screen_off(const struct player_status *st)
{
    if (!g_screen_off) return;
    inni_mod_publish_int("sleep.exit", "sleeping", 0);
    g_screen_off = false;
    g_sleep_have_prev_delta = false;
    g_sleep_have_wake_irqs = false;
    g_last_activity_ms = now_ms();
    inni_power_set_idle_sleep(false);
    inni_cpu_set_screen_off_clamp(false);
    invalidate_cpu_cache();
    update_cpu_power_state(true, inni_bt_a2dp_is_streaming());
    inni_display_exit_early_suspend();
    inni_input_set_touch_scanning(true);
    if (g_wp_art_deferred && g_wp_album_art && st) {
        g_wp_art_deferred = false;
        sync_album_art_wallpaper(st, false);
    }
    if (st) render_current_frame(st);
    fade_backlight(0, g_brightness);
}

static void enter_usb_mode(void)
{
    if (g_usb_active) return;
    exit_screen_off(NULL);
    save_resume_state();
    g_ctx_open = false;
    g_vol_warn_open = false;
    g_sel_held = false;
    player_stop();
    inni_usb_set_ipod_mode(g_use_ipod_db != 0);
    inni_usb_attach_mass_storage();
    g_usb_active = true;
    g_last_activity_ms = now_ms();
}

static void exit_usb_mode(bool to_charge_only)
{
    if (!g_usb_active) return;
    inni_usb_detach_mass_storage();
    g_usb_active = false;
    g_usb_charge_only = to_charge_only;
    inni_usb_sync_clock_from_sdcard();
    reload_library();
    apply_base_low_power();
    g_last_activity_ms = now_ms();
    if (to_charge_only)
        show_toast(TR_ID(STR_CHARGE_ONLY_MODE), 1400);
    else
        show_toast(TR_ID(STR_USB_DISCONNECTED), 1200);
}

static void format_clock(char *buf, size_t len)
{
    time_t now = (time_t)inni_rtc_get_time();
    struct tm *tm = localtime(&now);
    if (!tm) { snprintf(buf, len, "--:--"); return; }
    int h12 = tm->tm_hour % 12;
    if (h12 == 0) h12 = 12;
    bool pm = tm->tm_hour >= 12;
    if (g_lang == 1)
        snprintf(buf, len, "%s %d:%02d", meui_ampm_ko(pm), h12, tm->tm_min);
    else
        snprintf(buf, len, "%d:%02d %s", h12, tm->tm_min, pm ? "PM" : "AM");
}

static void format_mmss(uint32_t ms, char *buf, size_t len)
{
    uint32_t sec = ms / 1000;
    snprintf(buf, len, "%u:%02u", sec / 60, sec % 60);
}

static void open_genre_tracks(const char *genre_name)
{
    snprintf(g_filter_title, sizeof(g_filter_title), "%s", genre_name);
    reset_filter_list();
    for (int i = 0; i < g_db.track_count; i++) {
        const char *g = (g_db.tracks[i].genre && g_db.tracks[i].genre[0])
                            ? g_db.tracks[i].genre
                            : "Unknown Genre";
        if (strcasecmp(g, genre_name) == 0) push_filter_index(i);
    }
    push_screen(SCR_FILTERED_SONGS);
}

static void open_year_tracks(uint16_t year, const char *label)
{
    snprintf(g_filter_title, sizeof(g_filter_title), "%s", label);
    reset_filter_list();
    for (int i = 0; i < g_db.track_count; i++) {
        if (g_db.tracks[i].year == year) push_filter_index(i);
    }
    push_screen(SCR_FILTERED_SONGS);
}

static void open_audiobooks(void)
{
    snprintf(g_filter_title, sizeof(g_filter_title), "%s", TR("Audiobooks", "오디오북"));
    reset_filter_list();
    for (int i = 0; i < g_db.track_count; i++) {
        if (ab_is_audiobook(g_db.tracks[i].fs_path, g_db.tracks[i].genre))
            push_filter_index(i);
    }
    push_screen(SCR_FILTERED_SONGS);
}

static void open_album_tracks(const char *album_name)
{
    snprintf(g_filter_title, sizeof(g_filter_title), "%s", album_name);
    reset_filter_list();
    g_filter_is_album = true;
    for (int i = 0; i < g_db.track_count; i++) {
        const char *a = g_db.tracks[i].album[0] ? g_db.tracks[i].album : "Unknown Album";
        if (strcasecmp(a, album_name) == 0) push_filter_index(i);
    }
    if (g_filter_count > 1)
        qsort(g_filter_indices, (size_t)g_filter_count, sizeof(int), cmp_filter_track_num);
    push_screen(SCR_FILTERED_SONGS);
}

static int find_album_group_index(const char *album_name)
{
    for (int i = 0; i < g_db.album_count; i++) {
        if (strcasecmp(g_db.albums[i].name, album_name) == 0)
            return i;
    }
    return -1;
}

static int cmp_ipod_group_name(const void *a, const void *b)
{
    const struct ipod_group *ga = (const struct ipod_group *)a;
    const struct ipod_group *gb = (const struct ipod_group *)b;
    const char *aa = (ga->first_track_idx >= 0 && ga->first_track_idx < g_db.track_count &&
                      g_db.tracks[ga->first_track_idx].artist[0])
                         ? g_db.tracks[ga->first_track_idx].artist : "";
    const char *ab = (gb->first_track_idx >= 0 && gb->first_track_idx < g_db.track_count &&
                      g_db.tracks[gb->first_track_idx].artist[0])
                         ? g_db.tracks[gb->first_track_idx].artist : "";
    int c = strcasecmp(aa, ab);
    if (c != 0) return c;
    return strcasecmp(ga->name, gb->name);
}

static bool track_matches_album_filter(const struct ipod_track *tr)
{
    if (g_artist_album_mode == 1) {
        const char *g = (tr->genre && tr->genre[0]) ? tr->genre : "Unknown Genre";
        return strcasecmp(g, g_artist_album_artist) == 0;
    }
    if (g_artist_album_mode == 2) {
        return tr->year == g_artist_album_year;
    }
    if (strcasecmp(g_artist_album_artist, "Compilations") == 0)
        return tr->is_compilation;
    if (tr->is_compilation)
        return false;
    const char *a = tr->artist[0] ? tr->artist : "Unknown Artist";
    return strcasecmp(a, g_artist_album_artist) == 0;
}

static bool build_filtered_album_list(int mode, const char *label, uint16_t year)
{
    free(g_artist_album_groups);
    g_artist_album_groups = NULL;
    g_artist_album_count = 0;
    g_artist_album_cap = 0;
    g_artist_album_mode = mode;
    g_artist_album_year = year;
    snprintf(g_artist_album_artist, sizeof(g_artist_album_artist), "%s", label);

    if (g_db.album_count <= 0) return true;

    int *album_map = malloc(sizeof(int) * (size_t)g_db.album_count);
    if (!album_map) return false;
    for (int i = 0; i < g_db.album_count; i++)
        album_map[i] = -1;

    for (int i = 0; i < g_db.track_count; i++) {
        const struct ipod_track *tr = &g_db.tracks[i];
        if (!track_matches_album_filter(tr)) continue;

        const char *album_name = tr->album[0] ? tr->album : "Unknown Album";
        int album_idx = find_album_group_index(album_name);
        if (album_idx < 0) continue;

        int artist_album_idx = album_map[album_idx];
        if (artist_album_idx < 0) {
            if (g_artist_album_count >= g_artist_album_cap) {
                int new_cap = g_artist_album_cap > 0 ? g_artist_album_cap * 2 : 8;
                if (new_cap > g_db.album_count) new_cap = g_db.album_count;
                struct ipod_group *groups = realloc(
                    g_artist_album_groups, sizeof(struct ipod_group) * (size_t)new_cap);
                if (!groups) {
                    free(album_map);
                    free(g_artist_album_groups);
                    g_artist_album_groups = NULL;
                    g_artist_album_count = 0;
                    g_artist_album_cap = 0;
                    return false;
                }
                g_artist_album_groups = groups;
                g_artist_album_cap = new_cap;
            }
            artist_album_idx = g_artist_album_count++;
            album_map[album_idx] = artist_album_idx;
            g_artist_album_groups[artist_album_idx] = g_db.albums[album_idx];
        }
    }

    free(album_map);
    if (g_artist_album_count > 1)
        qsort(g_artist_album_groups, (size_t)g_artist_album_count,
              sizeof(struct ipod_group), cmp_ipod_group_name);
    return true;
}

static bool build_artist_album_list(const char *artist_name)
{
    return build_filtered_album_list(0, artist_name, 0);
}

static void open_artist_album_tracks(const char *album_name)
{
    open_album_tracks(album_name);
}

static void launch_system_settings(void)
{
    save_resume_state();
    const char *paths[] = {
        "/mnt/sdcard/.system/configapp/configapp",
        "/.system/configapp/configapp",
        NULL
    };
    const char *exe = NULL;
    for (int i = 0; paths[i]; i++) {
        if (access(paths[i], X_OK) == 0) { exe = paths[i]; break; }
    }
    if (!exe) {
        show_toast(TR_ID(STR_CONFIGAPP_NOT_FOUND), 1400);
        return;
    }

    /* Close MeUI's input fds BEFORE launching ConfigApp so events inside ConfigApp
     * don't buffer in MeUI and cause an instant re-launch soft-lock on exit! */
    inni_input_close();
    g_sel_held = false;
    g_sel_long_fired = false;

    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char *)exe, NULL };
        execv(exe, argv);
        _exit(127);
    } else if (pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }

    /* Re-open input (reloads smooth clickwheel config & kernel state) and flush any residual key events */
    inni_input_set_touch_scanning(true);
    inni_input_init();
    struct inni_input_event flush_ev;
    while (inni_input_poll(&flush_ev, 0) > 0) {}

    load_prefs();
    apply_base_low_power();
    inni_backlight_set_percent(g_brightness);
    g_last_activity_ms = now_ms();
}

static bool bt_rx_is_playing(void)
{
    uint8_t s = inni_bt_receiver_get_play_status();
    return (s == 1 || s == 3 || s == 4);
}

static void trigger_play_pause(void)
{
    if (inni_bt_is_receiver_mode()) {
        inni_bt_receiver_send_control(INNI_BT_RECEIVER_PLAY_PAUSE);
        return;
    }
    struct player_status st;
    player_get_status(&st);
    if (!st.has_track && g_db.track_count > 0) {
        play_all_tracks(0);
    } else {
        player_toggle_pause();
    }
    save_resume_state();
}

/* =========================================================================
 * UI Helpers
 * ========================================================================= */
static void draw_toggle_switch(int scope, int idx, int x, int y, int w, int row_h, bool on, bool sel)
{
    float t = sw_anim_get(scope, idx, on, now_ms());
    int pw = 58, ph = 34;
    int px = x + w - 16 - pw;
    int py = y + (row_h - ph) / 2;
    gfx_fill_round_rect(px, py, pw, ph, 17, sel ? COL_SURFACE : COL_SURFACE_HI);
    int tx = px + (int)roundf(t * (float)(pw - 34));
    uint32_t thumb_col = lerp_argb(COL_WARN, COL_SUCCESS, t);
    gfx_fill_round_rect(tx, py, 34, 34, 14, thumb_col);
    gfx_draw_icon(t >= 0.5f ? "check" : "x", tx + 7, py + 7, 20, COL_SWITCH_ICON);
}

static const char *active_status_icon(const struct player_status *st)
{
    if (g_media_seek_fired) {
        if (g_media_held_btn == INNI_BTN_RIGHT) return "fast-forward";
        if (g_media_held_btn == INNI_BTN_LEFT)  return "rewind";
    }
    if (inni_bt_is_receiver_mode())
        return bt_rx_is_playing() ? "play" : "pause";
    return (st && st->playing) ? "play" : "pause";
}

static void draw_header(const char *title, const char *icon_name, const struct player_status *st)
{
    bool rx_mode = inni_bt_is_receiver_mode();
    bool rx_playing = rx_mode && bt_rx_is_playing();
    gfx_reset_clip();
    gfx_fill_round_rect(8, 6, UI_W - 16, 48, 24, COL_SURFACE);

    char time_str[24];
    format_clock(time_str, sizeof(time_str));
    int time_w = gfx_text_width(time_str, 22.5f, UI_FONT_SEMIBOLD);
    int rx = UI_W - 22 - time_w;
    gfx_draw_text(rx, 17, time_str, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT);

    rx -= 58 + 10;
    gfx_draw_battery_icon(rx, 14, g_cached_bat_pct, g_cached_bat_chg, 0);

    if (g_cached_bt_conn || rx_mode) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, g_cached_bt_conn ? COL_ACCENT : COL_SURFACE_HI);
        gfx_draw_icon("bluetooth", rx + 7, 20, 20, g_cached_bt_conn ? COL_ACCENT_TEXT : COL_TEXT_DIM);
    }

    if (rx_mode && g_cached_bt_conn && g_screen != SCR_NOW_PLAYING) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, rx_playing ? COL_SUCCESS : COL_WARN);
        gfx_draw_icon(active_status_icon(st), rx + 7, 20, 20, COL_SWITCH_ICON);
    } else if (!rx_mode && st && st->has_track && g_screen != SCR_NOW_PLAYING) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, st->playing ? COL_SUCCESS : COL_WARN);
        gfx_draw_icon(active_status_icon(st), rx + 7, 20, 20, COL_SWITCH_ICON);
    }

    if (!rx_mode && st && st->repeat != REPEAT_OFF) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, COL_SURFACE_HI);
        gfx_draw_icon(st->repeat == REPEAT_ONE ? "repeat-1" : "repeat",
                      rx + 7, 20, 20, COL_TEXT);
    }

    if (!rx_mode && st && st->shuffle) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, COL_SURFACE_HI);
        gfx_draw_icon("shuffle", rx + 7, 20, 20, COL_TEXT);
    }

    if (g_hold_active) {
        rx -= 38;
        gfx_fill_round_rect(rx, 13, 34, 34, 17, COL_WARN);
        gfx_draw_icon("lock", rx + 7, 20, 20, COL_SWITCH_ICON);
    }

    uint32_t pill_bg = COL_ACCENT;
    uint32_t pill_fg = COL_ACCENT_TEXT;
    if (g_screen == SCR_NOW_PLAYING && (rx_mode ? g_cached_bt_conn : (st && st->has_track))) {
        bool seeking = g_media_seek_fired &&
                       (g_media_held_btn == INNI_BTN_LEFT || g_media_held_btn == INNI_BTN_RIGHT);
        bool is_play = rx_mode ? rx_playing : (st && st->playing);
        if (seeking) {
            pill_bg = COL_ACCENT;
            pill_fg = COL_ACCENT_TEXT;
        } else if (is_play) {
            pill_bg = COL_SUCCESS;
            pill_fg = COL_SWITCH_ICON;
        } else {
            pill_bg = COL_WARN;
            pill_fg = COL_SWITCH_ICON;
        }
    }

    int max_pill_w = rx - 20;
    int title_w = gfx_text_width(title ? title : "", 24.0f, UI_FONT_SEMIBOLD);
    int pill_w = icon_name ? (40 + title_w + 14) : (16 + title_w + 16);
    if (pill_w > max_pill_w) pill_w = max_pill_w;
    if (pill_w < 64) pill_w = 64;
    gfx_fill_round_rect(12, 10, pill_w, 40, 20, pill_bg);
    if (icon_name) {
        gfx_draw_icon(icon_name, 21, 18, 24, pill_fg);
        gfx_draw_text_ellipsize(52, 16, pill_w - 52, title ? title : "", 24.0f, UI_FONT_SEMIBOLD, pill_fg);
    } else {
        gfx_draw_text_ellipsize(28, 16, pill_w - 32, title ? title : "", 24.0f, UI_FONT_SEMIBOLD, pill_fg);
    }
}

static void render_abc_badge(void)
{
    if (!g_abc_active || now_ms() >= g_abc_until_ms || !g_abc_label[0]) {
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

/* =========================================================================
 * USB Mass Storage / iPod Mode Blocking Screen
 * ========================================================================= */
static void render_usb_screen(void)
{
    draw_header(g_use_ipod_db ? TR_ID(STR_IPOD_USB_MODE)
                              : TR_ID(STR_USB_STORAGE),
                "usb", NULL);

    int badge = 92;
    int bx = (UI_W - badge) / 2;
    int by = 112;
    gfx_fill_round_rect(bx, by, badge, badge, 30, COL_ACCENT);
    gfx_draw_icon("usb", bx + (badge - 50) / 2, by + (badge - 50) / 2, 50, COL_ACCENT_TEXT);

    const char *title = g_use_ipod_db ? TR_ID(STR_IPOD_MODE_CONNECTED)
                                      : TR_ID(STR_USB_MASS_STORAGE);
    int tw = gfx_text_width(title, 28.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text((UI_W - tw) / 2, by + badge + 24, title, 28.0f, UI_FONT_SEMIBOLD, COL_TEXT);
}

/* =========================================================================
 * Home Screen (iPod 6G Split-Screen)
 * ========================================================================= */
/* Home menu entries are defined in lang.h */

static void render_home(const struct player_status *st, int ox)
{
    gfx_set_text_shadow(false);
    draw_header("MeUI", NULL, st);

    int lx = 10 + ox, ly = 64, lw = 230;
    int row_h = 68, gap = 7, visible = 4;
    int step = row_h + gap;

    if (g_home_sel < g_home_scroll) g_home_scroll = g_home_sel;
    if (g_home_sel >= g_home_scroll + visible) g_home_scroll = g_home_sel - visible + 1;
    if (g_home_scroll < 0) g_home_scroll = 0;

    gfx_set_clip_y(62, UI_H - 4);
    uint64_t tnow = now_ms();
    gfx_set_text_shadow(false);
    for (int i = 0; i < NUM_HOME_ITEMS; i++) {
        int y = ly + (int)roundf(((float)i - g_home_scroll_anim) * (float)step);
        if (y + row_h < 62 || y > UI_H) continue;
        bool sel = (i == g_home_sel);
        float t = item_pill_get(SCR_HOME, i, sel, tnow);
        int r = (int)roundf(18.0f + t * (float)(row_h / 2 - 18));
        uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);

        gfx_fill_round_rect(lx, y, lw, row_h, r, bg);
        if (sel) gfx_stroke_round_rect(lx, y, lw, row_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast()) gfx_stroke_round_rect(lx, y, lw, row_h, r, 1, COL_BORDER);

        const char *ic = (i == 0 && st->has_track) ? active_status_icon(st) : k_home_items[i].icon;
        uint32_t fg = sel ? COL_SEL_TEXT : COL_TEXT;
        gfx_draw_icon(ic, lx + 14, y + 20, 28, fg);
        gfx_set_marquee_active(sel);
        gfx_draw_text_ellipsize(lx + 50, y + 19, lw - 76,
                                TR(k_home_items[i].en, k_home_items[i].ko),
                                26.0f, UI_FONT_SEMIBOLD, fg);
        gfx_set_marquee_active(false);
        if (sel) gfx_draw_icon("chevron-right", lx + lw - 28, y + 22, 24, fg);
    }
    gfx_set_text_shadow(false);
    gfx_reset_clip();
    gfx_draw_scrollbar(lx + lw + 4, ly, visible * step - gap, g_home_scroll_anim, visible, NUM_HOME_ITEMS);

    /* Right Pane: shown when media is loaded (even when paused), hidden when album art is wallpaper */
    if (!g_wp_album_art && st->has_track && st->track_idx >= 0 && st->track_idx < g_db.track_count) {
        const struct art_bitmap *art = album_art_get_for_track(&g_db.tracks[st->track_idx]);
        if (art) {
            int rx = 254 + ox, ry = 64, rw = UI_W - 254 - 10, rh = 286;
            gfx_blit_rgb565_squircle_pan(rx, ry, rw, rh, 34, art->rgb565, art->w, art->h,
                                         1.5f, g_art_pan_cur_x, g_art_pan_cur_y);
            gfx_stroke_round_rect(rx, ry, rw, rh, 34, 2, COL_BORDER);
        }
    }
}

/* =========================================================================
 * Cover Flow (Basic 3x2 Album Art Grid)
 * ========================================================================= */
static void render_coverflow(const struct player_status *st, int ox)
{
    draw_header(TR_ID(STR_COVER_FLOW), "layout-grid", st);

    if (g_db.album_count == 0) {
        gfx_fill_round_rect(24 + ox, 110, UI_W - 48, 120, 34, COL_SURFACE);
        const char *msg = TR_ID(STR_NO_ALBUMS_FOUND);
        int mw = gfx_text_width(msg, 24.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2 + ox, 154, msg, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        return;
    }

    int cols = 3, visible_rows = 2;
    int total_rows = (g_db.album_count + cols - 1) / cols;
    int sel_row = g_list_sel / cols;
    if (sel_row < g_list_scroll) g_list_scroll = sel_row;
    if (sel_row >= g_list_scroll + visible_rows) g_list_scroll = sel_row - visible_rows + 1;
    if (g_list_scroll < 0) g_list_scroll = 0;

    int cw = 142, ch = 138, gap_x = 8, gap_y = 8;
    int top_y = 62, left_x = 12 + ox;
    int step_y = ch + gap_y;

    gfx_set_clip_y(60, UI_H - 4);
    int first_row = (int)floorf(g_list_scroll_anim) - 1;
    if (first_row < 0) first_row = 0;
    int first_idx = first_row * cols;
    int last_idx = (first_row + visible_rows + 3) * cols;
    if (last_idx > g_db.album_count) last_idx = g_db.album_count;
    uint64_t tnow = now_ms();
    for (int i = first_idx; i < last_idx; i++) {
        int r = i / cols;
        int c = i % cols;
        int x = left_x + c * (cw + gap_x);
        int y = top_y + (int)roundf(((float)r - g_list_scroll_anim) * (float)step_y);
        if (y + ch < 60 || y > UI_H) continue;
        bool sel = (i == g_list_sel);
        float t = item_pill_get(SCR_COVERFLOW, i, sel, tnow);
        /* Grid card: slightly round more on selection (24 -> 34), not a pill */
        int cr = (int)roundf(24.0f + t * 10.0f);
        uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);

        gfx_fill_round_rect(x, y, cw, ch, cr, bg);
        if (sel) gfx_stroke_round_rect(x, y, cw, ch, cr, 2, COL_BORDER_HI);

        int alb_idx = cf_album_at(i);
        int ti = g_db.albums[alb_idx].first_track_idx;
        const struct art_bitmap *art = (ti >= 0 && ti < g_db.track_count) ? album_art_get_for_track(&g_db.tracks[ti]) : NULL;
        int asz = 92;
        int ax = x + (cw - asz) / 2;
        int ay = y + 10;
        if (art) {
            gfx_blit_rgb565_squircle(ax, ay, asz, asz, 20, art->rgb565, art->w, art->h);
        } else {
            gfx_fill_round_rect(ax, ay, asz, asz, 22, COL_ACCENT_SOFT);
            gfx_draw_icon("disc-3", ax + (asz - 44) / 2, ay + (asz - 44) / 2, 44, COL_TEXT_DIM);
        }
        gfx_draw_text_ellipsize(x + 10, ay + asz + 6, cw - 20, g_db.albums[alb_idx].name,
                                21.5f, UI_FONT_SEMIBOLD, COL_TEXT);
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 10, top_y, visible_rows * step_y - gap_y, g_list_scroll_anim, visible_rows, total_rows);
}

/* =========================================================================
 * Full-Width Lists (Songs / Artists / Albums / Playlists / Queue / Settings / BT Submenus)
 * ========================================================================= */
#define NUM_SETTINGS_ITEMS  9
#define NUM_ADVANCED_ITEMS  9
#define NUM_BT_MENU_ITEMS   5

#define NUM_FAV_RATING_ITEMS 6

static bool track_matches_fav_rating_cat(int ti, int cat)
{
    if (ti < 0 || ti >= g_db.track_count) return false;
    uint8_t r = g_db.tracks[ti].rating;
    switch (cat) {
        case 0: return r >= 90;
        case 1: return r >= 70 && r < 90;
        case 2: return r >= 50 && r < 70;
        case 3: return r >= 30 && r < 50;
        case 4: return r >= 10 && r < 30;
        case 5: return r >= 10;
        default: return false;
    }
}

static int count_fav_rating_cat(int cat)
{
    int cnt = 0;
    for (int i = 0; i < g_db.track_count; i++)
        if (track_matches_fav_rating_cat(i, cat)) cnt++;
    return cnt;
}

static const char *fav_rating_cat_label(int cat)
{
    static const char *const en[NUM_FAV_RATING_ITEMS] = {
        "5 Stars", "4 Stars", "3 Stars", "2 Stars", "1 Star", "All Rated"
    };
    static const char *const ko[NUM_FAV_RATING_ITEMS] = {
        "별점 5점", "별점 4점", "별점 3점", "별점 2점", "별점 1점", "별점 있는 노래"
    };
    if (cat < 0 || cat >= NUM_FAV_RATING_ITEMS) return "";
    return TR(en[cat], ko[cat]);
}

static void format_star_rating(uint8_t rating, char *buf, size_t len)
{
    int stars = (rating + 10) / 20;
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    if (stars == 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, len, "%d*", stars);
}

static int current_list_count(void)
{
    if (g_screen == SCR_COVERFLOW) return g_db.album_count;
    if (g_screen == SCR_PHOTO_ALBUMS) return 1 + photos_album_count();
    if (g_screen == SCR_PHOTOS) return photos_count();
    if (g_screen == SCR_VIDEOS_MENU) return 4;
    if (g_screen == SCR_VIDEOS) return videos_count();
    if (g_screen == SCR_SONGS) return g_db.track_count;
    if (g_screen == SCR_ARTISTS) return g_db.artist_count;
    if (g_screen == SCR_ARTIST_ALBUMS) return g_artist_album_count;
    if (g_screen == SCR_ALBUMS) return g_db.album_count;
    if (g_screen == SCR_PLAYLISTS) return g_db.playlist_count;
    if (g_screen == SCR_FAV_RATINGS) return NUM_FAV_RATING_ITEMS;
    if (g_screen == SCR_FILTERED_SONGS) return g_filter_count;
    if (g_screen == SCR_BOOKS) return g_book_count;
    if (g_screen == SCR_GENRES) return g_genre_count;
    if (g_screen == SCR_YEARS) return g_year_count;
    if (g_screen == SCR_QUEUE) {
        struct player_status st;
        player_get_status(&st);
        return st.queue_len;
    }
    if (g_screen == SCR_SETTINGS) return NUM_SETTINGS_ITEMS;
    if (g_screen == SCR_ADVANCED_SETTINGS) return NUM_ADVANCED_ITEMS;
    if (g_screen == SCR_HOLD_SETTINGS) return 2;
    if (g_screen == SCR_WALLPAPER || g_screen == SCR_FONT_PICKER) return g_wp_count;
    if (g_screen == SCR_BT_MENU) return NUM_BT_MENU_ITEMS;
    if (g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_NEW || g_screen == SCR_BT_FORGET)
        return g_bt_dev_count;
    return 0;
}

static void render_list_screen(const struct player_status *st, int ox)
{
    if (g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_NEW || g_screen == SCR_BT_FORGET)
        refresh_bt_sublist();

    const char *hdr = TR_ID(STR_SONGS);
    const char *ico = "music";
    if (g_screen == SCR_ARTISTS) { hdr = TR_ID(STR_ARTISTS); ico = "user"; }
    else if (g_screen == SCR_ARTIST_ALBUMS) { hdr = g_artist_album_artist; ico = "disc-3"; }
    else if (g_screen == SCR_ALBUMS) { hdr = TR_ID(STR_ALBUMS); ico = "disc-3"; }
    else if (g_screen == SCR_PLAYLISTS) { hdr = TR_ID(STR_PLAYLISTS); ico = "list-music"; }
    else if (g_screen == SCR_FAV_RATINGS) { hdr = TR("Ratings", "별점"); ico = "star"; }
    else if (g_screen == SCR_PHOTO_ALBUMS) { hdr = TR_ID(STR_PHOTOS); ico = "images"; }
    else if (g_screen == SCR_VIDEOS_MENU) { hdr = TR_ID(STR_VIDEOS); ico = "film"; }
    else if (g_screen == SCR_VIDEOS) {
        int vf = videos_get_category_filter();
        if (vf == VID_CAT_MOVIE) hdr = TR("Movies", "영화");
        else if (vf == VID_CAT_TVSHOW) hdr = TR("TV Shows", "TV 프로그램");
        else if (vf == VID_CAT_MUSICVID) hdr = TR("Music Videos", "뮤직 비디오");
        else hdr = TR_ID(STR_VIDEOS);
        ico = "film";
    }
    else if (g_screen == SCR_FILTERED_SONGS) { hdr = g_filter_title; ico = "music"; }
    else if (g_screen == SCR_BOOKS) { hdr = TR("Books", "전자책"); ico = "book-open"; }
    else if (g_screen == SCR_GENRES) { hdr = TR("Genres", "장르"); ico = "tag"; }
    else if (g_screen == SCR_YEARS) { hdr = TR("Years", "연도"); ico = "calendar"; }
    else if (g_screen == SCR_QUEUE) { hdr = TR_ID(STR_QUEUE); ico = "list-ordered"; }
    else if (g_screen == SCR_SETTINGS) { hdr = TR_ID(STR_SETTINGS); ico = "settings"; }
    else if (g_screen == SCR_ADVANCED_SETTINGS) { hdr = TR_ID(STR_ADVANCED); ico = "sliders"; }
    else if (g_screen == SCR_HOLD_SETTINGS) { hdr = TR("Hold Mode", "홀드 모드"); ico = "lock"; }
    else if (g_screen == SCR_WALLPAPER) { hdr = TR_ID(STR_WALLPAPER); ico = "image"; }
    else if (g_screen == SCR_FONT_PICKER) { hdr = TR_ID(STR_FONT); ico = "type"; }
    else if (g_screen == SCR_BT_MENU) { hdr = TR_ID(STR_BLUETOOTH); ico = "bluetooth"; }
    else if (g_screen == SCR_BT_PAIRED) { hdr = TR_ID(STR_PAIRED_DEVICES); ico = "bluetooth"; }
    else if (g_screen == SCR_BT_NEW) { hdr = TR_ID(STR_NEW_DEVICES); ico = "bluetooth"; }
    else if (g_screen == SCR_BT_FORGET) { hdr = TR_ID(STR_FORGET_DEVICES); ico = "trash-2"; }

    draw_header(hdr, ico, st);

    int total = current_list_count();
    if (total == 0) {
        bool bt_scan = (g_screen == SCR_BT_NEW && inni_bt_is_scanning());
        gfx_fill_round_rect(24 + ox, bt_scan ? 94 : 110, UI_W - 48, bt_scan ? 156 : 120, 34, COL_SURFACE);
        const char *msg = bt_scan
                          ? TR_ID(STR_SCANNING_FOR_BLUETOOTH_DEVICES)
                          : (g_screen == SCR_VIDEOS ? TR_ID(STR_NO_VIDEOS_FOUND)
                                                    : TR_ID(STR_NOTHING_HERE_YET));
        if (bt_scan) {
            uint64_t tnow_s = now_ms();
            float fade = 1.0f;
            if (g_bt_scan_start_ms > 0 && tnow_s >= g_bt_scan_start_ms) {
                float dt = (float)(tnow_s - g_bt_scan_start_ms) / 280.0f;
                if (dt < 0.0f) dt = 0.0f;
                if (dt > 1.0f) dt = 1.0f;
                fade = 1.0f - (1.0f - dt) * (1.0f - dt);
            }
            gfx_draw_spinner(UI_W / 2 + ox, 146, 52, COL_ACCENT, tnow_s, fade);
        }
        int mw = gfx_text_width(msg, 23.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2 + ox, bt_scan ? 194 : 154, msg, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        return;
    }

    int *q_buf = NULL;
    int q_n = 0;
    if (g_screen == SCR_QUEUE && st->queue_len > 0) {
        q_buf = malloc(sizeof(int) * (size_t)st->queue_len);
        if (q_buf) q_n = player_get_queue(q_buf, st->queue_len);
    }

    int visible = 4, row_h = 68, gap = 6, top_y = 60;
    int step = row_h + gap;
    if (g_list_sel < g_list_scroll) g_list_scroll = g_list_sel;
    if (g_list_sel >= g_list_scroll + visible) g_list_scroll = g_list_sel - visible + 1;
    if (g_list_scroll < 0) g_list_scroll = 0;

    int x = 10 + ox;
    int w = UI_W - 30;

    /* Compute ONLY visible index range (O(visible) instead of O(100,000)!) */
    int first_idx = (int)floorf(g_list_scroll_anim) - 1;
    if (first_idx < 0) first_idx = 0;
    int last_idx = first_idx + visible + 3;
    if (last_idx > total) last_idx = total;

    gfx_set_clip_y(58, UI_H - 4);
    uint64_t tnow = now_ms();
    for (int idx = first_idx; idx < last_idx; idx++) {
        int y = top_y + (int)roundf(((float)idx - g_list_scroll_anim) * (float)step);
        if (y + row_h < 58 || y > UI_H) continue;
        bool sel = (idx == g_list_sel);
        float t = item_pill_get((int)g_screen, idx, sel, tnow);
        int r = (int)roundf(18.0f + t * (float)(row_h / 2 - 18));
        uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(x, y, w, row_h, r, bg);
        if (sel) gfx_stroke_round_rect(x, y, w, row_h, r, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_BORDER_HI);
        else if (inni_a11y_high_contrast()) gfx_stroke_round_rect(x, y, w, row_h, r, 1, COL_BORDER);
        gfx_set_marquee_active(sel);

        if (g_screen == SCR_SONGS || g_screen == SCR_FILTERED_SONGS || g_screen == SCR_QUEUE) {
            int ti = (g_screen == SCR_SONGS) ? idx :
                     (g_screen == SCR_FILTERED_SONGS) ? g_filter_indices[idx] :
                     (idx < q_n ? q_buf[idx] : 0);
            const struct ipod_track *tr = &g_db.tracks[ti];
            bool is_cur = (g_screen == SCR_QUEUE) ? (idx == st->queue_pos)
                                                  : (st->has_track && st->track_idx == ti);
            int text_x = x + 66;
            if (g_screen == SCR_FILTERED_SONGS && g_filter_is_album && filter_has_track_nums()) {
                char tnum[16];
                snprintf(tnum, sizeof(tnum), "%d", tr->track_num > 0 ? (int)tr->track_num : 0);
                if (tr->track_num == 0) tnum[0] = 0;
                int nw = gfx_text_width(tnum, 21.0f, UI_FONT_SEMIBOLD);
                gfx_draw_text(x + 12 + (32 - nw) / 2, y + 21, tnum, 21.0f, UI_FONT_SEMIBOLD,
                              is_cur ? COL_SUCCESS : COL_TEXT_DIM);
                text_x = x + 52;
            } else {
                bool scrolling_fast = fabsf(g_list_scroll_anim - (float)g_list_scroll) > 2.5f;
                const struct art_bitmap *art = scrolling_fast ? NULL : album_art_get_for_track(tr);
                if (art) {
                    gfx_blit_rgb565_squircle(x + 11, y + 11, 46, 46, 12, art->rgb565, art->w, art->h);
                } else {
                    const char *row_ico = is_cur ? ((g_screen == SCR_QUEUE || st->playing) ? "play" : "pause") : "music";
                    gfx_draw_icon(row_ico, x + 20, y + 20, 28, is_cur ? COL_SUCCESS : COL_TEXT);
                }
            }
            int text_w = w - (text_x - x) - 82;
            gfx_draw_text_ellipsize(text_x, y + 7, text_w, tr->title, 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_draw_text_ellipsize(text_x, y + 39, text_w, tr->artist, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            if (tr->rating >= 10) {
                char rstr[8];
                format_star_rating(tr->rating, rstr, sizeof(rstr));
                int rw = gfx_text_width(rstr, 17.0f, UI_FONT_SEMIBOLD);
                gfx_draw_text(x + w - 62 - rw, y + 24, rstr, 17.0f, UI_FONT_SEMIBOLD, COL_ACCENT);
            }
            if (tr->duration_ms > 0) {
                char dstr[16];
                format_mmss(tr->duration_ms, dstr, sizeof(dstr));
                int dw = gfx_text_width(dstr, 19.0f, UI_FONT_SEMIBOLD);
                gfx_draw_text(x + w - 14 - dw, y + 23, dstr, 19.0f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
            }
        } else if (g_screen == SCR_ARTISTS || g_screen == SCR_ALBUMS ||
                   g_screen == SCR_ARTIST_ALBUMS) {
            const struct ipod_group *g = g_screen == SCR_ARTISTS ? &g_db.artists[idx] :
                g_screen == SCR_ARTIST_ALBUMS ? &g_artist_album_groups[idx] : &g_db.albums[idx];
            int text_x = x + 52;
            char sub[96] = "";
            if ((g_screen == SCR_ALBUMS || g_screen == SCR_ARTIST_ALBUMS) &&
                g->first_track_idx >= 0 && g->first_track_idx < g_db.track_count) {
                const struct ipod_track *ft = &g_db.tracks[g->first_track_idx];
                bool scrolling_fast = fabsf(g_list_scroll_anim - (float)g_list_scroll) > 2.5f;
                const struct art_bitmap *art = scrolling_fast ? NULL : album_art_get_for_track(ft);
                if (art) {
                    gfx_blit_rgb565_squircle(x + 11, y + 11, 46, 46, 12, art->rgb565, art->w, art->h);
                } else {
                    gfx_draw_icon(ico, x + 20, y + 20, 28, COL_TEXT);
                }
                text_x = x + 66;
                if (g->is_compilation || ft->is_compilation)
                    snprintf(sub, sizeof(sub), "%s", TR("Various Artists", "여러 아티스트"));
                else if (ft->artist[0])
                    snprintf(sub, sizeof(sub), "%s", ft->artist);
            } else {
                gfx_draw_icon(ico, x + 14, y + 20, 28, COL_TEXT);
            }
            int text_w = w - (text_x - x) - 46;
            gfx_draw_text_ellipsize(text_x, y + 7, text_w, g->name, 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            if (!sub[0])
                snprintf(sub, sizeof(sub), TR_ID(STR_N_SONGS), g->track_count);
            gfx_draw_text_ellipsize(text_x, y + 39, text_w, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_PLAYLISTS) {
            const struct ipod_playlist *pl = &g_db.playlists[idx];
            gfx_draw_icon("list-music", x + 14, y + 20, 28, COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 7, w - 98, pl->name, 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[32];
            snprintf(sub, sizeof(sub), TR_ID(STR_N_SONGS), pl->track_count);
            gfx_draw_text(x + 52, y + 39, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_FAV_RATINGS) {
            gfx_draw_icon("star", x + 14, y + 20, 28, COL_ACCENT);
            gfx_draw_text_ellipsize(x + 52, y + 7, w - 98, fav_rating_cat_label(idx), 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[32];
            snprintf(sub, sizeof(sub), TR_ID(STR_N_SONGS), count_fav_rating_cat(idx));
            gfx_draw_text(x + 52, y + 39, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_BOOKS) {
            gfx_draw_icon("book-open", x + 14, y + 20, 28, COL_TEXT);
            gfx_set_marquee_active(sel);
            gfx_draw_text_ellipsize(x + 52, y + 19, w - 98, g_books[idx].name,
                                    24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_set_marquee_active(false);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_GENRES) {
            gfx_draw_icon("tag", x + 14, y + 20, 28, COL_TEXT);
            gfx_set_marquee_active(sel);
            gfx_draw_text_ellipsize(x + 52, y + 19, w - 98, g_genres[idx].name,
                                    24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_set_marquee_active(false);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_YEARS) {
            gfx_draw_icon("calendar", x + 14, y + 20, 28, COL_TEXT);
            gfx_set_marquee_active(sel);
            gfx_draw_text_ellipsize(x + 52, y + 19, w - 98, g_years[idx].label,
                                    24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_set_marquee_active(false);
            gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_PHOTO_ALBUMS) {
            const char *aname = (idx == 0) ? TR("All Photos", "모든 사진") : photos_album_name(idx - 1);
            int acnt = (idx == 0) ? photos_total_count() : photos_album_photo_count(idx - 1);
            gfx_draw_icon("images", x + 14, y + 20, 28, COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 7, w - 94, aname, 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[48];
            snprintf(sub, sizeof(sub), "%d %s", acnt, acnt == 1 ? TR("Photo", "사진") : TR("Photos", "사진"));
            gfx_draw_text(x + 52, y + 39, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            gfx_draw_icon("chevron-right", x + w - 34, y + 22, 24, COL_TEXT_DIM);
        } else if (g_screen == SCR_VIDEOS_MENU) {
            const char *vlabels[4] = {
                TR("Movies", "영화"),
                TR("TV Shows", "TV 프로그램"),
                TR("Music Videos", "뮤직 비디오"),
                TR("All Videos", "모든 동영상")
            };
            int vcnts[4] = {
                videos_count_by_category(VID_CAT_MOVIE),
                videos_count_by_category(VID_CAT_TVSHOW),
                videos_count_by_category(VID_CAT_MUSICVID),
                videos_total_count()
            };
            int vi_idx = (idx >= 0 && idx < 4) ? idx : 3;
            gfx_draw_icon("film", x + 14, y + 20, 28, COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 7, w - 94, vlabels[vi_idx], 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[48];
            snprintf(sub, sizeof(sub), "%d %s", vcnts[vi_idx], vcnts[vi_idx] == 1 ? TR("Video", "동영상") : TR("Videos", "동영상"));
            gfx_draw_text(x + 52, y + 39, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
            gfx_draw_icon("chevron-right", x + w - 34, y + 22, 24, COL_TEXT_DIM);
        } else if (g_screen == SCR_VIDEOS) {
            const struct video_item *vi = videos_get(idx);
            if (vi) {
                gfx_draw_icon("film", x + 14, y + 20, 28, COL_TEXT);
                gfx_draw_text_ellipsize(x + 52, y + 7, w - 98, vi->title, 24.5f, UI_FONT_SEMIBOLD, COL_TEXT);
                char sub[128] = "";
                if (vi->category == VID_CAT_TVSHOW && vi->tv_show[0]) {
                    if (vi->season > 0 || vi->episode > 0)
                        snprintf(sub, sizeof(sub), "%s  S%02dE%02d", vi->tv_show, vi->season, vi->episode);
                    else
                        snprintf(sub, sizeof(sub), "%s", vi->tv_show);
                } else if (vi->category == VID_CAT_MOVIE) {
                    snprintf(sub, sizeof(sub), "%s", TR_ID(STR_MOVIE));
                } else if (vi->category == VID_CAT_MUSICVID) {
                    snprintf(sub, sizeof(sub), "%s", TR_ID(STR_MUSIC_VIDEO));
                } else {
                    snprintf(sub, sizeof(sub), "%s", TR_ID(STR_VIDEOS));
                }
                if (vi->duration_ms > 0) {
                    char dur[24];
                    format_mmss(vi->duration_ms, dur, sizeof(dur));
                    size_t sl = strlen(sub);
                    snprintf(sub + sl, sizeof(sub) - sl, "  •  %s", dur);
                }
                gfx_draw_text_ellipsize(x + 52, y + 39, w - 98, sub, 19.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
                gfx_draw_icon("play", x + w - 36, y + 22, 24, COL_ACCENT);
            }
        } else if (g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_NEW || g_screen == SCR_BT_FORGET) {
            const struct inni_bt_device *dev = &g_bt_devs[idx];
            const char *name = dev->name[0] ? dev->name : TR_ID(STR_UNKNOWN_DEVICE);
            gfx_draw_icon(g_screen == SCR_BT_FORGET ? "trash-2" : "bluetooth",
                          x + 14, y + 20, 28, g_screen == SCR_BT_FORGET ? COL_DANGER : COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 7, w - 170, name, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            char sub[48];
            snprintf(sub, sizeof(sub), "%02X:%02X:%02X:%02X:%02X:%02X",
                     dev->bdaddr[5], dev->bdaddr[4], dev->bdaddr[3],
                     dev->bdaddr[2], dev->bdaddr[1], dev->bdaddr[0]);
            gfx_draw_text(x + 52, y + 39, sub, 18.5f, UI_FONT_REGULAR, COL_TEXT_DIM);

            const char *badge = (g_screen == SCR_BT_FORGET) ? TR_ID(STR_FORGET)
                              : (dev->connected ? TR_ID(STR_DISCONNECT) : TR_ID(STR_CONNECT));
            uint32_t bcol = (g_screen == SCR_BT_FORGET) ? COL_DANGER
                          : (dev->connected ? COL_WARN : COL_ACCENT);
            uint32_t bfg  = (g_screen == SCR_BT_FORGET) ? 0xFFFFFFFFU
                          : (dev->connected ? COL_TEXT : COL_ACCENT_TEXT);
            int bw = gfx_text_width(badge, 19.5f, UI_FONT_SEMIBOLD) + 26;
            gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, bcol);
            gfx_draw_text(x + w - 14 - bw + 13, y + 21, badge, 19.5f, UI_FONT_SEMIBOLD, bfg);
        } else if (g_screen == SCR_WALLPAPER || g_screen == SCR_FONT_PICKER) {
            const struct wp_entry *we = &g_wp_items[idx];
            const char *wic = we->is_clear ? "trash-2" :
                              (we->is_album_art ? "disc-3" :
                               (we->is_dir ? "folder" : (g_screen == SCR_FONT_PICKER ? "type" : "image")));
            uint32_t wcol = we->is_clear ? COL_DANGER : COL_TEXT;
            gfx_draw_icon(wic, x + 14, y + 20, 28, wcol);
            gfx_draw_text_ellipsize(x + 52, y + 19, w - 110, we->name, 24.5f, UI_FONT_SEMIBOLD, wcol);
            if (we->is_album_art)
                draw_toggle_switch((int)g_screen, idx, x, y, w, row_h, g_wp_album_art != 0, sel);
            else if (we->is_dir)
                gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, COL_TEXT);
        } else if (g_screen == SCR_SETTINGS || g_screen == SCR_ADVANCED_SETTINGS || g_screen == SCR_HOLD_SETTINGS || g_screen == SCR_BT_MENU) {
            const char *lbl = "";
            char val[48] = "";
            const char *sico = "settings";
            bool is_toggle = false;
            bool toggle_val = false;
            bool is_danger = false;

            if (g_screen == SCR_SETTINGS) {
                switch (idx) {
                    case 0:
                        lbl = TR_ID(STR_BRIGHTNESS);
                        snprintf(val, sizeof(val), "%d%%", g_brightness);
                        sico = "sun";
                        break;
                    case 1:
                        lbl = TR_ID(STR_BLUETOOTH);
                        sico = "bluetooth";
                        break;
                    case 2:
                        lbl = TR_ID(STR_WALLPAPER);
                        sico = "image";
                        break;
                    case 3:
                        lbl = TR_ID(STR_DARK_MODE);
                        is_toggle = true; toggle_val = (g_dark_mode != 0);
                        sico = "moon";
                        break;
                    case 4:
                        lbl = TR_ID(STR_SHUFFLE);
                        is_toggle = true; toggle_val = st->shuffle;
                        sico = "shuffle";
                        break;
                    case 5:
                        lbl = TR_ID(STR_REPEAT);
                        snprintf(val, sizeof(val), "%s",
                                 st->repeat == REPEAT_ONE ? TR_ID(STR_ONE)
                                 : (st->repeat == REPEAT_ALL ? TR_ID(STR_ALL) : TR_ID(STR_OFF)));
                        sico = st->repeat == REPEAT_ONE ? "repeat-1" : "repeat";
                        break;
                    case 6:
                        lbl = TR_ID(STR_LANGUAGE);
                        snprintf(val, sizeof(val), "%s", TR_ID(STR_LANG_VALUE));
                        sico = "globe";
                        break;
                    case 7:
                        lbl = TR_ID(STR_ADVANCED);
                        sico = "sliders";
                        break;
                    case 8:
                        lbl = TR_ID(STR_POWER_OFF);
                        sico = "power";
                        is_danger = true;
                        break;
                }
            } else if (g_screen == SCR_BT_MENU) {
                switch (idx) {
                    case 0:
                        lbl = TR_ID(STR_BLUETOOTH_2);
                        is_toggle = true; toggle_val = inni_bt_is_enabled();
                        sico = "bluetooth";
                        break;
                    case 1:
                        lbl = TR_ID(STR_RECEIVER_MODE);
                        is_toggle = true; toggle_val = inni_bt_is_receiver_mode();
                        sico = "radio";
                        break;
                    case 2:
                        lbl = TR_ID(STR_PAIRED_DEVICES);
                        sico = "bluetooth-connected";
                        break;
                    case 3:
                        lbl = TR_ID(STR_NEW_DEVICES);
                        sico = "refresh-cw";
                        break;
                    case 4:
                        lbl = TR_ID(STR_FORGET_DEVICES);
                        sico = "trash-2";
                        is_danger = true;
                        break;
                }
            } else {
                switch (idx) {
                    case 0:
                        lbl = TR_ID(STR_SAFE_VOLUME);
                        is_toggle = true; toggle_val = (g_safe_vol_enabled != 0);
                        sico = "volume-2";
                        break;
                    case 1:
                        lbl = TR_ID(STR_MUSIC_SOURCE);
                        snprintf(val, sizeof(val), "%s", g_use_ipod_db ? "iPod DB" : TR_ID(STR_FILES));
                        sico = "hard-drive";
                        break;
                    case 2:
                        lbl = TR_ID(STR_SCREEN_TIMEOUT);
                        if (g_screen_timeout_sec == 0) snprintf(val, sizeof(val), "%s", TR_ID(STR_NEVER));
                        else snprintf(val, sizeof(val), "%ds", g_screen_timeout_sec);
                        sico = "clock";
                        break;
                    case 3:
                        lbl = TR_ID(STR_VOLUME_STEP);
                        snprintf(val, sizeof(val), "%d%%", g_vol_step);
                        sico = "volume-2";
                        break;
                    case 4:
                        lbl = TR_ID(STR_SEEK_STEP);
                        snprintf(val, sizeof(val), "%ds", g_seek_sec);
                        sico = "skip-forward";
                        break;
                    case 5:
                        lbl = TR_ID(STR_FONT);
                        sico = "type";
                        break;
                    case 6:
                        lbl = TR_ID(STR_RESCAN_LIBRARY);
                        sico = "refresh-cw";
                        break;
                    case 7:
                        lbl = TR_ID(STR_SYSTEM_SETTINGS);
                        sico = "sliders";
                        break;
                    case 8:
                        lbl = TR("Hold Mode", "홀드 모드");
                        snprintf(val, sizeof(val), "%s", g_hold_enabled ? TR("On", "켜짐") : TR("Off", "꺼짐"));
                        sico = "lock";
                        break;
                }
            }
            if (g_screen == SCR_HOLD_SETTINGS) {
                switch (idx) {
                    case 0:
                        lbl = TR("Hold Mode (2x MENU)", "홀드 모드 (MENU 두 번)");
                        is_toggle = true; toggle_val = (g_hold_enabled != 0);
                        sico = "lock";
                        break;
                    case 1:
                        lbl = TR("Screen-Off Playback Keys", "화면 꺼짐 재생 키");
                        is_toggle = true; toggle_val = (g_screen_off_media_keys != 0);
                        sico = "play";
                        break;
                }
            }

            gfx_draw_icon(sico, x + 14, y + 20, 28, is_danger ? COL_DANGER : COL_TEXT);
            gfx_draw_text_ellipsize(x + 52, y + 19, w - 170, lbl, 24.5f, UI_FONT_SEMIBOLD,
                                    is_danger ? COL_DANGER : COL_TEXT);
            if (is_toggle) {
                draw_toggle_switch((int)g_screen, idx, x, y, w, row_h, toggle_val, sel);
            } else if (val[0]) {
                int vw = gfx_text_width(val, 20.0f, UI_FONT_SEMIBOLD);
                int bw = vw + 26;
                gfx_fill_round_rect(x + w - 14 - bw, y + 15, bw, 38, 19, COL_ACCENT);
                gfx_draw_text(x + w - 14 - bw + 13, y + 21, val, 20.0f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
            } else {
                gfx_draw_icon("chevron-right", x + w - 36, y + 22, 24, is_danger ? COL_DANGER : COL_TEXT);
            }
        }
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 12, top_y, visible * step - gap, g_list_scroll_anim, visible, total);
    free(q_buf);
}

/* =========================================================================
 * Now Playing Screen
 * ========================================================================= */
static void render_now_playing(const struct player_status *st, int ox)
{
    gfx_set_text_shadow(false);
    if (inni_bt_is_receiver_mode()) {
        uint8_t rx_status = 0;
        uint32_t rx_pos = 0, rx_dur = 0;
        inni_bt_get_receiver_play_info(&rx_status, &rx_pos, &rx_dur);
        bool rx_conn = inni_bt_is_connected();
        bool rx_playing = (rx_status == 1 || rx_status == 3 || rx_status == 4);

        const char *hdr_title = TR_ID(STR_BT_RECEIVER);
        const char *hdr_ico = "bluetooth";
        if (rx_conn) {
            if (g_media_seek_fired && (g_media_held_btn == INNI_BTN_LEFT || g_media_held_btn == INNI_BTN_RIGHT)) {
                hdr_title = TR_ID(STR_SEEKING);
                hdr_ico = (g_media_held_btn == INNI_BTN_RIGHT) ? "chevron-right" : "chevron-left";
            } else if (rx_playing) {
                hdr_title = TR_ID(STR_PLAYING);
                hdr_ico = "play";
            } else {
                hdr_title = TR_ID(STR_PAUSED);
                hdr_ico = "pause";
            }
        }
        draw_header(hdr_title, hdr_ico, st);

        if (!rx_conn) {
            gfx_set_text_shadow(gfx_has_wallpaper() && g_bg_blur_anim < 0.5f);
            gfx_fill_round_rect((UI_W - 84) / 2 + ox, 98, 84, 84, 26, COL_SURFACE_HI);
            gfx_draw_icon("bluetooth", (UI_W - 44) / 2 + ox, 118, 44, COL_ACCENT);
            const char *msg = TR_ID(STR_BT_RECEIVER_WAITING);
            int mw = gfx_text_width(msg, 24.0f, UI_FONT_SEMIBOLD);
            gfx_draw_text((UI_W - mw) / 2 + ox, 200, msg, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            const char *hint = TR_ID(STR_BT_RECEIVER_HOLD_EXIT);
            int hw = gfx_text_width(hint, 19.5f, UI_FONT_REGULAR);
            gfx_draw_text((UI_W - hw) / 2 + ox, 238, hint, 19.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
            gfx_set_text_shadow(false);
            return;
        }

        char rx_title[128] = "", rx_artist[128] = "", rx_album[128] = "";
        inni_bt_get_receiver_metadata(rx_title, sizeof(rx_title),
                                    rx_artist, sizeof(rx_artist),
                                    rx_album, sizeof(rx_album));
        const char *dev_name = inni_bt_get_connected_name();
        if (!rx_title[0])
            snprintf(rx_title, sizeof(rx_title), "%s",
                     (dev_name && dev_name[0]) ? dev_name : TR_ID(STR_BT_RECEIVER));

        int ax = 26 + ox, ay = 94, asz = 168;
        const struct art_bitmap *art = album_art_get_for_file(INNI_BT_RECEIVER_ART_PATH,
                                                              inni_bt_receiver_art_generation());
        if (art) {
            gfx_blit_rgb565_squircle(ax, ay, asz, asz, 28, art->rgb565, art->w, art->h);
        } else {
            gfx_fill_round_rect(ax, ay, asz, asz, 32, COL_SURFACE_HI);
            gfx_draw_icon("bluetooth", ax + (asz - 64) / 2, ay + (asz - 64) / 2, 64, COL_ACCENT);
        }
        int tx = ax + asz + 16;
        int tw = (12 + ox + UI_W - 24) - 16 - tx;

        gfx_set_text_shadow(gfx_has_wallpaper() && g_bg_blur_anim < 0.5f);
        const char *src_lbl = (dev_name && dev_name[0]) ? dev_name : TR_ID(STR_BT_RECEIVER);
        gfx_draw_text_ellipsize(tx, 112, tw, src_lbl, 21.5f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
        gfx_draw_text_ellipsize(tx, 144, tw, rx_title, 30.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        if (rx_artist[0])
            gfx_draw_text_ellipsize(tx, 184, tw, rx_artist, 24.5f, UI_FONT_REGULAR, COL_TEXT_DIM);
        if (rx_album[0])
            gfx_draw_text_ellipsize(tx, 218, tw, rx_album, 21.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);

        int bx = 26 + ox, by = 294, bw = UI_W - 52, bh = 18;
        if (now_ms() < g_vol_hud_until_ms) {
            gfx_fill_round_rect(bx, by, bw, bh, 9, COL_SURFACE_HI);
            int vw = (bw * st->volume_pct) / 100;
            uint32_t vcol = (st->volume_pct > SAFE_VOL_LIMIT) ? COL_DANGER : COL_SUCCESS;
            if (vw > 0) gfx_fill_round_rect(bx, by, vw < 18 ? 18 : vw, bh, 9, vcol);
            char vstr[32];
            snprintf(vstr, sizeof(vstr), "%s %d%%", TR_ID(STR_VOLUME), st->volume_pct);
            gfx_draw_icon("volume-2", bx, by + 24, 24, vcol);
            gfx_draw_text(bx + 30, by + 23, vstr, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        } else if (rx_dur > 0) {
            if (rx_pos > rx_dur) rx_pos = rx_dur;
            gfx_fill_round_rect(bx, by, bw, bh, 9, COL_SURFACE_HI);
            int fill_w = (int)(((uint64_t)rx_pos * (uint64_t)bw) / rx_dur);
            if (fill_w > bw) fill_w = bw;
            if (fill_w > 0) gfx_fill_round_rect(bx, by, fill_w < 18 ? 18 : fill_w, bh, 9, COL_ACCENT);

            char t_cur[16], t_rem[16], rem_lbl[20];
            format_mmss(rx_pos, t_cur, sizeof(t_cur));
            uint32_t rem = (rx_dur > rx_pos) ? (rx_dur - rx_pos) : 0;
            format_mmss(rem, t_rem, sizeof(t_rem));
            snprintf(rem_lbl, sizeof(rem_lbl), "-%s", t_rem);

            gfx_draw_text(bx, by + 24, t_cur, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT);
            int rw = gfx_text_width(rem_lbl, 22.5f, UI_FONT_SEMIBOLD);
            gfx_draw_text(bx + bw - rw, by + 24, rem_lbl, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        } else {
            const char *hint = TR_ID(STR_BT_RECEIVER_HOLD_EXIT);
            int hw = gfx_text_width(hint, 19.5f, UI_FONT_REGULAR);
            gfx_draw_text((UI_W - hw) / 2 + ox, by + 18, hint, 19.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        }
        gfx_set_text_shadow(false);
        return;
    }

    const char *hdr_title = TR_ID(STR_NOW_PLAYING);
    const char *hdr_ico = active_status_icon(st);
    if (st && st->has_track) {
        if (g_media_seek_fired && (g_media_held_btn == INNI_BTN_LEFT || g_media_held_btn == INNI_BTN_RIGHT)) {
            hdr_title = TR_ID(STR_SEEKING);
            hdr_ico = (g_media_held_btn == INNI_BTN_RIGHT) ? "chevron-right" : "chevron-left";
        } else if (st->playing) {
            hdr_title = TR_ID(STR_PLAYING);
            hdr_ico = "play";
        } else {
            hdr_title = TR_ID(STR_PAUSED);
            hdr_ico = "pause";
        }
    }
    draw_header(hdr_title, hdr_ico, st);

    if (!st->has_track || st->track_idx < 0 || st->track_idx >= g_db.track_count) {
        gfx_set_text_shadow(gfx_has_wallpaper() && g_bg_blur_anim < 0.5f);
        const char *msg = TR_ID(STR_PICK_A_SONG_TO_START_LISTENING);
        int mw = gfx_text_width(msg, 24.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2 + ox, 158, msg, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        gfx_set_text_shadow(false);
        return;
    }

    const struct ipod_track *tr = &g_db.tracks[st->track_idx];
    if (g_show_lyrics) {
        lyrics_load_for_file(&g_lyrics, st->track_idx, tr->fs_path);
        gfx_set_text_shadow(gfx_has_wallpaper() && g_bg_blur_anim < 0.5f);

        int lx = 26 + ox, lw = UI_W - 52;
        gfx_draw_text_ellipsize(lx, 74, lw, tr->title, 20.5f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);

        if (g_lyrics.count <= 0) {
            const char *msg = TR("No lyrics found", "가사가 없습니다");
            gfx_draw_text(lx, 168, msg, 24.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        } else {
            static float s_lyrics_anim = 0.0f;
            static int   s_lyrics_track = -1;
            int cur = lyrics_active_index(&g_lyrics, lyrics_sync_pos_ms(st), st->dur_ms);
            if (s_lyrics_track != st->track_idx || inni_a11y_reduce_motion()) {
                s_lyrics_track = st->track_idx;
                s_lyrics_anim = (float)cur;
            } else {
                float diff = (float)cur - s_lyrics_anim;
                if (fabsf(diff) < 0.01f) s_lyrics_anim = (float)cur;
                else s_lyrics_anim += diff * 0.22f;
            }
            int first_i = (int)floorf(s_lyrics_anim) - 2;
            int last_i  = (int)ceilf(s_lyrics_anim) + 3;
            if (first_i < 0) first_i = 0;
            if (last_i >= g_lyrics.count) last_i = g_lyrics.count - 1;
            gfx_set_clip_y(98, 274);
            for (int idx = first_i; idx <= last_i; idx++) {
                const char *line = g_lyrics.lines[idx].text;
                if (!line || !line[0]) line = " • • • ";
                float delta = (float)idx - s_lyrics_anim;
                float dist = fabsf(delta);
                int y = 148 + (int)roundf(delta * 42.0f);
                if (y < 68 || y > 274) continue;
                bool active = (dist < 0.35f);
                int weight = active ? UI_FONT_SEMIBOLD : UI_FONT_REGULAR;
                uint32_t base = active ? COL_ACCENT : COL_TEXT;
                uint32_t a8 = active ? 255U : 128U;
                uint32_t col = (base & 0x00FFFFFFU) | (a8 << 24);
                gfx_draw_text_ellipsize(lx, y, lw, line, 26.5f, weight, col);
            }
            gfx_reset_clip();
        }
    } else {
        int tx = 26 + ox;
        int tw = UI_W - 52;
        if (!g_wp_album_art) {
            const struct art_bitmap *art = album_art_get_for_track(tr);
            int ax = 26 + ox, ay = 94, asz = 168;
            if (art) {
                gfx_blit_rgb565_squircle(ax, ay, asz, asz, 28, art->rgb565, art->w, art->h);
            } else {
                gfx_fill_round_rect(ax, ay, asz, asz, 32, COL_SURFACE_HI);
                gfx_draw_icon("music", ax + (asz - 64) / 2, ay + (asz - 64) / 2, 64, COL_ACCENT_TEXT);
            }
            tx = ax + asz + 16;
            tw = (12 + ox + UI_W - 24) - 16 - tx;
        }

        gfx_set_text_shadow(gfx_has_wallpaper() && g_bg_blur_anim < 0.5f);

        char cnt[32];
        snprintf(cnt, sizeof(cnt), "%d / %d", st->queue_pos + 1, st->queue_len);
        gfx_draw_text(tx, 112, cnt, 21.5f, UI_FONT_SEMIBOLD, COL_TEXT_MUTED);
        if (tr->rating >= 10) {
            char rstr[8];
            format_star_rating(tr->rating, rstr, sizeof(rstr));
            int rw = gfx_text_width(rstr, 20.5f, UI_FONT_SEMIBOLD);
            gfx_draw_text(tx + tw - rw, 112, rstr, 20.5f, UI_FONT_SEMIBOLD, COL_ACCENT);
        }

        char ystr[16] = "", artist_line[160], album_line[128];
        if (tr->year > 0) snprintf(ystr, sizeof(ystr), "%u", tr->year);
        format_meta_pair(artist_line, sizeof(artist_line), tr->artist, tr->genre);
        format_meta_pair(album_line, sizeof(album_line), tr->album, ystr);

        gfx_draw_text_ellipsize(tx, 144, tw, tr->title, 30.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        gfx_draw_text_ellipsize(tx, 184, tw, artist_line, 24.5f, UI_FONT_REGULAR, COL_TEXT_DIM);
        gfx_draw_text_ellipsize(tx, 218, tw, album_line, 21.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
    }

    int bx = 26 + ox, by = 294, bw = UI_W - 52, bh = 18;
    if (now_ms() < g_vol_hud_until_ms) {
        gfx_fill_round_rect(bx, by, bw, bh, 9, COL_SURFACE_HI);
        int vw = (bw * st->volume_pct) / 100;
        uint32_t vcol = (st->volume_pct > SAFE_VOL_LIMIT) ? COL_DANGER : COL_SUCCESS;
        if (vw > 0) gfx_fill_round_rect(bx, by, vw < 18 ? 18 : vw, bh, 9, vcol);
        char vstr[32];
        snprintf(vstr, sizeof(vstr), "%s %d%%", TR_ID(STR_VOLUME), st->volume_pct);
        gfx_draw_icon("volume-2", bx, by + 24, 24, vcol);
        gfx_draw_text(bx + 30, by + 23, vstr, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT);
    } else {
        gfx_fill_round_rect(bx, by, bw, bh, 9, COL_SURFACE_HI);
        int fill_w = (st->dur_ms > 0) ? (int)(((uint64_t)st->pos_ms * (uint64_t)bw) / st->dur_ms) : 0;
        if (fill_w > bw) fill_w = bw;
        if (fill_w > 0) gfx_fill_round_rect(bx, by, fill_w < 18 ? 18 : fill_w, bh, 9, COL_ACCENT);

        if (st->ab_state > 0 && st->dur_ms > 0) {
            int ax_p = bx + (int)(((uint64_t)st->ab_a_ms * (uint64_t)bw) / st->dur_ms);
            if (ax_p > bx + bw - 4) ax_p = bx + bw - 4;
            if (st->ab_state == 2 && st->ab_b_ms > st->ab_a_ms) {
                int bx_p = bx + (int)(((uint64_t)st->ab_b_ms * (uint64_t)bw) / st->dur_ms);
                if (bx_p > bx + bw) bx_p = bx + bw;
                int seg_w = bx_p - ax_p;
                if (seg_w < 6) seg_w = 6;
                gfx_fill_round_rect(ax_p, by, seg_w, bh, 6, 0xFFFFB020U);
            } else {
                gfx_fill_round_rect(ax_p, by - 2, 4, bh + 4, 2, 0xFFFFB020U);
            }
        }

        char t_cur[16], t_rem[16], rem_lbl[20];
        format_mmss(st->pos_ms, t_cur, sizeof(t_cur));
        uint32_t rem = (st->dur_ms > st->pos_ms) ? (st->dur_ms - st->pos_ms) : 0;
        format_mmss(rem, t_rem, sizeof(t_rem));
        snprintf(rem_lbl, sizeof(rem_lbl), "-%s", t_rem);

        gfx_draw_text(bx, by + 24, t_cur, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT);
        if (st->ab_state > 0) {
            const char *ab_lbl = (st->ab_state == 1) ? "A-" : "A-B";
            int abw = gfx_text_width(ab_lbl, 20.0f, UI_FONT_SEMIBOLD);
            gfx_draw_text(bx + (bw - abw) / 2, by + 25, ab_lbl, 20.0f, UI_FONT_SEMIBOLD, 0xFFFFB020U);
        }
        int rw = gfx_text_width(rem_lbl, 22.5f, UI_FONT_SEMIBOLD);
        gfx_draw_text(bx + bw - rw, by + 24, rem_lbl, 22.5f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
    }
    gfx_set_text_shadow(false);
}

/* =========================================================================
 * Modals & Full Frame Renderer
 * ========================================================================= */
static void render_vol_warn_modal(float anim)
{
    gfx_reset_clip();
    gfx_set_text_shadow(false);

    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int mw = 440, mh = 256;
    int mx = (UI_W - mw) / 2, my = (UI_H - mh) / 2 + y_off;
    gfx_fill_round_rect(mx, my, mw, mh, 34, COL_MODAL_BG);

    gfx_fill_round_rect(mx + 20, my + 18, 52, 52, 18, COL_DANGER);
    gfx_draw_icon("volume-2", mx + 32, my + 30, 28, 0xFFFFFFFFU);

    gfx_draw_text_ellipsize(mx + 84, my + 20, mw - 104,
                            TR_ID(STR_HIGH_VOLUME_WARNING),
                            26.0f, UI_FONT_SEMIBOLD, COL_DANGER);
    gfx_draw_text_ellipsize(mx + 84, my + 52, mw - 104,
                            TR_ID(STR_ABOVE_60_DB_SAFE_LIMIT),
                            21.0f, UI_FONT_REGULAR, COL_TEXT_DIM);

    gfx_draw_text_ellipsize(mx + 22, my + 92, mw - 44,
                            TR_ID(STR_LISTENING_AT_HIGH_VOLUME_MAY_HARM_YOUR),
                            22.0f, UI_FONT_REGULAR, COL_TEXT);
    gfx_draw_text_ellipsize(mx + 22, my + 122, mw - 44,
                            TR_ID(STR_HEARING_RAISE_VOLUME_ANYWAY),
                            22.0f, UI_FONT_REGULAR, COL_TEXT);

    int bw = (mw - 56) / 2, bh = 56;
    int by = my + mh - bh - 20;
    int bx0 = mx + 20, bx1 = bx0 + bw + 16;

    gfx_fill_round_rect(bx0, by, bw, bh, bh / 2, g_vol_warn_sel == 0 ? COL_SEL_BG : COL_MODAL_HI);
    if (g_vol_warn_sel == 0) gfx_stroke_round_rect(bx0, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *no_lbl = TR_ID(STR_NO);
    int nw = gfx_text_width(no_lbl, 24.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx0 + (bw - nw) / 2, by + 14, no_lbl, 24.0f, UI_FONT_SEMIBOLD,
                  g_vol_warn_sel == 0 ? COL_SEL_TEXT : COL_TEXT);

    gfx_fill_round_rect(bx1, by, bw, bh, bh / 2, g_vol_warn_sel == 1 ? COL_DANGER : COL_MODAL_HI);
    if (g_vol_warn_sel == 1) gfx_stroke_round_rect(bx1, by, bw, bh, bh / 2, 2, COL_BORDER_HI);
    const char *yes_lbl = TR_ID(STR_YES);
    int yw = gfx_text_width(yes_lbl, 24.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text(bx1 + (bw - yw) / 2, by + 14, yes_lbl, 24.0f, UI_FONT_SEMIBOLD,
                  g_vol_warn_sel == 1 ? 0xFFFFFFFFU : COL_TEXT);
}

static int dd_option_count(enum meui_dd_kind kind)
{
    switch (kind) {
        case DD_REPEAT:    return 3;
        case DD_LANG:      return 2;
        case DD_SOURCE:    return 2;
        case DD_TIMEOUT:   return 5;
        case DD_VOL_STEP:  return 4;
        case DD_SEEK_STEP: return 4;
    }
    return 0;
}

static int dd_current_index(enum meui_dd_kind kind, const struct player_status *st)
{
    switch (kind) {
        case DD_REPEAT:
            if (!st) return 0;
            return (st->repeat == REPEAT_ONE) ? 1 : (st->repeat == REPEAT_ALL ? 2 : 0);
        case DD_LANG:
            return g_lang ? 1 : 0;
        case DD_SOURCE:
            return g_use_ipod_db ? 0 : 1;
        case DD_TIMEOUT: {
            static const int ts[5] = { 15, 30, 60, 120, 0 };
            for (int i = 0; i < 5; i++) if (ts[i] == g_screen_timeout_sec) return i;
            return 1;
        }
        case DD_VOL_STEP: {
            static const int vs[4] = { 1, 2, 5, 10 };
            for (int i = 0; i < 4; i++) if (vs[i] == g_vol_step) return i;
            return 2;
        }
        case DD_SEEK_STEP: {
            static const int ss[4] = { 5, 10, 15, 30 };
            for (int i = 0; i < 4; i++) if (ss[i] == g_seek_sec) return i;
            return 1;
        }
    }
    return 0;
}

static void dd_format_option(enum meui_dd_kind kind, int idx, char *buf, size_t len)
{
    switch (kind) {
        case DD_REPEAT:
            snprintf(buf, len, "%s",
                     idx == 1 ? TR_ID(STR_ONE) : (idx == 2 ? TR_ID(STR_ALL) : TR_ID(STR_OFF)));
            break;
        case DD_LANG:
            snprintf(buf, len, "%s", idx == 1 ? "한국어" : "English");
            break;
        case DD_SOURCE:
            snprintf(buf, len, "%s", idx == 0 ? "iPod DB" : TR_ID(STR_FILES));
            break;
        case DD_TIMEOUT: {
            static const int ts[5] = { 15, 30, 60, 120, 0 };
            if (ts[idx] == 0) snprintf(buf, len, "%s", TR_ID(STR_NEVER));
            else snprintf(buf, len, "%ds", ts[idx]);
            break;
        }
        case DD_VOL_STEP: {
            static const int vs[4] = { 1, 2, 5, 10 };
            snprintf(buf, len, "%d%%", vs[idx]);
            break;
        }
        case DD_SEEK_STEP: {
            static const int ss[4] = { 5, 10, 15, 30 };
            snprintf(buf, len, "%ds", ss[idx]);
            break;
        }
    }
}

static void open_dropdown(enum meui_dd_kind kind, const struct player_status *st)
{
    g_dd_kind = kind;
    g_dd_sel = dd_current_index(kind, st);
    g_dd_open = true;
}

static void apply_dropdown_selection(void)
{
    int idx = g_dd_sel;
    g_dd_open = false;
    switch (g_dd_kind) {
        case DD_REPEAT: {
            enum repeat_mode rm = (idx == 1) ? REPEAT_ONE : (idx == 2 ? REPEAT_ALL : REPEAT_OFF);
            player_set_repeat(rm);
            break;
        }
        case DD_LANG:
            g_lang = (idx == 1) ? 1 : 0;
            save_meui_prefs();
            break;
        case DD_SOURCE: {
            int next_db = (idx == 0) ? 1 : 0;
            if (next_db != g_use_ipod_db) {
                g_use_ipod_db = next_db;
                inni_usb_set_ipod_mode(g_use_ipod_db != 0);
                save_meui_prefs();
                reload_library();
                show_toast(g_use_ipod_db ? TR_ID(STR_SWITCHED_TO_IPOD_DB)
                                         : TR_ID(STR_SWITCHED_TO_FILES), 1200);
            }
            break;
        }
        case DD_TIMEOUT: {
            static const int ts[5] = { 15, 30, 60, 120, 0 };
            if (idx >= 0 && idx < 5) { g_screen_timeout_sec = ts[idx]; save_meui_prefs(); }
            break;
        }
        case DD_VOL_STEP: {
            static const int vs[4] = { 1, 2, 5, 10 };
            if (idx >= 0 && idx < 4) { g_vol_step = vs[idx]; save_meui_prefs(); }
            break;
        }
        case DD_SEEK_STEP: {
            static const int ss[4] = { 5, 10, 15, 30 };
            if (idx >= 0 && idx < 4) { g_seek_sec = ss[idx]; save_meui_prefs(); }
            break;
        }
    }
}

static void render_settings_modals(const struct player_status *st, int kind, float anim)
{
    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    if (kind == 4) {
        gfx_set_text_shadow(false);
        int mw = 420, mh = 156;
        int mx = (UI_W - mw) / 2, my = (UI_H - mh) / 2 + y_off;
        gfx_fill_round_rect(mx, my, mw, mh, 34, COL_MODAL_BG);
        gfx_draw_text(mx + 24, my + 22, TR_ID(STR_BRIGHTNESS), 24.0f, UI_FONT_SEMIBOLD, COL_TEXT);

        char vbuf[24];
        snprintf(vbuf, sizeof(vbuf), "%d%%", g_brightness);
        int vw = gfx_text_width(vbuf, 24.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text(mx + mw - 24 - vw, my + 22, vbuf, 24.0f, UI_FONT_SEMIBOLD, COL_ACCENT);

        gfx_draw_figma_slider(mx + 24, my + 74, mw - 48, 60, g_slider_anim_ratio, false, false);
    }

    if (kind == 5) {
        gfx_set_text_shadow(false);
        int n = dd_option_count(g_dd_kind);
        int vis = (n > 4) ? 4 : n;
        int row_h = 46, gap = 6;
        int mw = 360, mh = 72 + vis * (row_h + gap) + 12;
        int mx = (UI_W - mw) / 2, my = (UI_H - mh) / 2 + y_off;

        gfx_fill_round_rect(mx, my, mw, mh, 30, COL_MODAL_BG);

        const char *title = TR_ID(STR_REPEAT);
        if (g_dd_kind == DD_LANG) title = TR_ID(STR_LANGUAGE);
        else if (g_dd_kind == DD_SOURCE) title = TR_ID(STR_MUSIC_SOURCE);
        else if (g_dd_kind == DD_TIMEOUT) title = TR_ID(STR_SCREEN_TIMEOUT);
        else if (g_dd_kind == DD_VOL_STEP) title = TR_ID(STR_VOLUME_STEP);
        else if (g_dd_kind == DD_SEEK_STEP) title = TR_ID(STR_SEEK_STEP);
        gfx_draw_text_ellipsize(mx + 22, my + 18, mw - 44, title, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);

        int cur = dd_current_index(g_dd_kind, st);
        int scroll = 0;
        if (g_dd_sel >= vis) scroll = g_dd_sel - vis + 1;
        if (scroll > n - vis) scroll = n - vis;
        if (scroll < 0) scroll = 0;

        for (int i = 0; i < vis; i++) {
            int oi = scroll + i;
            int ry = my + 58 + i * (row_h + gap);
            bool sel = (oi == g_dd_sel);
            gfx_fill_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2,
                                sel ? COL_SEL_BG : COL_MODAL_HI);
            if (sel) gfx_stroke_round_rect(mx + 16, ry, mw - 32, row_h, row_h / 2, 2, COL_BORDER_HI);
            char lbl[48];
            dd_format_option(g_dd_kind, oi, lbl, sizeof(lbl));
            gfx_draw_text_ellipsize(mx + 34, ry + 11, mw - 92, lbl,
                                    21.5f, UI_FONT_SEMIBOLD, sel ? COL_SEL_TEXT : COL_TEXT);
            if (oi == cur) {
                gfx_draw_icon("check", mx + mw - 50, ry + 13, 20,
                              sel ? COL_SEL_TEXT : COL_ACCENT);
            }
        }
    }
}

static void render_context_menu(const struct player_status *st, float anim)
{
    if (g_ctx_track_idx < 0 || g_ctx_track_idx >= g_db.track_count) return;
    const struct ipod_track *tr = &g_db.tracks[g_ctx_track_idx];
    bool is_fav = is_track_fav(g_ctx_track_idx);
    int n_items = ctx_item_count();

    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int mw = 432, mh = 344;
    int rh = 44, gap = 4, visible = 6;
    int step = rh + gap;
    int mx = (UI_W - mw) / 2, my = (UI_H - mh) / 2 + y_off;
    gfx_reset_clip();
    gfx_set_text_shadow(false);
    gfx_fill_round_rect(mx, my, mw, mh, 34, COL_MODAL_BG);

    gfx_draw_text_ellipsize(mx + 22, my + 12, mw - 44, tr->title, 25.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    if (g_ctx_sel < g_ctx_scroll) g_ctx_scroll = g_ctx_sel;
    if (g_ctx_sel >= g_ctx_scroll + visible) g_ctx_scroll = g_ctx_sel - visible + 1;
    if (g_ctx_scroll < 0) g_ctx_scroll = 0;
    int max_sc = n_items - visible;
    if (max_sc < 0) max_sc = 0;
    if (g_ctx_scroll > max_sc) g_ctx_scroll = max_sc;

    char shuf_en[32], shuf_ko[32], rep_en[32], rep_ko[32];
    bool shuf = st ? st->shuffle : false;
    enum repeat_mode rep = st ? st->repeat : REPEAT_ALL;
    snprintf(shuf_en, sizeof(shuf_en), "Shuffle: %s", shuf ? "ON" : "OFF");
    snprintf(shuf_ko, sizeof(shuf_ko), "%s: %s", STR_CTX_SHUFFLE_KO, shuf ? STR_CTX_ON_KO : STR_CTX_OFF_KO);
    const char *rn_en = (rep == REPEAT_OFF) ? "Off" : (rep == REPEAT_ONE) ? "One" : "All";
    const char *rn_ko = (rep == REPEAT_OFF) ? STR_CTX_REPEAT_OFF_KO : (rep == REPEAT_ONE) ? STR_CTX_REPEAT_ONE_KO : STR_CTX_REPEAT_ALL_KO;
    snprintf(rep_en, sizeof(rep_en), "Repeat: %s", rn_en);
    snprintf(rep_ko, sizeof(rep_ko), "%s: %s", STR_CTX_REPEAT_KO, rn_ko);

    char rate_en[32], rate_ko[32];
    int cur_stars = (tr->rating + 10) / 20;
    if (cur_stars < 0) cur_stars = 0;
    if (cur_stars > 5) cur_stars = 5;
    if (cur_stars > 0) {
        snprintf(rate_en, sizeof(rate_en), "Rating: %d / 5", cur_stars);
        snprintf(rate_ko, sizeof(rate_ko), "별점: %d / 5", cur_stars);
    } else {
        snprintf(rate_en, sizeof(rate_en), "Rating: None");
        snprintf(rate_ko, sizeof(rate_ko), "별점: 없음");
    }

    char lyr_en[32], lyr_ko[32], ab_en[40], ab_ko[48];
    snprintf(lyr_en, sizeof(lyr_en), "Lyrics: %s", g_show_lyrics ? "ON" : "OFF");
    snprintf(lyr_ko, sizeof(lyr_ko), "가사: %s", g_show_lyrics ? STR_CTX_ON_KO : STR_CTX_OFF_KO);
    int ab_st = st ? st->ab_state : 0;
    if (ab_st == 0) {
        snprintf(ab_en, sizeof(ab_en), "A-B Loop: Set A");
        snprintf(ab_ko, sizeof(ab_ko), "구간 반복: A 지정");
    } else if (ab_st == 1) {
        snprintf(ab_en, sizeof(ab_en), "A-B Loop: Set B");
        snprintf(ab_ko, sizeof(ab_ko), "구간 반복: B 지정");
    } else {
        snprintf(ab_en, sizeof(ab_en), "A-B Loop: Clear");
        snprintf(ab_ko, sizeof(ab_ko), "구간 반복: 해제");
    }

    const char *labels_en[10] = {
        "Play Next", "Add to Queue", "View Queue", "Add to Playlist...",
        rate_en, "Go to Album", shuf_en, rep_en, lyr_en, ab_en
    };
    const char *labels_ko[10] = {
        STR_CTX_PLAY_NEXT_KO, STR_CTX_ADD_QUEUE_KO, STR_CTX_VIEW_QUEUE_KO, STR_CTX_ADD_PL_KO,
        rate_ko, STR_CTX_GOTO_ALBUM_KO, shuf_ko, rep_ko, lyr_ko, ab_ko
    };
    const char *icons[10] = {
        "skip-forward", "list-plus", "list-ordered", "list-music", "heart", "disc-3",
        "shuffle", (rep == REPEAT_ONE) ? "repeat-1" : "repeat", "file-text", "repeat"
    };
    const char *q_en[6] = {
        "Remove from Queue", "Move Up", "Move Down", "Play Now",
        rate_en, "Clear Queue"
    };
    const char *q_ko[6] = {
        STR_CTX_REM_QUEUE_KO, STR_CTX_MOVE_UP_KO, STR_CTX_MOVE_DOWN_KO, STR_CTX_PLAY_NOW_KO,
        rate_ko, STR_CTX_CLEAR_QUEUE_KO
    };
    const char *q_icons[6] = {
        "trash-2", "arrow-up", "arrow-down", "play", "heart", "x"
    };
    const char **use_en = g_ctx_from_queue ? q_en : labels_en;
    const char **use_ko = g_ctx_from_queue ? q_ko : labels_ko;
    const char **use_ic = g_ctx_from_queue ? q_icons : icons;

    int ry = my + 48;
    int list_h = visible * step - gap;
    int rw = (n_items > visible) ? (mw - 34) : (mw - 28);
    gfx_set_clip_y(ry, ry + list_h);
    for (int i = 0; i < n_items; i++) {
        int y = ry + (int)roundf(((float)i - g_ctx_scroll_anim) * (float)step);
        if (y + rh <= ry || y >= ry + list_h) continue;
        bool sel = (i == g_ctx_sel);
        gfx_fill_round_rect(mx + 14, y, rw, rh, sel ? rh / 2 : 18, sel ? COL_SEL_BG : COL_MODAL_HI);
        if (sel) gfx_stroke_round_rect(mx + 14, y, rw, rh, rh / 2, 2, COL_BORDER_HI);
        uint32_t fg = sel ? COL_SEL_TEXT : COL_TEXT;
        gfx_draw_icon(use_ic[i], mx + 26, y + 9, 26, fg);
        gfx_draw_text_ellipsize(mx + 60, y + 9, rw - 46, TR(use_en[i], use_ko[i]),
                                24.0f, UI_FONT_SEMIBOLD, fg);
    }
    gfx_reset_clip();
    if (n_items > visible)
        gfx_draw_scrollbar(mx + mw - 14, ry, list_h, g_ctx_scroll_anim, visible, n_items);
}

static void render_toast(void)
{
    uint64_t now = now_ms();
    if (!g_toast[0] || now >= g_toast_until_ms) return;
    gfx_reset_clip();
    gfx_set_text_shadow(false);

    uint64_t el = now - g_toast_start_ms;
    uint64_t total = (uint64_t)g_toast_dur_ms;
    float t = 1.0f;
    if (el < 180ULL) t = (float)el / 180.0f;
    else if (total > 180ULL && el > total - 180ULL) t = (float)(total - el) / 180.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);

    int tw = gfx_text_width(g_toast, 23.0f, UI_FONT_SEMIBOLD);
    int pw = tw + 44;
    if (pw > UI_W - 24) pw = UI_W - 24;
    int px = (UI_W - pw) / 2;
    int slide = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 32.0f);
    int py = UI_H - 60 + slide;
    uint32_t bg = (COL_MODAL_BG & 0x00FFFFFFU) | ((uint32_t)roundf(ease * 245.0f) << 24);
    uint32_t fg = (COL_TEXT & 0x00FFFFFFU) | ((uint32_t)roundf(ease * 255.0f) << 24);
    gfx_fill_round_rect(px, py, pw, 48, 24, bg);
    gfx_draw_text_ellipsize(px + 22, py + 11, pw - 44, g_toast, 23.0f, UI_FONT_SEMIBOLD, fg);
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t k = 0;
        while (k < nlen && p[k]) {
            char a = p[k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            k++;
        }
        if (k == nlen) return true;
    }
    return false;
}

static void execute_search_query(void)
{
    hime_commit(&g_search_ime, g_search_buf);
    g_search_len = (int)strlen(g_search_buf);
    if (g_search_len == 0) {
        show_toast(TR_ID(STR_TYPE_A_SEARCH_TERM), 1100);
        return;
    }
    snprintf(g_filter_title, sizeof(g_filter_title), "%s: %s", TR_ID(STR_SEARCH), g_search_buf);
    reset_filter_list();
    for (int i = 0; i < g_db.track_count; i++) {
        if (ci_contains(g_db.tracks[i].title, g_search_buf) ||
            ci_contains(g_db.tracks[i].artist, g_search_buf) ||
            ci_contains(g_db.tracks[i].album, g_search_buf)) {
            push_filter_index(i);
        }
    }
    if (g_filter_count == 0) {
        show_toast(TR_ID(STR_NO_MATCHES_FOUND), 1200);
        return;
    }
    push_screen(SCR_FILTERED_SONGS);
}

static void meui_osk_draw_key(int x, int y, int w, int h, bool sel,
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

static int meui_search_row_len(int row)
{
    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    int n = 0;
    if (row == 0 || row == 1) {
        inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, row, &n);
        return n;
    }
    if (row == 2) {
        inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, 2, &n);
        return n + 2;
    }
    return (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1) ? 6 : 5;
}

static void meui_draw_wrapped_text(int tx, int y0, int line0_w, int full_w,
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
        char lbuf[128];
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

static void render_search_screen(const struct player_status *st, int ox)
{
    gfx_set_text_shadow(false);
    gfx_fill_rect(0, 0, UI_W, UI_H, COL_BG);

    /* Compute status pill bounds first so line 0 wraps before it */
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
    int px = UI_W - 8 - pill_w + ox;
    (void)st;

    meui_draw_wrapped_text(24 + ox, 20, (UI_W - 8 - pill_w) - 38, UI_W - 48,
                           g_search_buf, g_search_len, g_search_cursor,
                           TR("Search...", "검색..."));

    /* Draw status pill on top */
    gfx_fill_round_rect(px, 6, pill_w, 48, 24, COL_SURFACE);
    gfx_draw_battery_icon(px + 14, 14, inni_battery_percent(), inni_battery_is_charging(), 0);
    gfx_draw_text(px + 82, 17, clk, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    /* Bottom sheet (borderless, topLeft/topRight radius 30) */
    float ease = 1.0f - (1.0f - g_search_anim) * (1.0f - g_search_anim) * (1.0f - g_search_anim);
    int y_slide = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 232.0f);
    int sy = 128 + y_slide;
    gfx_fill_round_rect_corners(ox, sy, UI_W, 232, 30, 30, 0, 0, COL_SURFACE);

    struct inni_kbd_config kcfg;
    inni_kbd_get(&kcfg);
    bool has_globe = (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);

    int kw = 39, gap = 6, kh = 42;
    int n0 = 0;
    const char *const *r0 = inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, 0, &n0);
    int x0 = ox + (UI_W - (n0 * kw + (n0 - 1) * gap)) / 2;
    int y0 = sy + 16;
    for (int c = 0; c < n0; c++)
        meui_osk_draw_key(x0 + c * (kw + gap), y0, kw, kh, (g_search_row == 0 && g_search_col == c), r0[c], NULL, COL_TEXT);

    int n1 = 0;
    const char *const *r1 = inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, 1, &n1);
    int x1 = ox + (UI_W - (n1 * kw + (n1 - 1) * gap)) / 2;
    int y1 = y0 + kh + 10;
    for (int c = 0; c < n1; c++)
        meui_osk_draw_key(x1 + c * (kw + gap), y1, kw, kh, (g_search_row == 1 && g_search_col == c), r1[c], NULL, COL_TEXT);

    int n2 = 0;
    const char *const *r2 = inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, 2, &n2);
    int x2 = x0;
    int y2 = y1 + kh + 10;
    /* Shift key ALWAYS keeps the Shift icon */
    {
        bool sh_sel = (g_search_row == 2 && g_search_col == 0);
        uint32_t sh_bg = sh_sel ? COL_SEL_BG : (g_search_shift > 0 ? COL_ACCENT : COL_KEY_BG);
        gfx_fill_round_rect(x2, y2, 50, kh, 10, sh_bg);
        if (sh_sel) gfx_stroke_round_rect(x2, y2, 50, kh, 10, 3, COL_BORDER_HI);
        uint32_t sh_fg = sh_sel ? COL_SEL_TEXT : (g_search_shift > 0 ? COL_ACCENT_TEXT : COL_TEXT);
        bool locked = (g_search_page == 0 && g_search_shift == 2);
        gfx_draw_icon("arrow-big-up", x2 + (50 - 20) / 2, y2 + (locked ? 7 : 11), 20, sh_fg);
        if (locked)
            gfx_fill_rect(x2 + 17, y2 + 31, 16, 2, sh_fg);
    }
    int r2_mid_w = n2 * kw + (n2 - 1) * gap;
    int cx = ox + (UI_W - r2_mid_w) / 2;
    for (int c = 0; c < n2; c++) {
        meui_osk_draw_key(cx, y2, kw, kh, (g_search_row == 2 && g_search_col == c + 1), r2[c], NULL, COL_TEXT);
        cx += kw + gap;
    }
    meui_osk_draw_key(x0 + (n0 * kw + (n0 - 1) * gap) - 50, y2, 50, kh, (g_search_row == 2 && g_search_col == n2 + 1), NULL, "delete", COL_TEXT);

    int y3 = y2 + kh + 10;
    int x3 = ox + 20;
    const char *mode_lbl = (g_search_page == 1) ? inni_kbd_lang_short(g_search_lang) : "123";
    if (has_globe) {
        int r3_w[6]          = { 42, 50, 30, 30, 177, 81 };
        const char *r3_ic[6] = { "globe", NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[6] = { NULL, mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 6; c++) {
            meui_osk_draw_key(x3, y3, r3_w[c], kh, (g_search_row == 3 && g_search_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    } else {
        int r3_w[5]          = { 50, 30, 30, 225, 81 };
        const char *r3_ic[5] = { NULL, "chevron-left", "chevron-right", NULL, "corner-down-left" };
        const char *r3_lb[5] = { mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 5; c++) {
            meui_osk_draw_key(x3, y3, r3_w[c], kh, (g_search_row == 3 && g_search_col == c), r3_lb[c], r3_ic[c], COL_TEXT);
            x3 += r3_w[c] + gap;
        }
    }
}

static void open_playlist_picker(int track_idx)
{
    g_pl_pick_track_idx = track_idx;
    g_pl_pick_sel = 0;
    g_pl_pick_scroll = 0;
    g_pl_pick_count = 0;

    bool has_fav = false;
    DIR *d = opendir("/mnt/sdcard/Playlists");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && g_pl_pick_count < PL_PICK_MAX - 1) {
            if (de->d_name[0] == '.') continue;
            size_t nl = strlen(de->d_name);
            bool is_m3u = (nl >= 4 && strcasecmp(de->d_name + nl - 4, ".m3u") == 0);
            bool is_m3u8 = (nl >= 5 && strcasecmp(de->d_name + nl - 5, ".m3u8") == 0);
            if (!is_m3u && !is_m3u8) continue;
            snprintf(g_pl_pick_paths[g_pl_pick_count], sizeof(g_pl_pick_paths[0]),
                     "/mnt/sdcard/Playlists/%s", de->d_name);
            snprintf(g_pl_pick_names[g_pl_pick_count], sizeof(g_pl_pick_names[0]), "%s", de->d_name);
            char *dot = strrchr(g_pl_pick_names[g_pl_pick_count], '.');
            if (dot) *dot = '\0';
            if (strcasecmp(de->d_name, "MeUI_Favorites.m3u") == 0) has_fav = true;
            g_pl_pick_count++;
        }
        closedir(d);
    }
    if (!has_fav && g_pl_pick_count < PL_PICK_MAX) {
        snprintf(g_pl_pick_names[g_pl_pick_count], sizeof(g_pl_pick_names[0]), "MeUI_Favorites");
        snprintf(g_pl_pick_paths[g_pl_pick_count], sizeof(g_pl_pick_paths[0]),
                 "/mnt/sdcard/Playlists/MeUI_Favorites.m3u");
        g_pl_pick_count++;
    }
    g_pl_pick_open = (g_pl_pick_count > 0);
}

static void render_playlist_picker(float anim)
{
    if (g_pl_pick_count <= 0) return;
    float ease = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);
    int y_off = inni_a11y_reduce_motion() ? 0 : (int)roundf((1.0f - ease) * 28.0f);
    int mw = 420, mh = 304;
    int mx = (UI_W - mw) / 2, my = (UI_H - mh) / 2 + y_off;
    gfx_reset_clip();
    gfx_set_text_shadow(false);
    gfx_fill_round_rect(mx, my, mw, mh, 34, COL_MODAL_BG);
    gfx_draw_text_ellipsize(mx + 22, my + 12, mw - 44,
                            TR_ID(STR_ADD_TO_PLAYLIST), 25.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int visible = 5, rh = 44, gap = 4;
    int step = rh + gap;
    if (g_pl_pick_sel < g_pl_pick_scroll) g_pl_pick_scroll = g_pl_pick_sel;
    if (g_pl_pick_sel >= g_pl_pick_scroll + visible) g_pl_pick_scroll = g_pl_pick_sel - visible + 1;
    if (g_pl_pick_scroll < 0) g_pl_pick_scroll = 0;

    int ry = my + 48;
    int list_h = visible * step - gap;
    int rw = (g_pl_pick_count > visible) ? (mw - 34) : (mw - 28);
    gfx_set_clip_y(ry, ry + list_h);
    for (int i = g_pl_pick_scroll; i < g_pl_pick_count && i < g_pl_pick_scroll + visible; i++) {
        int y = ry + (i - g_pl_pick_scroll) * step;
        bool sel = (i == g_pl_pick_sel);
        gfx_fill_round_rect(mx + 14, y, rw, rh, sel ? rh / 2 : 18, sel ? COL_SEL_BG : COL_MODAL_HI);
        if (sel) gfx_stroke_round_rect(mx + 14, y, rw, rh, rh / 2, 2, COL_BORDER_HI);
        uint32_t fg = sel ? COL_SEL_TEXT : COL_TEXT;
        gfx_draw_icon("list-music", mx + 26, y + 9, 26, fg);
        gfx_draw_text_ellipsize(mx + 60, y + 9, rw - 46, g_pl_pick_names[i], 23.0f, UI_FONT_SEMIBOLD, fg);
    }
    gfx_reset_clip();
    if (g_pl_pick_count > visible)
        gfx_draw_scrollbar(mx + mw - 14, ry, list_h, (float)g_pl_pick_scroll, visible, g_pl_pick_count);
}

static void execute_playlist_pick(void)
{
    int ti = g_pl_pick_track_idx;
    int sel = g_pl_pick_sel;
    g_pl_pick_open = false;
    if (ti < 0 || ti >= g_db.track_count || sel < 0 || sel >= g_pl_pick_count) return;
    mkdir("/mnt/sdcard/Playlists", 0777);
    FILE *f = fopen(g_pl_pick_paths[sel], "a");
    if (f) {
        fprintf(f, "%s\n", g_db.tracks[ti].fs_path);
        fclose(f);
        char msg[128];
        snprintf(msg, sizeof(msg), "%s %s", TR_ID(STR_ADDED_TO), g_pl_pick_names[sel]);
        show_toast(msg, 1300);
    } else {
        show_toast(TR_ID(STR_FAILED_TO_SAVE_PLAYLIST), 1300);
    }
}

static void render_photos_grid(const struct player_status *st, int ox)
{
    int cur_alb = photos_current_album();
    const char *hdr = (cur_alb >= 0) ? photos_album_name(cur_alb) : TR("All Photos", "모든 사진");
    draw_header(hdr && hdr[0] ? hdr : TR_ID(STR_PHOTOS), "images", st);
    int total = photos_count();
    if (total == 0) {
        gfx_fill_round_rect(24 + ox, 110, UI_W - 48, 120, 34, COL_SURFACE);
        const char *msg = TR_ID(STR_NO_PHOTOS_IN_PHOTOS);
        int mw = gfx_text_width(msg, 23.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2 + ox, 154, msg, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
        return;
    }

    int cols = 3, visible_rows = 2;
    int total_rows = (total + cols - 1) / cols;
    int sel_row = g_list_sel / cols;
    if (sel_row < g_list_scroll) g_list_scroll = sel_row;
    if (sel_row >= g_list_scroll + visible_rows) g_list_scroll = sel_row - visible_rows + 1;
    if (g_list_scroll < 0) g_list_scroll = 0;

    int cw = 142, ch = 138, gap_x = 8, gap_y = 8;
    int top_y = 62, left_x = 12 + ox;
    int step_y = ch + gap_y;

    gfx_set_clip_y(60, UI_H - 4);
    int first_row = (int)floorf(g_list_scroll_anim) - 1;
    if (first_row < 0) first_row = 0;
    int first_idx = first_row * cols;
    int last_idx = (first_row + visible_rows + 3) * cols;
    if (last_idx > total) last_idx = total;
    uint64_t tnow = now_ms();
    for (int i = first_idx; i < last_idx; i++) {
        int r = i / cols;
        int c = i % cols;
        int x = left_x + c * (cw + gap_x);
        int y = top_y + (int)roundf(((float)r - g_list_scroll_anim) * (float)step_y);
        if (y + ch < 60 || y > UI_H) continue;
        bool sel = (i == g_list_sel);
        float t = item_pill_get(SCR_PHOTOS, i, sel, tnow);
        int cr = (int)roundf(24.0f + t * 10.0f);
        uint32_t bg = lerp_argb(COL_SURFACE, COL_SEL_BG, t);
        gfx_fill_round_rect(x, y, cw, ch, cr, bg);
        if (sel) gfx_stroke_round_rect(x, y, cw, ch, cr, 2, COL_BORDER_HI);

        const struct photo_bitmap *tb = photos_get_thumb(i);
        if (tb && tb->rgb565) {
            gfx_blit_rgb565_squircle(x + 5, y + 6, 132, 92, 18, tb->rgb565, tb->w, tb->h);
        } else {
            gfx_fill_round_rect(x + 5, y + 6, 132, 92, 18, COL_SURFACE_HI);
            gfx_draw_icon("images", x + 53, y + 34, 36, COL_TEXT_DIM);
        }
        const struct photo_item *pi = photos_get(i);
        uint32_t fg = sel ? COL_SEL_TEXT : COL_TEXT;
        gfx_draw_text_ellipsize(x + 8, y + 106, cw - 16, pi ? pi->name : "", 18.0f, UI_FONT_SEMIBOLD, fg);
    }
    gfx_reset_clip();
    gfx_draw_scrollbar(UI_W - 10, top_y, visible_rows * step_y - gap_y, g_list_scroll_anim, visible_rows, total_rows);
}

static void render_photo_view(void)
{
    gfx_reset_clip();
    const struct photo_bitmap *fbmp = photos_get_full(g_photo_idx);
    if (fbmp && fbmp->rgb565) {
        gfx_blit_rgb565_fit_zoom(fbmp->rgb565, fbmp->w, fbmp->h, g_photo_zoom);
    } else {
        gfx_clear(0xFF000000U);
        const char *msg = TR_ID(STR_CANNOT_LOAD_PHOTO);
        int mw = gfx_text_width(msg, 24.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2, 164, msg, 24.0f, UI_FONT_SEMIBOLD, 0xFFFFFFFFU);
    }
    if (now_ms() < g_photo_zoom_hud_ms) {
        char zbuf[24];
        snprintf(zbuf, sizeof(zbuf), "%.2fx", g_photo_zoom);
        int zw = gfx_text_width(zbuf, 20.0f, UI_FONT_SEMIBOLD) + 46;
        gfx_fill_round_rect(UI_W - zw - 12, 12, zw, 36, 18, 0xB018181BU);
        gfx_draw_icon(g_photo_zoom > 1.01f ? "zoom-in" : "zoom-out", UI_W - zw - 2, 20, 20, 0xFFFFFFFFU);
        gfx_draw_text(UI_W - zw + 24, 18, zbuf, 20.0f, UI_FONT_SEMIBOLD, 0xFFFFFFFFU);
    }
    if (g_photo_slideshow) {
        gfx_fill_round_rect(12, 12, 36, 36, 18, 0xB018181BU);
        gfx_draw_icon("play", 20, 20, 20, 0xFF69E484U);
    }
}

static uint64_t g_video_hud_until_ms = 0;
static uint16_t g_video_fb[480 * 360];

static void render_video_play(const struct player_status *st)
{
    gfx_reset_clip();
    if (video_player_copy_frame(g_video_fb)) {
        gfx_blit_rgb565_fit_zoom(g_video_fb, 480, 360, 1.0f);
    } else {
        gfx_clear(0xFF000000U);
    }

    struct video_playback_status vs;
    video_player_get_status(&vs);
    uint64_t tnow = now_ms();
    bool show_vol = (tnow < g_vol_hud_until_ms);
    bool show_hud = (!vs.playing || tnow < g_video_hud_until_ms || show_vol);
    if (!show_hud)
        return;

    /* Top translucent title bar */
    gfx_fill_round_rect(12, 10, UI_W - 24, 44, 18, 0xB8141418U);
    gfx_draw_icon(vs.playing ? "play" : "pause", 24, 21, 22, vs.playing ? 0xFF69E484U : 0xFFF5B74EU);
    char hdr[160];
    if (vs.height > 0)
        snprintf(hdr, sizeof(hdr), "%s  (%dp)", vs.title, vs.height);
    else
        snprintf(hdr, sizeof(hdr), "%s", vs.title);
    gfx_draw_text_ellipsize(54, 19, UI_W - 80, hdr, 21.0f, UI_FONT_SEMIBOLD, 0xFFFFFFFFU);

    /* Bottom translucent progress / volume bar */
    gfx_fill_round_rect(12, UI_H - 64, UI_W - 24, 54, 18, 0xB8141418U);
    int bx = 28, by = UI_H - 50, bw = UI_W - 56, bh = 12;
    if (show_vol && st) {
        gfx_fill_round_rect(bx, by, bw, bh, 6, 0xFF3A3A44U);
        int vw = (bw * st->volume_pct) / 100;
        uint32_t vcol = (st->volume_pct > SAFE_VOL_LIMIT) ? COL_DANGER : COL_SUCCESS;
        if (vw > 0) gfx_fill_round_rect(bx, by, vw < 12 ? 12 : vw, bh, 6, vcol);
        char vstr[32];
        snprintf(vstr, sizeof(vstr), "%s %d%%", TR_ID(STR_VOLUME), st->volume_pct);
        gfx_draw_text(bx, by + 18, vstr, 18.5f, UI_FONT_SEMIBOLD, 0xFFFFFFFFU);
    } else {
        gfx_fill_round_rect(bx, by, bw, bh, 6, 0xFF3A3A44U);
        int fill_w = (vs.dur_ms > 0) ? (int)((vs.pos_ms * (int64_t)bw) / vs.dur_ms) : 0;
        if (fill_w < 0) fill_w = 0;
        if (fill_w > bw) fill_w = bw;
        if (fill_w > 0) gfx_fill_round_rect(bx, by, fill_w < 12 ? 12 : fill_w, bh, 6, COL_ACCENT);
        char t_cur[16], t_dur[16];
        format_mmss((uint32_t)(vs.pos_ms > 0 ? vs.pos_ms : 0), t_cur, sizeof(t_cur));
        format_mmss((uint32_t)(vs.dur_ms > 0 ? vs.dur_ms : 0), t_dur, sizeof(t_dur));
        gfx_draw_text(bx, by + 18, t_cur, 18.5f, UI_FONT_SEMIBOLD, 0xFFFFFFFFU);
        int dw = gfx_text_width(t_dur, 18.5f, UI_FONT_SEMIBOLD);
        gfx_draw_text(bx + bw - dw, by + 18, t_dur, 18.5f, UI_FONT_SEMIBOLD, 0xFFD0D0D8U);
    }
}

static void render_fm_radio(const struct player_status *st, int ox)
{
    (void)st;
    gfx_set_text_shadow(false);
    draw_header(TR_ID(STR_FM_RADIO), "radio", st);

    /* Large frequency readout directly on normal menu background (no card, no border) */
    char freq_str[32];
    snprintf(freq_str, sizeof(freq_str), "%d.%d MHz",
             g_fm_freq_hz / 1000000, (g_fm_freq_hz / 100000) % 10);
    int fw = gfx_text_width(freq_str, 52.0f, UI_FONT_SEMIBOLD);
    gfx_draw_text((UI_W - fw) / 2 + ox, 112, freq_str, 52.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    if (g_fm_muted) {
        const char *ms = TR_ID(STR_FM_MUTED);
        int mw = gfx_text_width(ms, 20.0f, UI_FONT_SEMIBOLD);
        gfx_draw_text((UI_W - mw) / 2 + ox, 178, ms, 20.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
    }

    /* Clean FM tuning scale (87.5 .. 108.0 MHz) */
    int bx = 36 + ox, by = 228, bw = UI_W - 72, bh = 10;
    gfx_fill_round_rect(bx, by, bw, bh, 5, COL_SURFACE_HI);
    float norm = (float)(g_fm_freq_hz - 87500000) / (float)(108000000 - 87500000);
    if (norm < 0.0f) norm = 0.0f;
    if (norm > 1.0f) norm = 1.0f;
    int fill_w = (int)roundf(norm * (float)bw);
    if (fill_w > 4)
        gfx_fill_round_rect(bx, by, fill_w, bh, 5, COL_ACCENT);
    int kx = bx + fill_w - 7;
    if (kx < bx) kx = bx;
    if (kx > bx + bw - 14) kx = bx + bw - 14;
    gfx_fill_round_rect(kx, by - 5, 14, 20, 7, COL_TEXT);

    gfx_draw_text(bx, by + 22, "87.5", 16.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
    int w108 = gfx_text_width("108.0", 16.0f, UI_FONT_REGULAR);
    gfx_draw_text(bx + bw - w108, by + 22, "108.0", 16.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
}

static void render_voice_rec(const struct player_status *st, int ox)
{
    gfx_set_text_shadow(false);
    draw_header(TR_ID(STR_VOICE_RECORDER), "mic", st);

    /* Elapsed recording timer directly on normal menu background (no card, no border, no Ready/hint) */
    uint32_t sec = g_vrec_bytes / 192000U;
    char tstr[32];
    snprintf(tstr, sizeof(tstr), "%02u:%02u", sec / 60U, sec % 60U);
    int tw = gfx_text_width(tstr, 54.0f, UI_FONT_SEMIBOLD);
    int tx = (UI_W - tw) / 2 + ox;
    if (g_vrec_active && !g_vrec_paused) {
        gfx_fill_round_rect(tx - 26, 128, 14, 14, 7, COL_DANGER);
    }
    gfx_draw_text(tx, 108, tstr, 54.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    /* Live VU audio level meter */
    int bx = 36 + ox, by = 208, bw = UI_W - 72, bh = 14;
    gfx_fill_round_rect(bx, by, bw, bh, 7, COL_SURFACE_HI);
    float lvl = g_vrec_active ? g_vrec_level : 0.0f;
    if (lvl < 0.0f) lvl = 0.0f;
    if (lvl > 1.0f) lvl = 1.0f;
    int fill_w = (int)roundf(lvl * (float)bw);
    if (fill_w > 6) {
        uint32_t mcol = (lvl > 0.85f) ? COL_DANGER : ((lvl > 0.55f) ? COL_ACCENT : COL_SUCCESS);
        gfx_fill_round_rect(bx, by, fill_w, bh, 7, mcol);
    }

    if (g_vrec_last_name[0]) {
        int nw = gfx_text_width(g_vrec_last_name, 16.0f, UI_FONT_REGULAR);
        int nx = (UI_W - nw) / 2 + ox;
        if (nx < 20 + ox) nx = 20 + ox;
        gfx_draw_text_ellipsize(nx, 242, UI_W - 40, g_vrec_last_name, 16.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
    }
}

static void render_current_frame(const struct player_status *st)
{
    gfx_refresh_a11y_palette();
    gfx_marquee_begin_frame();
    if (g_screen == SCR_VIDEO_PLAY && !g_usb_active) {
        render_video_play(st);
        render_toast();
        gfx_present();
        return;
    }
    if (g_screen == SCR_PHOTO_VIEW && !g_usb_active) {
        render_photo_view();
        render_toast();
        gfx_present();
        return;
    }
    gfx_draw_wallpaper(g_bg_blur_anim);
    if (g_usb_active) {
        render_usb_screen();
    } else {
        int ox = (int)roundf(g_trans_x);
        if (g_screen == SCR_HOME) render_home(st, ox);
        else if (g_screen == SCR_COVERFLOW) render_coverflow(st, ox);
        else if (g_screen == SCR_PHOTOS) render_photos_grid(st, ox);
        else if (g_screen == SCR_NOW_PLAYING) render_now_playing(st, ox);
        else if (g_screen == SCR_FM_RADIO) render_fm_radio(st, ox);
        else if (g_screen == SCR_VOICE_REC) render_voice_rec(st, ox);
        else if (g_screen == SCR_BOOK_READ) {
            draw_header(g_book_cur_title, "book-open", st);
            int top_y = 62;
            int line_h = 26;
            int vis = (UI_H - top_y - 24) / line_h;
            if (vis < 1) vis = 1;
            if (g_book_scroll < 0) g_book_scroll = 0;
            if (g_book_scroll > g_book_line_count - vis && g_book_line_count > vis)
                g_book_scroll = g_book_line_count - vis;
            char lbuf[256];
            for (int r = 0; r < vis && (g_book_scroll + r) < g_book_line_count; r++) {
                int li = g_book_scroll + r;
                int len = g_book_line_lens[li];
                if (len > (int)sizeof(lbuf) - 1) len = (int)sizeof(lbuf) - 1;
                memcpy(lbuf, g_book_lines[li], (size_t)len);
                lbuf[len] = '\0';
                gfx_draw_text(16 + ox, top_y + r * line_h, lbuf, 19.0f, UI_FONT_REGULAR, COL_TEXT);
            }
            if (g_book_line_count > 0) {
                char pstr[32];
                int pct = ((g_book_scroll + vis) * 100) / g_book_line_count;
                if (pct > 100) pct = 100;
                snprintf(pstr, sizeof(pstr), "%d%%", pct);
                int pw = gfx_text_width(pstr, 15.0f, UI_FONT_SEMIBOLD);
                gfx_draw_text(UI_W - 14 - pw + ox, UI_H - 22, pstr, 15.0f, UI_FONT_SEMIBOLD, COL_TEXT_DIM);
            }
            gfx_draw_scrollbar(UI_W - 12, top_y, vis * line_h, (float)g_book_scroll, vis, g_book_line_count);
        }
        else if (g_screen == SCR_SEARCH) render_search_screen(st, ox);
        else render_list_screen(st, ox);

        render_abc_badge();
        if (g_ctx_open) g_last_modal_kind = 1;
        else if (g_pl_pick_open) g_last_modal_kind = 2;
        else if (g_vol_warn_open) g_last_modal_kind = 3;
        else if (g_slider_open) g_last_modal_kind = 4;
        else if (g_dd_open) g_last_modal_kind = 5;
        if (g_modal_anim > 0.02f) {
            uint8_t dim_a = (uint8_t)roundf(g_modal_anim * 100.0f);
            gfx_fill_rect(0, 0, UI_W, UI_H, ((uint32_t)dim_a << 24));
            if (g_last_modal_kind == 1) render_context_menu(st, g_modal_anim);
            else if (g_last_modal_kind == 2) render_playlist_picker(g_modal_anim);
            else if (g_last_modal_kind == 3) render_vol_warn_modal(g_modal_anim);
            else if (g_last_modal_kind == 4 || g_last_modal_kind == 5) render_settings_modals(st, g_last_modal_kind, g_modal_anim);
        }
    }
    render_toast();
    gfx_present();
}

static void execute_context_action(const struct player_status *st)
{
    int ti = g_ctx_track_idx;
    bool from_q = g_ctx_from_queue;
    int qpos = g_ctx_queue_pos;
    g_ctx_open = false;
    if (ti < 0 || ti >= g_db.track_count) return;
    const struct ipod_track *tr = &g_db.tracks[ti];

    if (from_q) {
        if (g_ctx_sel == 0) {
            player_remove_queue_pos(qpos);
            int total = current_list_count();
            if (g_list_sel >= total) g_list_sel = total > 0 ? total - 1 : 0;
            show_toast(TR_ID(STR_REMOVED_FROM_QUEUE), 1200);
        } else if (g_ctx_sel == 1) {
            if (qpos > 0) {
                player_move_queue_pos(qpos, qpos - 1);
                g_list_sel = qpos - 1;
            }
        } else if (g_ctx_sel == 2) {
            if (st && qpos + 1 < st->queue_len) {
                player_move_queue_pos(qpos, qpos + 1);
                g_list_sel = qpos + 1;
            }
        } else if (g_ctx_sel == 3) {
            player_jump_queue_pos(qpos);
        } else if (g_ctx_sel == 4) {
            int cur_stars = (g_db.tracks[ti].rating + 10) / 20;
            int next_stars = (cur_stars + 1) % 6;
            g_db.tracks[ti].rating = (uint8_t)(next_stars * 20);
            inni_ipod_native_record_rating(tr->rb_path, next_stars * 2);
            char tmsg[32];
            if (next_stars > 0)
                snprintf(tmsg, sizeof(tmsg), TR("Rated %d / 5", "별점 %d / 5"), next_stars);
            else
                snprintf(tmsg, sizeof(tmsg), "%s", TR("Rating Cleared", "별점 삭제됨"));
            show_toast(tmsg, 1200);
        } else if (g_ctx_sel == 5) {
            player_stop();
            g_list_sel = 0;
            g_list_scroll = 0;
            g_list_scroll_anim = 0.0f;
            show_toast(TR_ID(STR_QUEUE_CLEARED), 1200);
        }
        return;
    }

    if (g_ctx_sel == 0) {
        player_play_next(ti);
        show_toast(TR_ID(STR_ADDED_TO_PLAY_NEXT), 1200);
    } else if (g_ctx_sel == 1) {
        player_add_to_queue(ti);
        show_toast(TR_ID(STR_ADDED_TO_QUEUE), 1200);
    } else if (g_ctx_sel == 2) {
        push_screen(SCR_QUEUE);
    } else if (g_ctx_sel == 3) {
        open_playlist_picker(ti);
    } else if (g_ctx_sel == 4) {
        int cur_stars = (g_db.tracks[ti].rating + 10) / 20;
        int next_stars = (cur_stars + 1) % 6;
        g_db.tracks[ti].rating = (uint8_t)(next_stars * 20);
        inni_ipod_native_record_rating(tr->rb_path, next_stars * 2);
        char tmsg[32];
        if (next_stars > 0)
            snprintf(tmsg, sizeof(tmsg), TR("Rated %d / 5", "별점 %d / 5"), next_stars);
        else
            snprintf(tmsg, sizeof(tmsg), "%s", TR("Rating Cleared", "별점 삭제됨"));
        show_toast(tmsg, 1200);
    } else if (g_ctx_sel == 5) {
        const char *alb = tr->album[0] ? tr->album : "Unknown Album";
        open_album_tracks(alb);
    } else if (g_ctx_sel == 6) {
        bool ns = st ? !st->shuffle : true;
        player_set_shuffle(ns);
        show_toast(ns ? TR_ID(STR_SHUFFLE_ON) : TR_ID(STR_SHUFFLE_OFF), 1200);
    } else if (g_ctx_sel == 7) {
        enum repeat_mode nr = (enum repeat_mode)(((st ? st->repeat : REPEAT_ALL) + 1) % 3);
        player_set_repeat(nr);
        show_toast(nr == REPEAT_OFF ? TR_ID(STR_REPEAT_OFF)
                 : (nr == REPEAT_ONE ? TR_ID(STR_REPEAT_ONE)
                                     : TR_ID(STR_REPEAT_ALL)), 1200);
    } else if (g_ctx_sel == 8) {
        g_show_lyrics = !g_show_lyrics;
        show_toast(g_show_lyrics ? TR("Lyrics ON", "가사 켜짐") : TR("Lyrics OFF", "가사 꺼짐"), 1200);
    } else if (g_ctx_sel == 9) {
        int prev_ab = st ? st->ab_state : 0;
        player_ab_toggle();
        if (prev_ab == 0)
            show_toast(TR("A Point Set", "A 지점 지정됨"), 1200);
        else if (prev_ab == 1)
            show_toast(TR("A-B Loop ON", "구간 반복 켜짐"), 1200);
        else
            show_toast(TR("A-B Loop Cleared", "구간 반복 해제됨"), 1200);
    }
}

/* =========================================================================
 * Input Handling
 * ========================================================================= */
static void start_shuffle_all(void)
{
    if (g_db.track_count <= 0) return;
    player_set_shuffle(true);
    play_all_tracks(rand() % g_db.track_count);
    save_resume_state();
    push_screen(SCR_NOW_PLAYING);
}

static void handle_short_select(const struct player_status *st)
{
    if (g_vol_warn_open) {
        g_vol_warn_open = false;
        if (g_vol_warn_sel == 1) {
            g_safe_vol_acked = true;
            player_adjust_volume(g_vol_warn_pending_delta > 0 ? g_vol_warn_pending_delta : g_vol_step);
            g_vol_hud_until_ms = now_ms() + 1500;
            save_resume_state();
        }
        return;
    }

    if (g_slider_open) { g_slider_open = false; save_meui_prefs(); return; }
    if (g_dd_open) { apply_dropdown_selection(); return; }
    if (g_pl_pick_open) { execute_playlist_pick(); return; }
    if (g_ctx_open) { execute_context_action(st); return; }

    if (g_screen == SCR_VIDEO_PLAY) {
        video_player_toggle_pause();
        g_video_hud_until_ms = now_ms() + 2500;
        return;
    }

    if (g_screen == SCR_NOW_PLAYING) {
        if (inni_bt_is_receiver_mode())
            return;
        if (st->has_track && st->track_idx >= 0) {
            g_ctx_track_idx = st->track_idx;
            g_ctx_sel = 0;
            g_ctx_scroll = 0;
            g_ctx_scroll_anim = 0.0f;
            g_ctx_from_np = true;
            g_ctx_from_queue = false;
            g_ctx_queue_pos = -1;
            g_ctx_open = true;
        }
        return;
    }

    if (g_screen == SCR_SEARCH) {
        struct inni_kbd_config kcfg;
        inni_kbd_get(&kcfg);
        bool has_globe = (inni_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);
        if (g_search_row == 0 || g_search_row == 1) {
            int n = 0;
            const char *const *rk = inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, g_search_row, &n);
            if (g_search_col >= 0 && g_search_col < n) {
                const char *s = rk[g_search_col];
                if (g_search_cursor == g_search_len) {
                    hime_input_key(&g_search_ime, s, g_search_buf, sizeof(g_search_buf));
                    g_search_len = (int)strlen(g_search_buf);
                    g_search_cursor = g_search_len;
                } else {
                    hime_commit(&g_search_ime, g_search_buf);
                    g_search_len = (int)strlen(g_search_buf);
                    int sl = (int)strlen(s);
                    if (g_search_len + sl < (int)sizeof(g_search_buf)) {
                        memmove(g_search_buf + g_search_cursor + sl, g_search_buf + g_search_cursor, (size_t)(g_search_len - g_search_cursor + 1));
                        memcpy(g_search_buf + g_search_cursor, s, (size_t)sl);
                        g_search_cursor += sl;
                        g_search_len += sl;
                    }
                }
                if (g_search_page == 0 && g_search_shift == 1) g_search_shift = 0;
            }
        } else if (g_search_row == 2) {
            int n = 0;
            const char *const *rk = inni_kbd_row_keys_lang(kcfg.layout, g_search_lang, g_search_page, g_search_shift, 2, &n);
            if (g_search_col == 0) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                if (g_search_cursor > g_search_len) g_search_cursor = g_search_len;
                if (g_search_page == 1)
                    g_search_shift = g_search_shift ? 0 : 1;
                else
                    g_search_shift = (g_search_shift + 1) % 3;
            } else if (g_search_col == n + 1) {
                if (g_search_cursor == g_search_len) {
                    hime_backspace(&g_search_ime, g_search_buf);
                    g_search_len = (int)strlen(g_search_buf);
                    g_search_cursor = g_search_len;
                } else if (g_search_cursor > 0) {
                    hime_commit(&g_search_ime, g_search_buf);
                    g_search_len = (int)strlen(g_search_buf);
                    int prev = g_search_cursor - 1;
                    while (prev > 0 && ((unsigned char)g_search_buf[prev] & 0xC0) == 0x80) prev--;
                    memmove(g_search_buf + prev, g_search_buf + g_search_cursor, (size_t)(g_search_len - g_search_cursor + 1));
                    g_search_len -= (g_search_cursor - prev);
                    g_search_cursor = prev;
                }
            } else if (g_search_col >= 1 && g_search_col <= n) {
                const char *s = rk[g_search_col - 1];
                if (g_search_cursor == g_search_len) {
                    hime_input_key(&g_search_ime, s, g_search_buf, sizeof(g_search_buf));
                    g_search_len = (int)strlen(g_search_buf);
                    g_search_cursor = g_search_len;
                } else {
                    hime_commit(&g_search_ime, g_search_buf);
                    g_search_len = (int)strlen(g_search_buf);
                    int sl = (int)strlen(s);
                    if (g_search_len + sl < (int)sizeof(g_search_buf)) {
                        memmove(g_search_buf + g_search_cursor + sl, g_search_buf + g_search_cursor, (size_t)(g_search_len - g_search_cursor + 1));
                        memcpy(g_search_buf + g_search_cursor, s, (size_t)sl);
                        g_search_cursor += sl;
                        g_search_len += sl;
                    }
                }
                if (g_search_page == 0 && g_search_shift == 1) g_search_shift = 0;
            }
        } else if (g_search_row == 3) {
            int adj_col = has_globe ? g_search_col : (g_search_col + 1);
            if (adj_col == 0) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                g_search_cursor = g_search_len;
                g_search_lang = inni_kbd_next_enabled_lang(kcfg.enabled_langs_mask, g_search_lang);
                g_search_page = 0;
                g_search_shift = 0;
            } else if (adj_col == 1) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                g_search_page = g_search_page ? 0 : 1;
                g_search_shift = 0;
            } else if (adj_col == 2) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                if (g_search_cursor > 0) {
                    g_search_cursor--;
                    while (g_search_cursor > 0 && ((unsigned char)g_search_buf[g_search_cursor] & 0xC0) == 0x80)
                        g_search_cursor--;
                }
            } else if (adj_col == 3) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                if (g_search_cursor < g_search_len) {
                    g_search_cursor++;
                    while (g_search_cursor < g_search_len && ((unsigned char)g_search_buf[g_search_cursor] & 0xC0) == 0x80)
                        g_search_cursor++;
                }
            } else if (adj_col == 4) {
                hime_commit(&g_search_ime, g_search_buf);
                g_search_len = (int)strlen(g_search_buf);
                if (g_search_len < (int)sizeof(g_search_buf) - 1) {
                    memmove(g_search_buf + g_search_cursor + 1, g_search_buf + g_search_cursor, (size_t)(g_search_len - g_search_cursor + 1));
                    g_search_buf[g_search_cursor++] = ' ';
                    g_search_len++;
                }
            } else if (adj_col == 5) {
                execute_search_query();
            }
        }
        return;
    }

    if (g_screen == SCR_HOME) {
        if (g_home_sel == 0) push_screen(SCR_NOW_PLAYING);
        else if (g_home_sel == 1) push_screen(SCR_COVERFLOW);
        else if (g_home_sel == 2) push_screen(SCR_SONGS);
        else if (g_home_sel == 3) push_screen(SCR_ARTISTS);
        else if (g_home_sel == 4) push_screen(SCR_ALBUMS);
        else if (g_home_sel == 5) push_screen(SCR_PLAYLISTS);
        else if (g_home_sel == 6) push_screen(SCR_FAV_RATINGS);
        else if (g_home_sel == 7) {
            show_loading_fade_in(TR("Loading Photos...", "사진 불러오는 중..."), NULL);
            photos_scan();
            if (photos_album_count() > 0) {
                push_screen(SCR_PHOTO_ALBUMS);
            } else {
                photos_select_album(-1);
                push_screen(SCR_PHOTOS);
            }
        }
        else if (g_home_sel == 8) {
            show_loading_fade_in(TR("Loading Videos...", "동영상 불러오는 중..."), NULL);
            videos_scan();
            if (g_use_ipod_db) {
                push_screen(SCR_VIDEOS_MENU);
            } else {
                videos_set_category_filter(-1);
                push_screen(SCR_VIDEOS);
            }
        }
        else if (g_home_sel == 9) {
            struct inni_kbd_config kcfg;
            inni_kbd_get(&kcfg);
            g_search_len = 0; g_search_cursor = 0; g_search_buf[0] = '\0';
            g_search_lang = inni_kbd_first_enabled_lang(kcfg.enabled_langs_mask);
            g_search_page = 0;
            g_search_shift = 0;
            g_search_row = 0; g_search_col = 0;
            g_search_anim = inni_a11y_reduce_motion() ? 1.0f : 0.0f;
            hime_reset(&g_search_ime);
            push_screen(SCR_SEARCH);
        }
        else if (g_home_sel == 10) {
            if (inni_bt_is_receiver_mode()) inni_bt_set_receiver_mode(false);
            start_shuffle_all();
        }
        else if (g_home_sel == 11) {
            player_pause();
            inni_bt_set_enabled(true);
            inni_bt_set_receiver_mode(true);
            push_screen(SCR_NOW_PLAYING);
        }
        else if (g_home_sel == 12) {
            fm_enter();
            push_screen(SCR_FM_RADIO);
        }
        else if (g_home_sel == 13) {
            fm_exit();
            player_pause();
            push_screen(SCR_VOICE_REC);
        }
        else if (g_home_sel == 14) open_audiobooks();
        else if (g_home_sel == 15) {
            show_loading_fade_in(TR("Loading Books...", "전자책 불러오는 중..."), NULL);
            book_scan();
            push_screen(SCR_BOOKS);
        }
        else if (g_home_sel == 16) {
            show_loading_fade_in(TR("Loading Genres...", "장르 불러오는 중..."), NULL);
            genres_rebuild(&g_db);
            push_screen(SCR_GENRES);
        }
        else if (g_home_sel == 17) {
            show_loading_fade_in(TR("Loading Years...", "연도 불러오는 중..."), NULL);
            years_rebuild(&g_db);
            push_screen(SCR_YEARS);
        }
        else if (g_home_sel == 18) push_screen(SCR_SETTINGS);
        return;
    }

    if (g_screen == SCR_VOICE_REC) {
        if (g_vrec_active)
            vrec_stop(true);
        else
            vrec_start();
        return;
    }

    if (g_screen == SCR_FM_RADIO) {
        int found = inni_fm_seek(g_fm_freq_hz, true);
        if (found >= 87500000 && found <= 108000000) {
            g_fm_freq_hz = found;
        } else {
            g_fm_freq_hz += 100000;
            if (g_fm_freq_hz > 108000000) g_fm_freq_hz = 87500000;
            inni_fm_tune(g_fm_freq_hz);
        }
        g_fm_rssi = inni_fm_get_rssi();
        g_fm_stereo = inni_fm_is_stereo();
        return;
    }

    int total = current_list_count();
    if (total <= 0) return;

    if (g_screen == SCR_PHOTO_ALBUMS) {
        photos_select_album(g_list_sel == 0 ? -1 : (g_list_sel - 1));
        push_screen(SCR_PHOTOS);
    } else if (g_screen == SCR_VIDEOS_MENU) {
        if (g_list_sel == 0) videos_set_category_filter(VID_CAT_MOVIE);
        else if (g_list_sel == 1) videos_set_category_filter(VID_CAT_TVSHOW);
        else if (g_list_sel == 2) videos_set_category_filter(VID_CAT_MUSICVID);
        else videos_set_category_filter(-1);
        push_screen(SCR_VIDEOS);
    } else if (g_screen == SCR_PHOTOS) {
        g_photo_idx = g_list_sel;
        g_photo_zoom = 1.0f;
        g_photo_slideshow = false;
        push_screen(SCR_PHOTO_VIEW);
    } else if (g_screen == SCR_VIDEOS) {
        const struct video_item *vi = videos_get(g_list_sel);
        if (vi) {
            player_pause();
            player_wait_audio_closed(200);
            if (inni_bt_is_receiver_mode()) inni_bt_set_receiver_mode(false);
            if (video_player_open(vi, st ? st->volume_pct : 70)) {
                g_video_hud_until_ms = now_ms() + 2500;
                push_screen(SCR_VIDEO_PLAY);
            } else {
                show_toast(TR_ID(STR_CANNOT_PLAY_VIDEO), 1800);
            }
        }
    } else if (g_screen == SCR_COVERFLOW) {
        open_album_tracks(g_db.albums[cf_album_at(g_list_sel)].name);
    } else if (g_screen == SCR_ALBUMS) {
        open_album_tracks(g_db.albums[g_list_sel].name);
    } else if (g_screen == SCR_ARTIST_ALBUMS) {
        open_artist_album_tracks(g_artist_album_groups[g_list_sel].name);
    } else if (g_screen == SCR_SONGS) {
        if (inni_bt_is_receiver_mode()) inni_bt_set_receiver_mode(false);
        play_all_tracks(g_list_sel);
        save_resume_state();
        push_screen(SCR_NOW_PLAYING);
    } else if (g_screen == SCR_FILTERED_SONGS) {
        if (inni_bt_is_receiver_mode()) inni_bt_set_receiver_mode(false);
        int ti = g_filter_indices[g_list_sel];
        player_play_queue(g_filter_indices, g_filter_count, g_list_sel);
        if (ti >= 0 && ti < g_db.track_count &&
            ab_is_audiobook(g_db.tracks[ti].fs_path, g_db.tracks[ti].genre)) {
            uint32_t bm = ab_load_bookmark(g_db.tracks[ti].fs_path);
            if (bm > 2000) player_seek_delta_ms((int32_t)bm);
        }
        save_resume_state();
        push_screen(SCR_NOW_PLAYING);
    } else if (g_screen == SCR_BOOKS) {
        if (book_open(g_list_sel, 42))
            push_screen(SCR_BOOK_READ);
    } else if (g_screen == SCR_GENRES) {
        if (g_list_sel >= 0 && g_list_sel < g_genre_count) {
            if (build_filtered_album_list(1, g_genres[g_list_sel].name, 0))
                push_screen(SCR_ARTIST_ALBUMS);
        }
    } else if (g_screen == SCR_YEARS) {
        if (g_list_sel >= 0 && g_list_sel < g_year_count) {
            if (build_filtered_album_list(2, g_years[g_list_sel].label, g_years[g_list_sel].year))
                push_screen(SCR_ARTIST_ALBUMS);
        }
    } else if (g_screen == SCR_QUEUE) {
        if (inni_bt_is_receiver_mode()) inni_bt_set_receiver_mode(false);
        player_jump_queue_pos(g_list_sel);
        save_resume_state();
        push_screen(SCR_NOW_PLAYING);
    } else if (g_screen == SCR_ARTISTS) {
        const char *name = g_db.artists[g_list_sel].name;
        if (build_artist_album_list(name)) {
            push_screen(SCR_ARTIST_ALBUMS);
        } else {
            show_toast(TR("Unable to load artist albums", "아티스트 앨범을 불러올 수 없습니다"), 1600);
        }
    } else if (g_screen == SCR_PLAYLISTS) {
        const struct ipod_playlist *pl = &g_db.playlists[g_list_sel];
        snprintf(g_filter_title, sizeof(g_filter_title), "%s", pl->name);
        reset_filter_list();
        for (int i = 0; i < pl->track_count; i++)
            push_filter_index(pl->track_indices[i]);
        push_screen(SCR_FILTERED_SONGS);
    } else if (g_screen == SCR_FAV_RATINGS) {
        snprintf(g_filter_title, sizeof(g_filter_title), "%s", fav_rating_cat_label(g_list_sel));
        reset_filter_list();
        for (int i = 0; i < g_db.track_count; i++) {
            if (track_matches_fav_rating_cat(i, g_list_sel))
                push_filter_index(i);
        }
        push_screen(SCR_FILTERED_SONGS);
    } else if (g_screen == SCR_WALLPAPER || g_screen == SCR_FONT_PICKER) {
        if (g_list_sel >= 0 && g_list_sel < g_wp_count) {
            const struct wp_entry *we = &g_wp_items[g_list_sel];
            if (we->is_clear) {
                if (g_screen == SCR_FONT_PICKER) {
                    gfx_reset_default_font();
                    show_toast(TR_ID(STR_DEFAULT_FONT_RESTORED), 1200);
                } else {
                    g_wp_album_art = 0;
                    g_last_wp_art_track = -2;
                    save_meui_prefs();
                    gfx_clear_wallpaper();
                    show_toast(TR_ID(STR_WALLPAPER_CLEARED), 1200);
                }
                pop_screen();
            } else if (we->is_album_art) {
                g_wp_album_art = g_wp_album_art ? 0 : 1;
                save_meui_prefs();
                if (g_wp_album_art) {
                    g_last_wp_art_track = -2;
                    sync_album_art_wallpaper(st, true);
                    show_toast(TR_ID(STR_ALBUM_ART_WALLPAPER_ON), 1400);
                    pop_screen();
                } else {
                    gfx_clear_wallpaper();
                    show_toast(TR_ID(STR_ALBUM_ART_WALLPAPER_OFF), 1200);
                }
            } else if (we->is_dir) {
                show_loading_fade_in(TR("Loading Files...", "파일 불러오는 중..."), we->name);
                scan_picker_dir(we->path, g_screen == SCR_FONT_PICKER);
                g_list_sel = 0; g_list_scroll = 0; g_list_scroll_anim = 0.0f;
                item_pill_clear_scope((int)g_screen);
            } else if (g_screen == SCR_FONT_PICKER) {
                show_loading_fade_in(TR("Applying Font...", "글꼴 적용 중..."), we->name);
                if (gfx_set_custom_font(we->path)) {
                    show_toast(TR_ID(STR_FONT_APPLIED), 1400);
                    pop_screen();
                } else {
                    show_toast(TR_ID(STR_FAILED_TO_LOAD_FONT), 1400);
                }
            } else {
                show_loading_fade_in(TR_ID(STR_APPLYING_WALLPAPER), we->name);
                if (gfx_set_wallpaper_from_image(we->path)) {
                    g_wp_album_art = 0;
                    save_meui_prefs();
                    show_toast(TR_ID(STR_WALLPAPER_APPLIED), 1400);
                    pop_screen();
                } else {
                    show_toast(TR_ID(STR_FAILED_TO_LOAD_IMAGE), 1400);
                }
            }
        }
    } else if (g_screen == SCR_SETTINGS) {
        switch (g_list_sel) {
            case 0: g_slider_orig = g_brightness; g_slider_open = true; break;
            case 1: push_screen(SCR_BT_MENU); break;
            case 2: scan_picker_dir("/mnt/sdcard", false); push_screen(SCR_WALLPAPER); break;
            case 3: g_dark_mode = !g_dark_mode; gfx_set_dark_mode(g_dark_mode != 0); break;
            case 4: player_set_shuffle(!st->shuffle); break;
            case 5: open_dropdown(DD_REPEAT, st); break;
            case 6: open_dropdown(DD_LANG, st); break;
            case 7: push_screen(SCR_ADVANCED_SETTINGS); break;
            case 8: save_resume_state(); inni_sys_poweroff(); break;
        }
    } else if (g_screen == SCR_BT_MENU) {
        switch (g_list_sel) {
            case 0:
                inni_bt_set_enabled(!inni_bt_is_enabled());
                show_toast(inni_bt_is_enabled() ? TR_ID(STR_BLUETOOTH_ON)
                                              : TR_ID(STR_BLUETOOTH_OFF), 1200);
                break;
            case 1: {
                bool next_rx = !inni_bt_is_receiver_mode();
                if (next_rx && st->playing) player_pause();
                inni_bt_set_receiver_mode(next_rx);
                show_toast(next_rx ? TR_ID(STR_BT_RECEIVER_MODE_ON)
                                   : TR_ID(STR_BT_RECEIVER_MODE_OFF), 1200);
                break;
            }
            case 2: push_screen(SCR_BT_PAIRED); break;
            case 3: push_screen(SCR_BT_NEW); break;
            case 4: push_screen(SCR_BT_FORGET); break;
        }
    } else if (g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_NEW) {
        if (g_list_sel >= 0 && g_list_sel < g_bt_dev_count) {
            const struct inni_bt_device *dev = &g_bt_devs[g_list_sel];
            if (dev->connected) {
                inni_bt_disconnect();
                show_toast(TR_ID(STR_DISCONNECTING), 1200);
            } else {
                bt_connect_best_codec(dev->bdaddr);
                show_toast(TR_ID(STR_CONNECTING), 1500);
            }
        }
    } else if (g_screen == SCR_BT_FORGET) {
        if (g_list_sel >= 0 && g_list_sel < g_bt_dev_count) {
            inni_bt_forget_device(g_bt_devs[g_list_sel].bdaddr);
            refresh_bt_sublist();
            show_toast(TR_ID(STR_DEVICE_FORGOTTEN), 1200);
        }
    } else if (g_screen == SCR_ADVANCED_SETTINGS) {
        switch (g_list_sel) {
            case 0:
                g_safe_vol_enabled = g_safe_vol_enabled ? 0 : 1;
                g_safe_vol_acked = false;
                save_meui_prefs();
                break;
            case 1: open_dropdown(DD_SOURCE, st); break;
            case 2: open_dropdown(DD_TIMEOUT, st); break;
            case 3: open_dropdown(DD_VOL_STEP, st); break;
            case 4: open_dropdown(DD_SEEK_STEP, st); break;
            case 5: scan_picker_dir("/mnt/sdcard", true); push_screen(SCR_FONT_PICKER); break;
            case 6: reload_library(); show_toast(TR_ID(STR_LIBRARY_REFRESHED), 1200); break;
            case 7: launch_system_settings(); break;
            case 8: push_screen(SCR_HOLD_SETTINGS); break;
        }
    } else if (g_screen == SCR_HOLD_SETTINGS) {
        if (g_list_sel == 0) {
            g_hold_enabled = g_hold_enabled ? 0 : 1;
            if (!g_hold_enabled) g_hold_active = false;
            save_meui_prefs();
        } else if (g_list_sel == 1) {
            g_screen_off_media_keys = g_screen_off_media_keys ? 0 : 1;
            save_meui_prefs();
        }
    }
}

static bool meui_wheel_allow_wrap(int cur, int total, int dir, int tag);

static void handle_non_select_button(uint32_t btn, int ev_value)
{
    /* Photo Full View controls: clickwheel = zoom, Menu = back, Prev/Next = photo, Play = 1m slideshow */
    if (g_screen == SCR_VIDEO_PLAY && !g_ctx_open && !g_pl_pick_open && !g_vol_warn_open) {
        if (ev_value < 1) return;
        if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU)
        g_abc_active = false;
    if (btn == INNI_BTN_MENU) {
            video_player_close();
            pop_screen();
        } else if (btn == INNI_BTN_PLAY) {
            video_player_toggle_pause();
            g_video_hud_until_ms = now_ms() + 2500;
        } else if (btn == INNI_BTN_RIGHT) {
            video_player_seek_delta_ms((int64_t)g_seek_sec * 1000LL);
            g_video_hud_until_ms = now_ms() + 2500;
        } else if (btn == INNI_BTN_LEFT) {
            video_player_seek_delta_ms(-(int64_t)g_seek_sec * 1000LL);
            g_video_hud_until_ms = now_ms() + 2500;
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            request_volume_delta(g_vol_step);
            struct player_status vst; player_get_status(&vst);
            video_player_set_volume(vst.volume_pct);
            g_video_hud_until_ms = now_ms() + 2500;
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            request_volume_delta(-g_vol_step);
            struct player_status vst; player_get_status(&vst);
            video_player_set_volume(vst.volume_pct);
            g_video_hud_until_ms = now_ms() + 2500;
        }
        return;
    }

    if (g_screen == SCR_PHOTO_VIEW && !g_ctx_open && !g_pl_pick_open && !g_vol_warn_open) {
        if (ev_value < 1) return;
        int pcnt = photos_count();
        if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU)
        g_abc_active = false;
    if (btn == INNI_BTN_MENU) {
            g_photo_slideshow = false;
            pop_screen();
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            g_photo_zoom += 0.25f;
            if (g_photo_zoom > 4.0f) g_photo_zoom = 4.0f;
            g_photo_zoom_hud_ms = now_ms() + 1200;
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            g_photo_zoom -= 0.25f;
            if (g_photo_zoom < 1.0f) g_photo_zoom = 1.0f;
            g_photo_zoom_hud_ms = now_ms() + 1200;
        } else if (btn == INNI_BTN_RIGHT && pcnt > 0) {
            g_photo_idx = (g_photo_idx + 1) % pcnt;
            g_photo_zoom = 1.0f;
            g_photo_slide_ms = now_ms();
        } else if (btn == INNI_BTN_LEFT && pcnt > 0) {
            g_photo_idx = (g_photo_idx + pcnt - 1) % pcnt;
            g_photo_zoom = 1.0f;
            g_photo_slide_ms = now_ms();
        } else if (btn == INNI_BTN_PLAY && pcnt > 0) {
            g_photo_slideshow = !g_photo_slideshow;
            g_photo_slide_ms = now_ms();
            show_toast(g_photo_slideshow ? TR_ID(STR_SLIDESHOW_ON_60S)
                                         : TR_ID(STR_SLIDESHOW_OFF), 1200);
        }
        return;
    }

    /* Search Keyboard: Figma keyboard navigation */
    if (g_screen == SCR_SEARCH && !g_ctx_open && !g_vol_warn_open) {
        if (ev_value < 1) return;
        if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU)
            g_abc_active = false;
        int rlen = meui_search_row_len(g_search_row);
        if (btn == INNI_BTN_MENU) {
            pop_screen();
        } else if (btn == INNI_BTN_PLAY) {
            execute_search_query();
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            g_search_row = (g_search_row + 1) % 4;
            int nl = meui_search_row_len(g_search_row);
            if (g_search_col >= nl) g_search_col = nl - 1;
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            g_search_row = (g_search_row + 3) % 4;
            int nl = meui_search_row_len(g_search_row);
            if (g_search_col >= nl) g_search_col = nl - 1;
        } else if (btn == INNI_BTN_RIGHT) {
            g_search_col = (g_search_col + 1) % rlen;
        } else if (btn == INNI_BTN_LEFT) {
            g_search_col = (g_search_col + rlen - 1) % rlen;
        }
        return;
    }

    if (g_screen == SCR_BOOK_READ) {
        if (ev_value < 1) return;
        int vis = (UI_H - 62 - 24) / 26;
        if (vis < 1) vis = 1;
        if (btn == INNI_BTN_MENU) {
            book_close();
            pop_screen();
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            g_book_scroll += 3;
            if (g_book_scroll > g_book_line_count - vis) g_book_scroll = g_book_line_count - vis;
            if (g_book_scroll < 0) g_book_scroll = 0;
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            g_book_scroll -= 3;
            if (g_book_scroll < 0) g_book_scroll = 0;
        } else if (btn == INNI_BTN_RIGHT || btn == INNI_BTN_SELECT) {
            g_book_scroll += vis;
            if (g_book_scroll > g_book_line_count - vis) g_book_scroll = g_book_line_count - vis;
            if (g_book_scroll < 0) g_book_scroll = 0;
        } else if (btn == INNI_BTN_LEFT) {
            g_book_scroll -= vis;
            if (g_book_scroll < 0) g_book_scroll = 0;
        }
        return;
    }

    /* Voice Recorder screen intercepts Play (pause/resume), Wheel (mic gain), Select (start/stop), Menu (save & exit) */
    if (g_screen == SCR_VOICE_REC) {
        if (ev_value < 1) return;
        if (btn == INNI_BTN_MENU) {
            vrec_stop(true);
            pop_screen();
        } else if (btn == INNI_BTN_PLAY) {
            if (g_vrec_active)
                g_vrec_paused = !g_vrec_paused;
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            if (g_vrec_gain_db < 30) g_vrec_gain_db += 6;
            if (g_vrec_active) inni_audio_set_recording_pga_db(g_vrec_gain_db);
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            if (g_vrec_gain_db > 0) g_vrec_gain_db -= 6;
            if (g_vrec_active) inni_audio_set_recording_pga_db(g_vrec_gain_db);
        } else if (btn == INNI_BTN_SELECT) {
            struct player_status pst;
            player_get_status(&pst);
            handle_short_select(&pst);
        }
        return;
    }

    /* FM Radio screen intercepts Play (mute), Left/Right (tune), Wheel (volume), Menu (exit) */
    if (g_screen == SCR_FM_RADIO) {
        if (ev_value < 1) return;
        if (btn == INNI_BTN_MENU) {
            fm_exit();
            pop_screen();
        } else if (btn == INNI_BTN_PLAY) {
            g_fm_muted = !g_fm_muted;
            inni_fm_set_mute(g_fm_muted);
        } else if (btn == INNI_BTN_LEFT || btn == INNI_BTN_RIGHT) {
            g_fm_freq_hz += (btn == INNI_BTN_RIGHT) ? 100000 : -100000;
            if (g_fm_freq_hz > 108000000) g_fm_freq_hz = 87500000;
            if (g_fm_freq_hz < 87500000)  g_fm_freq_hz = 108000000;
            inni_fm_tune(g_fm_freq_hz);
            g_fm_rssi = inni_fm_get_rssi();
            g_fm_stereo = inni_fm_is_stereo();
        } else if (btn == INNI_BTN_SCROLL_FWD) {
            request_volume_delta(g_vol_step);
        } else if (btn == INNI_BTN_SCROLL_BACK) {
            request_volume_delta(-g_vol_step);
        } else if (btn == INNI_BTN_SELECT) {
            struct player_status pst;
            player_get_status(&pst);
            handle_short_select(&pst);
        }
        return;
    }

    /* Global Media Controls: Prev/Next & Play/Pause ALWAYS control media on every other page */
    if (btn == INNI_BTN_PLAY) {
        if (ev_value == 1) {
            g_play_held = true;
            g_play_hold_fired = false;
            g_play_press_ms = now_ms();
        } else if (ev_value == 0) {
            if (g_play_held && !g_play_hold_fired) {
                trigger_play_pause();
                if (g_screen == SCR_HOME && !g_ctx_open && !g_vol_warn_open)
                    push_screen(SCR_NOW_PLAYING);
            }
            g_play_held = false;
        }
        return;
    }
    if (btn == INNI_BTN_LEFT || btn == INNI_BTN_RIGHT) {
        if (ev_value == 1) {
            g_media_held_btn = btn;
            g_media_seek_fired = false;
            g_media_press_ms = now_ms();
            g_media_last_seek_ms = g_media_press_ms;
        } else if (ev_value == 0) {
            if (g_media_held_btn == btn && !g_media_seek_fired) {
                if (inni_bt_is_receiver_mode()) {
                    inni_bt_receiver_send_control(btn == INNI_BTN_RIGHT
                                                ? INNI_BT_RECEIVER_NEXT
                                                : INNI_BT_RECEIVER_PREVIOUS);
                } else {
                    if (btn == INNI_BTN_RIGHT) player_next();
                    else player_prev();
                    save_resume_state();
                }
            }
            g_media_held_btn = INNI_BTN_NONE;
            g_media_seek_fired = false;
        }
        return;
    }

    if (ev_value < 1)
        return;

    if (g_vol_warn_open) {
        if (btn == INNI_BTN_MENU) g_vol_warn_open = false;
        else if (btn == INNI_BTN_SCROLL_BACK) g_vol_warn_sel = 0;
        else if (btn == INNI_BTN_SCROLL_FWD) g_vol_warn_sel = 1;
        return;
    }

    if (g_slider_open) {
        if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU)
        g_abc_active = false;
    if (btn == INNI_BTN_MENU) {
            g_brightness = g_slider_orig;
            inni_backlight_set_percent(g_brightness);
            g_slider_open = false;
        } else if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_RIGHT) {
            g_brightness += 5;
            if (g_brightness > 100) g_brightness = 100;
            inni_backlight_set_percent(g_brightness);
        } else if (btn == INNI_BTN_SCROLL_BACK || btn == INNI_BTN_LEFT) {
            g_brightness -= 5;
            if (g_brightness < 1) g_brightness = 1;
            inni_backlight_set_percent(g_brightness);
        }
        return;
    }

    if (g_dd_open) {
        int n = dd_option_count(g_dd_kind);
        if (btn == INNI_BTN_MENU) g_dd_open = false;
        else if (btn == INNI_BTN_SCROLL_FWD && n > 0) g_dd_sel = (g_dd_sel + 1) % n;
        else if (btn == INNI_BTN_SCROLL_BACK && n > 0) g_dd_sel = (g_dd_sel + n - 1) % n;
        return;
    }

    if (g_pl_pick_open) {
        if (btn == INNI_BTN_MENU) g_pl_pick_open = false;
        else if (btn == INNI_BTN_SCROLL_FWD && g_pl_pick_count > 0) g_pl_pick_sel = (g_pl_pick_sel + 1) % g_pl_pick_count;
        else if (btn == INNI_BTN_SCROLL_BACK && g_pl_pick_count > 0) g_pl_pick_sel = (g_pl_pick_sel + g_pl_pick_count - 1) % g_pl_pick_count;
        return;
    }

    if (g_ctx_open) {
        int n_ctx = ctx_item_count();
        if (btn == INNI_BTN_MENU) g_ctx_open = false;
        else if (btn == INNI_BTN_SCROLL_FWD) g_ctx_sel = (g_ctx_sel + 1) % n_ctx;
        else if (btn == INNI_BTN_SCROLL_BACK) g_ctx_sel = (g_ctx_sel + n_ctx - 1) % n_ctx;
        return;
    }

    if (g_screen == SCR_NOW_PLAYING) {
        if (btn == INNI_BTN_MENU) pop_screen();
        else if (btn == INNI_BTN_SCROLL_FWD) request_volume_delta(g_vol_step);
        else if (btn == INNI_BTN_SCROLL_BACK) request_volume_delta(-g_vol_step);
        return;
    }

    if (g_screen == SCR_HOME) {
        if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK) {
            int dir = (btn == INNI_BTN_SCROLL_FWD) ? 1 : -1;
            bool allow_wrap = meui_wheel_allow_wrap(g_home_sel, NUM_HOME_ITEMS, dir, (int)SCR_HOME);
            int next = g_home_sel + dir;
            if (next < 0) {
                next = allow_wrap ? (NUM_HOME_ITEMS - 1) : 0;
                inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
            } else if (next >= NUM_HOME_ITEMS) {
                next = allow_wrap ? 0 : (NUM_HOME_ITEMS - 1);
                inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
            } else {
                inni_sfx_play(INNI_SFX_CLICK);
            }
            g_home_sel = next;
        }
        return;
    }

    if (btn == INNI_BTN_SELECT || btn == INNI_BTN_MENU)
        g_abc_active = false;
    if (btn == INNI_BTN_MENU) {
        pop_screen();
        return;
    }

    int total = current_list_count();
    if (total <= 0) return;

    if (btn == INNI_BTN_SCROLL_FWD || btn == INNI_BTN_SCROLL_BACK) {
        int dir = (btn == INNI_BTN_SCROLL_FWD) ? 1 : -1;
        uint64_t tnow = now_ms();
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
        int abc_thresh = 12;
        bool want_abc = screen_is_abc_sortable(g_screen) && total >= 20 &&
            (g_abc_active ||
             (smooth ? fast_by_velocity : g_scroll_fast_streak >= abc_thresh));
        if (want_abc && !g_abc_active) {
            int step = (total > 64) ? (total / 64) : 1;
            int prev = -1, transitions = 0, inversions = 0, distinct = 0;
            char tmp_l[8];
            for (int i = 0; i < total; i += step) {
                int b = meui_abc_bucket(list_item_sort_name(i), tmp_l, sizeof(tmp_l));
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
            g_abc_until_ms = tnow + 800;
            if (!was_active) {
                /* On activation: show current letter and ignore leftover activation spin inputs */
                meui_abc_bucket(list_item_sort_name(g_list_sel), g_abc_label, sizeof(g_abc_label));
                s_abc_div = 0;
                s_abc_ignore_until_ms = tnow + 80;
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
            bool allow_wrap = meui_wheel_allow_wrap(g_list_sel, total, dir, (int)g_screen);
            char cur_l[8] = "";
            int cur_b = meui_abc_bucket(list_item_sort_name(g_list_sel), cur_l, sizeof(cur_l));
            int next_idx = g_list_sel;
            for (int step = 1; step < total; step++) {
                int cand = g_list_sel + dir * step;
                if (cand < 0 || cand >= total) {
                    if (!allow_wrap) {
                        next_idx = (dir < 0) ? 0 : (total - 1);
                        break;
                    }
                    cand = (cand + total) % total;
                }
                char cl[8] = "";
                int cb = meui_abc_bucket(list_item_sort_name(cand), cl, sizeof(cl));
                if (cb != cur_b) {
                    next_idx = cand;
                    snprintf(g_abc_label, sizeof(g_abc_label), "%s", cl);
                    break;
                }
            }
            g_list_sel = next_idx;
            if (g_screen == SCR_COVERFLOW) {
                g_list_scroll = g_list_sel;
                g_list_scroll_anim = (float)g_list_sel;
            }
            if (!g_abc_label[0])
                meui_abc_bucket(list_item_sort_name(g_list_sel), g_abc_label, sizeof(g_abc_label));
        } else {
            bool allow_wrap = meui_wheel_allow_wrap(g_list_sel, total, dir, (int)g_screen);
            int accel = 1;
            if (!smooth && total >= 12 && g_scroll_fast_streak >= 4) {
                if (g_scroll_fast_streak >= 12) accel = (total >= 200) ? 8 : 5;
                else if (g_scroll_fast_streak >= 8) accel = 3;
                else accel = 2;
            }
            if (accel == 1) {
                int next = g_list_sel + dir;
                if (next < 0) {
                    next = allow_wrap ? (total - 1) : 0;
                    inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
                } else if (next >= total) {
                    next = allow_wrap ? 0 : (total - 1);
                    inni_sfx_play(allow_wrap ? INNI_SFX_WRAP : INNI_SFX_END);
                } else {
                    inni_sfx_play(INNI_SFX_CLICK);
                }
                g_list_sel = next;
            } else {
                int next = g_list_sel + dir * accel;
                if (next < 0) { next = 0; inni_sfx_play(INNI_SFX_END); }
                else if (next >= total) { next = total - 1; inni_sfx_play(INNI_SFX_END); }
                else { inni_sfx_play(INNI_SFX_CLICK); }
                g_list_sel = next;
            }
        }
    }
}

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

static void on_signal(int sig) { (void)sig; g_should_exit = true; }

static void meui_publish_mod_track(const char *ev, const struct ipod_track *t, uint32_t pos_ms, bool playing)
{
    if (!t) return;
    struct inni_mod_track mt;
    memset(&mt, 0, sizeof(mt));
    snprintf(mt.title, sizeof(mt.title), "%s", t->title ? t->title : "");
    snprintf(mt.artist, sizeof(mt.artist), "%s", t->artist ? t->artist : "");
    snprintf(mt.album, sizeof(mt.album), "%s", t->album ? t->album : "");
    snprintf(mt.path, sizeof(mt.path), "%s", t->fs_path ? t->fs_path : "");
    mt.duration_ms = t->duration_ms;
    mt.position_ms = pos_ms;
    mt.track_num = t->track_num;
    mt.playing = playing;
    inni_mod_publish_track(ev, &mt);
}

int main(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    inni_init();
    inni_pmic_tune_accdet_debounce();
    apply_base_low_power();
    init_bluetooth_callbacks();
    gfx_init();
    album_art_init();
    photos_init();
    videos_init();
    load_prefs();
    inni_backlight_set_percent(g_brightness);
    {
        struct inni_wheel_config wcfg;
        inni_wheel_reload_config();
        inni_wheel_get_config(&wcfg);
        if (wcfg.smooth_enabled && inni_wheel_pads_available())
            inni_wheel_pads_set_enabled(true);
    }

    ipod_db_init(&g_db);
    load_library_with_ui(true);
    player_init(&g_db);
    load_resume_state();
    inni_mod_ensure_daemon();
    inni_mod_init("meui");

    bool dirty = true;
    uint32_t last_sec = 0xFFFFFFFFU;
    int  last_min = -1;
    bool last_playing = false;
    bool last_has_track = false;
    int  last_track_idx = -1;
    int  last_bat_pct = -1;
    bool last_bat_chg = false;
    bool last_bt_conn = false;
    bool last_bt_en = false;
    int  last_bt_cnt = -1;
    int  last_mod_vol = -1;
    uint32_t mod_played_ms = 0;
    uint64_t mod_last_acc_ms = now_ms();
    bool mod_scrobbled = false;

    uint64_t last_hw_poll_ms = 0;
    uint64_t last_resume_save_ms = now_ms();
    g_last_activity_ms = now_ms();
    g_usb_was_online = inni_power_usb_data_online();
    g_jack_was_inserted = inni_jack_is_inserted();
    g_cached_bat_pct = inni_battery_percent();
    g_cached_bat_chg = inni_battery_is_charging();
    g_cached_bt_conn = inni_bt_is_connected();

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
        uint64_t tnow = now_ms();

        /* 0. Monitor USB, Headphone Jack, Battery & Bluetooth Status (every 1000ms for low power) */
        if (tnow - last_hw_poll_ms >= 1000) {
            last_hw_poll_ms = tnow;

            static bool s_vbus_was_online = false;
            bool vbus_now = inni_power_usb_online();
            if (vbus_now && !s_vbus_was_online && g_screen_off) {
                struct player_status pst;
                player_get_status(&pst);
                exit_screen_off(&pst);
                dirty = true;
            }
            s_vbus_was_online = vbus_now;

            bool usb_now = inni_power_usb_data_online();
            if (usb_now && !g_usb_was_online && !inni_usb_is_serial_active()) {
                g_usb_charge_only = false;
                enter_usb_mode();
                dirty = true;
            } else if (!usb_now) {
                g_usb_charge_only = false;
                if (g_usb_active) {
                    exit_usb_mode(false);
                    dirty = true;
                }
            } else if (g_usb_active && inni_usb_check_host_ejected()) {
                exit_usb_mode(true);
                dirty = true;
            }
            g_usb_was_online = usb_now;

            bool jack_now = inni_jack_is_inserted();
            if (g_jack_was_inserted && !jack_now) {
                inni_audio_on_jack_unplug();
                if (!inni_bt_is_connected()) {
                    struct player_status pst;
                    player_get_status(&pst);
                    if (pst.playing) {
                        player_pause();
                        save_resume_state();
                        show_toast(TR_ID(STR_HEADPHONES_UNPLUGGED), 1600);
                        dirty = true;
                    }
                    g_safe_vol_acked = false;
                }
            } else if (!g_jack_was_inserted && jack_now) {
                inni_audio_on_jack_settled();
            }
            g_jack_was_inserted = jack_now;

            bool bt_conn = false;
            char bt_name[64] = "";
            if (inni_bt_poll_connection_notify(&bt_conn, bt_name, sizeof(bt_name))) {
                char msg[96];
                if (bt_conn) {
                    if (bt_name[0])
                        snprintf(msg, sizeof(msg), "%s: %s", TR_ID(STR_BT_CONNECTED), bt_name);
                    else
                        snprintf(msg, sizeof(msg), "%s", TR_ID(STR_BLUETOOTH_CONNECTED));
                    show_toast(msg, 2000);
                } else {
                    player_pause();
                    save_resume_state();
                    show_toast(TR_ID(STR_BLUETOOTH_DISCONNECTED), 2000);
                }
                g_bt_ev_connected = 0;
                g_bt_ev_disconnected = 0;
                dirty = true;
            } else if (g_bt_ev_connected) {
                g_bt_ev_connected = 0;
                const char *bn = inni_bt_get_connected_name();
                char msg[96];
                if (bn && bn[0])
                    snprintf(msg, sizeof(msg), "%s: %s", TR_ID(STR_BT_CONNECTED), bn);
                else
                    snprintf(msg, sizeof(msg), "%s", TR_ID(STR_BLUETOOTH_CONNECTED));
                show_toast(msg, 2000);
                dirty = true;
            } else if (g_bt_ev_disconnected) {
                g_bt_ev_disconnected = 0;
                player_pause();
                save_resume_state();
                show_toast(TR_ID(STR_BLUETOOTH_DISCONNECTED), 2000);
                dirty = true;
            }

            /* Live status change detection (skip UI-only sysfs reads when screen is off) */
            if (!g_screen_off) {
                int  bp = inni_battery_percent();
                bool bc = inni_battery_is_charging();
                bool btc = inni_bt_is_connected();
                bool bte = inni_bt_is_enabled();
                g_cached_bat_pct = bp;
                g_cached_bat_chg = bc;
                g_cached_bt_conn = btc;
                if (bp != last_bat_pct || bc != last_bat_chg || btc != last_bt_conn || bte != last_bt_en) {
                    last_bat_pct = bp;
                    last_bat_chg = bc;
                    last_bt_conn = btc;
                    last_bt_en = bte;
                    dirty = true;
                }
                if (g_screen == SCR_BT_NEW || g_screen == SCR_BT_PAIRED || g_screen == SCR_BT_FORGET) {
                    refresh_bt_sublist();
                    if (g_bt_dev_count != last_bt_cnt) {
                        last_bt_cnt = g_bt_dev_count;
                        dirty = true;
                    }
                }
            }
        }

        /* Process Bluetooth AVRCP Controls */
        if (g_bt_avrcp_op != 0 && !g_usb_active) {
            uint8_t op = g_bt_avrcp_op;
            g_bt_avrcp_op = 0;
            if (op == 0x44) {
                struct player_status pst; player_get_status(&pst);
                if (!pst.playing) trigger_play_pause();
            } else if (op == 0x46 || op == 0x45) {
                player_pause(); save_resume_state();
            } else if (op == 0x4B) {
                player_next(); save_resume_state();
            } else if (op == 0x4C) {
                player_prev(); save_resume_state();
            } else if (op == 0x41) {
                request_volume_delta(g_vol_step);
            } else if (op == 0x42) {
                request_volume_delta(-g_vol_step);
            }
            dirty = true;
        }

        /* Resolve pending MFB multi-click */
        if (g_mfb_clicks > 0 && (now_ms() - g_mfb_last_ms >= 450)) {
            int clicks = g_mfb_clicks;
            g_mfb_clicks = 0;
            if (!g_usb_active) {
                if (clicks == 1) trigger_play_pause();
                else if (clicks == 2) { player_next(); save_resume_state(); }
                else if (clicks >= 3) { player_prev(); save_resume_state(); }
                dirty = true;
            }
        }

        struct player_status st;
        player_get_status(&st);

        /* Detect Play/Pause or Track changes immediately */
        if (st.playing != last_playing || st.has_track != last_has_track || st.track_idx != last_track_idx) {
            bool prev_playing = last_playing;
            int  prev_track_idx = last_track_idx;
            last_playing = st.playing;
            last_has_track = st.has_track;
            last_track_idx = st.track_idx;
            dirty = true;

            /* Publish track lifecycle events to Nugget Modules daemon */
            if (st.track_idx != prev_track_idx) {
                if (prev_track_idx >= 0 && prev_track_idx < g_db.track_count && !mod_scrobbled) {
                    const struct ipod_track *pt = &g_db.tracks[prev_track_idx];
                    uint32_t pdur = pt->duration_ms / 1000;
                    uint32_t pplay = mod_played_ms / 1000;
                    if (pdur >= 30 && (pplay >= pdur / 2 || pplay >= 240)) {
                        meui_publish_mod_track("track.complete", pt, mod_played_ms, false);
                    }
                }
                mod_played_ms = 0;
                mod_scrobbled = false;
                mod_last_acc_ms = tnow;
                if (st.has_track && st.track_idx >= 0 && st.track_idx < g_db.track_count && st.playing) {
                    meui_publish_mod_track("track.start", &g_db.tracks[st.track_idx], st.pos_ms, true);
                }
            } else if (st.has_track && st.track_idx >= 0 && st.track_idx < g_db.track_count && st.playing != prev_playing) {
                meui_publish_mod_track(st.playing ? "track.resume" : "track.pause",
                                       &g_db.tracks[st.track_idx], st.pos_ms, st.playing);
                mod_last_acc_ms = tnow;
            }
            if (g_wp_album_art) {
                if (g_screen_off)
                    g_wp_art_deferred = true;
                else
                    sync_album_art_wallpaper(&st, true);
            }
            if (g_screen_off) {
                bool keep_awake = st.playing || player_is_rx_active();
                if (!keep_awake)
                    player_wait_audio_closed(200);
                bool bt_stream = keep_awake && inni_bt_a2dp_is_streaming();
                inni_cpu_set_screen_off_clamp(!bt_stream);
                invalidate_cpu_cache();
                if (bt_stream)
                    update_cpu_power_state(false, true);
                inni_power_set_idle_sleep(!keep_awake);
            }
        }
        if (g_vol_save_pending && tnow >= g_vol_save_at_ms) {
            g_vol_save_pending = false;
            save_resume_state();
        }
        if (g_wp_album_art && !g_screen_off && g_last_wp_art_track == -2) {
            sync_album_art_wallpaper(&st, false);
            dirty = true;
        }

        /* Periodic resume-position save while playing (every 3 min to keep MicroSD asleep) */
        if (st.playing && (tnow - last_resume_save_ms >= 180000)) {
            last_resume_save_ms = tnow;
            save_resume_state();
        }

        /* Module bus: accumulate played time for track.complete & poll incoming module commands */
        if (st.playing && st.has_track && st.track_idx >= 0 && st.track_idx < g_db.track_count) {
            if (tnow - mod_last_acc_ms >= 1000) {
                uint32_t dt = (uint32_t)(tnow - mod_last_acc_ms);
                if (dt > 5000) dt = 1000;
                mod_played_ms += dt;
                mod_last_acc_ms = tnow;
                if (!mod_scrobbled) {
                    const struct ipod_track *ct = &g_db.tracks[st.track_idx];
                    uint32_t dur_s = ct->duration_ms / 1000;
                    uint32_t play_s = mod_played_ms / 1000;
                    if (dur_s >= 30 && (play_s >= dur_s / 2 || play_s >= 240)) {
                        mod_scrobbled = true;
                        meui_publish_mod_track("track.complete", ct, mod_played_ms, true);
                    }
                }
            }
        } else {
            mod_last_acc_ms = tnow;
        }
        if (st.volume_pct != last_mod_vol) {
            if (last_mod_vol >= 0)
                inni_mod_publish_int("volume.change", "value", st.volume_pct);
            last_mod_vol = st.volume_pct;
        }
        {
            struct inni_mod_cmd mcmd;
            while (inni_mod_poll_cmd(&mcmd)) {
                if (strcmp(mcmd.cmd, "play") == 0)         { player_play(); dirty = true; }
                else if (strcmp(mcmd.cmd, "pause") == 0)   { player_pause(); dirty = true; }
                else if (strcmp(mcmd.cmd, "toggle") == 0)  { player_toggle_pause(); dirty = true; }
                else if (strcmp(mcmd.cmd, "next") == 0)    { player_next(); dirty = true; }
                else if (strcmp(mcmd.cmd, "prev") == 0)    { player_prev(); dirty = true; }
                else if (strcmp(mcmd.cmd, "seek") == 0)    { player_seek_delta_ms(mcmd.ival); dirty = true; }
                else if (strcmp(mcmd.cmd, "volume") == 0)  { player_set_volume(mcmd.ival); dirty = true; }
                else if (strcmp(mcmd.cmd, "set_shuffle") == 0) { player_set_shuffle(mcmd.ival != 0); dirty = true; }
                else if (strcmp(mcmd.cmd, "set_repeat") == 0 && mcmd.ival >= 0 && mcmd.ival <= 2) {
                    player_set_repeat((enum repeat_mode)mcmd.ival); dirty = true;
                }
                else if (strcmp(mcmd.cmd, "set_theme") == 0) {
                    bool want_dark = (strcasecmp(mcmd.arg, "dark") == 0 ||
                                      strcasecmp(mcmd.arg, "night") == 0 ||
                                      strcmp(mcmd.arg, "1") == 0 || mcmd.ival != 0);
                    g_dark_mode = want_dark ? 1 : 0;
                    gfx_set_dark_mode(want_dark);
                    inni_mod_publish_kv("theme.change", "theme", want_dark ? "dark" : "light");
                    dirty = true;
                }
                else if (strcmp(mcmd.cmd, "set_wallpaper") == 0) {
                    if (!mcmd.arg[0] || strcasecmp(mcmd.arg, "clear") == 0)
                        gfx_clear_wallpaper();
                    else
                        gfx_set_wallpaper_from_image(mcmd.arg);
                    dirty = true;
                }
                else if (strcmp(mcmd.cmd, "set_font") == 0) {
                    if (!mcmd.arg[0] || strcasecmp(mcmd.arg, "default") == 0)
                        gfx_reset_default_font();
                    else
                        gfx_set_custom_font(mcmd.arg);
                    dirty = true;
                }
                else if (strcmp(mcmd.cmd, "set_brightness") == 0) {
                    int b = mcmd.ival;
                    if (b < 1) b = 1;
                    if (b > 100) b = 100;
                    g_brightness = b;
                    if (!g_screen_off) inni_backlight_set_percent(g_brightness);
                    inni_mod_publish_int("brightness.change", "value", g_brightness);
                    dirty = true;
                }
                else if (strcmp(mcmd.cmd, "sleep") == 0)   { enter_screen_off(); dirty = true; }
                else if (strcmp(mcmd.cmd, "wake") == 0)    { exit_screen_off(&st); dirty = true; }
                else if (strcmp(mcmd.cmd, "play_playlist") == 0 && mcmd.arg[0]) {
                    for (int pi = 0; pi < g_db.playlist_count; pi++) {
                        if (strcasecmp(g_db.playlists[pi].name, mcmd.arg) == 0 &&
                            g_db.playlists[pi].track_count > 0) {
                            player_play_queue(g_db.playlists[pi].track_indices,
                                              g_db.playlists[pi].track_count, 0);
                            dirty = true;
                            break;
                        }
                    }
                }
                else if (strcmp(mcmd.cmd, "takeover.acquire") == 0 && strcmp(mcmd.arg, "audio") == 0) {
                    player_pause();
                    player_wait_audio_closed(200);
                    dirty = true;
                }
                else if (strcmp(mcmd.cmd, "toast") == 0 && mcmd.arg[0]) { show_toast(mcmd.arg, 1800); dirty = true; }
            }
        }

        float target_blur = (g_screen == SCR_HOME || (g_screen == SCR_NOW_PLAYING && !g_show_lyrics)) ? 0.0f : 1.0f;
        bool home_art_anim = (!g_screen_off && !g_usb_active && !g_wp_album_art &&
                              g_screen == SCR_HOME && st.playing && st.has_track);
        float modal_target = (g_ctx_open || g_pl_pick_open || g_vol_warn_open || g_slider_open || g_dd_open) ? 1.0f : 0.0f;
        float slider_target = (float)(g_brightness - 1) / 99.0f;
        bool anim_pending = (fabsf(g_trans_x) > 0.5f ||
                             fabsf(g_bg_blur_anim - target_blur) > 0.02f ||
                             fabsf(g_home_scroll_anim - (float)g_home_scroll) > 0.02f ||
                             fabsf(g_list_scroll_anim - (float)g_list_scroll) > 0.02f ||
                             fabsf(g_modal_anim - modal_target) > 0.02f ||
                             (g_slider_open && fabsf(g_slider_anim_ratio - slider_target) > 0.01f) ||
                             (g_screen == SCR_SEARCH && g_search_anim < 0.99f) ||
                             toast_anim_active() ||
                             (g_ctx_open && fabsf(g_ctx_scroll_anim - (float)g_ctx_scroll) > 0.02f) ||
                             item_pill_any_active() || sw_anim_any_active() || gfx_wallpaper_is_fading() || gfx_marquee_needs_redraw());

        bool ui_burst = (!g_screen_off && (anim_pending || (tnow - g_last_activity_ms) < 1200));
        if (!g_screen_off || (inni_bt_a2dp_is_streaming() && (st.playing || player_is_rx_active())))
            update_cpu_power_state(ui_burst, inni_bt_a2dp_is_streaming());

        static uint64_t last_frame_start_ms = 0;
        int wait_ms;
        if (g_screen == SCR_VIDEO_PLAY && video_player_is_active()) {
            struct video_playback_status vs;
            video_player_get_status(&vs);
            if (vs.playing && !vs.eof) {
                g_last_activity_ms = tnow;
                uint64_t since_f = (last_frame_start_ms > 0 && tnow >= last_frame_start_ms) ? (tnow - last_frame_start_ms) : 16;
                wait_ms = (since_f < 12) ? (int)(12 - since_f) : 0;
                dirty = true;
            } else {
                wait_ms = 500;
            }
        } else if (g_mfb_clicks > 0 || g_menu_pending)
            wait_ms = 25;
        else if (g_screen_off)
            wait_ms = (st.playing || player_is_rx_active() || inni_fm_is_powered()) ? 1000 : 5000;
        else if (dirty)
            wait_ms = 0;
        else if (anim_pending) {
            uint64_t since_f = (last_frame_start_ms > 0 && tnow >= last_frame_start_ms) ? (tnow - last_frame_start_ms) : 16;
            wait_ms = (since_f < 12) ? (int)(12 - since_f) : 0;
        }
        else if (home_art_anim) {
            uint64_t since_f = (last_frame_start_ms > 0 && tnow >= last_frame_start_ms) ? (tnow - last_frame_start_ms) : 200;
            wait_ms = (since_f < 199) ? (int)(199 - since_f) : 0;
        }
        else if (st.playing && g_screen == SCR_NOW_PLAYING && g_show_lyrics && g_lyrics.count > 0)
            wait_ms = 50;
        else if (st.playing && g_screen == SCR_NOW_PLAYING)
            wait_ms = 500;
        else
            wait_ms = 1000;

        if (!g_screen_off && g_abc_active && g_abc_until_ms > tnow) {
            int rem = (int)(g_abc_until_ms - tnow);
            if (rem < wait_ms) wait_ms = rem;
        }

        /* 1. Poll & drain ALL pending input events */
        struct inni_input_event ev;
        if (inni_input_poll(&ev, wait_ms) > 0) {
            do {
                if (ev.button == INNI_BTN_HEADSET_MFB) {
                    if (ev.value == 1 && !g_usb_active) {
                        g_mfb_clicks++;
                        g_mfb_last_ms = now_ms();
                    }
                    continue;
                }
                if (ev.button == INNI_BTN_HEADSET_LONG) {
                    if (ev.value == 1 && !g_usb_active) {
                        g_mfb_clicks = 0;
                        struct player_status pst;
                        player_get_status(&pst);
                        bool next_shuf = !pst.shuffle;
                        player_set_shuffle(next_shuf);
                        show_toast(next_shuf ? TR_ID(STR_SHUFFLE_ON)
                                             : TR_ID(STR_SHUFFLE_OFF), 1200);
                        save_resume_state();
                        dirty = true;
                    }
                    continue;
                }

                if (g_screen_off) {
                    if (g_hold_enabled && ev.button == INNI_BTN_MENU && ev.value == 1) {
                        uint64_t now = now_ms();
                        if (g_menu_last_ms != 0 && (now - g_menu_last_ms) <= 200) {
                            g_menu_last_ms = 0;
                            g_menu_pending = false;
                            g_hold_active = !g_hold_active;
                            inni_vibrate(g_hold_active ? 25 : 15);
                            if (!g_hold_active) {
                                player_get_status(&st);
                                exit_screen_off(&st);
                            }
                            continue;
                        }
                        g_menu_last_ms = now;
                    }
                    if (g_hold_active) {
                        /* On Y1, screen-off disables APT32F touch/MENU scanning, so Center
                         * (or Power on Y2) must still wake the screen while keeping HOLD
                         * active so the user can see the lock state and double-click MENU. */
                        if ((ev.button == INNI_BTN_SELECT || ev.button == INNI_BTN_POWER) &&
                            (boot_now_ms() - g_screen_off_entered_ms) >= 400ULL) {
                            player_get_status(&st);
                            exit_screen_off(&st);
                            if (ev.button == INNI_BTN_SELECT && ev.value != 0)
                                g_wake_swallow_select = true;
                            dirty = true;
                        }
                        continue;
                    }
                    if (g_screen_off_media_keys && ev.value == 1) {
                        if (ev.button == INNI_BTN_PLAY) {
                            trigger_play_pause();
                            continue;
                        } else if (ev.button == INNI_BTN_RIGHT) {
                            if (inni_bt_is_receiver_mode()) inni_bt_receiver_send_control(INNI_BT_RECEIVER_NEXT);
                            else { player_next(); save_resume_state(); }
                            continue;
                        } else if (ev.button == INNI_BTN_LEFT) {
                            if (inni_bt_is_receiver_mode()) inni_bt_receiver_send_control(INNI_BT_RECEIVER_PREVIOUS);
                            else { player_prev(); save_resume_state(); }
                            continue;
                        }
                    }
                    bool is_hw_wake_btn = (ev.button == INNI_BTN_SELECT || ev.button == INNI_BTN_POWER);
                    if (ev.button != INNI_BTN_NONE &&
                        (ev.value == 1 || is_hw_wake_btn) &&
                        ev.button != INNI_BTN_SCROLL_FWD && ev.button != INNI_BTN_SCROLL_BACK &&
                        (boot_now_ms() - g_screen_off_entered_ms) >= 400ULL) {
                        player_get_status(&st);
                        exit_screen_off(&st);
                        if (ev.button == INNI_BTN_SELECT && ev.value != 0)
                            g_wake_swallow_select = true;
                        dirty = false;
                    }
                    continue;
                }

                if (ev.button != INNI_BTN_NONE)
                    g_last_activity_ms = now_ms();

                if (g_wake_swallow_select && ev.button == INNI_BTN_SELECT) {
                    if (ev.value == 0) g_wake_swallow_select = false;
                    continue;
                }

                if (g_usb_active) {
                    if (ev.value == 1 && ev.button != INNI_BTN_NONE &&
                        ev.button != INNI_BTN_SCROLL_FWD && ev.button != INNI_BTN_SCROLL_BACK) {
                        exit_usb_mode(true);
                        dirty = true;
                    }
                    continue;
                }

                if (g_hold_enabled && ev.button == INNI_BTN_MENU && ev.value == 1) {
                    uint64_t now = now_ms();
                    if (g_menu_pending && (now - g_menu_last_ms) <= 200) {
                        g_menu_pending = false;
                        g_menu_last_ms = 0;
                        g_hold_active = !g_hold_active;
                        inni_vibrate(g_hold_active ? 25 : 15);
                        dirty = true;
                        continue;
                    }
                    g_menu_pending = true;
                    g_menu_last_ms = now;
                    continue;
                }
                if (g_hold_active)
                    continue;

                if (ev.button == INNI_BTN_SELECT) {
                    if (ev.value == 1) {
                        g_sel_held = true;
                        g_sel_long_fired = false;
                        g_sel_press_ms = now_ms();
                    } else if (ev.value == 0) {
                        if (g_sel_held && !g_sel_long_fired) {
                            handle_short_select(&st);
                            dirty = true;
                        }
                        g_sel_held = false;
                    }
                } else if (ev.button != INNI_BTN_NONE) {
                    handle_non_select_button(ev.button, ev.value);
                    dirty = true;
                }
            } while (inni_input_poll(&ev, 0) > 0);
        }

        /* Detect resume from kernel mem suspend and also ensure idle mem suspend
         * is entered if playback paused/ended while the screen was already off. */
        if (g_screen_off) {
            bool mem_resumed = false;
            struct timespec rt, mt;
            if (clock_gettime(CLOCK_REALTIME, &rt) == 0 &&
                clock_gettime(CLOCK_MONOTONIC, &mt) == 0) {
                int64_t delta_ns =
                    ((int64_t)rt.tv_sec - (int64_t)mt.tv_sec) * 1000000000LL +
                    ((int64_t)rt.tv_nsec - (int64_t)mt.tv_nsec);
                if (g_sleep_have_prev_delta && (delta_ns - g_sleep_prev_delta_ns) > 200000000LL) {
                    mem_resumed = true;
                }
                g_sleep_prev_delta_ns = delta_ns;
                g_sleep_have_prev_delta = true;
            }
            if (mem_resumed) {
                /* Hold wakelock & disable autosleep BEFORE checking debounce/IRQs so
                 * kernel pm_autosleep cannot re-suspend mid-wake. */
                inni_power_set_idle_sleep(false);
                bool woke = false;
                uint32_t woke_btn = INNI_BTN_NONE;
                uint64_t dl_start = now_ms();
                for (;;) {
                    uint64_t elapsed = now_ms() - dl_start;
                    int rem = 150 - (int)elapsed;
                    if (rem <= 0) break;
                    struct inni_input_event wev;
                    if (inni_input_poll(&wev, rem) > 0 &&
                        wev.button != INNI_BTN_NONE) {
                        woke = true;
                        woke_btn = wev.button;
                        break;
                    }
                }
                if (!woke && g_sleep_have_wake_irqs) {
                    unsigned long cur_irqs = inni_input_read_wake_irq_count();
                    if (cur_irqs != g_sleep_prev_wake_irqs) {
                        g_sleep_prev_wake_irqs = cur_irqs;
                        woke = true;
                        woke_btn = INNI_BTN_SELECT;
                    }
                }
                if (woke && (!g_hold_active ||
                             woke_btn == INNI_BTN_SELECT || woke_btn == INNI_BTN_POWER)) {
                    player_get_status(&st);
                    exit_screen_off(&st);
                    if (woke_btn == INNI_BTN_SELECT)
                        g_wake_swallow_select = true;
                    dirty = g_hold_active;
                }
            } else {
                g_sleep_prev_wake_irqs = inni_input_read_wake_irq_count();
                g_sleep_have_wake_irqs = true;
            }
            if (g_screen_off && !g_usb_active) {
                player_get_status(&st);
                if (!st.playing && !player_is_rx_active() && !inni_fm_is_powered()) {
                    if (mem_resumed || !inni_power_is_mem_suspended()) {
                        player_wait_audio_closed(500);
                        inni_cpu_set_screen_off_clamp(true);
                        invalidate_cpu_cache();
                        capture_pre_sleep_baseline();
                        inni_power_set_idle_sleep(true);
                    }
                }
            }
        }

        /* Hold Play/Pause (>= 1000ms) -> Stop playback (refresh tnow AFTER poll to avoid uint64 underflow!) */
        tnow = now_ms();
        if (!g_screen_off && !g_usb_active && g_play_held && !g_play_hold_fired &&
            tnow >= g_play_press_ms && (tnow - g_play_press_ms >= 1000)) {
            if (inni_bt_is_receiver_mode()) {
                inni_bt_set_receiver_mode(false);
                show_toast(TR_ID(STR_BT_RECEIVER_MODE_OFF), 1200);
            } else {
                player_stop();
            }
            g_play_hold_fired = true;
            inni_vibrate(25);
            dirty = true;
        }

        /* Hold Prev/Next (>= 450ms) to seek -5s / +5s */
        if (!g_screen_off && !g_usb_active &&
            (g_media_held_btn == INNI_BTN_LEFT || g_media_held_btn == INNI_BTN_RIGHT) &&
            tnow >= g_media_press_ms && (tnow - g_media_press_ms >= 450)) {
            if (!g_media_seek_fired || (tnow >= g_media_last_seek_ms && tnow - g_media_last_seek_ms >= 300)) {
                if (inni_bt_is_receiver_mode()) {
                    inni_bt_receiver_send_control(g_media_held_btn == INNI_BTN_RIGHT
                                                ? INNI_BT_RECEIVER_SEEK_FORWARD
                                                : INNI_BT_RECEIVER_SEEK_BACKWARD);
                } else {
                    int delta_ms = (g_media_held_btn == INNI_BTN_RIGHT) ? 5000 : -5000;
                    player_seek_delta_ms(delta_ms);
                }
                g_media_seek_fired = true;
                g_media_last_seek_ms = tnow;
                dirty = true;
            }
        }

        /* 2. Screen Timeout check */
        if (g_menu_pending && (tnow - g_menu_last_ms) > 200) {
            g_menu_pending = false;
            if (!g_hold_active && !g_screen_off) {
                handle_non_select_button(INNI_BTN_MENU, 1);
                dirty = true;
            }
        }
        if (g_screen == SCR_VOICE_REC && g_vrec_active) {
            g_last_activity_ms = tnow;
            dirty = true;
        }
        if (st.playing && g_screen == SCR_NOW_PLAYING && g_show_lyrics && g_lyrics.count > 0) {
            g_last_activity_ms = tnow;
            static int s_last_lyric_idx = -2;
            static uint64_t s_lyric_anim_until = 0;
            int lcur = lyrics_active_index(&g_lyrics, lyrics_sync_pos_ms(&st), st.dur_ms);
            if (lcur != s_last_lyric_idx) {
                s_last_lyric_idx = lcur;
                s_lyric_anim_until = tnow + 450;
                dirty = true;
            } else if (tnow < s_lyric_anim_until) {
                dirty = true;
            }
        }
        if (!g_screen_off && !g_usb_active && g_screen_timeout_sec > 0 &&
            tnow >= g_last_activity_ms &&
            (tnow - g_last_activity_ms >= (uint64_t)g_screen_timeout_sec * 1000ULL)) {
            enter_screen_off();
            continue;
        }

        if (g_screen_off)
            continue;

        /* Keep ABC badge visible while finger is on pad; clear 0.8s after release */
        if (g_abc_active) {
            if (inni_wheel_pads_is_enabled() && inni_wheel_pads_read_mask() > 0) {
                g_abc_until_ms = tnow + 800;
            } else if (tnow >= g_abc_until_ms) {
                g_abc_active = false;
                dirty = true;
            }
        }

        /* 3. Press-and-hold (system Accessibility long_press_ms) on Select in Song Lists & Queue */
        if (!g_usb_active && !g_vol_warn_open && g_sel_held && !g_sel_long_fired && !g_ctx_open &&
            tnow >= g_sel_press_ms && (tnow - g_sel_press_ms >= (uint64_t)inni_a11y_long_press_ms())) {
            if (g_screen == SCR_SONGS || g_screen == SCR_FILTERED_SONGS || g_screen == SCR_QUEUE) {
                int total = current_list_count();
                if (g_list_sel >= 0 && g_list_sel < total) {
                    int ti = -1;
                    if (g_screen == SCR_SONGS) {
                        ti = g_list_sel;
                    } else if (g_screen == SCR_FILTERED_SONGS) {
                        ti = g_filter_indices[g_list_sel];
                    } else {
                        int *qb = malloc(sizeof(int) * (size_t)total);
                        if (qb) {
                            int qn = player_get_queue(qb, total);
                            if (g_list_sel < qn) ti = qb[g_list_sel];
                            free(qb);
                        }
                    }
                    if (ti >= 0) {
                        g_ctx_track_idx = ti;
                        g_ctx_sel = 0;
                        g_ctx_scroll = 0;
                        g_ctx_scroll_anim = 0.0f;
                        g_ctx_from_np = false;
                        g_ctx_from_queue = (g_screen == SCR_QUEUE);
                        g_ctx_queue_pos = g_ctx_from_queue ? g_list_sel : -1;
                        g_ctx_open = true;
                        g_sel_long_fired = true;
                        inni_vibrate(18);
                        dirty = true;
                    }
                }
            }
        }

        /* 4. Advance smooth scroll, 0.4s pill corner-radius morph & screen transition animations */
        tnow = now_ms();
        static uint64_t s_anim_prev_ms = 0;
        float dt_sec = 0.016667f;
        if (s_anim_prev_ms > 0 && tnow >= s_anim_prev_ms) {
            uint64_t dms = tnow - s_anim_prev_ms;
            if (dms == 0) dt_sec = 0.001f;
            else if (dms > 50) dt_sec = 0.050f;
            else dt_sec = (float)dms * 0.001f;
        }
        s_anim_prev_ms = tnow;

        bool animating = false;
        /* Always update toggle switches & pills so controls visually respond in Reduce Motion */
        if (item_pill_update_all(tnow)) animating = true;
        if (sw_anim_update_all(tnow)) animating = true;
        if (g_screen == SCR_BT_NEW && inni_bt_is_scanning()) animating = true;
        if (inni_a11y_reduce_motion()) {
            g_trans_x = 0.0f;
            g_home_scroll_anim = (float)g_home_scroll;
            g_bg_blur_anim = target_blur;
            g_list_scroll_anim = (float)g_list_scroll;
            g_ctx_scroll_anim = (float)g_ctx_scroll;
        } else {
            float k_trans  = anim_damp(0.24f, dt_sec);
            float k_scroll = anim_damp(0.28f, dt_sec);
            float k_blur   = anim_damp(0.22f, dt_sec);
            float k_modal  = anim_damp(0.26f, dt_sec);
            float k_slider = anim_damp(0.32f, dt_sec);
            if (home_art_anim) {
                update_art_pan(tnow);
                animating = true;
            }
            if (fabsf(g_trans_x) > 0.5f) {
                g_trans_x *= (1.0f - k_trans);
                if (fabsf(g_trans_x) < 1.0f) g_trans_x = 0.0f;
                animating = true;
            }
            float hdiff = (float)g_home_scroll - g_home_scroll_anim;
            if (fabsf(hdiff) > 0.015f) {
                g_home_scroll_anim += hdiff * k_scroll;
                animating = true;
            } else {
                g_home_scroll_anim = (float)g_home_scroll;
            }
            float bdiff = target_blur - g_bg_blur_anim;
            if (fabsf(bdiff) > 0.02f) {
                g_bg_blur_anim += bdiff * k_blur;
                animating = true;
            } else {
                g_bg_blur_anim = target_blur;
            }
            float ldiff = (float)g_list_scroll - g_list_scroll_anim;
            if (fabsf(ldiff) > 0.015f) {
                g_list_scroll_anim += ldiff * k_scroll;
                animating = true;
            } else {
                g_list_scroll_anim = (float)g_list_scroll;
            }
            float cdiff = (float)g_ctx_scroll - g_ctx_scroll_anim;
            if (g_ctx_open && fabsf(cdiff) > 0.015f) {
                g_ctx_scroll_anim += cdiff * k_scroll;
                animating = true;
            } else {
                g_ctx_scroll_anim = (float)g_ctx_scroll;
            }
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
            if (g_screen == SCR_SEARCH && g_search_anim < 0.99f) {
                g_search_anim += (1.0f - g_search_anim) * k_modal;
                if (g_search_anim > 0.985f) g_search_anim = 1.0f;
                animating = true;
            }
        }
        if (inni_a11y_reduce_motion()) {
            g_modal_anim = modal_target;
            g_slider_anim_ratio = slider_target;
            if (g_screen == SCR_SEARCH) g_search_anim = 1.0f;
        }
        if (gfx_marquee_needs_redraw() || toast_anim_active())
            animating = true;

        /* Photo Slideshow 1-minute (60000 ms) auto-advance */
        if (g_screen == SCR_PHOTO_VIEW && g_photo_slideshow && !g_screen_off && !g_usb_active) {
            int pcnt = photos_count();
            if (pcnt > 0 && tnow >= g_photo_slide_ms && (tnow - g_photo_slide_ms >= 60000ULL)) {
                g_photo_idx = (g_photo_idx + 1) % pcnt;
                g_photo_zoom = 1.0f;
                g_photo_slide_ms = tnow;
                dirty = true;
            }
        }

        /* 5. Live clock & playback progress updates */
        if (g_screen == SCR_NOW_PLAYING && inni_bt_is_receiver_mode()) {
            static uint64_t last_rx_poll_ms = 0;
            static char last_rx_title[128] = "";
            static char last_rx_artist[128] = "";
            static char last_rx_album[128] = "";
            static uint8_t last_rx_status = 0xFF;
            static uint32_t last_rx_sec = 0xFFFFFFFFu;
            static uint32_t last_rx_dur = 0xFFFFFFFFu;
            static uint32_t last_rx_art_gen = 0xFFFFFFFFu;
            if (tnow - last_rx_poll_ms >= 250) {
                last_rx_poll_ms = tnow;
                char rt[128], ra[128], rb[128];
                uint8_t rs = 0;
                uint32_t rp = 0, rd = 0;
                inni_bt_get_receiver_metadata(rt, sizeof(rt), ra, sizeof(ra), rb, sizeof(rb));
                inni_bt_get_receiver_play_info(&rs, &rp, &rd);
                uint32_t rsec = rp / 1000;
                uint32_t rgen = inni_bt_receiver_art_generation();
                if (strcmp(rt, last_rx_title) != 0 ||
                    strcmp(ra, last_rx_artist) != 0 ||
                    strcmp(rb, last_rx_album) != 0 ||
                    rs != last_rx_status || rsec != last_rx_sec ||
                    rd != last_rx_dur || rgen != last_rx_art_gen) {
                    snprintf(last_rx_title, sizeof(last_rx_title), "%s", rt);
                    snprintf(last_rx_artist, sizeof(last_rx_artist), "%s", ra);
                    snprintf(last_rx_album, sizeof(last_rx_album), "%s", rb);
                    last_rx_status = rs;
                    last_rx_sec = rsec;
                    last_rx_dur = rd;
                    last_rx_art_gen = rgen;
                    dirty = true;
                }
            }
        } else if (g_screen == SCR_NOW_PLAYING && st.playing) {
            uint32_t cur_sec = st.pos_ms / 1000;
            if (cur_sec != last_sec) {
                last_sec = cur_sec;
                dirty = true;
            }
        }
        time_t wt = (time_t)inni_rtc_get_time();
        struct tm *wtm = localtime(&wt);
        if (wtm && wtm->tm_min != last_min) {
            last_min = wtm->tm_min;
            dirty = true;
        }

        /* Event-driven HUD/toast expiry: redraw once when overlay hides instead of 60 FPS while visible */
        static bool last_hud_visible = false;
        bool hud_visible = (tnow < g_vol_hud_until_ms || tnow < g_toast_until_ms ||
                            (g_screen == SCR_PHOTO_VIEW && tnow < g_photo_zoom_hud_ms));
        if (hud_visible != last_hud_visible) {
            last_hud_visible = hud_visible;
            dirty = true;
        }

        if (dirty || animating) {
            last_frame_start_ms = now_ms();
            player_get_status(&st);
            render_current_frame(&st);
            dirty = false;
        }
    }

    save_resume_state();
    vrec_stop(false);
    fm_exit();
    if (g_usb_active) inni_usb_detach_mass_storage();
    album_art_shutdown();
    photos_shutdown();
    videos_shutdown();
    player_shutdown();
    inni_mod_shutdown();
    ipod_db_free(&g_db);
    free(g_filter_indices);
    free(g_artist_album_groups);
    free(g_fav_flags);
    gfx_shutdown();
    inni_shutdown();
    return 0;
}
