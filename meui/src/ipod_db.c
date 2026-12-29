#define _FILE_OFFSET_BITS 64
#include "ipod_db.h"
#include "innilib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <iconv.h>

#define STR_SLAB_CAP (256 * 1024)

static const char *arena_strdup(struct ipod_db *db, const char *s)
{
    if (!s || !s[0]) return "";
    size_t len = strlen(s) + 1;
    struct ipod_str_slab *slab = db->str_slabs;
    if (!slab || slab->used + len > slab->cap) {
        size_t cap = len > STR_SLAB_CAP ? len : STR_SLAB_CAP;
        slab = malloc(sizeof(struct ipod_str_slab) + cap);
        if (!slab) return "";
        slab->next = db->str_slabs;
        slab->used = 0;
        slab->cap = cap;
        db->str_slabs = slab;
    }
    char *dst = slab->data + slab->used;
    memcpy(dst, s, len);
    slab->used += len;
    return dst;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void utf16le_to_utf8(const uint8_t *src, size_t byte_len, char *dst, size_t dst_sz)
{
    size_t di = 0;
    for (size_t i = 0; i + 1 < byte_len && di + 4 < dst_sz; i += 2) {
        uint32_t cp = rd16(src + i);
        if (cp == 0) break;
        if (cp < 0x80) {
            dst[di++] = (char)cp;
        } else if (cp < 0x800) {
            dst[di++] = (char)(0xC0 | (cp >> 6));
            dst[di++] = (char)(0x80 | (cp & 0x3F));
        } else {
            dst[di++] = (char)(0xE0 | (cp >> 12));
            dst[di++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[di++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    dst[di] = '\0';
}

static void parse_mhod_string(const uint8_t *mhod, size_t max_len, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (max_len <= 40) return;
    uint32_t mhod_hdr  = rd32(mhod + 4);
    uint32_t total_len = rd32(mhod + 8);
    if (total_len > max_len) total_len = (uint32_t)max_len;
    if (mhod_hdr < 24 || mhod_hdr + 16 >= total_len) return;

    const uint8_t *sub = mhod + mhod_hdr;
    uint32_t encoding = rd32(sub + 0);
    uint32_t str_len  = rd32(sub + 4);
    size_t data_off   = mhod_hdr + 16;
    if (str_len > total_len - data_off)
        str_len = (uint32_t)(total_len - data_off);
    if (str_len == 0) return;

    const uint8_t *str_data = mhod + data_off;
    /* In iTunesDB, encoding 0 or 1 is UTF-16LE (even for non-ASCII leading chars); 2 is UTF-8 */
    bool is_utf16 = (encoding == 1) || (encoding == 0 && (str_len & 1) == 0 && str_len >= 2);
    if (is_utf16) {
        utf16le_to_utf8(str_data, str_len, out, out_sz);
    } else {
        bool valid_utf8 = true;
        for (size_t i = 0; i < str_len; ) {
            uint8_t c = str_data[i];
            if (c < 0x80) i++;
            else if ((c & 0xE0) == 0xC0 && i + 1 < str_len && (str_data[i + 1] & 0xC0) == 0x80) i += 2;
            else if ((c & 0xF0) == 0xE0 && i + 2 < str_len && (str_data[i + 1] & 0xC0) == 0x80 && (str_data[i + 2] & 0xC0) == 0x80) i += 3;
            else if ((c & 0xF8) == 0xF0 && i + 3 < str_len && (str_data[i + 1] & 0xC0) == 0x80 && (str_data[i + 2] & 0xC0) == 0x80 && (str_data[i + 3] & 0xC0) == 0x80) i += 4;
            else { valid_utf8 = false; break; }
        }
        if (valid_utf8) {
            size_t cp = str_len < out_sz - 1 ? str_len : out_sz - 1;
            memcpy(out, str_data, cp);
            out[cp] = '\0';
        } else {
            size_t di = 0;
            for (size_t i = 0; i < str_len && di + 3 < out_sz; i++) {
                uint8_t c = str_data[i];
                if (c < 0x80) out[di++] = (char)c;
                else {
                    out[di++] = (char)(0xC0 | (c >> 6));
                    out[di++] = (char)(0x80 | (c & 0x3F));
                }
            }
            out[di] = '\0';
        }
    }
}

static const struct ipod_db *g_sort_db = NULL;

static int cmp_group(const void *a, const void *b)
{
    const struct ipod_group *ga = (const struct ipod_group *)a;
    const struct ipod_group *gb = (const struct ipod_group *)b;
    return strcasecmp(ga->name, gb->name);
}

static bool is_various_artists_str(const char *s)
{
    return s && (strcasecmp(s, "Various Artists") == 0 ||
                 strcasecmp(s, "Various") == 0 ||
                 strcasecmp(s, "VA") == 0);
}

static int cmp_album_group_artist(const void *a, const void *b)
{
    const struct ipod_group *ga = (const struct ipod_group *)a;
    const struct ipod_group *gb = (const struct ipod_group *)b;
    const char *aa = ga->is_compilation ? "Various Artists"
        : ((g_sort_db && ga->first_track_idx >= 0 && ga->first_track_idx < g_sort_db->track_count &&
            g_sort_db->tracks[ga->first_track_idx].artist[0])
               ? g_sort_db->tracks[ga->first_track_idx].artist : "");
    const char *ab = gb->is_compilation ? "Various Artists"
        : ((g_sort_db && gb->first_track_idx >= 0 && gb->first_track_idx < g_sort_db->track_count &&
            g_sort_db->tracks[gb->first_track_idx].artist[0])
               ? g_sort_db->tracks[gb->first_track_idx].artist : "");
    int c = strcasecmp(aa, ab);
    if (c != 0) return c;
    return strcasecmp(ga->name, gb->name);
}

static int cmp_track(const void *a, const void *b)
{
    const struct ipod_track *ta = (const struct ipod_track *)a;
    const struct ipod_track *tb = (const struct ipod_track *)b;
    const char *aa = ta->is_compilation ? "Various Artists" : ta->artist;
    const char *ab = tb->is_compilation ? "Various Artists" : tb->artist;
    int c = strcasecmp(aa, ab);
    if (c != 0) return c;
    c = strcasecmp(ta->album, tb->album);
    if (c != 0) return c;
    if (ta->track_num != tb->track_num)
        return (int)ta->track_num - (int)tb->track_num;
    return strcasecmp(ta->title, tb->title);
}

static uint32_t hash_str_ci(const char *s)
{
    uint32_t h = 2166136261U;
    for (; *s; s++) {
        unsigned char c = (unsigned char)tolower((unsigned char)*s);
        h ^= c;
        h *= 16777619U;
    }
    return h;
}

static bool ensure_track_cap(struct ipod_db *db, int needed)
{
    if (needed <= db->track_cap) return true;
    if (needed > DB_MAX_TRACKS) return false;
    int new_cap = db->track_cap > 0 ? db->track_cap : 2048;
    while (new_cap < needed) {
        if (new_cap < 32768) new_cap *= 2;
        else new_cap += 32768;
    }
    if (new_cap > DB_MAX_TRACKS) new_cap = DB_MAX_TRACKS;
    struct ipod_track *nt = realloc(db->tracks, sizeof(struct ipod_track) * (size_t)new_cap);
    if (!nt) return false;
    db->tracks = nt;
    db->track_cap = new_cap;
    return true;
}

static void build_groups_hash(const struct ipod_db *db, bool is_album,
                              struct ipod_group **out_arr, int *out_cnt)
{
    *out_arr = NULL;
    *out_cnt = 0;
    if (db->track_count <= 0) return;

    int ht_cap = 2048;
    while (ht_cap < db->track_count && ht_cap < DB_MAX_GROUPS * 2) ht_cap *= 2;
    int *ht = malloc(sizeof(int) * (size_t)ht_cap);
    int arr_cap = 512;
    struct ipod_group *arr = malloc(sizeof(struct ipod_group) * (size_t)arr_cap);
    if (!ht || !arr) {
        free(ht); free(arr);
        return;
    }
    for (int i = 0; i < ht_cap; i++) ht[i] = -1;

    int cnt = 0;
    uint32_t mask = (uint32_t)(ht_cap - 1);
    for (int i = 0; i < db->track_count; i++) {
        bool tr_comp = db->tracks[i].is_compilation;
        const char *name = is_album
            ? (db->tracks[i].album[0] ? db->tracks[i].album : "Unknown Album")
            : (tr_comp ? "Compilations" : (db->tracks[i].artist[0] ? db->tracks[i].artist : "Unknown Artist"));
        uint32_t slot = hash_str_ci(name) & mask;
        int found = -1;
        while (ht[slot] >= 0) {
            if (strcasecmp(arr[ht[slot]].name, name) == 0) {
                found = ht[slot];
                break;
            }
            slot = (slot + 1) & mask;
        }
        if (found >= 0) {
            arr[found].track_count++;
            if (tr_comp) arr[found].is_compilation = true;
        } else if (cnt < DB_MAX_GROUPS) {
            if (cnt >= arr_cap) {
                int nc = arr_cap * 2;
                if (nc > DB_MAX_GROUPS) nc = DB_MAX_GROUPS;
                struct ipod_group *na = realloc(arr, sizeof(struct ipod_group) * (size_t)nc);
                if (!na) break;
                arr = na;
                arr_cap = nc;
            }
            if (cnt * 2 >= ht_cap && ht_cap < DB_MAX_GROUPS * 4) {
                int nht_cap = ht_cap * 2;
                int *nht = malloc(sizeof(int) * (size_t)nht_cap);
                if (nht) {
                    for (int k = 0; k < nht_cap; k++) nht[k] = -1;
                    uint32_t nmask = (uint32_t)(nht_cap - 1);
                    for (int k = 0; k < cnt; k++) {
                        uint32_t ns = hash_str_ci(arr[k].name) & nmask;
                        while (nht[ns] >= 0) ns = (ns + 1) & nmask;
                        nht[ns] = k;
                    }
                    free(ht);
                    ht = nht;
                    ht_cap = nht_cap;
                    mask = nmask;
                    slot = hash_str_ci(name) & mask;
                    while (ht[slot] >= 0) slot = (slot + 1) & mask;
                }
            }
            snprintf(arr[cnt].name, sizeof(arr[0].name), "%s", name);
            arr[cnt].track_count = 1;
            arr[cnt].first_track_idx = i;
            arr[cnt].is_compilation = tr_comp;
            ht[slot] = cnt;
            cnt++;
        }
    }
    free(ht);
    if (cnt > 1) {
        if (is_album) {
            g_sort_db = db;
            qsort(arr, (size_t)cnt, sizeof(struct ipod_group), cmp_album_group_artist);
            g_sort_db = NULL;
        } else {
            qsort(arr, (size_t)cnt, sizeof(struct ipod_group), cmp_group);
        }
    }
    *out_arr = arr;
    *out_cnt = cnt;
}

static void propagate_album_compilations(struct ipod_db *db)
{
    if (db->album_count <= 0 || db->track_count <= 0) return;
    bool any_comp = false;
    for (int i = 0; i < db->album_count; i++) {
        if (db->albums[i].is_compilation) { any_comp = true; break; }
    }
    if (!any_comp) return;

    int ht_cap = 256;
    while (ht_cap < db->album_count * 2 && ht_cap < DB_MAX_GROUPS * 2) ht_cap *= 2;
    int *ht = malloc(sizeof(int) * (size_t)ht_cap);
    if (!ht) return;
    for (int i = 0; i < ht_cap; i++) ht[i] = -1;
    uint32_t mask = (uint32_t)(ht_cap - 1);
    for (int i = 0; i < db->album_count; i++) {
        if (!db->albums[i].is_compilation) continue;
        uint32_t slot = hash_str_ci(db->albums[i].name) & mask;
        while (ht[slot] >= 0) slot = (slot + 1) & mask;
        ht[slot] = i;
    }
    for (int i = 0; i < db->track_count; i++) {
        if (db->tracks[i].is_compilation) continue;
        const char *alb = db->tracks[i].album[0] ? db->tracks[i].album : "Unknown Album";
        uint32_t slot = hash_str_ci(alb) & mask;
        while (ht[slot] >= 0) {
            if (strcasecmp(db->albums[ht[slot]].name, alb) == 0) {
                db->tracks[i].is_compilation = true;
                break;
            }
            slot = (slot + 1) & mask;
        }
    }
    free(ht);
}

static void build_groups(struct ipod_db *db)
{
    build_groups_hash(db, true,  &db->albums,  &db->album_count);
    propagate_album_compilations(db);
    build_groups_hash(db, false, &db->artists, &db->artist_count);
}

static bool has_audio_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    static const char *const exts[] = {
        ".mp3", ".m4a", ".m4b", ".aac", ".mp4", ".flac",
        ".wav", ".aiff", ".aif", ".wma", ".opus", ".ogg",
        NULL
    };
    for (int i = 0; exts[i]; i++) {
        if (strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

static bool has_ext_ci(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && strcasecmp(dot, ext) == 0;
}

static uint32_t rd32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void parse_m4a_ilst_buf(const uint8_t *buf, size_t len,
                               char *title, size_t tsz,
                               char *artist, size_t arsz,
                               char *album, size_t alsz,
                               char *genre, size_t gsz,
                               uint16_t *year_out,
                               uint16_t *track_num_out,
                               bool *comp_out)
{
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t sz = rd32_be(buf + pos);
        if (sz < 8 || pos + sz > len) break;
        const uint8_t *tag = buf + pos + 4;
        /* Look for child 'data' atom inside this item atom */
        size_t cp = pos + 8;
        while (cp + 16 <= pos + sz) {
            uint32_t csz = rd32_be(buf + cp);
            if (csz < 8 || cp + csz > pos + sz) break;
            if (memcmp(buf + cp + 4, "data", 4) == 0 && csz > 16) {
                uint32_t dtype = rd32_be(buf + cp + 8);
                if (memcmp(tag, "trkn", 4) == 0 && csz >= 20 && track_num_out) {
                    uint16_t tn = ((uint16_t)buf[cp + 18] << 8) | (uint16_t)buf[cp + 19];
                    if (tn > 0) *track_num_out = tn;
                } else if (memcmp(tag, "cpil", 4) == 0 && csz >= 17 && comp_out) {
                    if (buf[cp + 16] != 0) *comp_out = true;
                } else if (dtype == 1) { /* UTF-8 text */
                    size_t slen = csz - 16;
                    const char *s = (const char *)(buf + cp + 16);
                    if (memcmp(tag, "\xA9" "nam", 4) == 0 && slen > 0) {
                        size_t n = slen < tsz - 1 ? slen : tsz - 1;
                        memcpy(title, s, n); title[n] = '\0';
                    } else if (memcmp(tag, "\xA9" "ART", 4) == 0 && slen > 0) {
                        size_t n = slen < arsz - 1 ? slen : arsz - 1;
                        memcpy(artist, s, n); artist[n] = '\0';
                    } else if (memcmp(tag, "aART", 4) == 0 && slen > 0 && comp_out) {
                        char aabuf[96];
                        size_t n = slen < sizeof(aabuf) - 1 ? slen : sizeof(aabuf) - 1;
                        memcpy(aabuf, s, n); aabuf[n] = '\0';
                        if (is_various_artists_str(aabuf)) *comp_out = true;
                    } else if (memcmp(tag, "\xA9" "alb", 4) == 0 && slen > 0) {
                        size_t n = slen < alsz - 1 ? slen : alsz - 1;
                        memcpy(album, s, n); album[n] = '\0';
                    } else if (memcmp(tag, "\xA9" "gen", 4) == 0 && slen > 0) {
                        size_t n = slen < gsz - 1 ? slen : gsz - 1;
                        memcpy(genre, s, n); genre[n] = '\0';
                    } else if (memcmp(tag, "\xA9" "day", 4) == 0 && slen >= 4 && year_out) {
                        char ybuf[8];
                        size_t n = slen < 7 ? slen : 7;
                        memcpy(ybuf, s, n); ybuf[n] = '\0';
                        int y = atoi(ybuf);
                        if (y >= 1000 && y <= 2999) *year_out = (uint16_t)y;
                    }
                }
            }
            cp += csz;
        }
        pos += sz;
    }
}

static bool scan_m4a_atoms(FILE *f, uint64_t end_off, int depth,
                           char *title, size_t tsz,
                           char *artist, size_t arsz,
                           char *album, size_t alsz,
                           char *genre, size_t gsz,
                           uint16_t *year_out,
                           uint16_t *track_num_out,
                           bool *comp_out)
{
    if (depth > 6) return false;
    while (1) {
        uint64_t cur = (uint64_t)ftello(f);
        if (cur + 8 > end_off) break;
        uint8_t h[8];
        if (fread(h, 1, 8, f) != 8) break;
        uint64_t sz = rd32_be(h);
        uint64_t hdr = 8;
        if (sz == 1) {
            uint8_t ext[8];
            if (fread(ext, 1, 8, f) != 8) break;
            sz = ((uint64_t)rd32_be(ext) << 32) | rd32_be(ext + 4);
            hdr = 16;
        } else if (sz == 0) {
            sz = end_off - cur;
        }
        if (sz < hdr || cur + sz > end_off) break;
        uint64_t next = cur + sz;

        if (memcmp(h + 4, "moov", 4) == 0 || memcmp(h + 4, "udta", 4) == 0) {
            if (scan_m4a_atoms(f, next, depth + 1, title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out))
                return true;
        } else if (memcmp(h + 4, "meta", 4) == 0) {
            if (fseeko(f, (off_t)(cur + hdr + 4), SEEK_SET) == 0) {
                if (scan_m4a_atoms(f, next, depth + 1, title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out))
                    return true;
            }
        } else if (memcmp(h + 4, "ilst", 4) == 0) {
            uint64_t ilen = sz - hdr;
            if (ilen > 0 && ilen <= 256 * 1024) {
                uint8_t *ibuf = malloc((size_t)ilen);
                if (ibuf) {
                    if (fread(ibuf, 1, (size_t)ilen, f) == (size_t)ilen)
                        parse_m4a_ilst_buf(ibuf, (size_t)ilen, title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out);
                    free(ibuf);
                }
            }
            return true;
        }
        if (fseeko(f, (off_t)next, SEEK_SET) != 0) break;
    }
    return false;
}

static void read_m4a_tags(const char *path, char *title, size_t tsz,
                          char *artist, size_t arsz, char *album, size_t alsz,
                          char *genre, size_t gsz, uint16_t *year_out,
                          uint16_t *track_num_out, bool *comp_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseeko(f, 0, SEEK_END) == 0) {
        off_t sz = ftello(f);
        if (sz > 16 && fseeko(f, 0, SEEK_SET) == 0)
            scan_m4a_atoms(f, (uint64_t)sz, 0, title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out);
    }
    fclose(f);
}

static void trim_right(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static const char * const k_id3v1_genres[80] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop",
    "Jazz", "Metal", "New Age", "Oldies", "Other", "Pop", "R&B", "Rap",
    "Reggae", "Rock", "Techno", "Industrial", "Alternative", "Ska", "Death Metal", "Pranks",
    "Soundtrack", "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion", "Trance",
    "Classical", "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "AlternRock", "Bass", "Soul", "Punk", "Space", "Meditative", "Instrumental Pop", "Instrumental Rock",
    "Ethnic", "Gothic", "Darkwave", "Techno-Industrial", "Electronic", "Pop-Folk", "Eurodance", "Dream",
    "Southern Rock", "Comedy", "Cult", "Gangsta", "Top 40", "Christian Rap", "Pop/Funk", "Jungle",
    "Native American", "Cabaret", "New Wave", "Psychedelic", "Rave", "Showtunes", "Trailer", "Lo-Fi",
    "Tribal", "Acid Punk", "Acid Jazz", "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock"
};

static bool is_valid_utf8_str(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) { p++; continue; }
        if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80 || *p < 0xC2) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static void id3v1_copy_utf8(char *dst, size_t dsz, const char *src)
{
    if (!dst || dsz == 0 || !src || !src[0]) return;
    if (is_valid_utf8_str(src)) {
        snprintf(dst, dsz, "%s", src);
        return;
    }
    iconv_t cd = iconv_open("UTF-8", "CP949");
    if (cd == (iconv_t)-1)
        cd = iconv_open("UTF-8", "EUC-KR");
    if (cd != (iconv_t)-1) {
        char *in = (char *)src;
        size_t inleft = strlen(src);
        char *out = dst;
        size_t outleft = dsz - 1;
        size_t rc = iconv(cd, &in, &inleft, &out, &outleft);
        iconv_close(cd);
        if (rc != (size_t)-1 && out > dst) {
            *out = '\0';
            return;
        }
    }
    snprintf(dst, dsz, "%s", src);
}

static void read_id3v1_tags(const char *path, char *title, size_t tsz,
                            char *artist, size_t arsz, char *album, size_t alsz,
                            char *genre, size_t gsz, uint16_t *year_out,
                            uint16_t *track_num_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, -128, SEEK_END) == 0) {
        char tag[128];
        if (fread(tag, 1, 128, f) == 128 && memcmp(tag, "TAG", 3) == 0) {
            char t[31], ar[31], al[31], yr[5];
            memcpy(t,  tag + 3,  30); t[30]  = '\0'; trim_right(t);
            memcpy(ar, tag + 33, 30); ar[30] = '\0'; trim_right(ar);
            memcpy(al, tag + 63, 30); al[30] = '\0'; trim_right(al);
            memcpy(yr, tag + 93, 4);  yr[4]  = '\0'; trim_right(yr);
            if (t[0])  id3v1_copy_utf8(title,  tsz,  t);
            if (ar[0]) id3v1_copy_utf8(artist, arsz, ar);
            if (al[0]) id3v1_copy_utf8(album,  alsz, al);
            if (year_out && yr[0]) {
                int y = atoi(yr);
                if (y >= 1000 && y <= 2999) *year_out = (uint16_t)y;
            }
            if (track_num_out && tag[125] == 0 && (uint8_t)tag[126] > 0) {
                *track_num_out = (uint8_t)tag[126];
            }
            uint8_t g = (uint8_t)tag[127];
            if (genre && gsz > 0 && g < 80)
                snprintf(genre, gsz, "%s", k_id3v1_genres[g]);
        }
    }
    fclose(f);
}

static void decode_id3v2_text(const uint8_t *data, size_t len, char *out, size_t osz)
{
    if (!data || len < 2 || !out || osz == 0) return;
    uint8_t enc = data[0];
    const uint8_t *p = data + 1;
    size_t plen = len - 1;
    if (enc == 0) {
        /* ISO-8859-1 (or CP949/UTF-8 in wild) */
        char tmp[256];
        size_t n = plen < sizeof(tmp) - 1 ? plen : sizeof(tmp) - 1;
        memcpy(tmp, p, n);
        tmp[n] = '\0';
        trim_right(tmp);
        if (tmp[0]) id3v1_copy_utf8(out, osz, tmp);
    } else if (enc == 3) {
        /* UTF-8 */
        size_t n = 0;
        while (n < plen && p[n] != 0 && n < osz - 1) {
            out[n] = (char)p[n];
            n++;
        }
        out[n] = '\0';
        trim_right(out);
    } else if (enc == 1 || enc == 2) {
        /* UTF-16 with BOM (1) or UTF-16BE (2) */
        bool be = (enc == 2);
        if (enc == 1 && plen >= 2) {
            if (p[0] == 0xFE && p[1] == 0xFF) { be = true; p += 2; plen -= 2; }
            else if (p[0] == 0xFF && p[1] == 0xFE) { be = false; p += 2; plen -= 2; }
        }
        size_t oi = 0;
        for (size_t i = 0; i + 1 < plen && oi + 4 < osz; i += 2) {
            uint16_t u = be ? (((uint16_t)p[i] << 8) | p[i + 1])
                            : ((uint16_t)p[i] | ((uint16_t)p[i + 1] << 8));
            if (u == 0) break;
            if (u < 0x80) {
                out[oi++] = (char)u;
            } else if (u < 0x800) {
                out[oi++] = (char)(0xC0 | (u >> 6));
                out[oi++] = (char)(0x80 | (u & 0x3F));
            } else {
                out[oi++] = (char)(0xE0 | (u >> 12));
                out[oi++] = (char)(0x80 | ((u >> 6) & 0x3F));
                out[oi++] = (char)(0x80 | (u & 0x3F));
            }
        }
        out[oi] = '\0';
        trim_right(out);
    }
}

static void read_id3v2_tags(const char *path, char *title, size_t tsz,
                            char *artist, size_t arsz, char *album, size_t alsz,
                            char *genre, size_t gsz, uint16_t *year_out,
                            uint16_t *track_num_out, bool *comp_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t hdr[10];
    if (fread(hdr, 1, 10, f) != 10 || memcmp(hdr, "ID3", 3) != 0) {
        fclose(f);
        return;
    }
    uint8_t ver = hdr[3];
    if (ver < 2 || ver > 4) { fclose(f); return; }
    uint32_t tag_sz = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                      ((uint32_t)(hdr[7] & 0x7F) << 14) |
                      ((uint32_t)(hdr[8] & 0x7F) << 7)  |
                      ((uint32_t)(hdr[9] & 0x7F));
    if (tag_sz == 0) { fclose(f); return; }
    if (tag_sz > 256 * 1024) tag_sz = 256 * 1024;
    uint8_t *buf = malloc(tag_sz);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, tag_sz, f);
    fclose(f);

    size_t pos = 0;
    /* Skip extended header if present (v2.3 / v2.4 flag bit 6) */
    if ((ver == 3 || ver == 4) && (hdr[5] & 0x40) && got >= 4) {
        uint32_t extsz = (ver == 4)
            ? (((uint32_t)(buf[0] & 0x7F) << 21) | ((uint32_t)(buf[1] & 0x7F) << 14) |
               ((uint32_t)(buf[2] & 0x7F) << 7) | (uint32_t)(buf[3] & 0x7F))
            : (rd32_be(buf) + 4);
        pos = extsz;
    }

    while (pos < got) {
        if (buf[pos] == 0) break; /* padding */
        char fid[5] = {0};
        uint32_t fsz = 0;
        size_t fhdr = 0;
        if (ver == 2) {
            if (pos + 6 > got) break;
            memcpy(fid, buf + pos, 3);
            fsz = ((uint32_t)buf[pos + 3] << 16) | ((uint32_t)buf[pos + 4] << 8) | buf[pos + 5];
            fhdr = 6;
        } else {
            if (pos + 10 > got) break;
            memcpy(fid, buf + pos, 4);
            if (ver == 4) {
                fsz = ((uint32_t)(buf[pos + 4] & 0x7F) << 21) |
                      ((uint32_t)(buf[pos + 5] & 0x7F) << 14) |
                      ((uint32_t)(buf[pos + 6] & 0x7F) << 7)  |
                      ((uint32_t)(buf[pos + 7] & 0x7F));
            } else {
                fsz = rd32_be(buf + pos + 4);
            }
            fhdr = 10;
        }
        if (fsz == 0 || pos + fhdr + fsz > got) break;
        const uint8_t *fdata = buf + pos + fhdr;

        if (strcmp(fid, "TIT2") == 0 || strcmp(fid, "TT2") == 0) {
            char tmp[128] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (tmp[0]) snprintf(title, tsz, "%s", tmp);
        } else if (strcmp(fid, "TPE1") == 0 || strcmp(fid, "TP1") == 0) {
            char tmp[96] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (tmp[0]) snprintf(artist, arsz, "%s", tmp);
        } else if (strcmp(fid, "TALB") == 0 || strcmp(fid, "TAL") == 0) {
            char tmp[96] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (tmp[0]) snprintf(album, alsz, "%s", tmp);
        } else if (strcmp(fid, "TCON") == 0 || strcmp(fid, "TCO") == 0) {
            char tmp[64] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (tmp[0] == '(' && tmp[1] >= '0' && tmp[1] <= '9') {
                int gidx = atoi(tmp + 1);
                if (gidx >= 0 && gidx < 80)
                    snprintf(genre, gsz, "%s", k_id3v1_genres[gidx]);
            } else if (tmp[0]) {
                snprintf(genre, gsz, "%s", tmp);
            }
        } else if (year_out && (strcmp(fid, "TYER") == 0 || strcmp(fid, "TDRC") == 0 || strcmp(fid, "TYE") == 0)) {
            char tmp[16] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            int y = atoi(tmp);
            if (y >= 1000 && y <= 2999) *year_out = (uint16_t)y;
        } else if (track_num_out && (strcmp(fid, "TRCK") == 0 || strcmp(fid, "TRK") == 0)) {
            char tmp[24] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            int tn = atoi(tmp);
            if (tn > 0 && tn <= 9999) *track_num_out = (uint16_t)tn;
        } else if (comp_out && (strcmp(fid, "TCMP") == 0 || strcmp(fid, "TCP") == 0)) {
            char tmp[16] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (atoi(tmp) != 0) *comp_out = true;
        } else if (comp_out && (strcmp(fid, "TPE2") == 0 || strcmp(fid, "TP2") == 0)) {
            char tmp[96] = "";
            decode_id3v2_text(fdata, fsz, tmp, sizeof(tmp));
            if (is_various_artists_str(tmp)) *comp_out = true;
        }
        pos += fhdr + fsz;
    }
    free(buf);
}

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void parse_vorbis_comment_buf(const uint8_t *buf, size_t len,
                                     char *title, size_t tsz,
                                     char *artist, size_t arsz,
                                     char *album, size_t alsz,
                                     char *genre, size_t gsz,
                                     uint16_t *year_out,
                                     uint16_t *track_num_out,
                                     bool *comp_out)
{
    if (len < 8) return;
    uint32_t vlen = rd32_le(buf);
    size_t pos = 4 + (size_t)vlen;
    if (pos + 4 > len) return;
    uint32_t count = rd32_le(buf + pos);
    pos += 4;
    if (count > 512) count = 512;
    for (uint32_t i = 0; i < count && pos + 4 <= len; i++) {
        uint32_t clen = rd32_le(buf + pos);
        pos += 4;
        if (clen == 0 || pos + clen > len) break;
        const char *s = (const char *)(buf + pos);
        pos += clen;
        const char *eq = memchr(s, '=', clen);
        if (!eq) continue;
        size_t klen = (size_t)(eq - s);
        const char *val = eq + 1;
        size_t vslen = clen - klen - 1;
        if (vslen == 0) continue;

        if (klen == 5 && strncasecmp(s, "TITLE", 5) == 0) {
            size_t n = vslen < tsz - 1 ? vslen : tsz - 1;
            memcpy(title, val, n); title[n] = '\0';
        } else if (klen == 6 && strncasecmp(s, "ARTIST", 6) == 0) {
            size_t n = vslen < arsz - 1 ? vslen : arsz - 1;
            memcpy(artist, val, n); artist[n] = '\0';
        } else if (klen == 5 && strncasecmp(s, "ALBUM", 5) == 0) {
            size_t n = vslen < alsz - 1 ? vslen : alsz - 1;
            memcpy(album, val, n); album[n] = '\0';
        } else if (klen == 5 && strncasecmp(s, "GENRE", 5) == 0) {
            size_t n = vslen < gsz - 1 ? vslen : gsz - 1;
            memcpy(genre, val, n); genre[n] = '\0';
        } else if (year_out && ((klen == 4 && strncasecmp(s, "DATE", 4) == 0) ||
                                (klen == 4 && strncasecmp(s, "YEAR", 4) == 0))) {
            char ybuf[8];
            size_t n = vslen < 7 ? vslen : 7;
            memcpy(ybuf, val, n); ybuf[n] = '\0';
            int y = atoi(ybuf);
            if (y >= 1000 && y <= 2999) *year_out = (uint16_t)y;
        } else if (track_num_out && (klen == 11 && strncasecmp(s, "TRACKNUMBER", 11) == 0)) {
            char tbuf[16];
            size_t n = vslen < 15 ? vslen : 15;
            memcpy(tbuf, val, n); tbuf[n] = '\0';
            int tn = atoi(tbuf);
            if (tn > 0 && tn <= 9999) *track_num_out = (uint16_t)tn;
        } else if (comp_out && ((klen == 11 && strncasecmp(s, "COMPILATION", 11) == 0) ||
                                (klen == 4 && strncasecmp(s, "TCMP", 4) == 0))) {
            if ((vslen >= 1 && val[0] == '1') ||
                (vslen == 4 && strncasecmp(val, "true", 4) == 0))
                *comp_out = true;
        } else if (comp_out && ((klen == 11 && strncasecmp(s, "ALBUMARTIST", 11) == 0) ||
                                (klen == 12 && strncasecmp(s, "ALBUM_ARTIST", 12) == 0))) {
            char aabuf[96];
            size_t n = vslen < sizeof(aabuf) - 1 ? vslen : sizeof(aabuf) - 1;
            memcpy(aabuf, val, n); aabuf[n] = '\0';
            if (is_various_artists_str(aabuf)) *comp_out = true;
        }
    }
}

static void read_flac_tags(const char *path, char *title, size_t tsz,
                           char *artist, size_t arsz, char *album, size_t alsz,
                           char *genre, size_t gsz, uint16_t *year_out,
                           uint16_t *track_num_out, uint32_t *dur_ms_out, bool *comp_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "fLaC", 4) != 0) {
        fclose(f);
        return;
    }
    for (int iter = 0; iter < 64; iter++) {
        uint8_t bh[4];
        if (fread(bh, 1, 4, f) != 4) break;
        bool last = (bh[0] & 0x80) != 0;
        uint8_t btype = bh[0] & 0x7F;
        uint32_t blen = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | bh[3];
        if (btype == 0 && blen >= 18 && dur_ms_out) {
            uint8_t si[18];
            if (fread(si, 1, 18, f) == 18) {
                uint32_t sr = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | ((uint32_t)si[12] >> 4);
                uint64_t ns = (((uint64_t)(si[13] & 0x0F)) << 32) |
                              ((uint64_t)si[14] << 24) | ((uint64_t)si[15] << 16) |
                              ((uint64_t)si[16] << 8)  | (uint64_t)si[17];
                if (sr > 0 && ns > 0) *dur_ms_out = (uint32_t)((ns * 1000ULL) / sr);
            }
            if (last || (blen > 18 && fseeko(f, (off_t)(blen - 18), SEEK_CUR) != 0)) break;
            continue;
        }
        if (btype == 4 && blen > 0 && blen <= 256 * 1024) {
            uint8_t *buf = malloc(blen);
            if (buf) {
                if (fread(buf, 1, blen, f) == blen)
                    parse_vorbis_comment_buf(buf, blen, title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out);
                free(buf);
            }
            break;
        }
        if (last || fseeko(f, (off_t)blen, SEEK_CUR) != 0) break;
    }
    fclose(f);
}

