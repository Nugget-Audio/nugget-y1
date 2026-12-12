#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "liby1.h"
#include "ui_gfx.h"
#include "hangul_ime.h"
#include "wpe_host.h"
#include "wpe_backend_y1.h"

/* =========================================================================
 * UI Modes & Menu
 * ========================================================================= */
enum ui_mode {
    MODE_PAGE = 0,
    MODE_MENU,
    MODE_URL_KB,
    MODE_BOOKMARKS
};

enum menu_item_id {
    MENU_URL = 0,
    MENU_BOOKMARKS,
    MENU_ADD_BOOKMARK,
    MENU_RELOAD,
    MENU_DARK_MODE,
    MENU_EXIT,
    MENU_COUNT
};

static const char *k_menu_labels[MENU_COUNT] = {
    "Open URL / Search",
    "Bookmarks",
    "Bookmark This Page",
    "Reload Page",
    "Toggle Dark UI",
    "Exit Browser"
};

/* =========================================================================
 * Bookmarks (/mnt/sdcard/.browser/bookmarks.txt)
 * ========================================================================= */
#define MAX_BOOKMARKS 32
#define BOOKMARKS_PATH "/mnt/sdcard/.browser/bookmarks.txt"

struct bookmark_entry {
    char title[64];
    char url[256];
};

static struct bookmark_entry g_bookmarks[MAX_BOOKMARKS];
static int g_bookmark_count = 0;
static int g_bookmark_sel = 0;

static void bookmarks_load(void)
{
    g_bookmark_count = 0;
    FILE *f = fopen(BOOKMARKS_PATH, "r");
    if (f) {
        char line[384];
        while (g_bookmark_count < MAX_BOOKMARKS && fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            char *sep = strchr(line, '|');
            if (!sep) continue;
            *sep = '\0';
            snprintf(g_bookmarks[g_bookmark_count].title,
                     sizeof(g_bookmarks[0].title), "%.*s",
                     (int)sizeof(g_bookmarks[0].title) - 1, line);
            snprintf(g_bookmarks[g_bookmark_count].url,
                     sizeof(g_bookmarks[0].url), "%.*s",
                     (int)sizeof(g_bookmarks[0].url) - 1, sep + 1);
            g_bookmark_count++;
        }
        fclose(f);
    }

    if (g_bookmark_count == 0) {
        static const struct bookmark_entry defaults[] = {
            { "DuckDuckGo Lite", "https://lite.duckduckgo.com/lite/" },
            { "Wikipedia Mobile", "https://en.m.wikipedia.org/" },
            { "Hacker News", "https://news.ycombinator.com/" },
            { "68k.news", "http://68k.news/" },
            { "FrogFind", "http://frogfind.com/" },
        };
        int n = (int)(sizeof(defaults) / sizeof(defaults[0]));
        for (int i = 0; i < n && i < MAX_BOOKMARKS; i++)
            g_bookmarks[g_bookmark_count++] = defaults[i];
    }
}

static void bookmarks_save(void)
{
    FILE *f = fopen(BOOKMARKS_PATH, "w");
    if (!f) return;
    for (int i = 0; i < g_bookmark_count; i++)
        fprintf(f, "%s|%s\n", g_bookmarks[i].title, g_bookmarks[i].url);
    fclose(f);
}

static void bookmarks_add_current(void)
{
    if (g_bookmark_count >= MAX_BOOKMARKS)
        return;
    const struct y1_browser_state *st = y1_wpe_host_get_state();
    const char *title = st->title[0] ? st->title : st->url;
    snprintf(g_bookmarks[g_bookmark_count].title, sizeof(g_bookmarks[0].title),
             "%.*s", (int)sizeof(g_bookmarks[0].title) - 1, title);
    snprintf(g_bookmarks[g_bookmark_count].url, sizeof(g_bookmarks[0].url),
             "%.*s", (int)sizeof(g_bookmarks[0].url) - 1, st->url);
    g_bookmark_count++;
    bookmarks_save();
}

/* =========================================================================
 * On-Screen Keyboard (reused from configapp: 4x10 grid + Hangul IME)
 * ========================================================================= */
static char g_osk_buf[256] = "";
static int  g_osk_len = 0;
static int  g_osk_mode = 0; /* 0=lower, 1=upper, 2=symbols, 3=hangul, 4=hangul shift */
static int  g_osk_sel = 10; /* 0..39 (4 rows x 10 cols) */
static struct hangul_ime g_osk_ime = { -1, -1, -1, 0 };

