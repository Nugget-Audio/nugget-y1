#ifndef BOOKS_SUPPORT_H
#define BOOKS_SUPPORT_H

#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define BOOK_MAX_ENTRIES 256
#define BOOK_MAX_BYTES   (512 * 1024)
#define BOOK_MAX_LINES   16384

struct book_entry {
    char name[128];
    char path[512];
};

static struct book_entry g_books[BOOK_MAX_ENTRIES];
static int g_book_count = 0;

static char *g_book_buf = NULL;
static const char *g_book_lines[BOOK_MAX_LINES];
static int g_book_line_lens[BOOK_MAX_LINES];
static int g_book_line_count = 0;
static int g_book_scroll = 0;
static char g_book_cur_path[512] = "";
static char g_book_cur_title[128] = "";

static bool ab_strcasestr_local(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return true;
    }
    return false;
}

static bool ab_ends_with_ci(const char *s, const char *ext)
{
    if (!s || !ext) return false;
    size_t sl = strlen(s), el = strlen(ext);
    if (sl < el) return false;
    for (size_t i = 0; i < el; i++) {
        if (tolower((unsigned char)s[sl - el + i]) != tolower((unsigned char)ext[i]))
            return false;
    }
    return true;
}

static bool ab_is_audiobook(const char *path, const char *genre)
{
    if (path && (ab_ends_with_ci(path, ".m4b") ||
                 ab_strcasestr_local(path, "/audiobooks/")))
        return true;
    if (genre && ab_strcasestr_local(genre, "audiobook"))
        return true;
    return false;
}

static uint32_t ab_load_bookmark(const char *path)
{
    if (!path || !path[0]) return 0;
    FILE *f = fopen("/mnt/sdcard/.system/audiobook_bookmarks.conf", "r");
    if (!f) return 0;
    char line[640];
    uint32_t result = 0;
    while (fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        char *p = tab + 1;
        size_t l = strlen(p);
        while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r')) p[--l] = '\0';
        if (strcmp(p, path) == 0) {
            result = (uint32_t)strtoul(line, NULL, 10);
            break;
        }
    }
    fclose(f);
    return result;
}

static void ab_save_bookmark(const char *path, uint32_t pos_ms)
{
    if (!path || !path[0]) return;
    mkdir("/mnt/sdcard/.system", 0755);
    const char *cfg = "/mnt/sdcard/.system/audiobook_bookmarks.conf";
    const char *tmp = "/mnt/sdcard/.system/audiobook_bookmarks.tmp";
    FILE *in = fopen(cfg, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    bool written = false;
    if (in) {
        char line[640];
        while (fgets(line, sizeof(line), in)) {
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            char *p = tab + 1;
            size_t l = strlen(p);
            while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r')) p[--l] = '\0';
            if (strcmp(p, path) == 0) {
                fprintf(out, "%u\t%s\n", pos_ms, path);
                written = true;
            } else {
                *tab = '\0';
                fprintf(out, "%s\t%s\n", line, p);
            }
        }
        fclose(in);
    }
    if (!written)
        fprintf(out, "%u\t%s\n", pos_ms, path);
    fclose(out);
    rename(tmp, cfg);
}

static int book_cmp(const void *a, const void *b)
{
    const struct book_entry *ba = (const struct book_entry *)a;
    const struct book_entry *bb = (const struct book_entry *)b;
    return strcasecmp(ba->name, bb->name);
}

static void book_scan_folder(const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && g_book_count < BOOK_MAX_ENTRIES) {
        if (de->d_name[0] == '.') continue;
        if (!ab_ends_with_ci(de->d_name, ".txt") && !ab_ends_with_ci(de->d_name, ".md"))
            continue;
        struct book_entry *e = &g_books[g_book_count++];
        snprintf(e->path, sizeof(e->path), "%s/%s", dir_path, de->d_name);
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        char *dot = strrchr(e->name, '.');
        if (dot) *dot = '\0';
    }
    closedir(d);
}

static void book_scan(void)
{
    g_book_count = 0;
    book_scan_folder("/mnt/sdcard/Books");
    book_scan_folder("/mnt/sdcard/Ebooks");
    if (g_book_count > 1)
        qsort(g_books, (size_t)g_book_count, sizeof(g_books[0]), book_cmp);
}

static int book_load_pos(const char *path)
{
    if (!path || !path[0]) return 0;
    FILE *f = fopen("/mnt/sdcard/.system/book_bookmarks.conf", "r");
    if (!f) return 0;
    char line[640];
    int pos = 0;
    while (fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        char *p = tab + 1;
        size_t l = strlen(p);
        while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r')) p[--l] = '\0';
        if (strcmp(p, path) == 0) {
            pos = atoi(line);
            break;
        }
    }
    fclose(f);
    return pos > 0 ? pos : 0;
}