static void read_ogg_opus_tags(const char *path, char *title, size_t tsz,
                               char *artist, size_t arsz, char *album, size_t alsz,
                               char *genre, size_t gsz, uint16_t *year_out,
                               uint16_t *track_num_out, bool *comp_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t buf[16384];
    size_t got = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (got < 32) return;
    for (size_t i = 0; i + 8 < got; i++) {
        if (buf[i] == 0x03 && memcmp(buf + i + 1, "vorbis", 6) == 0) {
            parse_vorbis_comment_buf(buf + i + 7, got - (i + 7), title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out);
            return;
        }
        if (memcmp(buf + i, "OpusTags", 8) == 0) {
            parse_vorbis_comment_buf(buf + i + 8, got - (i + 8), title, tsz, artist, arsz, album, alsz, genre, gsz, year_out, track_num_out, comp_out);
            return;
        }
    }
}

static bool skip_normal_dir(const char *name)
{
    return (name[0] == '.' ||
            strcasecmp(name, "iPod_Control") == 0 ||
            strcasecmp(name, "Playlists") == 0 ||
            strcasecmp(name, "System Volume Information") == 0 ||
            strcasecmp(name, "LOST.DIR") == 0 ||
            strcasecmp(name, "Android") == 0);
}

struct scan_ctx {
    ipod_db_progress_cb cb;
    void               *user;
    int                 dirs_scanned;
    bool                cancelled;
};