static const char *const osk_keys[5][40] = {
    {
        "1","2","3","4","5","6","7","8","9","0",
        "q","w","e","r","t","y","u","i","o","p",
        "a","s","d","f","g","h","j","k","l","DEL",
        "ABC","z","x","c","v","b","n","m","SPC","OK"
    },
    {
        "!","@","#","$","%","^","&","*","(",")",
        "Q","W","E","R","T","Y","U","I","O","P",
        "A","S","D","F","G","H","J","K","L","DEL",
        "SYM","Z","X","C","V","B","N","M","SPC","OK"
    },
    {
        "-","_","=","+","[","]","{","}","\\","|",
        ";",":","'","\"",",",".","<",">","/","?",
        "`","~","!","@","#","$","%","^","&","DEL",
        "한글","(",")","*","+","-","_",".","SPC","OK"
    },
    {
        "1","2","3","4","5","6","7","8","9","0",
        "ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ",
        "ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ","DEL",
        "쌍자","ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ","SPC","OK"
    },
    {
        "1","2","3","4","5","6","7","8","9","0",
        "ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ",
        "ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ","DEL",
        "abc","ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ","SPC","OK"
    }
};

static bool is_osk_fn(const char *lbl)
{
    return (strcmp(lbl, "DEL") == 0 || strcmp(lbl, "SPC") == 0 || strcmp(lbl, "OK") == 0 ||
            strcmp(lbl, "ABC") == 0 || strcmp(lbl, "SYM") == 0 || strcmp(lbl, "abc") == 0 ||
            strcmp(lbl, "한글") == 0 || strcmp(lbl, "쌍자") == 0);
}

static void open_url_osk(const char *initial)
{
    snprintf(g_osk_buf, sizeof(g_osk_buf), "%.*s",
             (int)sizeof(g_osk_buf) - 1, initial ? initial : "");
    g_osk_len = (int)strlen(g_osk_buf);
    g_osk_mode = 0;
    g_osk_sel = 10; /* 'q' */
    hime_reset(&g_osk_ime);
}

static void submit_url_osk(void)
{
    hime_commit(&g_osk_ime, g_osk_buf);
    g_osk_len = (int)strlen(g_osk_buf);
    if (g_osk_len == 0)
        return;

    char final_url[512];
    if (strncmp(g_osk_buf, "http://", 7) == 0 || strncmp(g_osk_buf, "https://", 8) == 0) {
        snprintf(final_url, sizeof(final_url), "%s", g_osk_buf);
    } else if (strchr(g_osk_buf, '.') != NULL && strchr(g_osk_buf, ' ') == NULL) {
        snprintf(final_url, sizeof(final_url), "https://%s", g_osk_buf);
    } else {
        snprintf(final_url, sizeof(final_url), "https://lite.duckduckgo.com/lite/?q=%s", g_osk_buf);
    }
    y1_wpe_host_load_url(final_url);
}

static void render_osk_modal(void)
{
    gfx_set_text_shadow(false);
    int mx = 12, my = 14, mw = UI_W - 24, mh = UI_H - 28;
    gfx_fill_round_rect(mx, my, mw, mh, 36, COL_MODAL_BG);
    gfx_stroke_round_rect(mx, my, mw, mh, 36, 2, COL_BORDER_HI);

    gfx_draw_text_ellipsize(mx + 18, my + 12, mw - 36, "Open URL / Search",
                            21.0f, UI_FONT_SEMIBOLD, COL_TEXT);

    int bx = mx + 16, by = my + 46, bw = mw - 32, bh = 44;
    gfx_fill_round_rect(bx, by, bw, bh, 22, COL_MODAL_HI);
    const char *disp = g_osk_len > 0 ? g_osk_buf : "https://... or search";
    uint32_t dcol = g_osk_len > 0 ? COL_TEXT : COL_TEXT_MUTED;
    gfx_draw_text_ellipsize(bx + 16, by + 10, bw - 32, disp, 21.0f, UI_FONT_SEMIBOLD, dcol);

    int gx = mx + 14, gy = my + 102;
    int key_w = (mw - 28 - 9 * 4) / 10;
    int key_h = 48;
    int gap = 4;

    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            int idx = r * 10 + c;
            int kx = gx + c * (key_w + gap);
            int ky = gy + r * (key_h + gap);
            bool sel = (idx == g_osk_sel);
            const char *lbl = osk_keys[g_osk_mode][idx];
            bool is_ok = (strcmp(lbl, "OK") == 0);
            bool is_fn = is_osk_fn(lbl);

            uint32_t bg = sel ? COL_SEL_BG : (is_ok ? COL_SUCCESS : (is_fn ? COL_MODAL_HI : COL_KEY_BG));
            uint32_t fg = sel ? COL_SEL_TEXT : COL_TEXT;
            int rad = (sel || is_ok) ? 18 : 14;
            gfx_fill_round_rect(kx, ky, key_w, key_h, rad, bg);
            if (sel)
                gfx_stroke_round_rect(kx, ky, key_w, key_h, rad, 2, COL_BORDER_HI);

            float fsz = (is_fn && !is_ok) ? 14.5f : 21.0f;
            int tw = gfx_text_width(lbl, fsz, UI_FONT_SEMIBOLD);
            int tx = kx + (key_w - tw) / 2;
            int ty = ky + ((is_fn && !is_ok) ? 16 : 12);
            gfx_draw_text(tx, ty, lbl, fsz, UI_FONT_SEMIBOLD, fg);
        }
    }
}