static void book_save_pos(void)
{
    if (!g_book_cur_path[0]) return;
    mkdir("/mnt/sdcard/.system", 0755);
    const char *cfg = "/mnt/sdcard/.system/book_bookmarks.conf";
    const char *tmp = "/mnt/sdcard/.system/book_bookmarks.tmp";
    FILE *in = fopen(cfg, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    bool written = false;
    if (in) {
        char line[640];
        while (fgets(line, sizeof(line), in)) {
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            char *p = tab + 1;
            size_t l = strlen(p);
            while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r')) p[--l] = '\0';
            if (strcmp(p, g_book_cur_path) == 0) {
                fprintf(out, "%d\t%s\n", g_book_scroll, g_book_cur_path);
                written = true;
            } else {
                *tab = '\0';
                fprintf(out, "%s\t%s\n", line, p);
            }
        }
        fclose(in);
    }
    if (!written)
        fprintf(out, "%d\t%s\n", g_book_scroll, g_book_cur_path);
    fclose(out);
    rename(tmp, cfg);
}

static void book_close(void)
{
    book_save_pos();
    if (g_book_buf) {
        free(g_book_buf);
        g_book_buf = NULL;
    }
    g_book_line_count = 0;
    g_book_scroll = 0;
    g_book_cur_path[0] = '\0';
}

static bool book_open(int idx, int max_cols)
{
    if (idx < 0 || idx >= g_book_count) return false;
    book_close();
    const struct book_entry *e = &g_books[idx];
    FILE *f = fopen(e->path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    if (sz > BOOK_MAX_BYTES) sz = BOOK_MAX_BYTES;
    g_book_buf = (char *)malloc((size_t)sz + 1);
    if (!g_book_buf) {
        fclose(f);
        return false;
    }
    size_t nr = fread(g_book_buf, 1, (size_t)sz, f);
    g_book_buf[nr] = '\0';
    fclose(f);

    snprintf(g_book_cur_path, sizeof(g_book_cur_path), "%s", e->path);
    snprintf(g_book_cur_title, sizeof(g_book_cur_title), "%s", e->name);

    if (max_cols < 20) max_cols = 36;
    g_book_line_count = 0;
    const char *p = g_book_buf;
    while (*p && g_book_line_count < BOOK_MAX_LINES) {
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') {
            g_book_lines[g_book_line_count] = p;
            g_book_line_lens[g_book_line_count] = 0;
            g_book_line_count++;
            p++;
            continue;
        }
        const char *start = p;
        const char *last_space = NULL;
        int cols = 0;
        while (*p && *p != '\n' && *p != '\r' && cols < max_cols) {
            unsigned char c = (unsigned char)*p;
            if (c == ' ' || c == '\t') last_space = p;
            if ((c & 0xC0) != 0x80) cols += (c >= 0x80) ? 2 : 1;
            p++;
        }
        if (*p && *p != '\n' && *p != '\r' && last_space && last_space > start) {
            g_book_lines[g_book_line_count] = start;
            g_book_line_lens[g_book_line_count] = (int)(last_space - start);
            g_book_line_count++;
            p = last_space + 1;
        } else {
            g_book_lines[g_book_line_count] = start;
            g_book_line_lens[g_book_line_count] = (int)(p - start);
            g_book_line_count++;
            if (*p == '\r') p++;
            if (*p == '\n') p++;
        }
    }

    g_book_scroll = book_load_pos(e->path);
    if (g_book_scroll >= g_book_line_count) g_book_scroll = 0;
    return true;
}

#define GENRE_MAX_ENTRIES 256

struct genre_entry {
    char name[64];
    int  track_count;
};

static struct genre_entry g_genres[GENRE_MAX_ENTRIES];
static int g_genre_count = 0;

static int genre_cmp(const void *a, const void *b)
{
    const struct genre_entry *ga = (const struct genre_entry *)a;
    const struct genre_entry *gb = (const struct genre_entry *)b;
    return strcasecmp(ga->name, gb->name);
}

static void genres_rebuild(const struct ipod_db *db)
{
    g_genre_count = 0;
    if (!db || !db->tracks) return;
    for (int i = 0; i < db->track_count; i++) {
        const char *g = (db->tracks[i].genre && db->tracks[i].genre[0])
                            ? db->tracks[i].genre
                            : "Unknown Genre";
        int found = -1;
        for (int j = 0; j < g_genre_count; j++) {
            if (strcasecmp(g_genres[j].name, g) == 0) { found = j; break; }
        }
        if (found >= 0) {
            g_genres[found].track_count++;
        } else if (g_genre_count < GENRE_MAX_ENTRIES) {
            snprintf(g_genres[g_genre_count].name, sizeof(g_genres[g_genre_count].name), "%s", g);
            g_genres[g_genre_count].track_count = 1;
            g_genre_count++;
        }
    }
    if (g_genre_count > 1)
        qsort(g_genres, (size_t)g_genre_count, sizeof(g_genres[0]), genre_cmp);
}

#define YEAR_MAX_ENTRIES 128

struct year_entry {
    uint16_t year;
    char     label[24];
    int      track_count;
};

static struct year_entry g_years[YEAR_MAX_ENTRIES];
static int g_year_count = 0;

static int year_cmp(const void *a, const void *b)
{
    const struct year_entry *ya = (const struct year_entry *)a;
    const struct year_entry *yb = (const struct year_entry *)b;
    if (ya->year == 0 && yb->year != 0) return 1;
    if (yb->year == 0 && ya->year != 0) return -1;
    return (int)yb->year - (int)ya->year;
}

static void years_rebuild(const struct ipod_db *db)
{
    g_year_count = 0;
    if (!db || !db->tracks) return;
    for (int i = 0; i < db->track_count; i++) {
        uint16_t yr = db->tracks[i].year;
        int found = -1;
        for (int j = 0; j < g_year_count; j++) {
            if (g_years[j].year == yr) { found = j; break; }
        }
        if (found >= 0) {
            g_years[found].track_count++;
        } else if (g_year_count < YEAR_MAX_ENTRIES) {
            g_years[g_year_count].year = yr;
            if (yr > 0) snprintf(g_years[g_year_count].label, sizeof(g_years[g_year_count].label), "%u", (unsigned)yr);
            else snprintf(g_years[g_year_count].label, sizeof(g_years[g_year_count].label), "Unknown Year");
            g_years[g_year_count].track_count = 1;
            g_year_count++;
        }
    }
    if (g_year_count > 1)
        qsort(g_years, (size_t)g_year_count, sizeof(g_years[0]), year_cmp);
}

#endif /* BOOKS_SUPPORT_H */
