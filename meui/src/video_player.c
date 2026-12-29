#define _GNU_SOURCE
#include "video_player.h"
#include "innilib.h"
#include "y1_video_lib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/resource.h>

/* =========================================================================
 * Video Library Scanner (iTunes Movies/TV Shows + /mnt/sdcard/Videos)
 * ========================================================================= */
static struct video_item *g_videos = NULL;
static int g_video_count = 0;
static int g_video_cap = 0;
static int g_video_cat_filter = -1; /* -1 = All */

static bool has_video_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return (strcasecmp(dot, ".mp4") == 0 ||
            strcasecmp(dot, ".m4v") == 0 ||
            strcasecmp(dot, ".mkv") == 0 ||
            strcasecmp(dot, ".mov") == 0);
}

static bool video_path_exists(const char *path)
{
    for (int i = 0; i < g_video_count; i++) {
        if (strcasecmp(g_videos[i].path, path) == 0)
            return true;
    }
    return false;
}

static void push_video_item(const struct video_item *item)
{
    if (!item || !item->path[0]) return;
    if (video_path_exists(item->path)) return;
    if (g_video_count >= g_video_cap) {
        int nc = g_video_cap > 0 ? g_video_cap * 2 : 64;
        struct video_item *ni = realloc(g_videos, sizeof(struct video_item) * (size_t)nc);
        if (!ni) return;
        g_videos = ni;
        g_video_cap = nc;
    }
    g_videos[g_video_count++] = *item;
}

static void scan_local_video_dir(const char *dir, int depth)
{
    if (depth > 3) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_local_video_dir(full, depth + 1);
        } else if (S_ISREG(st.st_mode) && has_video_ext(de->d_name)) {
            struct video_item vi;
            memset(&vi, 0, sizeof(vi));
            snprintf(vi.path, sizeof(vi.path), "%s", full);
            if (strncmp(full, "/mnt/sdcard", 11) == 0)
                snprintf(vi.rb_path, sizeof(vi.rb_path), "%s", full + 11);
            else
                snprintf(vi.rb_path, sizeof(vi.rb_path), "%s", full);
            snprintf(vi.title, sizeof(vi.title), "%s", de->d_name);
            char *dot = strrchr(vi.title, '.');
            if (dot && dot > vi.title) *dot = '\0';
            vi.category = VID_CAT_LOCAL;
            push_video_item(&vi);
        }
    }
    closedir(d);
}

static int cmp_video_item(const void *a, const void *b)
{
    const struct video_item *va = (const struct video_item *)a;
    const struct video_item *vb = (const struct video_item *)b;
    if (va->category != vb->category)
        return (int)va->category - (int)vb->category;
    if (va->category == VID_CAT_TVSHOW) {
        int c = strcasecmp(va->tv_show, vb->tv_show);
        if (c != 0) return c;
        if (va->season != vb->season) return va->season - vb->season;
        if (va->episode != vb->episode) return va->episode - vb->episode;
    }
    return strcasecmp(va->title, vb->title);
}

void videos_init(void)
{
    g_videos = NULL;
    g_video_count = 0;
    g_video_cap = 0;
}

void videos_shutdown(void)
{
    video_player_close();
    free(g_videos);
    g_videos = NULL;
    g_video_count = 0;
    g_video_cap = 0;
}

void videos_scan(void)
{
    g_video_count = 0;

    /* 1. iTunes-synced Movies, TV Shows, and Music Videos from iTunesDB */
    int nv = inni_ipod_native_video_count();
    for (int i = 0; i < nv; i++) {
        struct inni_ipod_video_info info;
        if (!inni_ipod_native_video_get(i, &info))
            continue;
        struct video_item vi;
        memset(&vi, 0, sizeof(vi));
        if (info.rb_path[0] == '/')
            snprintf(vi.path, sizeof(vi.path), "/mnt/sdcard%s", info.rb_path);
        else
            snprintf(vi.path, sizeof(vi.path), "/mnt/sdcard/%s", info.rb_path);
        if (access(vi.path, R_OK) != 0)
            continue;
        snprintf(vi.rb_path, sizeof(vi.rb_path), "%s", info.rb_path);
        snprintf(vi.title, sizeof(vi.title), "%s", info.title[0] ? info.title : "Untitled Video");
        snprintf(vi.tv_show, sizeof(vi.tv_show), "%s", info.tv_show);
        vi.season = info.season;
        vi.episode = info.episode;
        vi.duration_ms = info.duration_ms;
        if (info.media_type & 0x40U)
            vi.category = VID_CAT_TVSHOW;
        else if (info.media_type & 0x20U)
            vi.category = VID_CAT_MUSICVID;
        else
            vi.category = VID_CAT_MOVIE;
        push_video_item(&vi);
    }

    /* 2. Local video files in /mnt/sdcard/Videos */
    scan_local_video_dir("/mnt/sdcard/Videos", 0);

    if (g_video_count > 1)
        qsort(g_videos, (size_t)g_video_count, sizeof(struct video_item), cmp_video_item);
}

