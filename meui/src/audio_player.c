#include "audio_player.h"
#include "innilib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#include "dr_flac.h"

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_thread;
static bool            g_running = false;
static const struct ipod_db *g_db = NULL;

static int             *g_queue = NULL;
static int             *g_orig_queue = NULL;
static int              g_queue_len = 0;
static int              g_queue_pos = 0;
static bool             g_playing = false;
static bool             g_reload_req = false;
static bool             g_stop_req = false;
static bool             g_queue_dirty = false;
static uint32_t         g_start_pos_ms = 0;
static int              g_seek_req_ms = 0;
static bool             g_has_seek_req = false;
static int              g_volume_pct = 70;
static bool             g_shuffle = false;
static enum repeat_mode g_repeat = REPEAT_ALL;
static uint32_t         g_pos_ms = 0;
static uint32_t         g_dur_ms = 0;
static int              g_ab_state = 0; /* 0=off, 1=A set, 2=A-B looping */
static uint32_t         g_ab_a_ms = 0;
static uint32_t         g_ab_b_ms = 0;

#define MEUI_RAM_TRACK_MAX_BYTES (24U * 1024U * 1024U)

struct mem_avio {
    uint8_t *data;
    size_t   size;
    size_t   pos;
};

static int mem_avio_read(void *opaque, uint8_t *buf, int buf_size)
{
    struct mem_avio *m = (struct mem_avio *)opaque;
    if (!m || m->pos >= m->size)
        return AVERROR_EOF;
    size_t rem = m->size - m->pos;
    size_t n = ((size_t)buf_size < rem) ? (size_t)buf_size : rem;
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (int)n;
}

static int64_t mem_avio_seek(void *opaque, int64_t offset, int whence)
{
    struct mem_avio *m = (struct mem_avio *)opaque;
    if (!m)
        return -1;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->size;
    int64_t target = 0;
    int w = whence & ~AVSEEK_FORCE;
    if (w == SEEK_SET)
        target = offset;
    else if (w == SEEK_CUR)
        target = (int64_t)m->pos + offset;
    else if (w == SEEK_END)
        target = (int64_t)m->size + offset;
    else
        return -1;
    if (target < 0 || (uint64_t)target > (uint64_t)m->size)
        return -1;
    m->pos = (size_t)target;
    return target;
}

struct ff_track {
    drflac          *flac;
    uint32_t         flac_in_sr;
    uint32_t         flac_in_ch;
    AVFormatContext *fmt;
    AVIOContext     *avio;
    struct mem_avio *mem_io;
    AVCodecContext  *ctx;
    SwrContext      *swr;
    AVPacket        *pkt;
    AVFrame         *frm;
    int              stream_idx;
    uint32_t         sample_rate;
    uint32_t         dur_ms;
    uint64_t         frames_out;
    bool             eof;
    bool             flushed_demux;
    int16_t         *pcm;
    size_t           pcm_cap;
    size_t           pcm_rd;
    size_t           pcm_len;
};

static void ff_track_close(struct ff_track *t)
{
    if (!t) return;
    if (t->flac) drflac_close(t->flac);
    if (t->pkt) av_packet_free(&t->pkt);
    if (t->frm) av_frame_free(&t->frm);
    if (t->swr) swr_free(&t->swr);
    if (t->ctx) avcodec_free_context(&t->ctx);
    if (t->fmt) avformat_close_input(&t->fmt);
    if (t->avio) {
        av_freep(&t->avio->buffer);
        avio_context_free(&t->avio);
    }
    if (t->mem_io) {
        free(t->mem_io->data);
        free(t->mem_io);
    }
    free(t->pcm);
    memset(t, 0, sizeof(*t));
}

static uint32_t hw_rate_for_input(uint32_t in_sr)
{
    switch (in_sr) {
    case 8000: case 11025: case 12000: case 16000:
    case 22050: case 24000: case 32000: case 44100: case 48000:
        return in_sr;
    default:
        if (in_sr > 0 && (in_sr % 44100U) == 0)
            return 44100;
        return 48000;
    }
}

static bool ff_track_open(struct ff_track *t, const char *path)
{
    memset(t, 0, sizeof(*t));
    if (!path || !*path) return false;

    const char *dot = strrchr(path, '.');
    if (dot && strcasecmp(dot, ".flac") == 0) {
        drflac *fl = drflac_open_file(path, NULL);
        if (!fl) return false;
        t->flac = fl;
        uint32_t in_sr = fl->sampleRate > 0 ? fl->sampleRate : 44100;
        uint32_t in_ch_cnt = fl->channels > 0 ? fl->channels : 2;
        t->flac_in_sr = in_sr;
        t->flac_in_ch = in_ch_cnt;
        t->sample_rate = hw_rate_for_input(in_sr);
        if (fl->totalPCMFrameCount > 0 && in_sr > 0)
            t->dur_ms = (uint32_t)((fl->totalPCMFrameCount * 1000ULL) / in_sr);
        if (in_ch_cnt != 2 || in_sr != t->sample_rate) {
            AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
            AVChannelLayout in_ch;
            av_channel_layout_default(&in_ch, (int)in_ch_cnt);
            if (swr_alloc_set_opts2(&t->swr,
                                    &out_ch, AV_SAMPLE_FMT_S16, (int)t->sample_rate,
                                    &in_ch, AV_SAMPLE_FMT_S16, (int)in_sr,
                                    0, NULL) < 0 ||
                swr_init(t->swr) < 0) {
                ff_track_close(t);
                return false;
            }
            t->pcm_cap = 16384;
            t->pcm = malloc(t->pcm_cap * 2 * sizeof(int16_t));
            if (!t->pcm) {
                ff_track_close(t);
                return false;
            }
        }
        return true;
    }

    /* Open directly with bounded probe/analyze limits so track skips start in <50ms
     * instead of synchronously reading up to 24 MB from MicroSD into RAM. */
    t->fmt = avformat_alloc_context();
    if (t->fmt) {
        t->fmt->probesize = 65536;
        t->fmt->max_analyze_duration = 500000;
        t->fmt->flags |= AVFMT_FLAG_FAST_SEEK;
    }

    if (avformat_open_input(&t->fmt, path, NULL, NULL) < 0) {
        ff_track_close(t);
        return false;
    }
    if (avformat_find_stream_info(t->fmt, NULL) < 0) {
        ff_track_close(t);
        return false;
    }

    int si = av_find_best_stream(t->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (si < 0) {
        ff_track_close(t);
        return false;
    }
    for (unsigned int i = 0; i < t->fmt->nb_streams; i++) {
        if ((int)i != si)
            t->fmt->streams[i]->discard = AVDISCARD_ALL;
    }
    t->stream_idx = si;
    AVStream *st = t->fmt->streams[si];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        ff_track_close(t);
        return false;
    }

    t->ctx = avcodec_alloc_context3(dec);
    if (!t->ctx || avcodec_parameters_to_context(t->ctx, st->codecpar) < 0 ||
        avcodec_open2(t->ctx, dec, NULL) < 0) {
        ff_track_close(t);
        return false;
    }

    uint32_t in_sr = t->ctx->sample_rate > 0 ? (uint32_t)t->ctx->sample_rate : 44100;
    t->sample_rate = hw_rate_for_input(in_sr);
    if (st->duration != AV_NOPTS_VALUE && st->time_base.den > 0) {
        int64_t ms = av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000});
        t->dur_ms = ms > 0 ? (uint32_t)ms : 0;
    } else if (t->fmt->duration != AV_NOPTS_VALUE && t->fmt->duration > 0) {
        t->dur_ms = (uint32_t)(t->fmt->duration / 1000);
    }

    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_ch = t->ctx->ch_layout;
    if (in_ch.nb_channels <= 0)
        av_channel_layout_default(&in_ch, 2);

    /* Bypass libswresample when decoder already produces native stereo S16 at target HW rate */
    if (t->ctx->sample_fmt == AV_SAMPLE_FMT_S16 &&
        in_ch.nb_channels == 2 &&
        in_sr == t->sample_rate) {
        t->swr = NULL;
    } else if (swr_alloc_set_opts2(&t->swr,
                                   &out_ch, AV_SAMPLE_FMT_S16, (int)t->sample_rate,
                                   &in_ch, t->ctx->sample_fmt, (int)in_sr,
                                   0, NULL) < 0 ||
               swr_init(t->swr) < 0) {
        ff_track_close(t);
        return false;
    }

    t->pkt = av_packet_alloc();
    t->frm = av_frame_alloc();
    t->pcm_cap = 16384;
    t->pcm = malloc(t->pcm_cap * 2 * sizeof(int16_t));
    if (!t->pkt || !t->frm || !t->pcm) {
        ff_track_close(t);
        return false;
    }
    return true;
}