static void scan_dir_mp3(struct ipod_db *db, const char *dir_path, int depth, bool skip_music_root, struct scan_ctx *ctx)
{
    if (depth > 24 || db->track_count >= DB_MAX_TRACKS || (ctx && ctx->cancelled)) return;
    DIR *d = opendir(dir_path);
    if (!d) return;
    if (ctx) {
        ctx->dirs_scanned++;
        if (ctx->cb && !ctx->cb(db->track_count, ctx->dirs_scanned, dir_path, ctx->user)) {
            ctx->cancelled = true;
            closedir(d);
            return;
        }
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL && db->track_count < DB_MAX_TRACKS) {
        if (ctx && ctx->cancelled) break;
        if (de->d_name[0] == '.') continue;
        if (depth == 0 && skip_music_root && strcasecmp(de->d_name, "Music") == 0) continue;

        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        if (n <= 0 || n >= (int)sizeof(full)) continue;

        bool is_dir = false;
        bool is_reg = false;
#ifdef DT_DIR
        if (de->d_type == DT_DIR) {
            is_dir = true;
        } else if (de->d_type == DT_REG) {
            is_reg = true;
        } else
#endif
        {
            struct stat st;
            if (stat(full, &st) != 0) continue;
            is_dir = S_ISDIR(st.st_mode);
            is_reg = S_ISREG(st.st_mode);
        }

        if (is_dir) {
            if (skip_normal_dir(de->d_name)) continue;
            scan_dir_mp3(db, full, depth + 1, false, ctx);
        } else if (is_reg && has_audio_ext(de->d_name)) {
            if (!ensure_track_cap(db, db->track_count + 1)) break;
            char title[128], artist[96], album[96], genre[64];
            uint16_t year = 0;
            uint16_t track_num = 0;
            snprintf(title, sizeof(title), "%.127s", de->d_name);
            char *dot = strrchr(title, '.');
            if (dot) *dot = '\0';

            const char *folder = strrchr(dir_path, '/');
            folder = folder ? folder + 1 : dir_path;
            snprintf(artist, sizeof(artist), "Music");
            snprintf(album, sizeof(album), "%.95s", folder[0] ? folder : "SD Card");
            genre[0] = '\0';

            uint32_t dur_ms = 0;
            bool is_comp = false;
            if (has_ext_ci(de->d_name, ".mp3")) {
                read_id3v1_tags(full, title, sizeof(title), artist, sizeof(artist), album, sizeof(album), genre, sizeof(genre), &year, &track_num);
                read_id3v2_tags(full, title, sizeof(title), artist, sizeof(artist), album, sizeof(album), genre, sizeof(genre), &year, &track_num, &is_comp);
            } else if (has_ext_ci(de->d_name, ".m4a") || has_ext_ci(de->d_name, ".m4b") || has_ext_ci(de->d_name, ".mp4")) {
                read_m4a_tags(full, title, sizeof(title), artist, sizeof(artist), album, sizeof(album), genre, sizeof(genre), &year, &track_num, &is_comp);
            } else if (has_ext_ci(de->d_name, ".flac")) {
                read_flac_tags(full, title, sizeof(title), artist, sizeof(artist), album, sizeof(album), genre, sizeof(genre), &year, &track_num, &dur_ms, &is_comp);
            } else if (has_ext_ci(de->d_name, ".ogg") || has_ext_ci(de->d_name, ".opus")) {
                read_ogg_opus_tags(full, title, sizeof(title), artist, sizeof(artist), album, sizeof(album), genre, sizeof(genre), &year, &track_num, &is_comp);
            }
            if (is_various_artists_str(artist))
                is_comp = true;

            const char *fs_p = arena_strdup(db, full);
            const char *rb_p = (strncmp(fs_p, "/mnt/sdcard", 11) == 0) ? (fs_p + 11) : fs_p;

            struct ipod_track *tr = &db->tracks[db->track_count];
            memset(tr, 0, sizeof(*tr));
            tr->track_id       = (uint32_t)(db->track_count + 1);
            tr->title          = arena_strdup(db, title);
            tr->artist         = arena_strdup(db, artist);
            tr->album          = arena_strdup(db, album);
            tr->genre          = arena_strdup(db, genre);
            tr->fs_path        = fs_p;
            tr->rb_path        = rb_p;
            tr->duration_ms    = dur_ms;
            tr->track_num      = track_num;
            tr->year           = year;
            tr->is_compilation = is_comp;
            db->track_count++;

            if (ctx && ctx->cb && (db->track_count & 31) == 0) {
                if (!ctx->cb(db->track_count, ctx->dirs_scanned, full, ctx->user)) {
                    ctx->cancelled = true;
                    break;
                }
            }
        }
    }
    closedir(d);
}