int videos_total_count(void)
{
    return g_video_count;
}

int videos_count_by_category(enum video_category cat)
{
    int cnt = 0;
    for (int i = 0; i < g_video_count; i++) {
        if (g_videos[i].category == cat)
            cnt++;
    }
    return cnt;
}

void videos_set_category_filter(int cat_filter)
{
    g_video_cat_filter = cat_filter;
}

int videos_get_category_filter(void)
{
    return g_video_cat_filter;
}

int videos_count(void)
{
    if (g_video_cat_filter < 0)
        return g_video_count;
    return videos_count_by_category((enum video_category)g_video_cat_filter);
}

const struct video_item *videos_get(int idx)
{
    if (idx < 0) return NULL;
    if (g_video_cat_filter < 0) {
        if (idx >= g_video_count) return NULL;
        return &g_videos[idx];
    }
    int cur = 0;
    for (int i = 0; i < g_video_count; i++) {
        if ((int)g_videos[i].category == g_video_cat_filter) {
            if (cur == idx)
                return &g_videos[i];
            cur++;
        }
    }
    return NULL;
}

/* =========================================================================
 * Dynamic liby1video.so Loader + Dual-Core 720p Playback Engine
 * ========================================================================= */
static void              *g_dl = NULL;
static struct y1vid_api   g_api;
static bool               g_api_ready = false;

static bool load_video_lib(void)
{
    if (g_api_ready) return true;
    static const char *const paths[] = {
        "/mnt/sdcard/.system/lib/liby1video.so",
        "/mnt/sdcard/.rockbox/lib/liby1video.so",
        "/.system/lib/liby1video.so",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        g_dl = dlopen(paths[i], RTLD_NOW);
        if (g_dl) break;
    }
    if (!g_dl) return false;

    g_api.get_abi_version   = (fn_y1vid_get_abi_version)dlsym(g_dl, "y1vid_get_abi_version");
    g_api.probe_metadata    = (fn_y1vid_probe_metadata)dlsym(g_dl, "y1vid_probe_metadata");
    g_api.open              = (fn_y1vid_open)dlsym(g_dl, "y1vid_open");
    g_api.set_output_format = (fn_y1vid_set_output_format)dlsym(g_dl, "y1vid_set_output_format");
    g_api.decode_video      = (fn_y1vid_decode_video)dlsym(g_dl, "y1vid_decode_video");
    g_api.decode_audio      = (fn_y1vid_decode_audio)dlsym(g_dl, "y1vid_decode_audio");
    g_api.seek              = (fn_y1vid_seek)dlsym(g_dl, "y1vid_seek");
    g_api.get_duration_ms   = (fn_y1vid_get_duration_ms)dlsym(g_dl, "y1vid_get_duration_ms");
    g_api.get_position_ms   = (fn_y1vid_get_position_ms)dlsym(g_dl, "y1vid_get_position_ms");
    g_api.get_meta          = (fn_y1vid_get_meta)dlsym(g_dl, "y1vid_get_meta");
    g_api.close             = (fn_y1vid_close)dlsym(g_dl, "y1vid_close");

    if (!g_api.open || !g_api.decode_video || !g_api.decode_audio ||
        !g_api.seek || !g_api.close) {
        dlclose(g_dl);
        g_dl = NULL;
        return false;
    }
    if (g_api.get_abi_version)
        g_api.get_abi_version();
    g_api_ready = true;
    return true;
}