static bool ff_track_append_pcm(struct ff_track *t, AVFrame *frm)
{
    int out_samples = t->swr ? swr_get_out_samples(t->swr, frm->nb_samples) : frm->nb_samples;
    if (out_samples <= 0) return true;

    if (t->pcm_rd > 0) {
        size_t rem = t->pcm_len - t->pcm_rd;
        if (rem > 0)
            memmove(t->pcm, t->pcm + t->pcm_rd * 2, rem * 2 * sizeof(int16_t));
        t->pcm_len = rem;
        t->pcm_rd = 0;
    }

    if (t->pcm_len + (size_t)out_samples > t->pcm_cap) {
        size_t nc = t->pcm_cap * 2;
        while (nc < t->pcm_len + (size_t)out_samples) nc *= 2;
        int16_t *np = realloc(t->pcm, nc * 2 * sizeof(int16_t));
        if (!np) return false;
        t->pcm = np;
        t->pcm_cap = nc;
    }

    if (!t->swr) {
        memcpy(t->pcm + t->pcm_len * 2, frm->extended_data[0],
               (size_t)out_samples * 2 * sizeof(int16_t));
        t->pcm_len += (size_t)out_samples;
        return true;
    }

    uint8_t *dst[1] = { (uint8_t *)(t->pcm + t->pcm_len * 2) };
    int conv = swr_convert(t->swr, dst, out_samples,
                           (const uint8_t **)frm->extended_data, frm->nb_samples);
    if (conv > 0)
        t->pcm_len += (size_t)conv;
    return true;
}

static size_t ff_track_read_frames(struct ff_track *t, int16_t *out_stereo, size_t want_frames)
{
    if (t->flac) {
        if (!t->swr) {
            drflac_uint64 got = drflac_read_pcm_frames_s16(t->flac, (drflac_uint64)want_frames, out_stereo);
            if (got == 0) t->eof = true;
            t->frames_out += got;
            return (size_t)got;
        }
        while ((t->pcm_len - t->pcm_rd) < want_frames && !t->eof) {
            uint32_t ch = t->flac_in_ch > 0 ? t->flac_in_ch : 2;
            if (ch > 8) ch = 8;
            int16_t tmp[1024 * 8];
            drflac_uint64 got = drflac_read_pcm_frames_s16(t->flac, 1024, tmp);
            if (got == 0) {
                t->eof = true;
                break;
            }
            int out_s = swr_get_out_samples(t->swr, (int)got);
            if (out_s <= 0) continue;
            if (t->pcm_rd > 0) {
                size_t rem = t->pcm_len - t->pcm_rd;
                if (rem > 0) memmove(t->pcm, t->pcm + t->pcm_rd * 2, rem * 2 * sizeof(int16_t));
                t->pcm_len = rem;
                t->pcm_rd = 0;
            }
            if (t->pcm_len + (size_t)out_s > t->pcm_cap) {
                size_t nc = t->pcm_cap * 2;
                while (nc < t->pcm_len + (size_t)out_s) nc *= 2;
                int16_t *np = realloc(t->pcm, nc * 2 * sizeof(int16_t));
                if (!np) { t->eof = true; break; }
                t->pcm = np;
                t->pcm_cap = nc;
            }
            uint8_t *dst[1] = { (uint8_t *)(t->pcm + t->pcm_len * 2) };
            const uint8_t *src[1] = { (const uint8_t *)tmp };
            int conv = swr_convert(t->swr, dst, out_s, src, (int)got);
            if (conv > 0) t->pcm_len += (size_t)conv;
        }
        size_t avail = t->pcm_len - t->pcm_rd;
        size_t got = avail < want_frames ? avail : want_frames;
        if (got > 0) {
            memcpy(out_stereo, t->pcm + t->pcm_rd * 2, got * 2 * sizeof(int16_t));
            t->pcm_rd += got;
            t->frames_out += got;
        }
        return got;
    }

    while ((t->pcm_len - t->pcm_rd) < want_frames && !t->eof) {
        int rc = avcodec_receive_frame(t->ctx, t->frm);
        if (rc == 0) {
            ff_track_append_pcm(t, t->frm);
            av_frame_unref(t->frm);
            continue;
        }
        if (rc == AVERROR_EOF) {
            t->eof = true;
            break;
        }
        if (rc != AVERROR(EAGAIN)) {
            t->eof = true;
            break;
        }

        if (t->flushed_demux) {
            t->eof = true;
            break;
        }

        int r = av_read_frame(t->fmt, t->pkt);
        if (r < 0) {
            avcodec_send_packet(t->ctx, NULL);
            t->flushed_demux = true;
        } else {
            if (t->pkt->stream_index == t->stream_idx)
                avcodec_send_packet(t->ctx, t->pkt);
            av_packet_unref(t->pkt);
        }
    }

    size_t avail = t->pcm_len - t->pcm_rd;
    size_t got = avail < want_frames ? avail : want_frames;
    if (got > 0) {
        memcpy(out_stereo, t->pcm + t->pcm_rd * 2, got * 2 * sizeof(int16_t));
        t->pcm_rd += got;
        t->frames_out += got;
    }
    return got;
}