/* =========================================================================
 * App State
 * ========================================================================= */
static bool g_running = true;
static enum ui_mode g_mode = MODE_PAGE;
static bool g_dark_mode = true;
static int  g_menu_sel = 0;

static void render_browser_screen(void)
{
    const struct y1_browser_state *st = y1_wpe_host_get_state();

#ifdef HAVE_WPE_WEBKIT
    bool dirty = false;
    const uint32_t *page_fb = y1_wpe_backend_get_frame(&dirty);
    (void)dirty;
    gfx_blit_xrgb8888(page_fb);
#else
    /* Preview placeholder when built with USE_WPE=0 */
    gfx_clear(COL_BG);
    gfx_fill_round_rect(20, 44, UI_W - 40, UI_H - 64, 18, COL_SURFACE);
    gfx_stroke_round_rect(20, 44, UI_W - 40, UI_H - 64, 18, 1, COL_BORDER);
    gfx_draw_text(40, 76, "Y1 Web Browser (WPE WebKit)", 20.0f, UI_FONT_SEMIBOLD, COL_TEXT);
    gfx_draw_text_ellipsize(40, 110, UI_W - 80, st->url, 15.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
    gfx_draw_text(40, 150, "Built with USE_WPE=0 (UI shell preview)", 14.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
    gfx_draw_text(40, 180, "Press Play/Pause to open Browser Menu", 14.0f, UI_FONT_REGULAR, COL_ACCENT);
#endif

    /* Slim top status bar */
    gfx_fill_rect(0, 0, UI_W, 28, COL_SURFACE);
    gfx_draw_text_ellipsize(10, 6, UI_W - 110, st->title[0] ? st->title : st->url,
                            13.0f, UI_FONT_SEMIBOLD, COL_TEXT);
    char zoom_buf[16];
    snprintf(zoom_buf, sizeof(zoom_buf), "%d%%", (int)(st->zoom * 100.0f + 0.5f));
    gfx_draw_text(UI_W - 92, 6, zoom_buf, 13.0f, UI_FONT_REGULAR, COL_TEXT_DIM);
    gfx_draw_battery_icon(UI_W - 38, 7, y1_battery_percent(), y1_battery_is_charging(), COL_TEXT);

    if (st->is_loading && st->load_pct > 0 && st->load_pct < 100) {
        int bar_w = (UI_W * st->load_pct) / 100;
        gfx_fill_rect(0, 26, bar_w, 2, COL_ACCENT);
    }

    if (g_mode != MODE_PAGE)
        gfx_dim_screen(130);

    if (g_mode == MODE_MENU) {
        const int mw = 330;
        const int mh = 282;
        const int mx = (UI_W - mw) / 2;
        const int my = (UI_H - mh) / 2;

        gfx_fill_round_rect(mx, my, mw, mh, 24, COL_MODAL_BG);
        gfx_stroke_round_rect(mx, my, mw, mh, 24, 2, COL_BORDER_HI);

        gfx_draw_text(mx + 18, my + 14, "Browser Menu", 17.0f, UI_FONT_SEMIBOLD, COL_TEXT);
        gfx_draw_text(mx + 18, my + 38, "Prev/Skip: Zoom  |  Play: Forward", 12.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);

        int row_y = my + 62;
        for (int i = 0; i < MENU_COUNT; i++) {
            bool sel = (i == g_menu_sel);
            if (sel)
                gfx_fill_round_rect(mx + 12, row_y - 2, mw - 24, 32, 12, COL_SEL_BG);
            gfx_draw_text(mx + 24, row_y + 6, k_menu_labels[i], 15.0f,
                          sel ? UI_FONT_SEMIBOLD : UI_FONT_REGULAR,
                          sel ? COL_SEL_TEXT : COL_TEXT);
            row_y += 34;
        }
    } else if (g_mode == MODE_BOOKMARKS) {
        const int mw = 380;
        const int mh = 270;
        const int mx = (UI_W - mw) / 2;
        const int my = (UI_H - mh) / 2;

        gfx_fill_round_rect(mx, my, mw, mh, 24, COL_MODAL_BG);
        gfx_stroke_round_rect(mx, my, mw, mh, 24, 2, COL_BORDER_HI);
        gfx_draw_text(mx + 18, my + 14, "Bookmarks", 17.0f, UI_FONT_SEMIBOLD, COL_TEXT);

        int visible = 5;
        int start = g_bookmark_sel - visible / 2;
        if (start < 0) start = 0;
        if (start > g_bookmark_count - visible) start = g_bookmark_count - visible;
        if (start < 0) start = 0;

        int row_y = my + 48;
        for (int i = start; i < g_bookmark_count && i < start + visible; i++) {
            bool sel = (i == g_bookmark_sel);
            if (sel)
                gfx_fill_round_rect(mx + 12, row_y - 2, mw - 24, 38, 12, COL_SEL_BG);
            gfx_draw_text_ellipsize(mx + 22, row_y + 2, mw - 44, g_bookmarks[i].title,
                                    14.0f, sel ? UI_FONT_SEMIBOLD : UI_FONT_REGULAR,
                                    sel ? COL_SEL_TEXT : COL_TEXT);
            gfx_draw_text_ellipsize(mx + 22, row_y + 20, mw - 44, g_bookmarks[i].url,
                                    11.0f, UI_FONT_REGULAR, COL_TEXT_MUTED);
            row_y += 42;
        }
    } else if (g_mode == MODE_URL_KB) {
        render_osk_modal();
    }

    gfx_present();
    y1_wpe_backend_mark_presented();
}

static void handle_menu_action(int item)
{
    switch (item) {
    case MENU_URL:
        open_url_osk(y1_wpe_host_get_state()->url);
        g_mode = MODE_URL_KB;
        break;
    case MENU_BOOKMARKS:
        g_bookmark_sel = 0;
        g_mode = MODE_BOOKMARKS;
        break;
    case MENU_ADD_BOOKMARK:
        bookmarks_add_current();
        g_mode = MODE_PAGE;
        break;
    case MENU_RELOAD:
        y1_wpe_host_reload();
        g_mode = MODE_PAGE;
        break;
    case MENU_DARK_MODE:
        g_dark_mode = !g_dark_mode;
        gfx_set_dark_mode(g_dark_mode);
        break;
    case MENU_EXIT:
        g_running = false;
        break;
    default:
        break;
    }
}

static void handle_osk_button(uint32_t btn)
{
    int row = g_osk_sel / 10;
    int col = g_osk_sel % 10;

    if (btn == Y1_BTN_MENU) {
        g_mode = MODE_MENU;
        return;
    }
    if (btn == Y1_BTN_PLAY) {
        submit_url_osk();
        g_mode = MODE_PAGE;
        return;
    }
    if (btn == Y1_BTN_SCROLL_FWD) {
        row = (row + 1) % 4;
        g_osk_sel = row * 10 + col;
    } else if (btn == Y1_BTN_SCROLL_BACK) {
        row = (row + 3) % 4;
        g_osk_sel = row * 10 + col;
    } else if (btn == Y1_BTN_RIGHT) {
        col = (col + 1) % 10;
        g_osk_sel = row * 10 + col;
    } else if (btn == Y1_BTN_LEFT) {
        col = (col + 9) % 10;
        g_osk_sel = row * 10 + col;
    } else if (btn == Y1_BTN_SELECT) {
        const char *lbl = osk_keys[g_osk_mode][g_osk_sel];
        if (strcmp(lbl, "ABC") == 0 || strcmp(lbl, "SYM") == 0 || strcmp(lbl, "abc") == 0 ||
            strcmp(lbl, "한글") == 0 || strcmp(lbl, "쌍자") == 0) {
            hime_commit(&g_osk_ime, g_osk_buf);
            g_osk_mode = (g_osk_mode + 1) % 5;
        } else if (strcmp(lbl, "DEL") == 0) {
            hime_backspace(&g_osk_ime, g_osk_buf);
            g_osk_len = (int)strlen(g_osk_buf);
        } else if (strcmp(lbl, "SPC") == 0) {
            hime_commit(&g_osk_ime, g_osk_buf);
            if (g_osk_len < (int)sizeof(g_osk_buf) - 1) {
                g_osk_buf[g_osk_len++] = ' ';
                g_osk_buf[g_osk_len] = '\0';
                hime_commit(&g_osk_ime, g_osk_buf);
            }
        } else if (strcmp(lbl, "OK") == 0) {
            submit_url_osk();
            g_mode = MODE_PAGE;
        } else {
            hime_input_key(&g_osk_ime, lbl, g_osk_buf, sizeof(g_osk_buf));
            g_osk_len = (int)strlen(g_osk_buf);
        }
    }
}

static void handle_button(uint32_t btn)
{
    if (g_mode == MODE_MENU) {
        if (btn == Y1_BTN_SCROLL_BACK) {
            g_menu_sel = (g_menu_sel + 1) % MENU_COUNT;
        } else if (btn == Y1_BTN_SCROLL_FWD) {
            g_menu_sel = (g_menu_sel - 1 + MENU_COUNT) % MENU_COUNT;
        } else if (btn == Y1_BTN_LEFT) {
            y1_wpe_host_adjust_zoom(-0.10f);
        } else if (btn == Y1_BTN_RIGHT) {
            y1_wpe_host_adjust_zoom(+0.10f);
        } else if (btn == Y1_BTN_SELECT) {
            handle_menu_action(g_menu_sel);
        } else if (btn == Y1_BTN_MENU) {
            g_mode = MODE_PAGE;
        } else if (btn == Y1_BTN_PLAY) {
            y1_wpe_host_go_forward();
            g_mode = MODE_PAGE;
        }
        return;
    }

    if (g_mode == MODE_BOOKMARKS) {
        if (btn == Y1_BTN_SCROLL_BACK && g_bookmark_count > 0) {
            g_bookmark_sel = (g_bookmark_sel + 1) % g_bookmark_count;
        } else if (btn == Y1_BTN_SCROLL_FWD && g_bookmark_count > 0) {
            g_bookmark_sel = (g_bookmark_sel - 1 + g_bookmark_count) % g_bookmark_count;
        } else if (btn == Y1_BTN_SELECT && g_bookmark_count > 0) {
            y1_wpe_host_load_url(g_bookmarks[g_bookmark_sel].url);
            g_mode = MODE_PAGE;
        } else if (btn == Y1_BTN_MENU) {
            g_mode = MODE_MENU;
        }
        return;
    }

    if (g_mode == MODE_URL_KB) {
        handle_osk_button(btn);
        return;
    }

    /* MODE_PAGE: Spatial focus navigation */
    if (btn == Y1_BTN_SCROLL_BACK) {
        y1_wpe_host_send_key(Y1_BKEY_DOWN);
    } else if (btn == Y1_BTN_SCROLL_FWD) {
        y1_wpe_host_send_key(Y1_BKEY_UP);
    } else if (btn == Y1_BTN_LEFT) {
        y1_wpe_host_send_key(Y1_BKEY_LEFT);
    } else if (btn == Y1_BTN_RIGHT) {
        y1_wpe_host_send_key(Y1_BKEY_RIGHT);
    } else if (btn == Y1_BTN_SELECT) {
        y1_wpe_host_send_key(Y1_BKEY_OK);
    } else if (btn == Y1_BTN_MENU) {
        y1_wpe_host_go_back();
    } else if (btn == Y1_BTN_PLAY) {
        g_mode = MODE_MENU;
    }
}

int main(int argc, char **argv)
{
    const char *start_url = (argc > 1) ? argv[1] : "https://lite.duckduckgo.com/lite/";

    if (y1_init() != 0)
        return 1;

    y1_cpu_set_dual_core(true);
    y1_cpu_set_mode(Y1_CPU_MODE_BALANCED);

    if (!gfx_init()) {
        y1_shutdown();
        return 1;
    }
    gfx_set_dark_mode(g_dark_mode);
    bookmarks_load();

    if (!y1_wpe_host_init(start_url)) {
        gfx_shutdown();
        y1_shutdown();
        return 1;
    }

    render_browser_screen();

    while (g_running) {
        y1_wpe_host_step();

        struct y1_input_event ev;
        if (y1_input_poll(&ev, 16) > 0 && ev.value == 1) {
            if (ev.button != Y1_BTN_NONE && y1_wheel_button_allowed(ev.button)) {
                handle_button(ev.button);
                render_browser_screen();
            }
        }
    }

    y1_wpe_host_shutdown();
    gfx_shutdown();
    y1_shutdown();
    return 0;
}