static pthread_mutex_t g_vp_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_vp_vthread;
static pthread_t       g_vp_athread;
static bool            g_vp_active = false;
static bool            g_vp_stop = false;
static bool            g_vp_playing = false;
static bool            g_vp_eof = false;
static bool            g_vp_has_seek = false;
static int64_t         g_vp_seek_target = 0;
static int             g_vp_vol_pct = 70;
static int64_t         g_vp_pos_ms = 0;
static int64_t         g_vp_dur_ms = 0;
static int             g_vp_w = 0;
static int             g_vp_h = 0;
static char            g_vp_title[128] = "";
static y1vid_ctx      *g_vp_ctx = NULL;
static uint16_t       *g_vp_frame = NULL;
static bool            g_vp_frame_ready = false;

static int64_t vp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static pthread_cond_t g_vp_cond = PTHREAD_COND_INITIALIZER;

static void vp_apply_volume(int vol_pct)
{
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    /* inni_audio_set_hp_analog_gain expects 0..7 (0=quietest, 7=+6dB loudest) */
    int idx = (vol_pct == 0) ? 0 : (1 + (vol_pct * 6) / 100);
    if (idx < 0) idx = 0;
    if (idx > 7) idx = 7;
    inni_audio_set_hp_analog_gain(idx, idx);
}

static void vp_scale_pcm(int16_t *pcm, int frames, int vol_pct)
{
    if (vol_pct >= 100) return;
    if (vol_pct <= 0) {
        memset(pcm, 0, (size_t)frames * 4);
        return;
    }
    int32_t q12 = (vol_pct * 4096) / 100;
    int n = frames * 2;
    for (int i = 0; i < n; i++)
        pcm[i] = (int16_t)(((int32_t)pcm[i] * q12) >> 12);
}

static void *vp_audio_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -8);

    int16_t pcm[1024 * 2];
    bool audio_opened = false;
    bool wl_held = false;
    int last_vol = -1;

    while (1) {
        bool playing = false;
        int vol = 70;
        pthread_mutex_lock(&g_vp_mtx);
        while (!g_vp_stop && (!g_vp_playing || g_vp_eof)) {
            if (audio_opened) {
                pthread_mutex_unlock(&g_vp_mtx);
                inni_audio_set_dma_running(false);
                inni_audio_close();
                audio_opened = false;
                pthread_mutex_lock(&g_vp_mtx);
            }
            if (wl_held) {
                pthread_mutex_unlock(&g_vp_mtx);
                inni_audio_wake_lock(false);
                wl_held = false;
                pthread_mutex_lock(&g_vp_mtx);
            }
            if (g_vp_stop || (g_vp_playing && !g_vp_eof))
                break;
            pthread_cond_wait(&g_vp_cond, &g_vp_mtx);
        }
        if (g_vp_stop) {
            pthread_mutex_unlock(&g_vp_mtx);
            break;
        }
        playing = g_vp_playing && !g_vp_eof;
        vol = g_vp_vol_pct;
        pthread_mutex_unlock(&g_vp_mtx);

        if (!playing)
            continue;

        if (!wl_held) {
            inni_audio_wake_lock(true);
            wl_held = true;
        }

        int64_t apts = 0;
        int got = g_api.decode_audio(g_vp_ctx, pcm, 1024, &apts);
        if (got <= 0) {
            usleep(8000);
            continue;
        }

        if (inni_bt_a2dp_is_streaming()) {
            if (audio_opened) {
                inni_audio_set_dma_running(false);
                inni_audio_close();
                audio_opened = false;
            }
            if (vol != last_vol) {
                uint8_t abs_vol = (uint8_t)((vol * 127 + 50) / 100);
                inni_bt_set_absolute_volume(abs_vol);
                last_vol = vol;
            }
            if (!inni_bt_has_absolute_volume() || vol <= 0)
                vp_scale_pcm(pcm, got, vol);
            size_t bytes = (size_t)got * 4;
            while (!g_vp_stop && inni_bt_a2dp_get_ring_free() < bytes)
                usleep(5000);
            if (!g_vp_stop)
                inni_bt_a2dp_write_pcm(pcm, bytes, 44100);
        } else {
            vp_scale_pcm(pcm, got, vol);
            if (!audio_opened) {
                if (inni_audio_open(44100) == 0) {
                    audio_opened = true;
                    vp_apply_volume(vol);
                    last_vol = vol;
                    inni_audio_set_dma_running(true);
                }
            } else if (vol != last_vol) {
                vp_apply_volume(vol);
                last_vol = vol;
            }
            if (audio_opened) {
                inni_audio_write_pcm(pcm, (size_t)got * 4);
            }
        }
    }

    if (audio_opened) {
        inni_audio_set_dma_running(false);
        inni_audio_close();
    }
    if (wl_held)
        inni_audio_wake_lock(false);
    return NULL;
}