static void ff_track_seek_ms(struct ff_track *t, uint32_t target_ms)
{
    if (!t) return;
    if (t->flac) {
        drflac_uint64 target_frame = ((drflac_uint64)target_ms * (drflac_uint64)t->flac_in_sr) / 1000ULL;
        drflac_seek_to_pcm_frame(t->flac, target_frame);
        if (t->swr) swr_init(t->swr);
        t->pcm_rd = 0;
        t->pcm_len = 0;
        t->eof = false;
        t->frames_out = ((uint64_t)target_ms * (uint64_t)t->sample_rate) / 1000ULL;
        return;
    }
    if (!t->fmt) return;
    AVStream *st = t->fmt->streams[t->stream_idx];
    int64_t ts = av_rescale_q((int64_t)target_ms, (AVRational){1, 1000}, st->time_base);
    av_seek_frame(t->fmt, t->stream_idx, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(t->ctx);
    if (t->swr)
        swr_init(t->swr);
    t->pcm_rd = 0;
    t->pcm_len = 0;
    t->eof = false;
    t->flushed_demux = false;
    t->frames_out = ((uint64_t)target_ms * (uint64_t)t->sample_rate) / 1000ULL;
}

static uint32_t ff_track_cur_ms(const struct ff_track *t)
{
    if (!t || t->sample_rate == 0) return 0;
    return (uint32_t)((t->frames_out * 1000ULL) / t->sample_rate);
}

static int volume_pct_to_cb(int vol_pct)
{
    if (vol_pct <= 0) return -740;
    if (vol_pct >= 100) return 60;
    /* Map 0..100% across Rockbox's full 80 dB span (-74.0 dB .. +6.0 dB) */
    return -740 + (vol_pct * 800) / 100;
}

static int volume_pct_to_hp_idx(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    int vol_cb = volume_pct_to_cb(vol_pct);
    if (vol_cb >= 40) return 7; /* +6 dB analog */
    if (vol_cb > 0)   return 6; /* +4 dB analog */
    int idx = ((vol_cb + 740) * 5) / 740;
    if (idx < 0) idx = 0;
    if (idx > 5) idx = 5;
    return idx;
}

static int volume_pct_to_sw_q12(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    if (vol_pct >= 100) return 4096;
    int vol_cb = volume_pct_to_cb(vol_pct);
    /* Above 0 dB (93..100%), keep software PCM at full 0 dBFS so analog PGA handles +4/+6 dB */
    if (vol_cb >= 0) return 4096;
    double sw_db = ((double)vol_cb * 64.0) / 740.0;
    int q12 = (int)(pow(10.0, sw_db / 20.0) * 4096.0 + 0.5);
    if (q12 < 0) q12 = 0;
    if (q12 > 4096) q12 = 4096;
    return q12;
}

static int volume_pct_to_bt_sw_q12(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    if (vol_pct >= 100) return 4096;
    /* Smooth perceptual curve (-48 dB .. 0 dB) for non-Absolute-Volume BT sinks */
    double sw_db = -48.0 * (double)(100 - vol_pct) / 100.0;
    int q12 = (int)(pow(10.0, sw_db / 20.0) * 4096.0 + 0.5);
    if (q12 < 0) q12 = 0;
    if (q12 > 4096) q12 = 4096;
    return q12;
}

static void apply_hw_volume(int vol_pct)
{
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    int gain = volume_pct_to_hp_idx(vol_pct);
    inni_audio_set_hp_analog_gain(gain, gain);
    inni_audio_set_fm_volume_cb(volume_pct_to_cb(vol_pct));
    if (inni_fm_is_powered()) {
        int fm_vol = (vol_pct == 0) ? 0 : ((vol_pct * 15 + 50) / 100);
        if (fm_vol > 15) fm_vol = 15;
        inni_fm_set_volume(fm_vol);
    }
}

static int peek_next_pos_locked(void)
{
    if (!g_queue || g_queue_len <= 0) return -1;
    if (g_repeat == REPEAT_ONE) return g_queue_pos;
    if (g_queue_pos + 1 < g_queue_len) return g_queue_pos + 1;
    if (g_repeat == REPEAT_ALL) return 0;
    return -1;
}

static void scale_stereo_pcm(int16_t *buf, size_t frames, int scale_q12)
{
    size_t n = frames * 2;
    for (size_t i = 0; i < n; i++) {
        int32_t s = ((int32_t)buf[i] * scale_q12) >> 12;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        buf[i] = (int16_t)s;
    }
}

#define PCM_OUT_FRAMES 65536 /* Stereo int16 sample pairs (~1.48s @ 44.1kHz) */
#define PCM_OUT_MASK   (PCM_OUT_FRAMES - 1)

static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_out_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_ctrl_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_out_thread;
static int16_t         g_out_ring[PCM_OUT_FRAMES * 2];
static size_t          g_out_rd = 0;
static size_t          g_out_wr = 0;
static uint32_t        g_out_sr = 44100;
static bool            g_out_playing = false;
static bool            g_out_drain_eof = false;
static bool            g_out_hw_open = false;
static bool            g_out_force_close = false;
static bool            g_rx_active = false;
static int             g_out_vol = 70;
static uint32_t        g_out_gen = 0;
static bool            g_out_hw_flush_req = false;

static int volume_pct_to_active_sw_q12(int vol_pct)
{
    if (!g_rx_active && (inni_bt_is_connected() || inni_bt_a2dp_is_streaming())) {
        if (inni_bt_has_absolute_volume())
            return (vol_pct <= 0) ? 0 : 4096;
        return volume_pct_to_bt_sw_q12(vol_pct);
    }
    return volume_pct_to_sw_q12(vol_pct);
}

static void add_ms_to_ts(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

bool player_is_rx_active(void)
{
    pthread_mutex_lock(&g_out_mtx);
    bool active = g_rx_active;
    pthread_mutex_unlock(&g_out_mtx);
    return active;
}

void player_wait_audio_closed(int timeout_ms)
{
    struct timespec ts;
    add_ms_to_ts(&ts, timeout_ms > 0 ? timeout_ms : 250);
    pthread_mutex_lock(&g_out_mtx);
    if (!g_out_playing) {
        g_out_force_close = true;
        pthread_cond_broadcast(&g_out_cond);
    }
    while (g_out_hw_open && g_running) {
        if (pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts) == ETIMEDOUT)
            break;
    }
    pthread_mutex_unlock(&g_out_mtx);
}

static void out_ring_flush_ex(bool playing, uint32_t sr, int vol, bool hw_flush)
{
    pthread_mutex_lock(&g_out_mtx);
    if (g_rx_active) {
        pthread_mutex_unlock(&g_out_mtx);
        return;
    }
    g_out_rd = 0;
    g_out_wr = 0;
    g_out_gen++;
    if (hw_flush)
        g_out_hw_flush_req = true;
    g_out_drain_eof = false;
    g_out_playing = playing;
    if (playing) g_out_force_close = false;
    if (sr > 0) g_out_sr = sr;
    g_out_vol = vol;
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

static void out_ring_flush(bool playing, uint32_t sr, int vol)
{
    out_ring_flush_ex(playing, sr, vol, true);
}

static void out_ring_flush_immediate_skip(void)
{
    pthread_mutex_lock(&g_out_mtx);
    if (!g_rx_active) {
        g_out_rd = 0;
        g_out_wr = 0;
        g_out_gen++;
        g_out_hw_flush_req = true;
        g_out_drain_eof = false;
    }
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

void player_receiver_set_active(bool active, unsigned long sample_rate)
{
    int vol = 70;
    pthread_mutex_lock(&g_mtx);
    if (active)
        g_playing = false;
    vol = g_volume_pct;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);

    pthread_mutex_lock(&g_out_mtx);
    g_rx_active = active;
    g_out_rd = 0;
    g_out_wr = 0;
    g_out_drain_eof = false;
    g_out_playing = active;
    if (sample_rate > 0)
        g_out_sr = (uint32_t)sample_rate;
    g_out_vol = vol;
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

size_t player_receiver_write_pcm(const int16_t *samples, size_t frames)
{
    if (!samples || frames == 0)
        return 0;
    int vol = 70;
    pthread_mutex_lock(&g_mtx);
    vol = g_volume_pct;
    pthread_mutex_unlock(&g_mtx);

    pthread_mutex_lock(&g_out_mtx);
    if (!g_rx_active) {
        pthread_mutex_unlock(&g_out_mtx);
        return 0;
    }
    g_out_playing = true;
    g_out_vol = vol;
    size_t w = g_out_wr;
    size_t r = g_out_rd;
    size_t written = 0;
    for (size_t i = 0; i < frames; i++) {
        if (((w - r) & PCM_OUT_MASK) >= PCM_OUT_FRAMES - 2)
            break;
        g_out_ring[w * 2 + 0] = samples[i * 2 + 0];
        g_out_ring[w * 2 + 1] = samples[i * 2 + 1];
        w = (w + 1) & PCM_OUT_MASK;
        written++;
    }
    g_out_wr = w;
    if (written > 0)
        pthread_cond_signal(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
    return written;
}

static size_t out_ring_used(void)
{
    pthread_mutex_lock(&g_out_mtx);
    size_t u = (g_out_wr - g_out_rd) & PCM_OUT_MASK;
    pthread_mutex_unlock(&g_out_mtx);
    return u;
}

static void out_ring_push(const int16_t *pcm, size_t frames, uint32_t sr, int vol)
{
    if (!pcm || frames == 0) return;
    pthread_mutex_lock(&g_out_mtx);
    if (sr > 0) g_out_sr = sr;
    g_out_vol = vol;
    g_out_playing = true;
    size_t w = g_out_wr;
    size_t r = g_out_rd;
    for (size_t i = 0; i < frames; i++) {
        if (((w - r) & PCM_OUT_MASK) >= PCM_OUT_FRAMES - 2)
            break;
        g_out_ring[w * 2 + 0] = pcm[i * 2 + 0];
        g_out_ring[w * 2 + 1] = pcm[i * 2 + 1];
        w = (w + 1) & PCM_OUT_MASK;
    }
    g_out_wr = w;
    pthread_cond_signal(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

static uint64_t g_bt_pace_ns = 0;

static uint64_t ap_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool bt_wait_abort(void)
{
    bool abort_wait = false;
    pthread_mutex_lock(&g_mtx);
    if (!g_playing || g_reload_req || g_stop_req || g_has_seek_req)
        abort_wait = true;
    pthread_mutex_unlock(&g_mtx);
    return abort_wait;
}

static void pace_bt_a2dp_write(const int16_t *pcm, size_t frames, uint32_t sr)
{
    if (!pcm || frames == 0) return;
    uint32_t rate = (sr > 0) ? sr : 44100U;
    uint64_t chunk_ns = ((uint64_t)frames * 1000000000ULL) / (uint64_t)rate;
    uint64_t now = ap_now_ns();
    if (g_bt_pace_ns == 0) {
        g_bt_pace_ns = (now > 160000000ULL) ? (now - 160000000ULL) : 0;
    } else if (now > g_bt_pace_ns + 200000000ULL) {
        g_bt_pace_ns = now;
    }

    while (g_running && inni_bt_a2dp_is_streaming()) {
        now = ap_now_ns();
        if (now >= g_bt_pace_ns)
            break;
        if (bt_wait_abort()) return;
        uint64_t rem_ms = (g_bt_pace_ns - now) / 1000000ULL;
        if (rem_ms < 2ULL) rem_ms = 2ULL;
        if (rem_ms > 120ULL) rem_ms = 120ULL;
        struct timespec ts;
        add_ms_to_ts(&ts, (int)rem_ms);
        pthread_mutex_lock(&g_out_mtx);
        if (g_running && g_out_playing && !g_out_hw_flush_req)
            pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts);
        pthread_mutex_unlock(&g_out_mtx);
    }

    while (g_running && inni_bt_a2dp_is_streaming()) {
        if (inni_bt_a2dp_get_ring_free() >= frames) {
            inni_bt_a2dp_write_pcm(pcm, frames * 4, sr);
            g_bt_pace_ns += chunk_ns;
            return;
        }
        if (bt_wait_abort()) return;
        struct timespec ts;
        add_ms_to_ts(&ts, 40);
        pthread_mutex_lock(&g_out_mtx);
        if (g_running && g_out_playing && !g_out_hw_flush_req)
            pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts);
        pthread_mutex_unlock(&g_out_mtx);
    }
}

static void write_smooth_fadeout_and_silence(int16_t last_l, int16_t last_r, uint32_t sr)
{
    /* 10 ms linear fade-out from last sample to 0 + 30 ms zero silence
     * so DAC settles cleanly at 0x0000 before DMA stops (eliminates pause pop). */
    size_t fade_frames = (sr > 0) ? (sr / 100U) : 441U;
    size_t sil_frames  = (sr > 0) ? ((sr * 3U) / 100U) : 1323U;
    if (fade_frames > 512) fade_frames = 512;
    if (sil_frames > 1536) sil_frames = 1536;
    size_t total = fade_frames + sil_frames;
    int16_t ramp[2048 * 2];
    for (size_t i = 0; i < fade_frames; i++) {
        int32_t num = (int32_t)(fade_frames - 1 - i);
        int32_t den = (int32_t)fade_frames;
        ramp[i * 2 + 0] = (int16_t)(((int32_t)last_l * num) / den);
        ramp[i * 2 + 1] = (int16_t)(((int32_t)last_r * num) / den);
    }
    memset(&ramp[fade_frames * 2], 0, sil_frames * 2 * sizeof(int16_t));
    inni_audio_write_pcm(ramp, total * 4);
}

static void *audio_output_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -10);

    int16_t chunk[4096 * 2];
    bool dma_active = false;
    bool hw_dma_running = false;
    bool need_fade_in = true;
    int16_t last_l = 0, last_r = 0;
    uint32_t wired_sr = 0;

    while (g_running) {
        bool playing = false;
        bool drain_eof = false;
        bool do_hw_flush = false;
        uint32_t my_gen = 0;
        uint32_t sr = 44100;
        int vol = 70;
        size_t got = 0;
        bool rx_mode = false;
        bool bt_hold = (inni_bt_get_state() == INNI_BT_STATE_CONNECTING ||
                        (inni_bt_is_connected() && !inni_bt_a2dp_is_streaming()));

        pthread_mutex_lock(&g_out_mtx);
        rx_mode = g_rx_active;
        playing = g_out_playing;
        drain_eof = g_out_drain_eof;
        do_hw_flush = g_out_hw_flush_req;
        g_out_hw_flush_req = false;
        my_gen = g_out_gen;
        sr = g_out_sr;
        vol = g_out_vol;
        if (playing && (!bt_hold || rx_mode)) {
            size_t avail = (g_out_wr - g_out_rd) & PCM_OUT_MASK;
            if (avail > 0) {
                size_t want = avail < 4096 ? avail : 4096;
                size_t r = g_out_rd;
                for (size_t i = 0; i < want; i++) {
                    chunk[i * 2 + 0] = g_out_ring[r * 2 + 0];
                    chunk[i * 2 + 1] = g_out_ring[r * 2 + 1];
                    r = (r + 1) & PCM_OUT_MASK;
                }
                g_out_rd = r;
                got = want;
                if (((g_out_wr - g_out_rd) & PCM_OUT_MASK) <= (PCM_OUT_FRAMES / 2))
                    pthread_cond_broadcast(&g_out_cond);
            } else if (drain_eof) {
                g_out_drain_eof = false;
                g_out_playing = false;
                playing = false;
            }
        }
        pthread_mutex_unlock(&g_out_mtx);

        if (do_hw_flush) {
            g_bt_pace_ns = 0;
            last_l = 0;
            last_r = 0;
            need_fade_in = true;
            if (inni_audio_is_open() && !inni_fm_is_powered() && !inni_audio_get_transparency() && !inni_audio_rec_is_active()) {
                /* Flush stale kernel DMA immediately and pause DMA until new track PCM arrives
                 * so /dev/eac circular ring never replays old samples during track load. */
                inni_audio_flush();
                inni_audio_set_dma_running(false);
                hw_dma_running = false;
            }
        }

        if (playing && bt_hold && !rx_mode) {
            inni_bt_a2dp_request_resume();
            g_bt_pace_ns = 0;
            if (inni_audio_is_open()) {
                inni_audio_set_dma_running(false);
                hw_dma_running = false;
                inni_audio_close();
                wired_sr = 0;
                pthread_mutex_lock(&g_out_mtx);
                g_out_hw_open = false;
                pthread_cond_broadcast(&g_out_cond);
                pthread_mutex_unlock(&g_out_mtx);
            }
            usleep(20000);
            continue;
        }

        if (!playing || got == 0) {
            if (!playing) {
                g_bt_pace_ns = 0;
                /* Smoothly ramp to zero and pad digital silence BEFORE stopping DMA
                 * so DAC never sees an abrupt DC step (eliminates pause pop/glitch). */
                if (hw_dma_running && inni_audio_is_open() && !inni_fm_is_powered() && !inni_audio_get_transparency() && !inni_audio_rec_is_active()) {
                    write_smooth_fadeout_and_silence(last_l, last_r, wired_sr ? wired_sr : sr);
                    inni_audio_set_dma_running(false);
                    hw_dma_running = false;
                    last_l = 0;
                    last_r = 0;
                    need_fade_in = true;
                }
                /* Keep audio open for 30s after pause to accommodate keyclicks without DAC pop/latency,
                 * unless screen-off idle sleep requested an immediate close (g_out_force_close). */
                struct timespec ts;
                add_ms_to_ts(&ts, 30000);
                pthread_mutex_lock(&g_out_mtx);
                while (g_running && !g_out_playing && !g_out_force_close) {
                    int rc = pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts);
                    if (rc == ETIMEDOUT) break;
                }
                bool still_paused = (g_running && !g_out_playing);
                g_out_force_close = false;
                pthread_mutex_unlock(&g_out_mtx);

                if (still_paused) {
                    if (inni_audio_is_open() && !inni_fm_is_powered() && !inni_audio_get_transparency() && !inni_audio_rec_is_active()) {
                        inni_audio_set_dma_running(false);
                        hw_dma_running = false;
                        inni_audio_close();
                        wired_sr = 0;
                    }
                    if (dma_active && !inni_fm_is_powered() && !inni_audio_get_transparency() && !inni_audio_rec_is_active()) {
                        inni_audio_wake_lock(false);
                        inni_audio_set_deep_idle(true);
                        dma_active = false;
                    }
                    pthread_mutex_lock(&g_out_mtx);
                    if (g_out_hw_open) {
                        g_out_hw_open = false;
                        pthread_cond_broadcast(&g_out_cond);
                    }
                    while (g_running && !g_out_playing)
                        pthread_cond_wait(&g_out_cond, &g_out_mtx);
                    pthread_mutex_unlock(&g_out_mtx);
                }
            } else {
                struct timespec ts;
                add_ms_to_ts(&ts, 20);
                pthread_mutex_lock(&g_out_mtx);
                if (g_running && g_out_playing && !g_out_hw_flush_req && ((g_out_wr - g_out_rd) & PCM_OUT_MASK) == 0)
                    pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts);
                pthread_mutex_unlock(&g_out_mtx);
            }
            continue;
        }

        /* Discard stale in-flight chunk if a track skip/flush occurred after dequeue */
        pthread_mutex_lock(&g_out_mtx);
        bool stale = (my_gen != g_out_gen);
        pthread_mutex_unlock(&g_out_mtx);
        if (stale)
            continue;

        if (!dma_active) {
            inni_audio_set_deep_idle(rx_mode ? false : true);
            inni_audio_wake_lock(true);
            dma_active = true;
        }

        if (!rx_mode && (inni_bt_is_connected() || inni_bt_a2dp_is_streaming())) {
            if (inni_audio_is_open()) {
                inni_audio_set_dma_running(false);
                hw_dma_running = false;
                inni_audio_close();
                wired_sr = 0;
                pthread_mutex_lock(&g_out_mtx);
                g_out_hw_open = false;
                pthread_cond_broadcast(&g_out_cond);
                pthread_mutex_unlock(&g_out_mtx);
            }
            if (inni_bt_a2dp_is_streaming()) {
                pace_bt_a2dp_write(chunk, got, sr);
            } else {
                g_bt_pace_ns = 0;
                usleep(10000);
            }
        } else {
            g_bt_pace_ns = 0;
            if (!inni_audio_is_open()) {
                if (inni_audio_open(sr) == 0) {
                    apply_hw_volume(vol);
                    wired_sr = sr;
                    inni_audio_set_dma_running(true);
                    hw_dma_running = true;
                    need_fade_in = true;
                    pthread_mutex_lock(&g_out_mtx);
                    g_out_hw_open = true;
                    pthread_mutex_unlock(&g_out_mtx);
                }
            } else {
                if (wired_sr != sr) {
                    inni_audio_set_sample_rate(sr);
                    wired_sr = sr;
                    need_fade_in = true;
                }
                if (!hw_dma_running) {
                    inni_audio_set_dma_running(true);
                    hw_dma_running = true;
                    need_fade_in = true;
                }
            }
            if (need_fade_in && got > 0) {
                size_t fi_len = (sr > 0) ? (sr / 200U) : 220U; /* 5 ms fade-in */
                if (fi_len > got) fi_len = got;
                for (size_t i = 0; i < fi_len; i++) {
                    int32_t num = (int32_t)i;
                    int32_t den = (int32_t)fi_len;
                    chunk[i * 2 + 0] = (int16_t)(((int32_t)chunk[i * 2 + 0] * num) / den);
                    chunk[i * 2 + 1] = (int16_t)(((int32_t)chunk[i * 2 + 1] * num) / den);
                }
                need_fade_in = false;
            }
            if (inni_audio_is_open()) {
                last_l = chunk[(got - 1) * 2 + 0];
                last_r = chunk[(got - 1) * 2 + 1];
                inni_audio_write_pcm(chunk, got * 4);
            } else {
                usleep(20000);
            }
        }
    }

    if (inni_audio_is_open()) {
        inni_audio_set_dma_running(false);
        inni_audio_close();
    }
    if (dma_active) {
        inni_audio_wake_lock(false);
        inni_audio_set_deep_idle(true);
    }
    pthread_mutex_lock(&g_out_mtx);
    g_out_hw_open = false;
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
    return NULL;
}

