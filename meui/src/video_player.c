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
#include <errno.h>
#include <sys/stat.h>
#include <sys/resource.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>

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
static bool            g_vp_native = false;
static uint32_t        g_vp_seek_gen = 0;

struct ni_vp;
static struct ni_vp   *g_ni_vp = NULL;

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

/* =========================================================================
 * Native InniLib Hardware Video Engine (FFmpeg MOV/MP4 demux + audio)
 * ========================================================================= */
#define NI_FRAME_PIXELS (480 * 360)
#define NI_FRAME_BYTES  (NI_FRAME_PIXELS * sizeof(uint16_t))
#define NI_QUEUE_SLOTS  6
#define NI_QUEUE_DEPTH  4

struct ni_qframe {
    uint16_t *rgb;
    int64_t   pts_ms;
    bool      used;
};

struct ni_vp {
    char              path[512];
    AVFormatContext  *fmt;
    AVPacket         *pkt;
    inni_video_decoder *dec;
    int               video_stream;
    int               width;
    int               height;
    int               fps_x100;
    int64_t           step_ms;
    bool              y1_order;
    bool              is_h264;
    int               nalu_len;
    uint8_t          *au_buf;
    size_t            au_cap;
    struct ni_qframe  q[NI_QUEUE_SLOTS];
    int               q_count;
    int               reorder_depth;
    uint16_t         *scratch;
    uint16_t         *pending_rgb;
    int64_t           pending_pts_ms;
    bool              pending;
    int               last_src_w;
    int               last_src_h;
    int               scaled_w;
    int               scaled_h;
    int               dst_x;
    int               dst_y;
    int               x_map[480];
    int               y_map[360];
    int64_t           seq_pts_ms;
    int64_t           fallback_pts_ms;
    bool              demux_eof;
    bool              fatal;
};

static int ni_h264_nalu_len(const uint8_t *ext, int sz)
{
    if (ext && sz >= 7 && ext[0] == 1 && (ext[5] & 0xE0) == 0xE0)
        return (ext[4] & 3) + 1;
    return 4;
}

static const uint8_t *ni_h264_to_annexb(struct ni_vp *nv, const uint8_t *data,
                                        int size, size_t *out_size)
{
    *out_size = 0;
    if (!data || size <= 0) return NULL;

    if (size >= 3 && data[0] == 0 && data[1] == 0 &&
        (data[2] == 1 || (size >= 4 && data[2] == 0 && data[3] == 1))) {
        *out_size = (size_t)size;
        return data;
    }

    int len_sz = (nv->nalu_len >= 1 && nv->nalu_len <= 4) ? nv->nalu_len : 4;
    int pos = 0;
    size_t need = 0;
    while (pos + len_sz <= size) {
        uint32_t n = 0;
        for (int i = 0; i < len_sz; i++)
            n = (n << 8) | data[pos + i];
        pos += len_sz;
        if (n == 0 || pos + (int)n > size) break;
        need += 4 + (size_t)n;
        pos += (int)n;
    }
    if (need == 0) return NULL;

    if (need > nv->au_cap) {
        uint8_t *nb = realloc(nv->au_buf, need);
        if (!nb) return NULL;
        nv->au_buf = nb;
        nv->au_cap = need;
    }

    pos = 0;
    size_t w = 0;
    while (pos + len_sz <= size) {
        uint32_t n = 0;
        for (int i = 0; i < len_sz; i++)
            n = (n << 8) | data[pos + i];
        pos += len_sz;
        if (n == 0 || pos + (int)n > size) break;
        nv->au_buf[w++] = 0;
        nv->au_buf[w++] = 0;
        nv->au_buf[w++] = 0;
        nv->au_buf[w++] = 1;
        memcpy(nv->au_buf + w, data + pos, (size_t)n);
        w += n;
        pos += (int)n;
    }
    *out_size = w;
    return w > 0 ? nv->au_buf : NULL;
}

