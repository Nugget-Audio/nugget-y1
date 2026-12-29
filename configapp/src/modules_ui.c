#define _GNU_SOURCE
#include "modules_ui.h"
#include "ui_gfx.h"
#include "innilib.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static struct mod_ui_host g_host;
static struct mod_entry   g_mods[MOD_MAX_COUNT];
static int                g_mod_count = 0;

static bool g_open = false;
static int  g_cur_idx = -1;
static int  g_sel = 0;
static int  g_scroll = 0;
static bool g_log_open = false;
static int  g_log_scroll = 0;
static int  g_osk_setting_idx = -1;

#define MAX_LOG_LINES 160
static char g_log_lines[MAX_LOG_LINES][128];
static int  g_log_count = 0;

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

static const char *get_sd_root(void)
{
    const char *e = getenv("Y1_EMU_SDCARD");
    return (e && e[0]) ? e : "/mnt/sdcard";
}

static bool read_kv(const char *path, const char *key, char *out, size_t out_sz)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t klen = strlen(key);
    char line[512];
    bool ok = false;
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (line[0] == '#' || !line[0]) continue;
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, out_sz, "%s", line + klen + 1);
            ok = true;
            break;
        }
    }
    fclose(f);
    return ok;
}

static void write_kv(const char *path, const char *key, const char *val)
{
    char tmp[420];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *in = fopen(path, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) { if (in) fclose(in); return; }
    size_t klen = strlen(key);
    bool replaced = false;
    if (in) {
        char line[512];
        while (fgets(line, sizeof(line), in)) {
            char cp[512];
            snprintf(cp, sizeof(cp), "%s", line);
            trim(cp);
            if (strncmp(cp, key, klen) == 0 && cp[klen] == '=') {
                fprintf(out, "%s=%s\n", key, val ? val : "");
                replaced = true;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    if (!replaced)
        fprintf(out, "%s=%s\n", key, val ? val : "");
    fclose(out);
    rename(tmp, path);
}

static void refresh_mod_runtime(struct mod_entry *m)
{
    char cfg[384], stp[384];
    snprintf(cfg, sizeof(cfg), "%s/config.ini", m->dir);
    snprintf(stp, sizeof(stp), "%s/status.txt", m->dir);

    char en[16] = "";
    if (read_kv(cfg, "enabled", en, sizeof(en)))
        m->enabled = (strcmp(en, "1") == 0 || strcasecmp(en, "true") == 0);

    for (int i = 0; i < m->num_settings; i++) {
        char v[192] = "";
        if (read_kv(cfg, m->settings[i].key, v, sizeof(v)))
            snprintf(m->settings[i].value, sizeof(m->settings[i].value), "%s", v);
        else
            snprintf(m->settings[i].value, sizeof(m->settings[i].value), "%s", m->settings[i].def_val);
    }
    for (int i = 0; i < m->num_actions; i++) {
        char ak[64], av[48] = "";
        snprintf(ak, sizeof(ak), "auto.%s", m->actions[i].key);
        if (read_kv(cfg, ak, av, sizeof(av)))
            snprintf(m->actions[i].auto_trigger, sizeof(m->actions[i].auto_trigger), "%s", av);
        else
            snprintf(m->actions[i].auto_trigger, sizeof(m->actions[i].auto_trigger), "off");
    }

    m->status[0] = '\0';
    FILE *sf = fopen(stp, "r");
    if (sf) {
        if (fgets(m->status, sizeof(m->status), sf))
            trim(m->status);
        fclose(sf);
    }
    if (!m->status[0])
        snprintf(m->status, sizeof(m->status), "%s", m->enabled ? "Running" : "Disabled");
}

static int cmp_mod_entry(const void *a, const void *b)
{
    const struct mod_entry *ma = (const struct mod_entry *)a;
    const struct mod_entry *mb = (const struct mod_entry *)b;
    return strcasecmp(ma->name, mb->name);
}

void mod_ui_init(const struct mod_ui_host *host)
{
    if (host) g_host = *host;
}

void mod_ui_scan(void)
{
    g_mod_count = 0;
    char root[320];
    snprintf(root, sizeof(root), "%s/.modules", get_sd_root());
    DIR *d = opendir(root);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL && g_mod_count < MOD_MAX_COUNT) {
        if (de->d_name[0] == '.') continue;
        char dir[320], mf[384];
        snprintf(dir, sizeof(dir), "%s/%s", root, de->d_name);
        snprintf(mf, sizeof(mf), "%s/MODULE_MANIFEST.NUG", dir);
        if (access(mf, R_OK) != 0) continue;

        struct mod_entry *m = &g_mods[g_mod_count];
        memset(m, 0, sizeof(*m));
        snprintf(m->id, sizeof(m->id), "%s", de->d_name);
        snprintf(m->name, sizeof(m->name), "%s", de->d_name);
        snprintf(m->targets, sizeof(m->targets), "*");
        snprintf(m->dir, sizeof(m->dir), "%s", dir);

        FILE *f = fopen(mf, "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                trim(line);
                if (!line[0] || line[0] == '#') continue;
                char *eq = strchr(line, '=');
                if (!eq) continue;
                *eq = '\0';
                const char *k = line, *v = eq + 1;

                if (strcmp(k, "id") == 0 && v[0]) snprintf(m->id, sizeof(m->id), "%s", v);
                else if (strcmp(k, "name") == 0 && v[0]) snprintf(m->name, sizeof(m->name), "%s", v);
                else if (strcmp(k, "name_ko") == 0) snprintf(m->name_ko, sizeof(m->name_ko), "%s", v);
                else if (strcmp(k, "description") == 0) snprintf(m->description, sizeof(m->description), "%s", v);
                else if (strcmp(k, "description_ko") == 0) snprintf(m->description_ko, sizeof(m->description_ko), "%s", v);
                else if (strcmp(k, "targets") == 0 && v[0]) snprintf(m->targets, sizeof(m->targets), "%s", v);
                else if (strcmp(k, "version") == 0) snprintf(m->version, sizeof(m->version), "%s", v);
                else if (strcmp(k, "enabled") == 0) m->enabled = (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0);
                else if (strncmp(k, "setting.", 8) == 0 && m->num_settings < MOD_MAX_SETTINGS) {
                    /* Format: type|label|label_ko|default|extra */
                    struct mod_setting_def *sd = &m->settings[m->num_settings];
                    memset(sd, 0, sizeof(*sd));
                    snprintf(sd->key, sizeof(sd->key), "%s", k + 8);
                    char buf[384];
                    snprintf(buf, sizeof(buf), "%s", v);
                    char *parts[5] = {0};
                    int np = 0;
                    char *p = buf;
                    while (p && np < 5) {
                        parts[np++] = p;
                        char *bar = strchr(p, '|');
                        if (!bar) break;
                        *bar = '\0';
                        p = bar + 1;
                    }
                    if (np >= 2) {
                        if (strcmp(parts[0], "bool") == 0) sd->type = MOD_SET_BOOL;
                        else if (strcmp(parts[0], "password") == 0) sd->type = MOD_SET_PASSWORD;
                        else if (strcmp(parts[0], "select") == 0) sd->type = MOD_SET_SELECT;
                        else if (strcmp(parts[0], "int") == 0) sd->type = MOD_SET_INT;
                        else sd->type = MOD_SET_TEXT;
                        snprintf(sd->label, sizeof(sd->label), "%s", parts[1]);
                        snprintf(sd->label_ko, sizeof(sd->label_ko), "%s", (np >= 3 && parts[2][0]) ? parts[2] : parts[1]);
                        if (np >= 4) snprintf(sd->def_val, sizeof(sd->def_val), "%s", parts[3]);
                        if (np >= 5) snprintf(sd->extra, sizeof(sd->extra), "%s", parts[4]);
                        m->num_settings++;
                    }
                } else if (strncmp(k, "action.", 7) == 0 && m->num_actions < MOD_MAX_ACTIONS) {
                    /* Format: label|label_ko */
                    struct mod_action_def *ad = &m->actions[m->num_actions];
                    memset(ad, 0, sizeof(*ad));
                    snprintf(ad->key, sizeof(ad->key), "%s", k + 7);
                    const char *bar = strchr(v, '|');
                    if (bar) {
                        size_t l1 = (size_t)(bar - v);
                        if (l1 >= sizeof(ad->label)) l1 = sizeof(ad->label) - 1;
                        memcpy(ad->label, v, l1);
                        ad->label[l1] = '\0';
                        snprintf(ad->label_ko, sizeof(ad->label_ko), "%s", bar + 1);
                    } else {
                        snprintf(ad->label, sizeof(ad->label), "%s", v);
                        snprintf(ad->label_ko, sizeof(ad->label_ko), "%s", v);
                    }
                    m->num_actions++;
                }
            }
            fclose(f);
        }
        refresh_mod_runtime(m);
        g_mod_count++;
    }
    closedir(d);
    if (g_mod_count > 1)
        qsort(g_mods, (size_t)g_mod_count, sizeof(g_mods[0]), cmp_mod_entry);
}

int mod_ui_count(void) { return g_mod_count; }

const struct mod_entry *mod_ui_get(int idx)
{
    if (idx < 0 || idx >= g_mod_count) return NULL;
    return &g_mods[idx];
}

static void load_mod_log(const struct mod_entry *m)
{
    g_log_count = 0;
    g_log_scroll = 0;
    char p[384];
    snprintf(p, sizeof(p), "%s/module.log", m->dir);
    FILE *f = fopen(p, "r");
    if (!f) {
        snprintf(g_log_lines[0], sizeof(g_log_lines[0]), "%s",
                 (g_host.is_korean && g_host.is_korean()) ? "로그가 없습니다" : "No log output yet");
        g_log_count = 1;
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0]) continue;
        if (g_log_count < MAX_LOG_LINES) {
            snprintf(g_log_lines[g_log_count++], sizeof(g_log_lines[0]), "%s", line);
        } else {
            memmove(&g_log_lines[0], &g_log_lines[1], (MAX_LOG_LINES - 1) * sizeof(g_log_lines[0]));
            snprintf(g_log_lines[MAX_LOG_LINES - 1], sizeof(g_log_lines[0]), "%s", line);
        }
    }
    fclose(f);
    if (g_log_count > 7) g_log_scroll = g_log_count - 7;
}