static void *audio_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -5);

    struct ff_track cur_tr;
    bool cur_open = false;
    struct ff_track next_tr;
    bool next_open = false;
    int  next_pos = -1;
    int  next_tr_idx = -1;

    uint32_t cur_sr = 44100;
    int16_t out_buf[2304 * 2];
    char cur_rb_path[256] = "";

    while (g_running) {
        bool want_play = false;
        bool need_reload = false;
        bool need_stop = false;
        bool q_dirty = false;
        bool has_seek = false;
        int  seek_delta = 0;
        int  vol_pct = 70;
        int  tr_idx = -1;
        int  planned_next_pos = -1;
        int  planned_next_tr = -1;

        pthread_mutex_lock(&g_mtx);
        want_play = g_playing;
        need_reload = g_reload_req;
        g_reload_req = false;
        need_stop = g_stop_req;
        g_stop_req = false;
        q_dirty = g_queue_dirty;
        g_queue_dirty = false;
        has_seek = g_has_seek_req;
        seek_delta = g_seek_req_ms;
        g_has_seek_req = false;
        g_seek_req_ms = 0;
        vol_pct = (inni_audio_get_active_route() == INNI_AUDIO_ROUTE_SPEAKER)
                  ? inni_audio_get_speaker_volume_pct()
                  : g_volume_pct;
        if (g_queue && g_queue_len > 0 && g_queue_pos >= 0 && g_queue_pos < g_queue_len)
            tr_idx = g_queue[g_queue_pos];
        planned_next_pos = peek_next_pos_locked();
        if (planned_next_pos >= 0 && g_queue)
            planned_next_tr = g_queue[planned_next_pos];
        pthread_mutex_unlock(&g_mtx);

        if ((need_stop || need_reload || q_dirty) && next_open) {
            ff_track_close(&next_tr);
            next_open = false;
            next_pos = -1;
            next_tr_idx = -1;
        }

        if (need_stop) {
            out_ring_flush(false, cur_sr, vol_pct);
            if (cur_open) {
                ff_track_close(&cur_tr);
                cur_open = false;
            }
            usleep(50000);
            continue;
        }

        if (need_reload) {
            out_ring_flush(want_play, cur_sr, vol_pct);
            if (cur_open) {
                ff_track_close(&cur_tr);
                cur_open = false;
            }
            if (tr_idx >= 0 && g_db && tr_idx < g_db->track_count) {
                const struct ipod_track *tr = &g_db->tracks[tr_idx];
                if (ff_track_open(&cur_tr, tr->fs_path)) {
                    /* Coalesce rapid skips: if another skip arrived while opening, skip straight to it */
                    bool superseded = false;
                    pthread_mutex_lock(&g_mtx);
                    if (g_reload_req || g_stop_req)
                        superseded = true;
                    pthread_mutex_unlock(&g_mtx);
                    if (superseded) {
                        ff_track_close(&cur_tr);
                        continue;
                    }
                    cur_open = true;
                    cur_sr = cur_tr.sample_rate;
                    snprintf(cur_rb_path, sizeof(cur_rb_path), "%s", tr->rb_path);
                    uint32_t dur = cur_tr.dur_ms ? cur_tr.dur_ms : tr->duration_ms;

                    out_ring_flush_ex(want_play, cur_sr, vol_pct, false);

                    uint32_t init_pos = 0;
                    pthread_mutex_lock(&g_mtx);
                    init_pos = g_start_pos_ms;
                    g_start_pos_ms = 0;
                    g_pos_ms = init_pos;
                    g_dur_ms = dur;
                    g_ab_state = 0;
                    g_ab_a_ms = 0;
                    g_ab_b_ms = 0;
                    pthread_mutex_unlock(&g_mtx);

                    if (init_pos > 0)
                        ff_track_seek_ms(&cur_tr, init_pos);

                    inni_bt_update_metadata(tr->title, tr->artist, tr->album, dur, init_pos, want_play ? 1 : 2);
                } else {
                    pthread_mutex_lock(&g_mtx);
                    g_playing = false;
                    pthread_mutex_unlock(&g_mtx);
                }
            }
        }

        if (!cur_open || !want_play) {
            pthread_mutex_lock(&g_out_mtx);
            if (!g_rx_active && !g_out_drain_eof) {
                g_out_playing = false;
                pthread_cond_broadcast(&g_out_cond);
            }
            pthread_mutex_unlock(&g_out_mtx);

            pthread_mutex_lock(&g_mtx);
            while (g_running && !g_reload_req && !g_stop_req && !g_has_seek_req &&
                   (!g_playing || g_queue_len == 0)) {
                pthread_cond_wait(&g_ctrl_cond, &g_mtx);
            }
            pthread_mutex_unlock(&g_mtx);
            continue;
        }

        if (has_seek) {
            out_ring_flush(true, cur_sr, vol_pct);
            int64_t cur_ms = (int64_t)ff_track_cur_ms(&cur_tr);
            int64_t target_ms = cur_ms + seek_delta;
            if (target_ms < 0) target_ms = 0;
            ff_track_seek_ms(&cur_tr, (uint32_t)target_ms);
            pthread_mutex_lock(&g_mtx);
            g_pos_ms = (uint32_t)target_ms;
            pthread_mutex_unlock(&g_mtx);
        }

        pthread_mutex_lock(&g_out_mtx);
        g_out_playing = true;
        g_out_vol = vol_pct;
        pthread_cond_signal(&g_out_cond);
        pthread_mutex_unlock(&g_out_mtx);

        /* A/B loop check */
        bool do_ab_loop = false;
        uint32_t ab_target = 0;
        pthread_mutex_lock(&g_mtx);
        if (g_ab_state == 2 && g_ab_b_ms > g_ab_a_ms && g_pos_ms >= g_ab_b_ms) {
            do_ab_loop = true;
            ab_target = g_ab_a_ms;
        }
        pthread_mutex_unlock(&g_mtx);
        if (do_ab_loop) {
            out_ring_flush(true, cur_sr, vol_pct);
            ff_track_seek_ms(&cur_tr, ab_target);
            pthread_mutex_lock(&g_mtx);
            g_pos_ms = ab_target;
            pthread_mutex_unlock(&g_mtx);
            continue;
        }

        /* Burst-decode up to ~1.48s into RAM, then sleep until ring drains below
         * 1/3 capacity so CPU and MicroSD stay in deep idle between bursts. */
        if (out_ring_used() >= PCM_OUT_FRAMES - 4096) {
            while (g_running) {
                bool ab_active = false;
                if (cur_open) {
                    uint32_t dec_ms = ff_track_cur_ms(&cur_tr);
                    uint32_t buf_ms = (uint32_t)(((uint64_t)out_ring_used() * 1000ULL) / (cur_sr > 0 ? cur_sr : 44100));
                    pthread_mutex_lock(&g_mtx);
                    g_pos_ms = (dec_ms > buf_ms) ? (dec_ms - buf_ms) : 0;
                    ab_active = (g_ab_state == 2);
                    bool ab_hit = (ab_active && g_ab_b_ms > g_ab_a_ms && g_pos_ms >= g_ab_b_ms);
                    bool abort_sleep = (!g_playing || g_reload_req || g_stop_req || g_has_seek_req || ab_hit);
                    pthread_mutex_unlock(&g_mtx);
                    if (abort_sleep)
                        break;
                }
                int wait_ms = ab_active ? 80 : (inni_display_is_early_suspended() ? 600 : 250);
                struct timespec ts;
                add_ms_to_ts(&ts, wait_ms);
                pthread_mutex_lock(&g_out_mtx);
                size_t used = (g_out_wr - g_out_rd) & PCM_OUT_MASK;
                if (used <= (PCM_OUT_FRAMES / 3) || !g_out_playing) {
                    pthread_mutex_unlock(&g_out_mtx);
                    break;
                }
                pthread_cond_timedwait(&g_out_cond, &g_out_mtx, &ts);
                used = (g_out_wr - g_out_rd) & PCM_OUT_MASK;
                pthread_mutex_unlock(&g_out_mtx);
                if (used <= (PCM_OUT_FRAMES / 3))
                    break;
            }
            continue;
        }

        /* Gapless pre-open ~5s before EOF */
        uint32_t cur_ms_now = ff_track_cur_ms(&cur_tr);
        if (!next_open && planned_next_pos >= 0 && planned_next_tr >= 0 &&
            g_db && planned_next_tr < g_db->track_count &&
            (cur_tr.dur_ms == 0 || cur_ms_now + 5000 >= cur_tr.dur_ms)) {
            const struct ipod_track *ntr = &g_db->tracks[planned_next_tr];
            if (ff_track_open(&next_tr, ntr->fs_path)) {
                next_open = true;
                next_pos = planned_next_pos;
                next_tr_idx = planned_next_tr;
            }
        }

        int scale_q12 = volume_pct_to_active_sw_q12(vol_pct);
        size_t frames = ff_track_read_frames(&cur_tr, out_buf, 2304);
        if (frames > 0 && scale_q12 != 4096)
            scale_stereo_pcm(out_buf, frames, scale_q12);

        if (frames < 2304) {
            if (cur_rb_path[0])
                inni_ipod_native_record_play(cur_rb_path, 1, (uint32_t)time(NULL), 0);

            ff_track_close(&cur_tr);
            cur_open = false;

            if (!next_open && planned_next_pos >= 0 && planned_next_tr >= 0 &&
                g_db && planned_next_tr < g_db->track_count) {
                const struct ipod_track *ntr = &g_db->tracks[planned_next_tr];
                if (ff_track_open(&next_tr, ntr->fs_path)) {
                    next_open = true;
                    next_pos = planned_next_pos;
                    next_tr_idx = planned_next_tr;
                }
            }

            if (next_open) {
                cur_tr = next_tr;
                cur_open = true;
                memset(&next_tr, 0, sizeof(next_tr));
                next_open = false;

                uint32_t new_sr = cur_tr.sample_rate;
                const struct ipod_track *ntr = &g_db->tracks[next_tr_idx];
                snprintf(cur_rb_path, sizeof(cur_rb_path), "%s", ntr->rb_path);
                uint32_t ndur = cur_tr.dur_ms ? cur_tr.dur_ms : ntr->duration_ms;

                pthread_mutex_lock(&g_mtx);
                g_queue_pos = next_pos;
                g_pos_ms = 0;
                g_dur_ms = ndur;
                pthread_mutex_unlock(&g_mtx);

                inni_bt_update_metadata(ntr->title, ntr->artist, ntr->album, ndur, 0, 1);

                if (new_sr == cur_sr) {
                    size_t rem = 2304 - frames;
                    size_t nread = ff_track_read_frames(&cur_tr, out_buf + frames * 2, rem);
                    if (nread > 0) {
                        if (scale_q12 != 4096)
                            scale_stereo_pcm(out_buf + frames * 2, nread, scale_q12);
                        frames += nread;
                    }
                } else {
                    if (frames > 0)
                        out_ring_push(out_buf, frames, cur_sr, vol_pct);
                    cur_sr = new_sr;
                    continue;
                }
            } else {
                if (frames > 0)
                    out_ring_push(out_buf, frames, cur_sr, vol_pct);
                pthread_mutex_lock(&g_out_mtx);
                g_out_drain_eof = true;
                pthread_cond_signal(&g_out_cond);
                pthread_mutex_unlock(&g_out_mtx);
                pthread_mutex_lock(&g_mtx);
                g_playing = false;
                pthread_mutex_unlock(&g_mtx);
                continue;
            }
        }

        if (frames > 0)
            out_ring_push(out_buf, frames, cur_sr, vol_pct);

        if (cur_open) {
            uint32_t dec_ms = ff_track_cur_ms(&cur_tr);
            uint32_t buf_ms = (uint32_t)(((uint64_t)out_ring_used() * 1000ULL) / (cur_sr > 0 ? cur_sr : 44100));
            pthread_mutex_lock(&g_mtx);
            g_pos_ms = (dec_ms > buf_ms) ? (dec_ms - buf_ms) : 0;
            pthread_mutex_unlock(&g_mtx);
        }
    }

    if (next_open) ff_track_close(&next_tr);
    if (cur_open) ff_track_close(&cur_tr);
    return NULL;
}