struct id_map_entry {
    uint32_t track_id;
    int      index;
};

static int cmp_id_map(const void *a, const void *b)
{
    const struct id_map_entry *ia = (const struct id_map_entry *)a;
    const struct id_map_entry *ib = (const struct id_map_entry *)b;
    if (ia->track_id < ib->track_id) return -1;
    if (ia->track_id > ib->track_id) return 1;
    return 0;
}

static int find_track_by_id_map(const struct id_map_entry *map, int n, uint32_t tid)
{
    if (!map || n <= 0) return -1;
    struct id_map_entry key = { .track_id = tid, .index = 0 };
    const struct id_map_entry *res = bsearch(&key, map, (size_t)n, sizeof(struct id_map_entry), cmp_id_map);
    return res ? res->index : -1;
}

void ipod_db_init(struct ipod_db *db)
{
    memset(db, 0, sizeof(*db));
}

void ipod_db_free(struct ipod_db *db)
{
    free(db->tracks);
    if (!db->groups_mmapped) {
        free(db->artists);
        free(db->albums);
    }
    for (int i = 0; i < db->playlist_count; i++)
        free(db->playlists[i].track_indices);
    struct ipod_str_slab *s = db->str_slabs;
    while (s) {
        struct ipod_str_slab *nx = s->next;
        free(s);
        s = nx;
    }
    if (db->mmap_base && db->mmap_size > 0)
        munmap(db->mmap_base, db->mmap_size);
    memset(db, 0, sizeof(*db));
}