static void ni_compute_scale(struct ni_vp *nv, int src_w, int src_h)
{
    nv->last_src_w = src_w;
    nv->last_src_h = src_h;
    if (src_w <= 0 || src_h <= 0) {
        nv->scaled_w = 480;
        nv->scaled_h = 360;
        nv->dst_x = 0;
        nv->dst_y = 0;
        return;
    }
    if (src_w * 360 > 480 * src_h) {
        nv->scaled_w = 480;
        nv->scaled_h = (src_h * 480) / src_w;
    } else {
        nv->scaled_h = 360;
        nv->scaled_w = (src_w * 360) / src_h;
    }
    nv->scaled_w = (nv->scaled_w + 1) & ~1;
    nv->scaled_h = (nv->scaled_h + 1) & ~1;
    if (nv->scaled_w < 2) nv->scaled_w = 2;
    if (nv->scaled_h < 2) nv->scaled_h = 2;
    if (nv->scaled_w > 480) nv->scaled_w = 480;
    if (nv->scaled_h > 360) nv->scaled_h = 360;
    nv->dst_x = (480 - nv->scaled_w) / 2;
    nv->dst_y = (360 - nv->scaled_h) / 2;

    uint32_t step_x = ((uint32_t)src_w << 16) / (uint32_t)nv->scaled_w;
    uint32_t step_y = ((uint32_t)src_h << 16) / (uint32_t)nv->scaled_h;
    for (int dx = 0; dx < 480; dx++) {
        int rel = dx - nv->dst_x;
        if (rel < 0) rel = 0;
        int sx = (int)(((uint32_t)rel * step_x) >> 16);
        if (sx >= src_w) sx = src_w - 1;
        nv->x_map[dx] = sx;
    }
    for (int dy = 0; dy < 360; dy++) {
        int rel = dy - nv->dst_y;
        if (rel < 0) rel = 0;
        int sy = (int)(((uint32_t)rel * step_y) >> 16);
        if (sy >= src_h) sy = src_h - 1;
        nv->y_map[dy] = sy;
    }
}