void player_init(const struct ipod_db *db)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_ctrl_cond, &attr);
    pthread_cond_init(&g_out_cond, &attr);
    pthread_condattr_destroy(&attr);

    g_db = db;
    srand((unsigned int)time(NULL));
    g_running = true;
    pthread_create(&g_thread, NULL, audio_worker, NULL);
    pthread_create(&g_out_thread, NULL, audio_output_worker, NULL);
}

static void shuffle_active_queue_locked(int keep_pos)
{
    if (!g_queue || g_queue_len <= 1) return;
    if (keep_pos >= 0 && keep_pos < g_queue_len && keep_pos != 0) {
        int tmp = g_queue[0];
        g_queue[0] = g_queue[keep_pos];
        g_queue[keep_pos] = tmp;
        g_queue_pos = 0;
    }
    int start = (keep_pos >= 0) ? 1 : 0;
    for (int i = g_queue_len - 1; i > start; i--) {
        int j = start + (rand() % (i - start + 1));
        int tmp = g_queue[i];
        g_queue[i] = g_queue[j];
        g_queue[j] = tmp;
    }
}

void player_shutdown(void)
{
    if (!g_running) return;
    g_running = false;
    pthread_mutex_lock(&g_mtx);
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_out_mtx);
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
    pthread_join(g_out_thread, NULL);
    pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_mtx);
    free(g_queue);
    free(g_orig_queue);
    g_queue = NULL;
    g_orig_queue = NULL;
    g_queue_len = 0;
    pthread_mutex_unlock(&g_mtx);
}