static void overlay_itunes_sidecars(struct ipod_db *db, const char *db_path,
                                    const int *pos_to_track, uint32_t num_pos)
{
    if (!db || !db_path || !pos_to_track || num_pos == 0)
        return;

    const char *slash = strrchr(db_path, '/');
    if (!slash)
        return;
    size_t dir_len = (size_t)(slash - db_path);
    char pc_path[384], otg_path[384];
    if (dir_len + 32 >= sizeof(pc_path))
        return;
    memcpy(pc_path, db_path, dir_len);
    strcpy(pc_path + dir_len, "/Play Counts");
    memcpy(otg_path, db_path, dir_len);
    strcpy(otg_path + dir_len, "/OTGPlaylistInfo");

    FILE *f = fopen(pc_path, "rb");
    if (f) {
        uint8_t hdr[16];
        if (fread(hdr, 1, 16, f) == 16 && memcmp(hdr, "mhdp", 4) == 0) {
            uint32_t hdr_len = rd32(hdr + 4);
            uint32_t ent_len = rd32(hdr + 8);
            uint32_t ent_cnt = rd32(hdr + 12);
            if (hdr_len >= 16 && ent_len >= 12 && ent_len <= 256 &&
                fseeko(f, (off_t)hdr_len, SEEK_SET) == 0) {
                uint8_t ent[256];
                uint32_t n = ent_cnt < num_pos ? ent_cnt : num_pos;
                for (uint32_t i = 0; i < n; i++) {
                    if (fread(ent, 1, ent_len, f) != ent_len)
                        break;
                    int ti = pos_to_track[i];
                    if (ti < 0 || ti >= db->track_count)
                        continue;
                    struct ipod_track *tr = &db->tracks[ti];
                    tr->play_count += rd32(ent + 0);
                    uint32_t lp = rd32(ent + 4);
                    if (lp > 0) tr->last_played_mac = lp;
                    uint32_t bm = rd32(ent + 8);
                    if (bm > 0) tr->bookmark_ms = bm;
                    if (ent_len >= 16) {
                        uint32_t rt = rd32(ent + 12);
                        if (rt <= 100) tr->rating = (uint8_t)rt;
                    }
                    if (ent_len >= 28) {
                        tr->skip_count += rd32(ent + 20);
                        uint32_t ls = rd32(ent + 24);
                        if (ls > 0) tr->last_skipped_mac = ls;
                    }
                }
            }
        }
        fclose(f);
    }

    f = fopen(otg_path, "rb");
    if (f) {
        uint8_t hdr[16];
        if (fread(hdr, 1, 16, f) == 16 && memcmp(hdr, "mhpo", 4) == 0) {
            uint32_t hdr_len = rd32(hdr + 4);
            uint32_t ent_len = rd32(hdr + 8);
            uint32_t ent_cnt = rd32(hdr + 12);
            if (hdr_len >= 16 && ent_len >= 4 && ent_len <= 64 &&
                fseeko(f, (off_t)hdr_len, SEEK_SET) == 0) {
                uint8_t ent[64];
                for (uint32_t i = 0; i < ent_cnt; i++) {
                    if (fread(ent, 1, ent_len, f) != ent_len)
                        break;
                    uint32_t idx = rd32(ent);
                    if (idx < num_pos) {
                        int ti = pos_to_track[idx];
                        if (ti >= 0 && ti < db->track_count)
                            db->tracks[ti].is_favorite = true;
                    }
                }
            }
        }
        fclose(f);
    }
}