static void ni_yuv_blit(struct ni_vp *nv, const struct inni_video_frame *f,
                        uint16_t *dst)
{
    if (!nv || !f || !dst || f->format != INNI_VIDEO_FMT_YUV420P)
        return;
    if (!f->y || !f->u || !f->v || f->width <= 0 || f->height <= 0)
        return;

    if (f->width != nv->last_src_w || f->height != nv->last_src_h)
        ni_compute_scale(nv, f->width, f->height);

    memset(dst, 0, NI_FRAME_BYTES);
    int x_start = nv->dst_x;
    int x_end = nv->dst_x + nv->scaled_w;
    int y_start = nv->dst_y;
    int y_end = nv->dst_y + nv->scaled_h;
    if (x_start < 0) x_start = 0;
    if (y_start < 0) y_start = 0;
    if (x_end > 480) x_end = 480;
    if (y_end > 360) y_end = 360;

    for (int dy = y_start; dy < y_end; dy++) {
        int sy = nv->y_map[dy];
        const uint8_t *y_row = f->y + (size_t)sy * (size_t)f->y_stride;
        const uint8_t *u_row = f->u + (size_t)(sy >> 1) * (size_t)f->u_stride;
        const uint8_t *v_row = f->v + (size_t)(sy >> 1) * (size_t)f->v_stride;
        uint16_t *dst_row = dst + (size_t)dy * 480;
        for (int dx = x_start; dx < x_end; dx++) {
            int sx = nv->x_map[dx];
            int cx = sx >> 1;
            int yv = (int)y_row[sx] - 16;
            int u = (int)u_row[cx] - 128;
            int v = (int)v_row[cx] - 128;
            int r = (298 * yv + 409 * v + 128) >> 8;
            int g = (298 * yv - 100 * u - 208 * v + 128) >> 8;
            int b = (298 * yv + 516 * u + 128) >> 8;
            if (r < 0) r = 0; else if (r > 255) r = 255;
            if (g < 0) g = 0; else if (g > 255) g = 255;
            if (b < 0) b = 0; else if (b > 255) b = 255;
            dst_row[dx] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

static int ni_read_video_au(struct ni_vp *nv, const uint8_t **au,
                            size_t *au_size, int64_t *pts_ms)
{
    AVStream *st = nv->fmt->streams[nv->video_stream];
    for (;;) {
        int r = av_read_frame(nv->fmt, nv->pkt);
        if (r < 0)
            return 0;
        if (nv->pkt->stream_index != nv->video_stream || nv->pkt->size <= 0) {
            av_packet_unref(nv->pkt);
            continue;
        }
        int64_t pts = AV_NOPTS_VALUE;
        if (nv->pkt->pts != AV_NOPTS_VALUE)
            pts = av_rescale_q(nv->pkt->pts, st->time_base, (AVRational){1, 1000});
        else if (nv->pkt->dts != AV_NOPTS_VALUE)
            pts = av_rescale_q(nv->pkt->dts, st->time_base, (AVRational){1, 1000});
        if (pts == AV_NOPTS_VALUE) {
            pts = nv->fallback_pts_ms;
            nv->fallback_pts_ms += nv->step_ms;
        }
        if (pts < 0) pts = 0;

        if (nv->is_h264) {
            const uint8_t *buf = ni_h264_to_annexb(nv, nv->pkt->data,
                                                  nv->pkt->size, au_size);
            if (!buf || *au_size == 0) {
                av_packet_unref(nv->pkt);
                continue;
            }
            *au = buf;
        } else {
            *au = nv->pkt->data;
            *au_size = (size_t)nv->pkt->size;
        }
        *pts_ms = pts;
        return 1;
    }
}

static bool ni_q_push_frame(struct ni_vp *nv, const struct inni_video_frame *f,
                            int64_t pts_ms)
{
    for (int i = 0; i < NI_QUEUE_SLOTS; i++) {
        if (!nv->q[i].used) {
            if (!nv->q[i].rgb)
                return false;
            ni_yuv_blit(nv, f, nv->q[i].rgb);
            nv->q[i].pts_ms = pts_ms;
            nv->q[i].used = true;
            nv->q_count++;
            return true;
        }
    }
    return false;
}

static bool ni_q_pop(struct ni_vp *nv, uint16_t *out_rgb, int64_t *pts_ms)
{
    int best = -1;
    for (int i = 0; i < NI_QUEUE_SLOTS; i++) {
        if (!nv->q[i].used) continue;
        if (best < 0 || nv->q[i].pts_ms < nv->q[best].pts_ms)
            best = i;
    }
    if (best < 0) return false;
    if (out_rgb) memcpy(out_rgb, nv->q[best].rgb, NI_FRAME_BYTES);
    if (pts_ms) *pts_ms = nv->q[best].pts_ms;
    nv->q[best].used = false;
    nv->q_count--;
    return true;
}

static void ni_q_clear(struct ni_vp *nv)
{
    for (int i = 0; i < NI_QUEUE_SLOTS; i++)
        nv->q[i].used = false;
    nv->q_count = 0;
}

static int ni_next_display_frame(struct ni_vp *nv, uint16_t *out_rgb,
                                 int64_t *out_pts_ms)
{
    if (nv->fatal) return -EIO;

    if (nv->pending && nv->pending_rgb) {
        memcpy(out_rgb, nv->pending_rgb, NI_FRAME_BYTES);
        *out_pts_ms = nv->pending_pts_ms;
        nv->pending = false;
        return 1;
    }

    for (int guard = 0; guard < 4096; guard++) {
        if (!nv->y1_order) {
            if (nv->q_count > nv->reorder_depth ||
                (nv->demux_eof && nv->q_count > 0) ||
                nv->q_count >= NI_QUEUE_SLOTS) {
                return ni_q_pop(nv, out_rgb, out_pts_ms) ? 1 : 0;
            }
        }

        if (nv->demux_eof) {
            if (!nv->y1_order)
                return ni_q_pop(nv, out_rgb, out_pts_ms) ? 1 : 0;
            struct inni_video_frame f;
            memset(&f, 0, sizeof(f));
            int rc = inni_video_decode(nv->dec, NULL, 0, nv->seq_pts_ms, &f);
            if (rc == 1) {
                if (f.width > 0) nv->width = f.width;
                if (f.height > 0) nv->height = f.height;
                ni_yuv_blit(nv, &f, out_rgb);
                *out_pts_ms = nv->seq_pts_ms;
                nv->seq_pts_ms += nv->step_ms;
                return 1;
            }
            if (rc == 0) return 0;
            if (rc == -EAGAIN) return rc;
            nv->fatal = true;
            return rc;
        }

        const uint8_t *au = NULL;
        size_t au_size = 0;
        int64_t pts = 0;
        int gr = ni_read_video_au(nv, &au, &au_size, &pts);
        if (gr <= 0) {
            nv->demux_eof = true;
            continue;
        }

        struct inni_video_frame f;
        memset(&f, 0, sizeof(f));
        int rc = inni_video_decode(nv->dec, au, au_size, pts, &f);
        av_packet_unref(nv->pkt);
        if (rc == -ENODATA)
            continue;
        if (rc < 0) {
            if (rc == -EAGAIN) return rc;
            nv->fatal = true;
            return rc;
        }
        if (rc == 0)
            continue;

        if (f.width > 0) nv->width = f.width;
        if (f.height > 0) nv->height = f.height;
        if (nv->y1_order) {
            ni_yuv_blit(nv, &f, out_rgb);
            *out_pts_ms = nv->seq_pts_ms;
            nv->seq_pts_ms += nv->step_ms;
            return 1;
        }
        if (!ni_q_push_frame(nv, &f, pts)) {
            nv->fatal = true;
            return -ENOMEM;
        }
        if (nv->q_count > nv->reorder_depth)
            return ni_q_pop(nv, out_rgb, out_pts_ms) ? 1 : 0;
    }
    return 0;
}

static int ni_vp_seek(struct ni_vp *nv, int64_t target_ms)
{
    if (target_ms < 0) target_ms = 0;
    AVStream *st = nv->fmt->streams[nv->video_stream];
    int64_t ts = av_rescale_q(target_ms, (AVRational){1, 1000}, st->time_base);
    int r = av_seek_frame(nv->fmt, nv->video_stream, ts, AVSEEK_FLAG_BACKWARD);
    if (nv->dec)
        (void)inni_video_flush(nv->dec);
    ni_q_clear(nv);
    nv->pending = false;
    nv->demux_eof = false;
    nv->fatal = false;
    nv->fallback_pts_ms = target_ms;
    nv->seq_pts_ms = target_ms;
    return r;
}

static void ni_vp_free(struct ni_vp *nv)
{
    if (!nv) return;
    for (int i = 0; i < NI_QUEUE_SLOTS; i++)
        free(nv->q[i].rgb);
    free(nv->pending_rgb);
    free(nv->scratch);
    free(nv->au_buf);
    if (nv->pkt)
        av_packet_free(&nv->pkt);
    if (nv->dec)
        inni_video_close(nv->dec);
    if (nv->fmt)
        avformat_close_input(&nv->fmt);
    free(nv);
}

struct ni_audio {
    AVFormatContext *fmt;
    int              stream_idx;
    AVCodecContext  *ctx;
    SwrContext      *swr;
    AVPacket        *pkt;
    AVFrame         *frm;
    int16_t         *pcm;
    size_t           pcm_cap;
    size_t           pcm_rd;
    size_t           pcm_len;
    bool             eof;
    bool             flushed_demux;
};

static void ni_audio_close(struct ni_audio *a)
{
    if (!a) return;
    if (a->swr) swr_free(&a->swr);
    if (a->ctx) avcodec_free_context(&a->ctx);
    if (a->fmt) avformat_close_input(&a->fmt);
    if (a->pkt) av_packet_free(&a->pkt);
    if (a->frm) av_frame_free(&a->frm);
    free(a->pcm);
    memset(a, 0, sizeof(*a));
}

static bool ni_audio_open(struct ni_audio *a, const char *path)
{
    memset(a, 0, sizeof(*a));
    if (!path || !path[0]) return false;
    if (avformat_open_input(&a->fmt, path, NULL, NULL) < 0) {
        ni_audio_close(a);
        return false;
    }
    if (avformat_find_stream_info(a->fmt, NULL) < 0) {
        ni_audio_close(a);
        return false;
    }
    int si = av_find_best_stream(a->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (si < 0) {
        ni_audio_close(a);
        return false;
    }
    a->stream_idx = si;
    AVStream *st = a->fmt->streams[si];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        ni_audio_close(a);
        return false;
    }
    a->ctx = avcodec_alloc_context3(dec);
    if (!a->ctx || avcodec_parameters_to_context(a->ctx, st->codecpar) < 0 ||
        avcodec_open2(a->ctx, dec, NULL) < 0) {
        ni_audio_close(a);
        return false;
    }

    int in_sr = a->ctx->sample_rate > 0 ? a->ctx->sample_rate : 44100;
    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_ch = a->ctx->ch_layout;
    if (in_ch.nb_channels <= 0)
        av_channel_layout_default(&in_ch, 2);
    if (a->ctx->sample_fmt == AV_SAMPLE_FMT_S16 &&
        in_ch.nb_channels == 2 && in_sr == 44100) {
        a->swr = NULL;
    } else if (swr_alloc_set_opts2(&a->swr,
                                   &out_ch, AV_SAMPLE_FMT_S16, 44100,
                                   &in_ch, a->ctx->sample_fmt, in_sr,
                                   0, NULL) < 0 ||
               swr_init(a->swr) < 0) {
        ni_audio_close(a);
        return false;
    }

    a->pkt = av_packet_alloc();
    a->frm = av_frame_alloc();
    a->pcm_cap = 16384;
    a->pcm = malloc(a->pcm_cap * 2 * sizeof(int16_t));
    if (!a->pkt || !a->frm || !a->pcm) {
        ni_audio_close(a);
        return false;
    }
    return true;
}

static bool ni_audio_append_pcm(struct ni_audio *a, AVFrame *frm)
{
    int out_samples = a->swr ? swr_get_out_samples(a->swr, frm->nb_samples)
                             : frm->nb_samples;
    if (out_samples <= 0) return true;
    if (a->pcm_rd > 0) {
        size_t rem = a->pcm_len - a->pcm_rd;
        if (rem > 0)
            memmove(a->pcm, a->pcm + a->pcm_rd * 2, rem * 2 * sizeof(int16_t));
        a->pcm_len = rem;
        a->pcm_rd = 0;
    }
    if (a->pcm_len + (size_t)out_samples > a->pcm_cap) {
        size_t nc = a->pcm_cap * 2;
        while (nc < a->pcm_len + (size_t)out_samples) nc *= 2;
        int16_t *np = realloc(a->pcm, nc * 2 * sizeof(int16_t));
        if (!np) return false;
        a->pcm = np;
        a->pcm_cap = nc;
    }
    if (!a->swr) {
        memcpy(a->pcm + a->pcm_len * 2, frm->extended_data[0],
               (size_t)out_samples * 2 * sizeof(int16_t));
        a->pcm_len += (size_t)out_samples;
        return true;
    }
    uint8_t *dst[1] = { (uint8_t *)(a->pcm + a->pcm_len * 2) };
    int conv = swr_convert(a->swr, dst, out_samples,
                           (const uint8_t **)frm->extended_data, frm->nb_samples);
    if (conv > 0)
        a->pcm_len += (size_t)conv;
    return true;
}

static size_t ni_audio_read_frames(struct ni_audio *a, int16_t *out_stereo,
                                   size_t want_frames)
{
    while ((a->pcm_len - a->pcm_rd) < want_frames && !a->eof) {
        int rc = avcodec_receive_frame(a->ctx, a->frm);
        if (rc == 0) {
            ni_audio_append_pcm(a, a->frm);
            av_frame_unref(a->frm);
            continue;
        }
        if (rc == AVERROR_EOF) {
            a->eof = true;
            break;
        }
        if (rc != AVERROR(EAGAIN)) {
            a->eof = true;
            break;
        }
        if (a->flushed_demux) {
            a->eof = true;
            break;
        }
        int r = av_read_frame(a->fmt, a->pkt);
        if (r < 0) {
            avcodec_send_packet(a->ctx, NULL);
            a->flushed_demux = true;
        } else {
            if (a->pkt->stream_index == a->stream_idx)
                avcodec_send_packet(a->ctx, a->pkt);
            av_packet_unref(a->pkt);
        }
    }
    size_t avail = a->pcm_len - a->pcm_rd;
    size_t got = avail < want_frames ? avail : want_frames;
    if (got > 0) {
        memcpy(out_stereo, a->pcm + a->pcm_rd * 2, got * 2 * sizeof(int16_t));
        a->pcm_rd += got;
    }
    return got;
}

static void ni_audio_seek(struct ni_audio *a, int64_t target_ms)
{
    if (!a || !a->fmt) return;
    AVStream *st = a->fmt->streams[a->stream_idx];
    int64_t ts = av_rescale_q(target_ms, (AVRational){1, 1000}, st->time_base);
    av_seek_frame(a->fmt, a->stream_idx, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(a->ctx);
    if (a->swr) swr_init(a->swr);
    a->pcm_rd = 0;
    a->pcm_len = 0;
    a->eof = false;
    a->flushed_demux = false;
}

static void *vp_ni_audio_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -8);

    char path[512];
    path[0] = '\0';
    if (g_ni_vp)
        snprintf(path, sizeof(path), "%s", g_ni_vp->path);
    struct ni_audio *na = calloc(1, sizeof(*na));
    if (na && !ni_audio_open(na, path)) {
        ni_audio_close(na);
        free(na);
        na = NULL;
    }

    int16_t pcm[1024 * 2];
    bool audio_opened = false;
    bool wl_held = false;
    int last_vol = -1;
    uint32_t local_gen = g_vp_seek_gen;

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
        uint32_t gen = g_vp_seek_gen;
        int64_t target = g_vp_seek_target;
        pthread_mutex_unlock(&g_vp_mtx);

        if (gen != local_gen) {
            local_gen = gen;
            if (na) ni_audio_seek(na, target);
        }
        if (!playing)
            continue;

        if (!wl_held) {
            inni_audio_wake_lock(true);
            wl_held = true;
        }

        int got = na ? (int)ni_audio_read_frames(na, pcm, 1024) : 0;
        if (got <= 0) {
            usleep(na ? 8000 : 20000);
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
            if (audio_opened)
                inni_audio_write_pcm(pcm, (size_t)got * 4);
        }
    }

    if (audio_opened) {
        inni_audio_set_dma_running(false);
        inni_audio_close();
    }
    if (wl_held)
        inni_audio_wake_lock(false);
    if (na) {
        ni_audio_close(na);
        free(na);
    }
    return NULL;
}

static void *vp_ni_video_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -5);
    struct ni_vp *nv = g_ni_vp;
    if (!nv) return NULL;

    uint16_t *scratch = malloc(NI_FRAME_BYTES);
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
            (void)ni_vp_seek(nv, seek_ms);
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

        int64_t pts_ms = g_vp_pos_ms;
        int rc = ni_next_display_frame(nv, scratch, &pts_ms);
        if (rc == 1) {
            if (!have_origin) {
                wall_origin = vp_now_ms();
                pts_origin = pts_ms;
                have_origin = true;
            } else {
                int64_t due_wall = wall_origin + (pts_ms - pts_origin);
                int64_t now = vp_now_ms();
                if (due_wall > now + 2 && due_wall - now < 500)
                    usleep((useconds_t)((due_wall - now) * 1000LL));
                else if (now > due_wall + 400) {
                    wall_origin = now;
                    pts_origin = pts_ms;
                }
            }
            pthread_mutex_lock(&g_vp_mtx);
            if (g_vp_frame) {
                memcpy(g_vp_frame, scratch, NI_FRAME_BYTES);
                g_vp_frame_ready = true;
            }
            g_vp_pos_ms = pts_ms;
            if (nv->width > 0) g_vp_w = nv->width;
            if (nv->height > 0) g_vp_h = nv->height;
            pthread_mutex_unlock(&g_vp_mtx);
        } else if (rc == 0) {
            pthread_mutex_lock(&g_vp_mtx);
            g_vp_eof = true;
            g_vp_playing = false;
            pthread_mutex_unlock(&g_vp_mtx);
            usleep(30000);
        } else if (rc == -EAGAIN) {
            usleep(2000);
        } else {
            pthread_mutex_lock(&g_vp_mtx);
            g_vp_eof = true;
            g_vp_playing = false;
            pthread_mutex_unlock(&g_vp_mtx);
            usleep(30000);
        }
    }

    if (boosted)
        inni_cpu_boost_for_conversion(false);
    free(scratch);
    return NULL;
}

