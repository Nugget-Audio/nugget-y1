#include "simple_applet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#define MAX_ENTRIES 256

struct fb_entry {
    char      name[160];
    char      size_str[32];
    bool      is_dir;
    long long size;
};

static const struct sa_host_api *g_host = NULL;
static struct sa_list            g_list;
static struct fb_entry           g_entries[MAX_ENTRIES];
static int                       g_count = 0;
static struct sa_row             g_rows[MAX_ENTRIES + 2];

static char g_cur_dir[512] = "";
static bool g_show_hidden = false;

static char g_clip_path[512] = "";
static char g_clip_name[160] = "";
static bool g_clip_is_move = false;

static void format_size(long long sz, char *out, size_t out_sz)
{
    if (sz < 1024LL)
        snprintf(out, out_sz, "%lld B", sz);
    else if (sz < 1024LL * 1024LL)
        snprintf(out, out_sz, "%.1f KB", (double)sz / 1024.0);
    else if (sz < 1024LL * 1024LL * 1024LL)
        snprintf(out, out_sz, "%.1f MB", (double)sz / (1024.0 * 1024.0));
    else
        snprintf(out, out_sz, "%.2f GB", (double)sz / (1024.0 * 1024.0 * 1024.0));
}

static bool has_ext(const char *name, const char *const *exts)
{
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1]) return false;
    dot++;
    for (int i = 0; exts[i]; i++) {
        if (strcasecmp(dot, exts[i]) == 0)
            return true;
    }
    return false;
}

static bool is_image_file(const char *name)
{
    static const char *const exts[] = { "png", "jpg", "jpeg", NULL };
    return has_ext(name, exts);
}

static bool is_audio_file(const char *name)
{
    static const char *const exts[] = { "mp3", "flac", "wav", "m4a", "aac", "ogg", "opus", NULL };
    return has_ext(name, exts);
}

static bool is_text_file(const char *name)
{
    static const char *const exts[] = {
        "txt", "conf", "cfg", "nug", "log", "md", "json", "xml",
        "sh", "c", "h", "py", "ini", "m3u", "m3u8", "csv", NULL
    };
    return has_ext(name, exts);
}

static const char *icon_for_entry(const struct fb_entry *e)
{
    if (e->is_dir) return "folder";
    if (is_image_file(e->name)) return "image";
    if (is_audio_file(e->name)) return "music";
    if (is_text_file(e->name)) return "file-text";
    return "file";
}

static int cmp_entry(const void *a, const void *b)
{
    const struct fb_entry *ea = (const struct fb_entry *)a;
    const struct fb_entry *eb = (const struct fb_entry *)b;
    if (ea->is_dir != eb->is_dir)
        return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void scan_dir(void)
{
    g_count = 0;
    DIR *d = opendir(g_cur_dir);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL && g_count < MAX_ENTRIES) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (!g_show_hidden && de->d_name[0] == '.')
            continue;

        char full[768];
        snprintf(full, sizeof(full), "%s/%s", g_cur_dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;

        struct fb_entry *e = &g_entries[g_count++];
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        e->is_dir = S_ISDIR(st.st_mode);
        e->size = (long long)st.st_size;
        if (e->is_dir)
            e->size_str[0] = '\0';
        else
            format_size(e->size, e->size_str, sizeof(e->size_str));
    }
    closedir(d);

    if (g_count > 1)
        qsort(g_entries, (size_t)g_count, sizeof(g_entries[0]), cmp_entry);

    const char *root = g_host->sdcard_root();
    if (strcmp(g_cur_dir, root) == 0) {
        g_host->set_header("File Browser", "파일 탐색기", "folder");
    } else {
        const char *bn = strrchr(g_cur_dir, '/');
        bn = (bn && bn[1]) ? (bn + 1) : g_cur_dir;
        g_host->set_header(bn, bn, "folder");
    }
}

static bool copy_file_data(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }

    uint8_t buf[16384];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    fclose(in);
    return ok;
}

