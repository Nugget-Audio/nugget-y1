#define _FILE_OFFSET_BITS 64
#include "lyrics.h"

#include <ctype.h>
#include <iconv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <libavformat/avformat.h>
#include <libavutil/dict.h>

static bool is_valid_utf8(const char *s, size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    const unsigned char *end = p + len;
    while (p < end && *p) {
        if (*p < 0x80) { p++; continue; }
        if ((*p & 0xE0) == 0xC0) {
            if (p + 1 >= end || (p[1] & 0xC0) != 0x80 || *p < 0xC2) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if (p + 2 >= end || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if (p + 3 >= end || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static char *convert_to_utf8(const char *raw, size_t len)
{
    if (!raw || len == 0) return NULL;

    /* Strip UTF-8 BOM */
    if (len >= 3 && (unsigned char)raw[0] == 0xEF &&
        (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) {
        raw += 3;
        len -= 3;
    }

    /* Detect UTF-16 BOM */
    const char *from_enc = NULL;
    if (len >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) {
        from_enc = "UTF-16LE";
        raw += 2;
        len -= 2;
    } else if (len >= 2 && (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF) {
        from_enc = "UTF-16BE";
        raw += 2;
        len -= 2;
    } else if (is_valid_utf8(raw, len)) {
        char *out = malloc(len + 1);
        if (!out) return NULL;
        memcpy(out, raw, len);
        out[len] = '\0';
        return out;
    } else {
        from_enc = "CP949";
    }

    iconv_t cd = iconv_open("UTF-8", from_enc);
    if (cd == (iconv_t)-1 && strcmp(from_enc, "CP949") == 0)
        cd = iconv_open("UTF-8", "EUC-KR");
    if (cd != (iconv_t)-1) {
        size_t out_cap = len * 3 + 16;
        char *out = malloc(out_cap);
        if (out) {
            char *in_p = (char *)raw;
            size_t in_left = len;
            char *out_p = out;
            size_t out_left = out_cap - 1;
            size_t rc = iconv(cd, &in_p, &in_left, &out_p, &out_left);
            iconv_close(cd);
            if (rc != (size_t)-1 && out_p > out) {
                *out_p = '\0';
                return out;
            }
            free(out);
        } else {
            iconv_close(cd);
        }
    }

    char *fallback = malloc(len + 1);
    if (!fallback) return NULL;
    memcpy(fallback, raw, len);
    fallback[len] = '\0';
    return fallback;
}

static char *read_file_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 512 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    char *utf8 = convert_to_utf8(buf, n);
    free(buf);
    return utf8;
}

static char *read_sidecar_lrc(const char *audio_path)
{
    if (!audio_path || !audio_path[0]) return NULL;
    const char *dot = strrchr(audio_path, '.');
    const char *slash = strrchr(audio_path, '/');
    size_t base_len = (dot && (!slash || dot > slash))
                          ? (size_t)(dot - audio_path)
                          : strlen(audio_path);
    if (base_len + 5 >= 512) return NULL;

    char lrc_path[512];
    memcpy(lrc_path, audio_path, base_len);
    memcpy(lrc_path + base_len, ".lrc", 5);
    char *txt = read_file_text(lrc_path);
    if (txt) return txt;

    memcpy(lrc_path + base_len, ".LRC", 5);
    return read_file_text(lrc_path);
}

static char *read_embedded_lyrics(const char *audio_path)
{
    if (!audio_path || !audio_path[0]) return NULL;
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, audio_path, NULL, NULL) != 0 || !fmt)
        return NULL;

    char *result = NULL;
    const AVDictionaryEntry *e = NULL;
    while ((e = av_dict_get(fmt->metadata, "", e, AV_DICT_IGNORE_SUFFIX)) != NULL) {
        if (!e->key || !e->value || !e->value[0]) continue;
        if (strcasestr(e->key, "lyric") || strcasecmp(e->key, "USLT") == 0 ||
            strcasecmp(e->key, "SYLT") == 0) {
            result = convert_to_utf8(e->value, strlen(e->value));
            break;
        }
    }
    if (!result) {
        for (unsigned i = 0; i < fmt->nb_streams && !result; i++) {
            e = NULL;
            while ((e = av_dict_get(fmt->streams[i]->metadata, "", e, AV_DICT_IGNORE_SUFFIX)) != NULL) {
                if (!e->key || !e->value || !e->value[0]) continue;
                if (strcasestr(e->key, "lyric") || strcasecmp(e->key, "USLT") == 0 ||
                    strcasecmp(e->key, "SYLT") == 0) {
                    result = convert_to_utf8(e->value, strlen(e->value));
                    break;
                }
            }
        }
    }
    avformat_close_input(&fmt);
    return result;
}

static bool parse_lrc_tag(const char **pp, uint32_t *ms_out)
{
    const char *p = *pp;
    if (*p != '[') return false;
    p++;
    if (!isdigit((unsigned char)*p)) return false;

    int min = 0;
    while (isdigit((unsigned char)*p)) {
        min = min * 10 + (*p - '0');
        p++;
    }
    if (*p != ':') return false;
    p++;
    if (!isdigit((unsigned char)*p)) return false;

    int sec = 0;
    while (isdigit((unsigned char)*p)) {
        sec = sec * 10 + (*p - '0');
        p++;
    }

    int ms = 0;
    if (*p == '.' || *p == ':') {
        p++;
        int digits = 0, val = 0;
        while (isdigit((unsigned char)*p)) {
            if (digits < 3) {
                val = val * 10 + (*p - '0');
                digits++;
            }
            p++;
        }
        if (digits == 1) ms = val * 100;
        else if (digits == 2) ms = val * 10;
        else ms = val;
    }
    if (*p != ']') return false;
    p++;

    *ms_out = (uint32_t)min * 60000U + (uint32_t)sec * 1000U + (uint32_t)ms;
    *pp = p;
    return true;
}

static int cmp_lyric_line(const void *a, const void *b)
{
    const struct lyric_line *la = (const struct lyric_line *)a;
    const struct lyric_line *lb = (const struct lyric_line *)b;
    if (la->time_ms < lb->time_ms) return -1;
    if (la->time_ms > lb->time_ms) return 1;
    return 0;
}

static void add_lyric_line(struct lyric_doc *doc, int *cap, uint32_t time_ms, const char *text)
{
    if (doc->count >= MEUI_LYRICS_MAX_LINES) return;
    if (doc->count >= *cap) {
        int ncap = (*cap == 0) ? 64 : (*cap * 2);
        if (ncap > MEUI_LYRICS_MAX_LINES) ncap = MEUI_LYRICS_MAX_LINES;
        struct lyric_line *nl = realloc(doc->lines, (size_t)ncap * sizeof(*nl));
        if (!nl) return;
        doc->lines = nl;
        *cap = ncap;
    }
    char *dup = strdup(text ? text : "");
    if (!dup) return;
    doc->lines[doc->count].time_ms = time_ms;
    doc->lines[doc->count].text = dup;
    doc->count++;
}

static void parse_lyrics_text(struct lyric_doc *doc, char *text)
{
    int cap = 0;
    int offset_ms = 0;
    int synced_count = 0;

    /* First pass: parse LRC timestamps */
    char *p = text;
    while (*p) {
        char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        char saved = *eol;
        *eol = '\0';

        const char *s = p;
        while (*s == ' ' || *s == '\t') s++;

        if (strncasecmp(s, "[offset:", 8) == 0) {
            offset_ms = atoi(s + 8);
        } else {
            uint32_t stamps[16];
            int nstamps = 0;
            const char *cur = s;
            while (nstamps < 16) {
                uint32_t t = 0;
                if (!parse_lrc_tag(&cur, &t)) break;
                stamps[nstamps++] = t;
            }
            if (nstamps > 0) {
                while (*cur == ' ' || *cur == '\t') cur++;
                for (int i = 0; i < nstamps; i++) {
                    int64_t adj = (int64_t)stamps[i] - (int64_t)offset_ms;
                    if (adj < 0) adj = 0;
                    add_lyric_line(doc, &cap, (uint32_t)adj, cur);
                    synced_count++;
                }
            }
        }

        *eol = saved;
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }

    if (synced_count > 0) {
        doc->synced = true;
        if (doc->count > 1)
            qsort(doc->lines, (size_t)doc->count, sizeof(*doc->lines), cmp_lyric_line);
        return;
    }

    /* Fallback: unsynced plain-text lyrics (e.g. USLT / ©lyr without timestamps) */
    doc->synced = false;
    p = text;
    while (*p) {
        char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        char saved = *eol;
        *eol = '\0';

        const char *s = p;
        while (*s == ' ' || *s == '\t') s++;
        /* Skip LRC metadata-only tags like [ti:...] [ar:...] */
        if (*s && !(*s == '[' && strchr(s, ']') && *(strchr(s, ']') + 1) == '\0'))
            add_lyric_line(doc, &cap, 0, s);

        *eol = saved;
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }
}

void lyrics_init(struct lyric_doc *doc)
{
    memset(doc, 0, sizeof(*doc));
    doc->loaded_track_idx = -1;
}

void lyrics_free(struct lyric_doc *doc)
{
    if (!doc) return;
    for (int i = 0; i < doc->count; i++)
        free(doc->lines[i].text);
    free(doc->lines);
    doc->lines = NULL;
    doc->count = 0;
    doc->synced = false;
    doc->loaded_track_idx = -1;
}

bool lyrics_load_for_file(struct lyric_doc *doc, int track_idx, const char *audio_path)
{
    if (!doc) return false;
    if (doc->loaded_track_idx == track_idx)
        return doc->count > 0;

    lyrics_free(doc);
    doc->loaded_track_idx = track_idx;

    if (!audio_path || !audio_path[0])
        return false;

    char *txt = read_sidecar_lrc(audio_path);
    if (!txt)
        txt = read_embedded_lyrics(audio_path);
    if (!txt)
        return false;

    parse_lyrics_text(doc, txt);
    free(txt);
    return doc->count > 0;
}

int lyrics_active_index(const struct lyric_doc *doc, uint32_t pos_ms, uint32_t dur_ms)
{
    if (!doc || doc->count <= 0) return -1;
    if (!doc->synced) {
        if (dur_ms == 0) return 0;
        int idx = (int)(((uint64_t)pos_ms * (uint64_t)doc->count) / dur_ms);
        if (idx < 0) idx = 0;
        if (idx >= doc->count) idx = doc->count - 1;
        return idx;
    }
    int lo = 0, hi = doc->count - 1, ans = 0;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (doc->lines[mid].time_ms <= pos_ms) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}