static bool vp_try_open_native(const struct video_item *item, int volume_pct)
{
    if (!item || !item->path[0]) return false;
    const char *dot = strrchr(item->path, '.');
    if (dot && strcasecmp(dot, ".mkv") == 0)
        return false;
    if (!inni_video_available())
        return false;

    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, item->path, NULL, NULL) < 0)
        return false;
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vs < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    AVStream *st = fmt->streams[vs];
    enum inni_video_codec codec;
    bool is_h264 = false;
    if (st->codecpar->codec_id == AV_CODEC_ID_H264) {
        codec = INNI_VIDEO_CODEC_H264;
        is_h264 = true;
    } else if (st->codecpar->codec_id == AV_CODEC_ID_MPEG4) {
        codec = INNI_VIDEO_CODEC_MPEG4;
    } else {
        avformat_close_input(&fmt);
        return false;
    }
    if (!inni_video_codec_supported(codec)) {
        avformat_close_input(&fmt);
        return false;
    }
    const struct inni_device_caps *caps = inni_get_caps();
    if (caps) {
        if (caps->video_max_width > 0 && st->codecpar->width > caps->video_max_width) {
            avformat_close_input(&fmt);
            return false;
        }
        if (caps->video_max_height > 0 && st->codecpar->height > caps->video_max_height) {
            avformat_close_input(&fmt);
            return false;
        }
    }

    const uint8_t *extra = st->codecpar->extradata;
    size_t extra_sz = st->codecpar->extradata_size > 0 ?
                      (size_t)st->codecpar->extradata_size : 0;
    struct inni_video_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = codec;
    cfg.width = st->codecpar->width > 0 ? st->codecpar->width : 0;
    cfg.height = st->codecpar->height > 0 ? st->codecpar->height : 0;
    cfg.extradata = extra;
    cfg.extradata_size = extra_sz;
    cfg.max_frames = 0;
    cfg.flags = 0;

    inni_video_decoder *dec = inni_video_open(&cfg);
    if (!dec) {
        avformat_close_input(&fmt);
        return false;
    }

    struct ni_vp *nv = calloc(1, sizeof(*nv));
    if (!nv) {
        inni_video_close(dec);
        avformat_close_input(&fmt);
        return false;
    }
    snprintf(nv->path, sizeof(nv->path), "%s", item->path);
    nv->fmt = fmt;
    nv->video_stream = vs;
    nv->dec = dec;
    nv->width = st->codecpar->width;
    nv->height = st->codecpar->height;
    nv->is_h264 = is_h264;
    nv->y1_order = (inni_video_backend() == INNI_VIDEO_BACKEND_Y1_MTK);
    nv->reorder_depth = NI_QUEUE_DEPTH;
    nv->nalu_len = is_h264 ? ni_h264_nalu_len(extra, (int)extra_sz) : 4;

    AVRational fr = av_guess_frame_rate(fmt, st, NULL);
    if (fr.num <= 0 || fr.den <= 0) fr = st->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = (AVRational){30, 1};
    int fps_x100 = (int)(((int64_t)fr.num * 100 + fr.den / 2) / fr.den);
    if (fps_x100 < 100) fps_x100 = 100;
    if (fps_x100 > 12000) fps_x100 = 12000;
    nv->fps_x100 = fps_x100;
    nv->step_ms = 100000 / fps_x100;
    if (nv->step_ms <= 0) nv->step_ms = 33;

    nv->pkt = av_packet_alloc();
    nv->scratch = malloc(NI_FRAME_BYTES);
    if (!nv->pkt || !nv->scratch) {
        ni_vp_free(nv);
        return false;
    }
    if (nv->y1_order) {
        nv->pending_rgb = malloc(NI_FRAME_BYTES);
        if (!nv->pending_rgb) {
            ni_vp_free(nv);
            return false;
        }
    } else {
        for (int i = 0; i < NI_QUEUE_SLOTS; i++) {
            nv->q[i].rgb = malloc(NI_FRAME_BYTES);
            if (!nv->q[i].rgb) {
                ni_vp_free(nv);
                return false;
            }
        }
    }

    /* Decode one picture before returning so unsupported streams fall back. */
    bool got_frame = false;
    bool reached_eof = false;
    for (int i = 0; i < 4096; i++) {
        const uint8_t *au = NULL;
        size_t au_size = 0;
        int64_t pts = 0;
        int gr = ni_read_video_au(nv, &au, &au_size, &pts);
        if (gr == 0) {
            reached_eof = true;
            break;
        }
        if (gr < 0) {
            ni_vp_free(nv);
            return false;
        }
        struct inni_video_frame f;
        memset(&f, 0, sizeof(f));
        int rc = inni_video_decode(nv->dec, au, au_size, pts, &f);
        av_packet_unref(nv->pkt);
        if (rc == -ENODATA)
            continue;
        if (rc < 0) {
            ni_vp_free(nv);
            return false;
        }
        if (rc == 1) {
            if (f.width > 0) nv->width = f.width;
            if (f.height > 0) nv->height = f.height;
            if (nv->y1_order) {
                ni_yuv_blit(nv, &f, nv->pending_rgb);
                nv->pending = true;
                nv->pending_pts_ms = pts;
                nv->seq_pts_ms = pts + nv->step_ms;
            } else if (!ni_q_push_frame(nv, &f, pts)) {
                ni_vp_free(nv);
                return false;
            }
            nv->fallback_pts_ms = pts + nv->step_ms;
            got_frame = true;
            break;
        }
    }
    if (!got_frame && reached_eof) {
        ni_vp_free(nv);
        return false;
    }

    int64_t dur_ms = 0;
    if (st->duration != AV_NOPTS_VALUE && st->time_base.den > 0)
        dur_ms = av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000});
    if (dur_ms <= 0 && fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        dur_ms = fmt->duration / 1000;

    g_vp_frame = calloc(NI_FRAME_PIXELS, sizeof(uint16_t));
    if (!g_vp_frame) {
        ni_vp_free(nv);
        return false;
    }

    pthread_mutex_lock(&g_vp_mtx);
    g_vp_native = true;
    g_vp_ctx = NULL;
    g_ni_vp = nv;
    g_vp_stop = false;
    g_vp_active = true;
    g_vp_playing = true;
    g_vp_eof = false;
    g_vp_has_seek = false;
    g_vp_seek_target = 0;
    g_vp_seek_gen = 0;
    g_vp_vol_pct = volume_pct;
    g_vp_pos_ms = 0;
    g_vp_dur_ms = dur_ms > 0 ? dur_ms : item->duration_ms;
    g_vp_w = nv->width;
    g_vp_h = nv->height;
    snprintf(g_vp_title, sizeof(g_vp_title), "%s", item->title);
    g_vp_frame_ready = false;
    pthread_mutex_unlock(&g_vp_mtx);

    pthread_create(&g_vp_vthread, NULL, vp_ni_video_worker, NULL);
    pthread_create(&g_vp_athread, NULL, vp_ni_audio_worker, NULL);
    return true;
}

bool video_player_open(const struct video_item *item, int volume_pct)
{
    if (!item || !item->path[0]) return false;
    video_player_close();
    if (vp_try_open_native(item, volume_pct))
        return true;
    g_vp_native = false;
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
    if (g_vp_native) {
        ni_vp_free(g_ni_vp);
        g_ni_vp = NULL;
        g_vp_native = false;
    }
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
        g_vp_seek_gen++;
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
    g_vp_seek_gen++;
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