static void open_text_file(const char *name, const char *full)
{
    FILE *f = fopen(full, "rb");
    if (!f) {
        g_host->toast(SA_TR(g_host, "Cannot open file", "파일을 열 수 없음"), 1400);
        return;
    }
    char *buf = (char *)malloc(65536);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, 65535, f);
    buf[n] = '\0';
    fclose(f);
    g_host->view_text(name, buf);
    free(buf);
}

static void handle_paste(void)
{
    if (!g_clip_path[0] || !g_clip_name[0]) return;
    char dst[768];
    snprintf(dst, sizeof(dst), "%s/%s", g_cur_dir, g_clip_name);
    if (strcmp(g_clip_path, dst) == 0) {
        g_host->toast(SA_TR(g_host, "Same folder", "같은 폴더입니다"), 1200);
        return;
    }

    bool ok = false;
    if (g_clip_is_move) {
        if (rename(g_clip_path, dst) == 0) ok = true;
        else if (copy_file_data(g_clip_path, dst)) { unlink(g_clip_path); ok = true; }
    } else {
        ok = copy_file_data(g_clip_path, dst);
    }

    if (ok) {
        g_host->toast(g_clip_is_move ? SA_TR(g_host, "Moved", "이동됨")
                                     : SA_TR(g_host, "Copied", "복사됨"), 1200);
        g_clip_path[0] = '\0';
        g_clip_name[0] = '\0';
        scan_dir();
    } else {
        g_host->toast(SA_TR(g_host, "Operation failed", "작업 실패"), 1400);
    }
}

static void handle_file_actions(const struct fb_entry *e)
{
    char full[768];
    snprintf(full, sizeof(full), "%s/%s", g_cur_dir, e->name);

    const char *opts[6];
    int actions[6];
    int n = 0;

    if (is_image_file(e->name)) {
        opts[n] = SA_TR(g_host, "View Image", "이미지 보기");
        actions[n++] = 1;
    } else if (is_text_file(e->name)) {
        opts[n] = SA_TR(g_host, "View Text", "텍스트 보기");
        actions[n++] = 2;
    }
    opts[n] = SA_TR(g_host, "Copy", "복사");
    actions[n++] = 3;
    opts[n] = SA_TR(g_host, "Move", "이동");
    actions[n++] = 4;
    opts[n] = SA_TR(g_host, "Delete", "삭제");
    actions[n++] = 5;

    int choice = g_host->modal_menu(e->name, opts, n);
    if (choice < 0 || choice >= n) return;

    switch (actions[choice]) {
    case 1:
        g_host->view_image(e->name, full);
        break;
    case 2:
        open_text_file(e->name, full);
        break;
    case 3:
        snprintf(g_clip_path, sizeof(g_clip_path), "%s", full);
        snprintf(g_clip_name, sizeof(g_clip_name), "%s", e->name);
        g_clip_is_move = false;
        g_host->toast(SA_TR(g_host, "Copied to clipboard", "클립보드에 복사됨"), 1200);
        break;
    case 4:
        snprintf(g_clip_path, sizeof(g_clip_path), "%s", full);
        snprintf(g_clip_name, sizeof(g_clip_name), "%s", e->name);
        g_clip_is_move = true;
        g_host->toast(SA_TR(g_host, "Ready to move", "이동 준비됨"), 1200);
        break;
    case 5: {
        char body[200];
        snprintf(body, sizeof(body), SA_TR(g_host, "Delete %s?", "%s을(를) 삭제할까요?"), e->name);
        if (g_host->modal_confirm(SA_TR(g_host, "Delete File", "파일 삭제"), body,
                                  SA_TR(g_host, "Delete", "삭제"), SA_TR(g_host, "Cancel", "취소"))) {
            if (unlink(full) == 0) {
                g_host->toast(SA_TR(g_host, "Deleted", "삭제됨"), 1200);
                scan_dir();
            } else {
                g_host->toast(SA_TR(g_host, "Delete failed", "삭제 실패"), 1400);
            }
        }
        break;
    }
    default:
        break;
    }
}