static void *vp_video_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -5);

    uint16_t *scratch = malloc(480 * 360 * sizeof(uint16_t));
    if (!scratch) return NULL;

    int64_t wall_origin = vp_now_ms();
    int64_t pts_origin = 0;
    bool have_origin = false;
    bool boosted = false;

    while (!g_vp_stop) {
        bool playing = false;
        bool do_seek = false;
        int64_t seek_ms = 0;

        pthread_mutex_lock(&g_vp_mtx);
        playing = g_vp_playing;
        do_seek = g_vp_has_seek;
        seek_ms = g_vp_seek_target;
        g_vp_has_seek = false;
        pthread_mutex_unlock(&g_vp_mtx);

        if (do_seek) {
            if (seek_ms < 0) seek_ms = 0;
            if (g_vp_dur_ms > 0 && seek_ms > g_vp_dur_ms) seek_ms = g_vp_dur_ms;
            g_api.seek(g_vp_ctx, seek_ms);
            have_origin = false;
            pthread_mutex_lock(&g_vp_mtx);
            g_vp_eof = false;
            g_vp_pos_ms = seek_ms;
            pthread_mutex_unlock(&g_vp_mtx);
        }

        if (!playing) {
            if (boosted) {
                inni_cpu_boost_for_conversion(false);
                boosted = false;
            }
            have_origin = false;
            pthread_mutex_lock(&g_vp_mtx);
            while (!g_vp_stop && !g_vp_playing && !g_vp_has_seek)
                pthread_cond_wait(&g_vp_cond, &g_vp_mtx);
            pthread_mutex_unlock(&g_vp_mtx);
            continue;
        }

        if (!boosted) {
            inni_cpu_boost_for_conversion(true);
            boosted = true;
        }

        int drop = 0;
        if (have_origin) {
            int64_t target_pts = pts_origin + (vp_now_ms() - wall_origin);
            if (target_pts - g_vp_pos_ms > 60)
                drop = 1; /* Drop non-ref B-frames when >60ms behind to stay in A/V sync */
        }

        int64_t pts_ms = g_vp_pos_ms;
        int rc = g_api.decode_video(g_vp_ctx, scratch, &pts_ms, drop);
        if (rc == 1) {
            if (!have_origin) {
                wall_origin = vp_now_ms();
                pts_origin = pts_ms;
                have_origin = true;
            } else {
                int64_t due_wall = wall_origin + (pts_ms - pts_origin);
                int64_t now = vp_now_ms();
                if (due_wall > now + 2 && due_wall - now < 500) {
                    usleep((useconds_t)((due_wall - now) * 1000LL));
                } else if (now > due_wall + 400) {
                    /* Re-anchor after large stall/seek */
                    wall_origin = now;
                    pts_origin = pts_ms;
                }
            }
            pthread_mutex_lock(&g_vp_mtx);
            if (g_vp_frame) {
                memcpy(g_vp_frame, scratch, 480 * 360 * sizeof(uint16_t));
                g_vp_frame_ready = true;
            }
            g_vp_pos_ms = pts_ms;
            pthread_mutex_unlock(&g_vp_mtx);
        } else if (rc == 0) {
            pthread_mutex_lock(&g_vp_mtx);
            g_vp_eof = true;
            g_vp_playing = false;
            pthread_mutex_unlock(&g_vp_mtx);
            usleep(30000);
        } else {
            usleep(5000);
        }
    }

    if (boosted)
        inni_cpu_boost_for_conversion(false);
    free(scratch);
    return NULL;
}