bool mod_ui_is_open(void) { return g_open; }

void mod_ui_open(int idx)
{
    if (idx < 0 || idx >= g_mod_count) return;
    g_cur_idx = idx;
    refresh_mod_runtime(&g_mods[idx]);
    g_sel = 0;
    g_scroll = 0;
    g_log_open = false;
    g_osk_setting_idx = -1;
    g_open = true;
}

void mod_ui_close(void)
{
    g_open = false;
    g_log_open = false;
    g_cur_idx = -1;
}

static const char *k_auto_vals[] = {
    "off", "event:app.start", "event:wifi.connected", "event:bt.connected",
    "event:charging.change", "battery_low", "time:07:00", "time:19:00", "time:22:00"
};
static const char *k_auto_lbls[] = {
    "Manual", "App Start", "Wi-Fi On", "BT Connect",
    "Charging", "Low Batt", "07:00", "19:00", "22:00"
};
static const char *k_auto_lbls_ko[] = {
    "수동", "앱 시작", "Wi-Fi 연결", "BT 연결",
    "충전 시", "저전력", "07:00", "19:00", "22:00"
};
#define NUM_AUTO_TRIGGERS ((int)(sizeof(k_auto_vals) / sizeof(k_auto_vals[0])))

static const char *auto_trigger_label(const char *val, bool ko)
{
    for (int i = 0; i < NUM_AUTO_TRIGGERS; i++) {
        if (strcmp(val, k_auto_vals[i]) == 0)
            return ko ? k_auto_lbls_ko[i] : k_auto_lbls[i];
    }
    return val[0] ? val : (ko ? "수동" : "Manual");
}