static int build_rows(int *out_paste_idx, int *out_hidden_idx)
{
    int total = 0;
    for (int i = 0; i < g_count; i++) {
        g_rows[total].title = g_entries[i].name;
        g_rows[total].subtitle = NULL;
        g_rows[total].icon = icon_for_entry(&g_entries[i]);
        if (g_entries[i].is_dir) {
            g_rows[total].type = SA_ROW_ACTION;
            g_rows[total].value = NULL;
        } else {
            g_rows[total].type = SA_ROW_INFO;
            g_rows[total].value = g_entries[i].size_str;
        }
        g_rows[total].toggle_on = false;
        total++;
    }

    int paste_idx = -1;
    if (g_clip_path[0]) {
        paste_idx = total;
        g_rows[total].title = g_clip_is_move ? SA_TR(g_host, "Move Here", "여기로 이동")
                                             : SA_TR(g_host, "Paste Here", "여기에 붙여넣기");
        g_rows[total].subtitle = g_clip_name;
        g_rows[total].icon = "copy";
        g_rows[total].type = SA_ROW_BADGE;
        g_rows[total].value = SA_TR(g_host, "Paste", "붙여넣기");
        g_rows[total].toggle_on = false;
        total++;
    }

    int hidden_idx = total;
    g_rows[total].title = SA_TR(g_host, "Show Hidden Files", "숨김 파일 표시");
    g_rows[total].subtitle = NULL;
    g_rows[total].icon = g_show_hidden ? "eye" : "eye-off";
    g_rows[total].type = SA_ROW_TOGGLE;
    g_rows[total].value = NULL;
    g_rows[total].toggle_on = g_show_hidden;
    total++;

    if (out_paste_idx) *out_paste_idx = paste_idx;
    if (out_hidden_idx) *out_hidden_idx = hidden_idx;
    return total;
}

static bool fb_on_open(void)
{
    snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", g_host->sdcard_root());
    memset(&g_list, 0, sizeof(g_list));
    scan_dir();
    return true;
}

static void fb_on_close(void)
{
    /* Nothing to tear down */
}

static void fb_on_render(int ox)
{
    int total = build_rows(NULL, NULL);
    g_host->list_clamp(&g_list, total);
    g_host->list_draw(&g_list, g_rows, total, ox);
}

static void fb_on_button(uint32_t btn)
{
    int paste_idx = -1, hidden_idx = -1;
    int total = build_rows(&paste_idx, &hidden_idx);

    if (g_host->list_scroll(&g_list, btn, total))
        return;

    if (btn == SA_BTN_MENU) {
        const char *root = g_host->sdcard_root();
        if (strcmp(g_cur_dir, root) == 0) {
            g_host->request_close();
        } else {
            char *sl = strrchr(g_cur_dir, '/');
            if (sl && sl > g_cur_dir && (size_t)(sl - g_cur_dir) >= strlen(root))
                *sl = '\0';
            else
                snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", root);
            scan_dir();
            memset(&g_list, 0, sizeof(g_list));
        }
    } else if (btn == SA_BTN_SELECT) {
        if (g_list.sel < g_count) {
            struct fb_entry *e = &g_entries[g_list.sel];
            if (e->is_dir) {
                char next[512];
                snprintf(next, sizeof(next), "%s/%s", g_cur_dir, e->name);
                snprintf(g_cur_dir, sizeof(g_cur_dir), "%s", next);
                scan_dir();
                memset(&g_list, 0, sizeof(g_list));
            } else {
                handle_file_actions(e);
            }
        } else if (g_list.sel == paste_idx) {
            handle_paste();
        } else if (g_list.sel == hidden_idx) {
            g_show_hidden = !g_show_hidden;
            scan_dir();
            g_host->list_clamp(&g_list, g_count + (g_clip_path[0] ? 2 : 1));
        }
    }
}

static const struct sa_applet_desc g_desc = {
    .api_version = SA_API_VERSION,
    .on_open     = fb_on_open,
    .on_close    = fb_on_close,
    .on_render   = fb_on_render,
    .on_button   = fb_on_button,
};

const struct sa_applet_desc *y1_applet_register(const struct sa_host_api *host)
{
    g_host = host;
    return &g_desc;
}