bool video_player_open(const struct video_item *item, int volume_pct)
{
    if (!item || !item->path[0]) return false;
    video_player_close();
    if (!load_video_lib()) return false;

    g_vp_frame = calloc(480 * 360, sizeof(uint16_t));
    if (!g_vp_frame) return false;

    y1vid_ctx *ctx = g_api.open(item->path, 480, 360, Y1VID_SCALE_FIT, 44100);
    if (!ctx) {
        free(g_vp_frame);
        g_vp_frame = NULL;
        return false;
    }

    struct y1vid_meta meta;
    memset(&meta, 0, sizeof(meta));
    if (g_api.get_meta)
        g_api.get_meta(ctx, &meta);

    pthread_mutex_lock(&g_vp_mtx);
    g_vp_ctx = ctx;
    g_vp_stop = false;
    g_vp_active = true;
    g_vp_playing = true;
    g_vp_eof = false;
    g_vp_has_seek = false;
    g_vp_vol_pct = volume_pct;
    g_vp_pos_ms = 0;
    g_vp_dur_ms = (g_api.get_duration_ms ? g_api.get_duration_ms(ctx) : 0);
    if (g_vp_dur_ms <= 0) g_vp_dur_ms = item->duration_ms;
    g_vp_w = meta.width;
    g_vp_h = meta.height;
    snprintf(g_vp_title, sizeof(g_vp_title), "%s", item->title);
    g_vp_frame_ready = false;
    pthread_mutex_unlock(&g_vp_mtx);

    pthread_create(&g_vp_vthread, NULL, vp_video_worker, NULL);
    pthread_create(&g_vp_athread, NULL, vp_audio_worker, NULL);
    return true;
}

void video_player_close(void)
{
    if (!g_vp_active) return;
    pthread_mutex_lock(&g_vp_mtx);
    g_vp_stop = true;
    pthread_cond_broadcast(&g_vp_cond);
    pthread_mutex_unlock(&g_vp_mtx);
    pthread_join(g_vp_vthread, NULL);
    pthread_join(g_vp_athread, NULL);
    if (g_vp_ctx && g_api.close) {
        g_api.close(g_vp_ctx);
        g_vp_ctx = NULL;
    }
    free(g_vp_frame);
    g_vp_frame = NULL;
    g_vp_frame_ready = false;
    g_vp_active = false;
    g_vp_playing = false;
    inni_audio_wake_lock(false);
}

void video_player_toggle_pause(void)
{
    pthread_mutex_lock(&g_vp_mtx);
    if (g_vp_eof) {
        g_vp_has_seek = true;
        g_vp_seek_target = 0;
        g_vp_eof = false;
        g_vp_playing = true;
    } else {
        g_vp_playing = !g_vp_playing;
    }
    pthread_cond_broadcast(&g_vp_cond);
    pthread_mutex_unlock(&g_vp_mtx);
}

void video_player_seek_delta_ms(int64_t delta_ms)
{
    pthread_mutex_lock(&g_vp_mtx);
    int64_t base = g_vp_has_seek ? g_vp_seek_target : g_vp_pos_ms;
    int64_t target = base + delta_ms;
    if (target < 0) target = 0;
    if (g_vp_dur_ms > 0 && target > g_vp_dur_ms) target = g_vp_dur_ms;
    g_vp_seek_target = target;
    g_vp_has_seek = true;
    pthread_cond_broadcast(&g_vp_cond);
    pthread_mutex_unlock(&g_vp_mtx);
}

void video_player_set_volume(int vol_pct)
{
    pthread_mutex_lock(&g_vp_mtx);
    g_vp_vol_pct = vol_pct;
    pthread_mutex_unlock(&g_vp_mtx);
}

bool video_player_is_active(void)
{
    return g_vp_active;
}

void video_player_get_status(struct video_playback_status *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_vp_mtx);
    out->active  = g_vp_active;
    out->playing = g_vp_playing;
    out->eof     = g_vp_eof;
    out->pos_ms  = g_vp_pos_ms;
    out->dur_ms  = g_vp_dur_ms;
    out->width   = g_vp_w;
    out->height  = g_vp_h;
    snprintf(out->title, sizeof(out->title), "%s", g_vp_title);
    pthread_mutex_unlock(&g_vp_mtx);
}

bool video_player_copy_frame(uint16_t *dst_480x360)
{
    if (!dst_480x360) return false;
    bool ok = false;
    pthread_mutex_lock(&g_vp_mtx);
    if (g_vp_frame && g_vp_frame_ready) {
        memcpy(dst_480x360, g_vp_frame, 480 * 360 * sizeof(uint16_t));
        ok = true;
    }
    pthread_mutex_unlock(&g_vp_mtx);
    return ok;
}