static bool load_itunesdb_stream(struct ipod_db *db, FILE *f, const char *db_path)
{
    if (fseeko(f, 0, SEEK_END) != 0) return false;
    off_t fsz_off = ftello(f);
    if (fsz_off <= 24) return false;
    uint64_t fsz = (uint64_t)fsz_off;
    if (fseeko(f, 0, SEEK_SET) != 0) return false;

    uint8_t hdr[24];
    if (fread(hdr, 1, 24, f) != 24 || memcmp(hdr, "mhbd", 4) != 0)
        return false;

    uint32_t mhbd_hdr = rd32(hdr + 4);
    uint32_t num_mhsd = rd32(hdr + 20);
    uint64_t pos = mhbd_hdr;

    uint8_t *chunk = NULL;
    size_t chunk_cap = 0;

    for (uint32_t s = 0; s < num_mhsd && pos + 16 <= fsz; s++) {
        uint8_t mhsd[16];
        if (fseeko(f, (off_t)pos, SEEK_SET) != 0) break;
        if (fread(mhsd, 1, 16, f) != 16 || memcmp(mhsd, "mhsd", 4) != 0) break;

        uint32_t mhsd_hdr  = rd32(mhsd + 4);
        uint32_t mhsd_len  = rd32(mhsd + 8);
        uint32_t mhsd_type = rd32(mhsd + 12);
        if (mhsd_len == 0 || pos + mhsd_len > fsz) break;

        uint64_t mhsd_end = pos + mhsd_len;
        uint64_t child = pos + mhsd_hdr;

        if (mhsd_type == 1 && child + 12 <= mhsd_end) {
            uint8_t mhlt[12];
            if (fseeko(f, (off_t)child, SEEK_SET) == 0 &&
                fread(mhlt, 1, 12, f) == 12 && memcmp(mhlt, "mhlt", 4) == 0) {
                uint32_t mhlt_hdr   = rd32(mhlt + 4);
                uint32_t num_tracks = rd32(mhlt + 8);
                uint64_t tp = child + mhlt_hdr;
                int *pos_to_track = NULL;
                if (num_tracks > 0 && num_tracks <= DB_MAX_TRACKS) {
                    ensure_track_cap(db, (int)num_tracks);
                    pos_to_track = malloc(sizeof(int) * (size_t)num_tracks);
                    if (pos_to_track) {
                        for (uint32_t i = 0; i < num_tracks; i++)
                            pos_to_track[i] = -1;
                    }
                }

                for (uint32_t t = 0; t < num_tracks && tp + 48 <= mhsd_end; t++) {
                    uint8_t mhit_head[164];
                    memset(mhit_head, 0, sizeof(mhit_head));
                    if (fseeko(f, (off_t)tp, SEEK_SET) != 0) break;
                    if (fread(mhit_head, 1, 48, f) != 48 || memcmp(mhit_head, "mhit", 4) != 0) break;
                    uint32_t mhit_hdr = rd32(mhit_head + 4);
                    uint32_t mhit_len = rd32(mhit_head + 8);
                    uint32_t num_mhod = rd32(mhit_head + 12);
                    if (mhit_len < mhit_hdr || tp + mhit_len > mhsd_end) break;

                    uint32_t extra_hdr = (mhit_hdr > sizeof(mhit_head) ? (uint32_t)sizeof(mhit_head) : mhit_hdr);
                    if (extra_hdr > 48) {
                        (void)fread(mhit_head + 48, 1, extra_hdr - 48, f);
                    }

                    uint32_t media_type = 0;
                    if (mhit_hdr >= 212) {
                        uint8_t mt_buf[4];
                        if (fseeko(f, (off_t)(tp + 208), SEEK_SET) == 0 &&
                            fread(mt_buf, 1, 4, f) == 4) {
                            media_type = rd32(mt_buf);
                        }
                    }

                    size_t body_len = mhit_len - mhit_hdr;
                    if (body_len > chunk_cap) {
                        size_t nc = body_len < 65536 ? 65536 : body_len;
                        uint8_t *nb = realloc(chunk, nc);
                        if (!nb) break;
                        chunk = nb;
                        chunk_cap = nc;
                    }
                    if (body_len > 0) {
                        if (fseeko(f, (off_t)(tp + mhit_hdr), SEEK_SET) != 0) break;
                        if (fread(chunk, 1, body_len, f) != body_len) break;
                    }

                    char title[128] = "", artist[96] = "", album[96] = "", genre[64] = "", loc[384] = "", album_artist[96] = "";
                    size_t mp = 0;
                    for (uint32_t m = 0; m < num_mhod && mp + 16 <= body_len; m++) {
                        if (memcmp(chunk + mp, "mhod", 4) != 0) break;
                        uint32_t mhod_len  = rd32(chunk + mp + 8);
                        uint32_t mhod_type = rd32(chunk + mp + 12);
                        if (mhod_len == 0 || mp + mhod_len > body_len) break;
                        if (mhod_type == 1)      parse_mhod_string(chunk + mp, mhod_len, title, sizeof(title));
                        else if (mhod_type == 2) parse_mhod_string(chunk + mp, mhod_len, loc, sizeof(loc));
                        else if (mhod_type == 3) parse_mhod_string(chunk + mp, mhod_len, album, sizeof(album));
                        else if (mhod_type == 4) parse_mhod_string(chunk + mp, mhod_len, artist, sizeof(artist));
                        else if (mhod_type == 5) parse_mhod_string(chunk + mp, mhod_len, genre, sizeof(genre));
                        else if (mhod_type == 22) parse_mhod_string(chunk + mp, mhod_len, album_artist, sizeof(album_artist));
                        mp += mhod_len;
                    }

                    trim_right(loc);
                    if (loc[0]) {
                        for (char *c = loc; *c; c++) {
                            if (*c == ':') *c = '/';
                        }
                        char fs_buf[420];
                        if (loc[0] == '/')
                            snprintf(fs_buf, sizeof(fs_buf), "/mnt/sdcard%s", loc);
                        else
                            snprintf(fs_buf, sizeof(fs_buf), "/mnt/sdcard/%s", loc);

                        bool is_video_item = ((media_type & (0x02U | 0x20U | 0x40U)) != 0) ||
                                             has_ext_ci(fs_buf, ".m4v") ||
                                             has_ext_ci(fs_buf, ".mov") ||
                                             has_ext_ci(fs_buf, ".mkv");
                        if (!is_video_item && has_audio_ext(fs_buf) && ensure_track_cap(db, db->track_count + 1)) {
                            if (!title[0]) {
                                const char *sl = strrchr(fs_buf, '/');
                                snprintf(title, sizeof(title), "%.127s", sl ? sl + 1 : fs_buf);
                            }
                            const char *fs_p = arena_strdup(db, fs_buf);
                            const char *rb_p = (strncmp(fs_p, "/mnt/sdcard", 11) == 0) ? (fs_p + 11) : fs_p;

                            struct ipod_track *tr = &db->tracks[db->track_count];
                            memset(tr, 0, sizeof(*tr));
                            uint32_t y = (mhit_hdr >= 56) ? rd32(mhit_head + 52) : 0;
                            tr->track_id       = rd32(mhit_head + 16);
                            tr->is_compilation = (mhit_head[30] != 0) ||
                                                 is_various_artists_str(album_artist) ||
                                                 is_various_artists_str(artist);
                            tr->rating         = (mhit_head[31] <= 100) ? mhit_head[31] : 0;
                            tr->year        = (y >= 1000 && y <= 2999) ? (uint16_t)y : 0;
                            tr->duration_ms = rd32(mhit_head + 40);
                            tr->track_num   = (uint16_t)rd32(mhit_head + 44);
                            if (mhit_hdr >= 84)  tr->play_count      = rd32(mhit_head + 80);
                            if (mhit_hdr >= 92)  tr->last_played_mac = rd32(mhit_head + 88);
                            if (mhit_hdr >= 112) tr->bookmark_ms     = rd32(mhit_head + 108);
                            if (mhit_hdr >= 156) tr->skip_count      = rd32(mhit_head + 152);
                            if (mhit_hdr >= 164) tr->last_skipped_mac = rd32(mhit_head + 160);
                            tr->title       = arena_strdup(db, title);
                            tr->artist      = arena_strdup(db, artist);
                            tr->album       = arena_strdup(db, album);
                            tr->genre       = arena_strdup(db, genre);
                            tr->fs_path     = fs_p;
                            tr->rb_path     = rb_p;
                            if (pos_to_track && t < num_tracks)
                                pos_to_track[t] = db->track_count;
                            db->track_count++;
                        }
                    }
                    tp += mhit_len;
                }
                if (pos_to_track) {
                    overlay_itunes_sidecars(db, db_path, pos_to_track, num_tracks);
                    free(pos_to_track);
                }
                if (db->track_count > 1)
                    qsort(db->tracks, (size_t)db->track_count, sizeof(struct ipod_track), cmp_track);
                db->from_itunesdb = true;
            }
        } else if (mhsd_type == 2 && child + 12 <= mhsd_end) {
            uint8_t mhlp[12];
            if (fseeko(f, (off_t)child, SEEK_SET) == 0 &&
                fread(mhlp, 1, 12, f) == 12 && memcmp(mhlp, "mhlp", 4) == 0) {
                uint32_t mhlp_hdr = rd32(mhlp + 4);
                uint32_t num_pl   = rd32(mhlp + 8);
                uint64_t pp = child + mhlp_hdr;

                struct id_map_entry *id_map = NULL;
                int id_map_n = db->track_count;
                if (id_map_n > 0) {
                    id_map = malloc(sizeof(struct id_map_entry) * (size_t)id_map_n);
                    if (id_map) {
                        for (int i = 0; i < id_map_n; i++) {
                            id_map[i].track_id = db->tracks[i].track_id;
                            id_map[i].index = i;
                        }
                        qsort(id_map, (size_t)id_map_n, sizeof(struct id_map_entry), cmp_id_map);
                    }
                }

                for (uint32_t p = 0; p < num_pl && pp + 24 <= mhsd_end; p++) {
                    uint8_t mhyp[24];
                    if (fseeko(f, (off_t)pp, SEEK_SET) != 0) break;
                    if (fread(mhyp, 1, 24, f) != 24 || memcmp(mhyp, "mhyp", 4) != 0) break;
                    uint32_t mhyp_hdr  = rd32(mhyp + 4);
                    uint32_t mhyp_len  = rd32(mhyp + 8);
                    uint32_t n_mhod    = rd32(mhyp + 12);
                    uint32_t n_mhip    = rd32(mhyp + 16);
                    uint8_t  is_master = mhyp[20];
                    if (mhyp_len < mhyp_hdr || pp + mhyp_len > mhsd_end) break;

                    if (!is_master && n_mhip > 0 && db->playlist_count < DB_MAX_PLAYLISTS) {
                        struct ipod_playlist *pl = &db->playlists[db->playlist_count];
                        memset(pl, 0, sizeof(*pl));
                        snprintf(pl->name, sizeof(pl->name), "Playlist %d", db->playlist_count + 1);
                        uint64_t mp = pp + mhyp_hdr;
                        uint64_t p_end = pp + mhyp_len;

                        for (uint32_t m = 0; m < n_mhod && mp + 16 <= p_end; m++) {
                            uint8_t mh[16];
                            if (fseeko(f, (off_t)mp, SEEK_SET) != 0) break;
                            if (fread(mh, 1, 16, f) != 16 || memcmp(mh, "mhod", 4) != 0) break;
                            uint32_t ml = rd32(mh + 8);
                            uint32_t mt = rd32(mh + 12);
                            if (ml == 0 || mp + ml > p_end) break;
                            if (mt == 50 || mt == 51) {
                                pl->is_smart = true;
                            } else if (mt == 1 && ml <= 4096) {
                                if (ml > chunk_cap) {
                                    uint8_t *nb = realloc(chunk, ml);
                                    if (nb) { chunk = nb; chunk_cap = ml; }
                                }
                                if (chunk && ml <= chunk_cap &&
                                    fseeko(f, (off_t)mp, SEEK_SET) == 0 &&
                                    fread(chunk, 1, ml, f) == ml) {
                                    parse_mhod_string(chunk, ml, pl->name, sizeof(pl->name));
                                }
                            }
                            mp += ml;
                        }

                        pl->track_indices = malloc(sizeof(int) * n_mhip);
                        if (pl->track_indices) {
                            for (uint32_t k = 0; k < n_mhip && mp + 28 <= p_end; k++) {
                                uint8_t mhip[28];
                                if (fseeko(f, (off_t)mp, SEEK_SET) != 0) break;
                                if (fread(mhip, 1, 28, f) != 28 || memcmp(mhip, "mhip", 4) != 0) break;
                                uint32_t il  = rd32(mhip + 8);
                                uint32_t tid = rd32(mhip + 24);
                                if (il == 0 || mp + il > p_end) break;
                                int ti = find_track_by_id_map(id_map, id_map_n, tid);
                                if (ti >= 0) pl->track_indices[pl->track_count++] = ti;
                                mp += il;
                            }
                            if (pl->track_count > 0) db->playlist_count++;
                            else { free(pl->track_indices); pl->track_indices = NULL; }
                        }
                    }
                    pp += mhyp_len;
                }
                free(id_map);
            }
        }
        pos += mhsd_len;
    }

    free(chunk);
    return db->track_count > 0;
}