void player_play_queue(const int *track_indices, int count, int start_pos)
{
    if (!track_indices || count <= 0) return;
    pthread_mutex_lock(&g_mtx);
    free(g_queue);
    free(g_orig_queue);
    g_queue = malloc(sizeof(int) * (size_t)count);
    g_orig_queue = malloc(sizeof(int) * (size_t)count);
    if (g_queue && g_orig_queue) {
        memcpy(g_orig_queue, track_indices, sizeof(int) * (size_t)count);
        memcpy(g_queue, track_indices, sizeof(int) * (size_t)count);
        g_queue_len = count;
        g_queue_pos = (start_pos >= 0 && start_pos < count) ? start_pos : 0;
        if (g_shuffle && count > 1)
            shuffle_active_queue_locked(g_queue_pos);
        g_start_pos_ms = 0;
        g_playing = true;
        g_reload_req = true;
    } else {
        free(g_queue); free(g_orig_queue);
        g_queue = NULL; g_orig_queue = NULL; g_queue_len = 0;
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    out_ring_flush_immediate_skip();
}

void player_prepare_resume(const int *track_indices, int count, int start_pos, uint32_t pos_ms, int vol_pct)
{
    if (!track_indices || count <= 0) return;
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    pthread_mutex_lock(&g_mtx);
    free(g_queue);
    free(g_orig_queue);
    g_queue = malloc(sizeof(int) * (size_t)count);
    g_orig_queue = malloc(sizeof(int) * (size_t)count);
    if (g_queue && g_orig_queue) {
        memcpy(g_orig_queue, track_indices, sizeof(int) * (size_t)count);
        memcpy(g_queue, track_indices, sizeof(int) * (size_t)count);
        g_queue_len = count;
        g_queue_pos = (start_pos >= 0 && start_pos < count) ? start_pos : 0;
        if (g_shuffle && count > 1)
            shuffle_active_queue_locked(g_queue_pos);
        g_start_pos_ms = pos_ms;
        g_pos_ms = pos_ms;
        g_volume_pct = vol_pct;
        apply_hw_volume(g_volume_pct);
        g_playing = false;
        g_reload_req = true;
    } else {
        free(g_queue); free(g_orig_queue);
        g_queue = NULL; g_orig_queue = NULL; g_queue_len = 0;
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
}

void player_play_next(int track_idx)
{
    pthread_mutex_lock(&g_mtx);
    if (!g_queue || g_queue_len <= 0) {
        g_queue = malloc(sizeof(int));
        if (g_queue) {
            g_queue[0] = track_idx;
            g_queue_len = 1;
            g_queue_pos = 0;
            g_playing = true;
            g_reload_req = true;
        }
    } else {
        int *nq = realloc(g_queue, sizeof(int) * (size_t)(g_queue_len + 1));
        if (nq) {
            g_queue = nq;
            int ins = g_queue_pos + 1;
            if (ins > g_queue_len) ins = g_queue_len;
            if (ins < g_queue_len)
                memmove(&g_queue[ins + 1], &g_queue[ins], sizeof(int) * (size_t)(g_queue_len - ins));
            g_queue[ins] = track_idx;
            g_queue_len++;
            g_queue_dirty = true;
        }
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
}

void player_add_to_queue(int track_idx)
{
    pthread_mutex_lock(&g_mtx);
    int *nq = realloc(g_queue, sizeof(int) * (size_t)(g_queue_len + 1));
    if (nq) {
        g_queue = nq;
        g_queue[g_queue_len++] = track_idx;
        g_queue_dirty = true;
        if (g_queue_len == 1) {
            g_queue_pos = 0;
            g_playing = true;
            g_reload_req = true;
        }
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
}

void player_jump_queue_pos(int pos)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue && pos >= 0 && pos < g_queue_len) {
        g_queue_pos = pos;
        g_playing = true;
        g_reload_req = true;
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    out_ring_flush_immediate_skip();
}

void player_remove_queue_pos(int pos)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue && pos >= 0 && pos < g_queue_len) {
        if (g_queue_len == 1) {
            g_playing = false;
            g_reload_req = false;
            g_stop_req = true;
            free(g_queue);
            free(g_orig_queue);
            g_queue = NULL;
            g_orig_queue = NULL;
            g_queue_len = 0;
            g_queue_pos = 0;
            g_pos_ms = 0;
            g_dur_ms = 0;
        } else {
            for (int i = pos; i < g_queue_len - 1; i++)
                g_queue[i] = g_queue[i + 1];
            g_queue_len--;
            g_queue_dirty = true;
            if (pos < g_queue_pos) {
                g_queue_pos--;
            } else if (pos == g_queue_pos) {
                if (g_queue_pos >= g_queue_len)
                    g_queue_pos = 0;
                g_reload_req = true;
            }
        }
    }
    pthread_mutex_unlock(&g_mtx);
}

void player_move_queue_pos(int from_pos, int to_pos)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue && from_pos >= 0 && from_pos < g_queue_len &&
        to_pos >= 0 && to_pos < g_queue_len && from_pos != to_pos) {
        int moved = g_queue[from_pos];
        if (from_pos < to_pos) {
            for (int i = from_pos; i < to_pos; i++)
                g_queue[i] = g_queue[i + 1];
        } else {
            for (int i = from_pos; i > to_pos; i--)
                g_queue[i] = g_queue[i - 1];
        }
        g_queue[to_pos] = moved;
        if (g_queue_pos == from_pos)
            g_queue_pos = to_pos;
        else if (from_pos < g_queue_pos && to_pos >= g_queue_pos)
            g_queue_pos--;
        else if (from_pos > g_queue_pos && to_pos <= g_queue_pos)
            g_queue_pos++;
        g_queue_dirty = true;
    }
    pthread_mutex_unlock(&g_mtx);
}