static int detail_row_count(const struct mod_entry *m)
{
    /* Row 0: Enabled, Row 1: Status, 2..: Settings, Actions, Automations, last: View Log */
    return 2 + m->num_settings + m->num_actions + m->num_actions + 1;
}

void mod_ui_render(void)
{
    if (!g_open || g_cur_idx < 0 || g_cur_idx >= g_mod_count) return;
    struct mod_entry *m = &g_mods[g_cur_idx];
    bool ko = g_host.is_korean ? g_host.is_korean() : false;
    const char *mname = (ko && m->name_ko[0]) ? m->name_ko : m->name;

    if (g_log_open) {
        if (g_host.draw_header)
            g_host.draw_header(ko ? "모듈 로그" : "Module Log", "file-text");
        int y0 = 64;
        for (int i = 0; i < 7; i++) {
            int li = g_log_scroll + i;
            if (li >= g_log_count) break;
            int ry = y0 + i * 38;
            gfx_fill_round_rect(12, ry, UI_W - 24, 34, 10, COL_SURFACE);
            gfx_draw_text_ellipsize(22, ry + 7, UI_W - 44, g_log_lines[li],
                                    17.0f, UI_FONT_REGULAR, COL_TEXT);
        }
        return;
    }

    if (g_host.draw_header)
        g_host.draw_header(mname, "blocks");

    int total = detail_row_count(m);
    const int list_y = 64;
    const int row_h  = 72;
    const int vis    = 4;
    if (g_sel < g_scroll) g_scroll = g_sel;
    if (g_sel >= g_scroll + vis) g_scroll = g_sel - vis + 1;

    for (int i = 0; i < vis; i++) {
        int idx = g_scroll + i;
        if (idx >= total) break;
        int ry = list_y + i * row_h;
        bool sel = (idx == g_sel);
        int x = 14, w = UI_W - 28, h = 64;

        gfx_fill_round_rect(x, ry, w, h, 18, sel ? COL_SURFACE_HI : COL_SURFACE);
        if (sel) gfx_stroke_round_rect(x, ry, w, h, 18, (inni_a11y_high_contrast() || inni_a11y_button_shapes()) ? 3 : 2, COL_TEXT);
        gfx_set_marquee_active(sel);

        if (idx == 0) {
            /* Enable / Disable toggle */
            gfx_draw_icon("power", x + 16, ry + 18, 26, COL_TEXT);
            gfx_draw_text(x + 54, ry + 8, ko ? "모듈 활성화" : "Enable Module",
                          23.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            char tsub[160];
            snprintf(tsub, sizeof(tsub), "%s: %s", ko ? "대상" : "Targets", m->targets);
            gfx_draw_text_ellipsize(x + 54, ry + 37, 240, tsub, 18.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
            const char *b = m->enabled ? "ON" : "OFF";
            int bw = gfx_text_width(b, 19.0f, UI_FONT_SEMIBOLD) + 26;
            gfx_fill_round_rect(x + w - 14 - bw, ry + 14, bw, 36, 18, m->enabled ? 0xFF10B981U : COL_SURFACE_HI);
            gfx_draw_text(x + w - 14 - bw + 13, ry + 20, b, 19.0f, UI_FONT_SEMIBOLD,
                          m->enabled ? 0xFFFFFFFFU : COL_TEXT_MUTED);
        } else if (idx == 1) {
            /* Live Status */
            gfx_draw_icon("activity", x + 16, ry + 18, 26, COL_TEXT);
            gfx_draw_text(x + 54, ry + 8, ko ? "상태" : "Status", 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_draw_text_ellipsize(x + 54, ry + 37, w - 74, m->status, 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        } else if (idx < 2 + m->num_settings) {
            const struct mod_setting_def *sd = &m->settings[idx - 2];
            const char *lbl = (ko && sd->label_ko[0]) ? sd->label_ko : sd->label;
            const char *ico = (sd->type == MOD_SET_PASSWORD) ? "lock" :
                              (sd->type == MOD_SET_BOOL) ? "toggle-right" : "sliders";
            gfx_draw_icon(ico, x + 16, ry + 18, 26, COL_TEXT);
            gfx_draw_text_ellipsize(x + 54, ry + 8, 220, lbl, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);

            char disp[128];
            if (sd->type == MOD_SET_PASSWORD) {
                size_t l = strlen(sd->value);
                if (l == 0) snprintf(disp, sizeof(disp), "%s", ko ? "(미설정)" : "(not set)");
                else snprintf(disp, sizeof(disp), "••••••••");
            } else if (sd->type == MOD_SET_BOOL) {
                bool on = (strcmp(sd->value, "1") == 0 || strcasecmp(sd->value, "true") == 0);
                snprintf(disp, sizeof(disp), "%s", on ? "ON" : "OFF");
            } else {
                snprintf(disp, sizeof(disp), "%s", sd->value[0] ? sd->value : (ko ? "(비어 있음)" : "(empty)"));
            }
            gfx_draw_text_ellipsize(x + 54, ry + 37, w - 74, disp, 18.5f, UI_FONT_REGULAR, COL_TEXT_MUTED);
        } else if (idx < 2 + m->num_settings + m->num_actions) {
            const struct mod_action_def *ad = &m->actions[idx - 2 - m->num_settings];
            const char *lbl = (ko && ad->label_ko[0]) ? ad->label_ko : ad->label;
            gfx_draw_icon("play", x + 16, ry + 18, 26, COL_TEXT);
            const char *b = ko ? "실행" : "Run";
            int bw = gfx_text_width(b, 18.5f, UI_FONT_SEMIBOLD) + 24;
            gfx_draw_text_ellipsize(x + 54, ry + 18, w - 76 - bw, lbl, 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_fill_round_rect(x + w - 14 - bw, ry + 14, bw, 36, 18, COL_ACCENT);
            gfx_draw_text(x + w - 14 - bw + 12, ry + 20, b, 18.5f, UI_FONT_SEMIBOLD, COL_ACCENT_TEXT);
        } else if (idx < 2 + m->num_settings + m->num_actions * 2) {
            const struct mod_action_def *ad = &m->actions[idx - 2 - m->num_settings - m->num_actions];
            const char *lbl = (ko && ad->label_ko[0]) ? ad->label_ko : ad->label;
            gfx_draw_icon("clock", x + 16, ry + 18, 26, COL_TEXT);
            const char *tlbl = auto_trigger_label(ad->auto_trigger, ko);
            int bw = gfx_text_width(tlbl, 18.0f, UI_FONT_SEMIBOLD) + 22;
            char albl[96];
            snprintf(albl, sizeof(albl), "%s: %s", ko ? "자동화" : "Auto", lbl);
            gfx_draw_text_ellipsize(x + 54, ry + 18, w - 76 - bw, albl, 22.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            bool active_a = (strcmp(ad->auto_trigger, "off") != 0 && ad->auto_trigger[0]);
            gfx_fill_round_rect(x + w - 14 - bw, ry + 14, bw, 36, 18, active_a ? COL_ACCENT : COL_SURFACE_HI);
            gfx_draw_text(x + w - 14 - bw + 11, ry + 20, tlbl, 18.0f, UI_FONT_SEMIBOLD,
                          active_a ? COL_ACCENT_TEXT : COL_TEXT_MUTED);
        } else {
            /* View Log */
            gfx_draw_icon("file-text", x + 16, ry + 18, 26, COL_TEXT);
            gfx_draw_text(x + 54, ry + 18, ko ? "로그 보기" : "View Log", 23.0f, UI_FONT_SEMIBOLD, COL_TEXT);
            gfx_draw_icon("chevron-right", x + w - 36, ry + 20, 24, COL_TEXT);
        }
    }
}

void mod_ui_on_osk_commit(const char *text)
{
    if (!g_open || g_cur_idx < 0 || g_cur_idx >= g_mod_count) return;
    struct mod_entry *m = &g_mods[g_cur_idx];
    if (g_osk_setting_idx < 0 || g_osk_setting_idx >= m->num_settings) return;

    struct mod_setting_def *sd = &m->settings[g_osk_setting_idx];
    snprintf(sd->value, sizeof(sd->value), "%s", text ? text : "");
    char cfg[384];
    snprintf(cfg, sizeof(cfg), "%s/config.ini", m->dir);
    write_kv(cfg, sd->key, sd->value);
    g_osk_setting_idx = -1;

    if (m->enabled)
        inni_mod_send_control("mod.reload", m->id, "");
    if (g_host.show_toast)
        g_host.show_toast((g_host.is_korean && g_host.is_korean()) ? "저장됨" : "Saved", 1200);
}

void mod_ui_handle_btn(uint32_t btn)
{
    if (!g_open || g_cur_idx < 0 || g_cur_idx >= g_mod_count) return;
    struct mod_entry *m = &g_mods[g_cur_idx];
    bool ko = g_host.is_korean ? g_host.is_korean() : false;

    if (g_log_open) {
        if (btn == INNI_BTN_MENU) { g_log_open = false; return; }
        if (btn == INNI_BTN_SCROLL_FWD && g_log_scroll + 7 < g_log_count) g_log_scroll++;
        else if (btn == INNI_BTN_SCROLL_BACK && g_log_scroll > 0) g_log_scroll--;
        return;
    }

    if (btn == INNI_BTN_MENU) {
        mod_ui_close();
        return;
    }

    int total = detail_row_count(m);
    if (btn == INNI_BTN_SCROLL_FWD) {
        if (g_sel + 1 < total) g_sel++;
        return;
    }
    if (btn == INNI_BTN_SCROLL_BACK) {
        if (g_sel > 0) g_sel--;
        return;
    }
    if (btn != INNI_BTN_SELECT) return;

    char cfg[384];
    snprintf(cfg, sizeof(cfg), "%s/config.ini", m->dir);

    if (g_sel == 0) {
        m->enabled = !m->enabled;
        write_kv(cfg, "enabled", m->enabled ? "1" : "0");
        inni_mod_ensure_daemon();
        inni_mod_send_control(m->enabled ? "mod.enable" : "mod.disable", m->id, "");
        snprintf(m->status, sizeof(m->status), "%s", m->enabled ? "Running" : "Disabled");
        if (g_host.show_toast)
            g_host.show_toast(m->enabled ? (ko ? "모듈 켜짐" : "Module enabled")
                                         : (ko ? "모듈 꺼짐" : "Module disabled"), 1200);
    } else if (g_sel == 1) {
        refresh_mod_runtime(m);
    } else if (g_sel < 2 + m->num_settings) {
        int si = g_sel - 2;
        struct mod_setting_def *sd = &m->settings[si];
        if (sd->type == MOD_SET_BOOL) {
            bool on = (strcmp(sd->value, "1") == 0 || strcasecmp(sd->value, "true") == 0);
            snprintf(sd->value, sizeof(sd->value), "%s", on ? "0" : "1");
            write_kv(cfg, sd->key, sd->value);
            if (m->enabled) inni_mod_send_control("mod.reload", m->id, "");
        } else if (sd->type == MOD_SET_SELECT && sd->extra[0]) {
            /* Cycle through comma-separated options */
            char opts[16][48];
            int nopt = 0, cur = 0;
            char cp[192];
            snprintf(cp, sizeof(cp), "%s", sd->extra);
            char *save = NULL;
            for (char *tok = strtok_r(cp, ",", &save); tok && nopt < 16; tok = strtok_r(NULL, ",", &save)) {
                snprintf(opts[nopt], sizeof(opts[nopt]), "%s", tok);
                if (strcmp(opts[nopt], sd->value) == 0) cur = nopt;
                nopt++;
            }
            if (nopt > 0) {
                snprintf(sd->value, sizeof(sd->value), "%s", opts[(cur + 1) % nopt]);
                write_kv(cfg, sd->key, sd->value);
                if (m->enabled) inni_mod_send_control("mod.reload", m->id, "");
            }
        } else if (sd->type == MOD_SET_INT) {
            int mn = 0, mx = 100, step = 1;
            sscanf(sd->extra, "%d,%d,%d", &mn, &mx, &step);
            if (step <= 0) step = 1;
            int v = atoi(sd->value) + step;
            if (v > mx) v = mn;
            snprintf(sd->value, sizeof(sd->value), "%d", v);
            write_kv(cfg, sd->key, sd->value);
            if (m->enabled) inni_mod_send_control("mod.reload", m->id, "");
        } else {
            g_osk_setting_idx = si;
            if (g_host.open_osk)
                g_host.open_osk((ko && sd->label_ko[0]) ? sd->label_ko : sd->label, sd->value);
        }
    } else if (g_sel < 2 + m->num_settings + m->num_actions) {
        int ai = g_sel - 2 - m->num_settings;
        inni_mod_ensure_daemon();
        inni_mod_send_control("mod.action", m->id, m->actions[ai].key);
        if (g_host.show_toast)
            g_host.show_toast(ko ? "작업 실행됨" : "Action triggered", 1400);
        usleep(150000);
        refresh_mod_runtime(m);
    } else if (g_sel < 2 + m->num_settings + m->num_actions * 2) {
        int ai = g_sel - 2 - m->num_settings - m->num_actions;
        struct mod_action_def *ad = &m->actions[ai];
        int cur = 0;
        for (int i = 0; i < NUM_AUTO_TRIGGERS; i++) {
            if (strcmp(ad->auto_trigger, k_auto_vals[i]) == 0) { cur = i; break; }
        }
        int next = (cur + 1) % NUM_AUTO_TRIGGERS;
        snprintf(ad->auto_trigger, sizeof(ad->auto_trigger), "%s", k_auto_vals[next]);
        char ak[64];
        snprintf(ak, sizeof(ak), "auto.%s", ad->key);
        write_kv(cfg, ak, ad->auto_trigger);
        if (m->enabled) inni_mod_send_control("mod.reload", m->id, "");
    } else {
        load_mod_log(m);
        g_log_open = true;
    }
}