/* =========================================================================
 * Persistent Disk-Backed File DB Cache (/mnt/sdcard/.system/file_db.bin)
 * Stores scanned file metadata on disk and mmaps string pool + group tables
 * read-only so large libraries don't exhaust RAM or rescan on every boot.
 * ========================================================================= */
#define FILE_DB_PATH     "/mnt/sdcard/.system/file_db.bin"
#define FILE_DB_TMP_PATH "/mnt/sdcard/.system/file_db.bin.tmp"
#define FILE_DB_MAGIC    0x31424446U /* "FDB1" */
#define FILE_DB_VERSION  2U

struct file_db_header {
    uint32_t magic;
    uint32_t version;
    uint32_t track_count;
    uint32_t artist_count;
    uint32_t album_count;
    uint32_t reserved;
    int64_t  music_mtime;
    int64_t  sdcard_mtime;
    uint64_t tracks_offset;
    uint64_t artists_offset;
    uint64_t albums_offset;
    uint64_t strings_offset;
    uint64_t strings_size;
    uint64_t total_size;
};

struct file_db_track_disk {
    uint32_t track_id;
    uint32_t title_off;
    uint32_t artist_off;
    uint32_t album_off;
    uint32_t genre_off;
    uint32_t fs_path_off;
    uint32_t rb_path_off;
    uint32_t duration_ms;
    uint16_t track_num;
    uint16_t year;
    uint8_t  rating;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t play_count;
    uint32_t last_played_mac;
    uint32_t skip_count;
    uint32_t last_skipped_mac;
    uint32_t bookmark_ms;
};

struct fdb_str_pool {
    char    *buf;
    size_t   used;
    size_t   cap;
    uint32_t *ht_off;
    uint32_t *ht_hash;
    size_t   ht_cap;
    size_t   ht_used;
};

static uint32_t fdb_hash_str(const char *s)
{
    uint32_t h = 2166136261U;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619U;
    }
    return h ? h : 1U;
}

static bool fdb_pool_init(struct fdb_str_pool *p)
{
    memset(p, 0, sizeof(*p));
    p->cap = 65536;
    p->buf = malloc(p->cap);
    p->ht_cap = 4096;
    p->ht_off = calloc(p->ht_cap, sizeof(uint32_t));
    p->ht_hash = calloc(p->ht_cap, sizeof(uint32_t));
    if (!p->buf || !p->ht_off || !p->ht_hash) {
        free(p->buf); free(p->ht_off); free(p->ht_hash);
        memset(p, 0, sizeof(*p));
        return false;
    }
    p->buf[0] = '\0';
    p->used = 1;
    return true;
}

static void fdb_pool_free(struct fdb_str_pool *p)
{
    free(p->buf);
    free(p->ht_off);
    free(p->ht_hash);
    memset(p, 0, sizeof(*p));
}

static bool fdb_pool_rehash(struct fdb_str_pool *p, size_t new_cap)
{
    uint32_t *no = calloc(new_cap, sizeof(uint32_t));
    uint32_t *nh = calloc(new_cap, sizeof(uint32_t));
    if (!no || !nh) { free(no); free(nh); return false; }
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < p->ht_cap; i++) {
        if (!p->ht_hash[i]) continue;
        size_t slot = p->ht_hash[i] & mask;
        while (nh[slot]) slot = (slot + 1) & mask;
        nh[slot] = p->ht_hash[i];
        no[slot] = p->ht_off[i];
    }
    free(p->ht_off);
    free(p->ht_hash);
    p->ht_off = no;
    p->ht_hash = nh;
    p->ht_cap = new_cap;
    return true;
}

static uint32_t fdb_pool_intern(struct fdb_str_pool *p, const char *s, bool dedup)
{
    if (!s || !s[0]) return 0;
    size_t len = strlen(s) + 1;
    uint32_t h = 0;
    if (dedup) {
        if ((p->ht_used + 1) * 10 >= p->ht_cap * 7)
            fdb_pool_rehash(p, p->ht_cap * 2);
        h = fdb_hash_str(s);
        size_t mask = p->ht_cap - 1;
        size_t slot = h & mask;
        while (p->ht_hash[slot]) {
            if (p->ht_hash[slot] == h && strcmp(p->buf + p->ht_off[slot], s) == 0)
                return p->ht_off[slot];
            slot = (slot + 1) & mask;
        }
        if (p->used + len > p->cap) {
            size_t nc = p->cap * 2;
            while (nc < p->used + len) nc *= 2;
            char *nb = realloc(p->buf, nc);
            if (!nb) return 0;
            p->buf = nb;
            p->cap = nc;
        }
        uint32_t off = (uint32_t)p->used;
        memcpy(p->buf + off, s, len);
        p->used += len;
        p->ht_hash[slot] = h;
        p->ht_off[slot] = off;
        p->ht_used++;
        return off;
    }
    if (p->used + len > p->cap) {
        size_t nc = p->cap * 2;
        while (nc < p->used + len) nc *= 2;
        char *nb = realloc(p->buf, nc);
        if (!nb) return 0;
        p->buf = nb;
        p->cap = nc;
    }
    uint32_t off = (uint32_t)p->used;
    memcpy(p->buf + off, s, len);
    p->used += len;
    return off;
}

static int64_t get_dir_mtime(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (int64_t)st.st_mtime;
}