int player_get_queue(int *out_indices, int max_count)
{
    if (!out_indices || max_count <= 0) return 0;
    pthread_mutex_lock(&g_mtx);
    int n = g_queue_len < max_count ? g_queue_len : max_count;
    if (g_queue && n > 0)
        memcpy(out_indices, g_queue, sizeof(int) * (size_t)n);
    pthread_mutex_unlock(&g_mtx);
    return n;
}

void player_toggle_pause(void)
{
    bool now_playing = false;
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) g_playing = !g_playing;
    now_playing = g_playing;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    if (!now_playing) {
        pthread_mutex_lock(&g_out_mtx);
        if (!g_rx_active) {
            g_out_drain_eof = false;
            g_out_playing = false;
        }
        pthread_cond_broadcast(&g_out_cond);
        pthread_mutex_unlock(&g_out_mtx);
    }
}

void player_pause(void)
{
    pthread_mutex_lock(&g_mtx);
    g_playing = false;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_out_mtx);
    if (!g_rx_active) {
        g_out_drain_eof = false;
        g_out_playing = false;
    }
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

void player_play(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) g_playing = true;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
}

void player_stop(void)
{
    pthread_mutex_lock(&g_mtx);
    g_playing = false;
    g_reload_req = false;
    g_stop_req = true;
    free(g_queue);
    free(g_orig_queue);
    g_queue = NULL;
    g_orig_queue = NULL;
    g_queue_len = 0;
    g_queue_pos = 0;
    g_pos_ms = 0;
    g_dur_ms = 0;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_out_mtx);
    if (!g_rx_active) {
        g_out_drain_eof = false;
        g_out_playing = false;
    }
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
    player_wait_audio_closed(200);
}