static bool file_db_save(const struct ipod_db *db)
{
    if (!db || db->track_count <= 0) return false;
    mkdir("/mnt/sdcard/.system", 0755);

    struct fdb_str_pool pool;
    if (!fdb_pool_init(&pool)) return false;

    struct file_db_track_disk *dtracks = calloc((size_t)db->track_count, sizeof(*dtracks));
    if (!dtracks) {
        fdb_pool_free(&pool);
        return false;
    }

    for (int i = 0; i < db->track_count; i++) {
        const struct ipod_track *t = &db->tracks[i];
        struct file_db_track_disk *d = &dtracks[i];
        d->track_id         = t->track_id;
        d->title_off        = fdb_pool_intern(&pool, t->title, false);
        d->artist_off       = fdb_pool_intern(&pool, t->artist, true);
        d->album_off        = fdb_pool_intern(&pool, t->album, true);
        d->genre_off        = fdb_pool_intern(&pool, t->genre, true);
        d->fs_path_off      = fdb_pool_intern(&pool, t->fs_path, false);
        d->rb_path_off      = fdb_pool_intern(&pool, t->rb_path, false);
        d->duration_ms      = t->duration_ms;
        d->track_num        = t->track_num;
        d->year             = t->year;
        d->rating           = t->rating;
        d->flags            = (t->is_favorite ? 1U : 0U) | (t->is_compilation ? 2U : 0U);
        d->play_count       = t->play_count;
        d->last_played_mac  = t->last_played_mac;
        d->skip_count       = t->skip_count;
        d->last_skipped_mac = t->last_skipped_mac;
        d->bookmark_ms      = t->bookmark_ms;
    }

    struct file_db_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic          = FILE_DB_MAGIC;
    hdr.version        = FILE_DB_VERSION;
    hdr.track_count    = (uint32_t)db->track_count;
    hdr.artist_count   = (uint32_t)db->artist_count;
    hdr.album_count    = (uint32_t)db->album_count;
    hdr.music_mtime    = get_dir_mtime("/mnt/sdcard/Music");
    hdr.sdcard_mtime   = get_dir_mtime("/mnt/sdcard");
    hdr.tracks_offset  = sizeof(hdr);
    hdr.artists_offset = hdr.tracks_offset + (uint64_t)hdr.track_count * sizeof(struct file_db_track_disk);
    hdr.albums_offset  = hdr.artists_offset + (uint64_t)hdr.artist_count * sizeof(struct ipod_group);
    hdr.strings_offset = hdr.albums_offset + (uint64_t)hdr.album_count * sizeof(struct ipod_group);
    hdr.strings_size   = (uint64_t)pool.used;
    hdr.total_size     = hdr.strings_offset + hdr.strings_size;

    FILE *f = fopen(FILE_DB_TMP_PATH, "wb");
    if (!f) {
        free(dtracks);
        fdb_pool_free(&pool);
        return false;
    }

    bool ok = true;
    if (fwrite(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) ok = false;
    if (ok && hdr.track_count > 0 &&
        fwrite(dtracks, sizeof(*dtracks), hdr.track_count, f) != hdr.track_count) ok = false;
    if (ok && hdr.artist_count > 0 &&
        fwrite(db->artists, sizeof(struct ipod_group), hdr.artist_count, f) != hdr.artist_count) ok = false;
    if (ok && hdr.album_count > 0 &&
        fwrite(db->albums, sizeof(struct ipod_group), hdr.album_count, f) != hdr.album_count) ok = false;
    if (ok && pool.used > 0 &&
        fwrite(pool.buf, 1, pool.used, f) != pool.used) ok = false;
    if (ok && fflush(f) != 0) ok = false;
    if (ok) fsync(fileno(f));
    fclose(f);

    free(dtracks);
    fdb_pool_free(&pool);

    if (!ok) {
        unlink(FILE_DB_TMP_PATH);
        return false;
    }
    if (rename(FILE_DB_TMP_PATH, FILE_DB_PATH) != 0) {
        unlink(FILE_DB_TMP_PATH);
        return false;
    }
    return true;
}

static const char *fdb_str_at(const char *pool, uint64_t pool_sz, uint32_t off)
{
    if (!pool || off >= pool_sz) return "";
    return pool + off;
}

static bool file_db_load_mmap(struct ipod_db *db, bool check_mtime)
{
    int fd = open(FILE_DB_PATH, O_RDONLY);
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct file_db_header)) {
        close(fd);
        return false;
    }
    size_t fsz = (size_t)st.st_size;
    void *base = mmap(NULL, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (base == MAP_FAILED) return false;

    const struct file_db_header *hdr = (const struct file_db_header *)base;
    if (hdr->magic != FILE_DB_MAGIC || hdr->version != FILE_DB_VERSION ||
        hdr->total_size != (uint64_t)fsz ||
        hdr->track_count == 0 || hdr->track_count > DB_MAX_TRACKS ||
        hdr->artist_count > DB_MAX_GROUPS || hdr->album_count > DB_MAX_GROUPS ||
        hdr->strings_size == 0 ||
        hdr->tracks_offset + (uint64_t)hdr->track_count * sizeof(struct file_db_track_disk) > hdr->total_size ||
        hdr->artists_offset + (uint64_t)hdr->artist_count * sizeof(struct ipod_group) > hdr->total_size ||
        hdr->albums_offset + (uint64_t)hdr->album_count * sizeof(struct ipod_group) > hdr->total_size ||
        hdr->strings_offset + hdr->strings_size > hdr->total_size) {
        munmap(base, fsz);
        return false;
    }

    const char *str_pool = (const char *)base + hdr->strings_offset;
    if (str_pool[hdr->strings_size - 1] != '\0') {
        munmap(base, fsz);
        return false;
    }

    if (check_mtime) {
        int64_t cur_music = get_dir_mtime("/mnt/sdcard/Music");
        if (cur_music != hdr->music_mtime) {
            munmap(base, fsz);
            return false;
        }
    }

    struct ipod_track *tracks = calloc((size_t)hdr->track_count, sizeof(struct ipod_track));
    if (!tracks) {
        munmap(base, fsz);
        return false;
    }

    const struct file_db_track_disk *dtracks =
        (const struct file_db_track_disk *)((const uint8_t *)base + hdr->tracks_offset);
    for (uint32_t i = 0; i < hdr->track_count; i++) {
        const struct file_db_track_disk *d = &dtracks[i];
        struct ipod_track *t = &tracks[i];
        t->track_id         = d->track_id;
        t->title            = fdb_str_at(str_pool, hdr->strings_size, d->title_off);
        t->artist           = fdb_str_at(str_pool, hdr->strings_size, d->artist_off);
        t->album            = fdb_str_at(str_pool, hdr->strings_size, d->album_off);
        t->genre            = fdb_str_at(str_pool, hdr->strings_size, d->genre_off);
        t->fs_path          = fdb_str_at(str_pool, hdr->strings_size, d->fs_path_off);
        t->rb_path          = fdb_str_at(str_pool, hdr->strings_size, d->rb_path_off);
        t->duration_ms      = d->duration_ms;
        t->track_num        = d->track_num;
        t->year             = d->year;
        t->rating           = d->rating;
        t->is_favorite      = (d->flags & 1U) != 0;
        t->is_compilation   = (d->flags & 2U) != 0;
        t->play_count       = d->play_count;
        t->last_played_mac  = d->last_played_mac;
        t->skip_count       = d->skip_count;
        t->last_skipped_mac = d->last_skipped_mac;
        t->bookmark_ms      = d->bookmark_ms;
    }

    ipod_db_free(db);
    db->tracks         = tracks;
    db->track_count    = (int)hdr->track_count;
    db->track_cap      = (int)hdr->track_count;
    db->artists        = hdr->artist_count ? (struct ipod_group *)((uint8_t *)base + hdr->artists_offset) : NULL;
    db->artist_count   = (int)hdr->artist_count;
    db->albums         = hdr->album_count ? (struct ipod_group *)((uint8_t *)base + hdr->albums_offset) : NULL;
    db->album_count    = (int)hdr->album_count;
    db->mmap_base      = base;
    db->mmap_size      = fsz;
    db->groups_mmapped = true;
    db->from_itunesdb  = false;
    return true;
}

bool ipod_db_load_ex(struct ipod_db *db, bool use_ipod_db, bool force_rescan, ipod_db_progress_cb cb, void *user)
{
    ipod_db_free(db);

    if (!use_ipod_db) {
        if (!force_rescan && file_db_load_mmap(db, true))
            return true;
        if (!ensure_track_cap(db, 2048)) return false;
        struct scan_ctx sctx = { .cb = cb, .user = user, .dirs_scanned = 0, .cancelled = false };
        scan_dir_mp3(db, "/mnt/sdcard/Music", 0, false, &sctx);
        if (!sctx.cancelled)
            scan_dir_mp3(db, "/mnt/sdcard", 0, true, &sctx);
        if (db->track_count > 1)
            qsort(db->tracks, (size_t)db->track_count, sizeof(struct ipod_track), cmp_track);
        build_groups(db);
        if (!sctx.cancelled && db->track_count > 0 && file_db_save(db)) {
            /* Reload via read-only mmap so heap string slabs & group copies are freed immediately */
            file_db_load_mmap(db, false);
        }
        return db->track_count > 0;
    }

    if (cb) cb(0, 0, "iTunesDB", user);
    if (!ensure_track_cap(db, 2048)) return false;

    const char *db_paths[] = {
        "/mnt/sdcard/iPod_Control/iTunes/iTunesDB",
        "/iPod_Control/iTunes/iTunesDB",
        NULL
    };

    for (int i = 0; db_paths[i]; i++) {
        FILE *f = fopen(db_paths[i], "rb");
        if (!f) continue;
        bool ok = load_itunesdb_stream(db, f, db_paths[i]);
        fclose(f);
        if (ok) break;
    }

    if (db->track_count == 0) {
        if (!force_rescan && file_db_load_mmap(db, true))
            return true;
        struct scan_ctx sctx = { .cb = cb, .user = user, .dirs_scanned = 0, .cancelled = false };
        scan_dir_mp3(db, "/mnt/sdcard/iPod_Control/Music", 0, false, &sctx);
        if (!sctx.cancelled)
            scan_dir_mp3(db, "/mnt/sdcard/Music", 0, false, &sctx);
        if (db->track_count > 1)
            qsort(db->tracks, (size_t)db->track_count, sizeof(struct ipod_track), cmp_track);
        build_groups(db);
        if (!sctx.cancelled && db->track_count > 0 && file_db_save(db))
            file_db_load_mmap(db, false);
        return db->track_count > 0;
    }

    build_groups(db);
    return db->track_count > 0;
}

bool ipod_db_load(struct ipod_db *db, bool use_ipod_db, ipod_db_progress_cb cb, void *user)
{
    return ipod_db_load_ex(db, use_ipod_db, false, cb, user);
}