void player_next(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) {
        g_queue_pos = (g_queue_pos + 1) % g_queue_len;
        g_playing = true;
        g_reload_req = true;
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    out_ring_flush_immediate_skip();
}

void player_prev(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) {
        if (g_pos_ms > 3000) {
            g_seek_req_ms = -(int)g_pos_ms - 60000;
            g_has_seek_req = true;
        } else {
            g_queue_pos = (g_queue_pos + g_queue_len - 1) % g_queue_len;
            g_playing = true;
            g_reload_req = true;
        }
    }
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    out_ring_flush_immediate_skip();
}

void player_seek_delta_ms(int delta_ms)
{
    pthread_mutex_lock(&g_mtx);
    g_seek_req_ms += delta_ms;
    g_has_seek_req = true;
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_out_mtx);
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

void player_set_volume(int vol_pct)
{
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    if (inni_audio_get_active_route() == INNI_AUDIO_ROUTE_SPEAKER) {
        inni_audio_set_speaker_volume_pct(vol_pct);
        return;
    }
    pthread_mutex_lock(&g_mtx);
    bool changed = (g_volume_pct != vol_pct);
    g_volume_pct = vol_pct;
    apply_hw_volume(g_volume_pct);
    pthread_mutex_unlock(&g_mtx);
    if (inni_bt_is_connected()) {
        if (changed)
            inni_audio_set_route_volume_pct(INNI_AUDIO_ROUTE_BLUETOOTH, vol_pct);
    } else {
        inni_audio_set_route_volume_pct(INNI_AUDIO_ROUTE_HEADPHONE, vol_pct);
    }
}

void player_sync_bt_volume(int vol_pct)
{
    pthread_mutex_lock(&g_mtx);
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    g_volume_pct = vol_pct;
    apply_hw_volume(g_volume_pct);
    pthread_mutex_unlock(&g_mtx);
}

void player_adjust_volume(int delta_pct)
{
    if (inni_audio_get_active_route() == INNI_AUDIO_ROUTE_SPEAKER) {
        int sv = inni_audio_get_speaker_volume_pct() + delta_pct;
        if (sv < 0) sv = 0;
        if (sv > 100) sv = 100;
        inni_audio_set_speaker_volume_pct(sv);
        return;
    }
    pthread_mutex_lock(&g_mtx);
    int old_vol = g_volume_pct;
    g_volume_pct += delta_pct;
    if (g_volume_pct < 0) g_volume_pct = 0;
    if (g_volume_pct > 100) g_volume_pct = 100;
    int new_vol = g_volume_pct;
    apply_hw_volume(g_volume_pct);
    pthread_mutex_unlock(&g_mtx);
    if (inni_bt_is_connected()) {
        if (new_vol != old_vol)
            inni_audio_set_route_volume_pct(INNI_AUDIO_ROUTE_BLUETOOTH, new_vol);
    } else {
        inni_audio_set_route_volume_pct(INNI_AUDIO_ROUTE_HEADPHONE, new_vol);
    }
}

void player_set_shuffle(bool on)
{
    pthread_mutex_lock(&g_mtx);
    if (g_shuffle != on) {
        g_shuffle = on;
        if (g_queue && g_queue_len > 1) {
            int cur_ti = (g_queue_pos >= 0 && g_queue_pos < g_queue_len) ? g_queue[g_queue_pos] : -1;
            if (on) {
                shuffle_active_queue_locked(g_queue_pos);
            } else if (g_orig_queue) {
                memcpy(g_queue, g_orig_queue, sizeof(int) * (size_t)g_queue_len);
                g_queue_pos = 0;
                for (int i = 0; i < g_queue_len; i++) {
                    if (g_queue[i] == cur_ti) { g_queue_pos = i; break; }
                }
            }
            g_queue_dirty = true;
        }
    }
    pthread_mutex_unlock(&g_mtx);
}

void player_set_repeat(enum repeat_mode mode)
{
    pthread_mutex_lock(&g_mtx);
    g_repeat = mode;
    g_queue_dirty = true;
    pthread_mutex_unlock(&g_mtx);
}

void player_ab_toggle(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) {
        if (g_ab_state == 0) {
            g_ab_a_ms = g_pos_ms;
            g_ab_b_ms = 0;
            g_ab_state = 1;
        } else if (g_ab_state == 1) {
            uint32_t b = g_pos_ms;
            if (b < g_ab_a_ms) {
                uint32_t tmp = g_ab_a_ms;
                g_ab_a_ms = b;
                b = tmp;
            }
            if (b > g_ab_a_ms + 200) {
                g_ab_b_ms = b;
                g_ab_state = 2;
            } else {
                g_ab_state = 0;
                g_ab_a_ms = 0;
                g_ab_b_ms = 0;
            }
        } else {
            g_ab_state = 0;
            g_ab_a_ms = 0;
            g_ab_b_ms = 0;
        }
        pthread_cond_broadcast(&g_ctrl_cond);
    }
    pthread_mutex_unlock(&g_mtx);
    pthread_mutex_lock(&g_out_mtx);
    pthread_cond_broadcast(&g_out_cond);
    pthread_mutex_unlock(&g_out_mtx);
}

void player_ab_clear(void)
{
    pthread_mutex_lock(&g_mtx);
    g_ab_state = 0;
    g_ab_a_ms = 0;
    g_ab_b_ms = 0;
    pthread_mutex_unlock(&g_mtx);
}

void player_get_status(struct player_status *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_mtx);
    out->queue_len  = g_queue_len;
    out->queue_pos  = g_queue_pos;
    out->has_track  = (g_queue && g_queue_len > 0 && g_queue_pos >= 0 && g_queue_pos < g_queue_len);
    out->track_idx  = out->has_track ? g_queue[g_queue_pos] : -1;
    out->playing    = g_playing;
    out->pos_ms     = g_pos_ms;
    out->dur_ms     = g_dur_ms;
    out->volume_pct = (inni_audio_get_active_route() == INNI_AUDIO_ROUTE_SPEAKER)
                      ? inni_audio_get_speaker_volume_pct()
                      : g_volume_pct;
    out->shuffle    = g_shuffle;
    out->repeat     = g_repeat;
    out->ab_state   = g_ab_state;
    out->ab_a_ms    = g_ab_a_ms;
    out->ab_b_ms    = g_ab_b_ms;
    pthread_mutex_unlock(&g_mtx);
}
