#ifndef NUGGET_SIMPLE_APPLET_H
#define NUGGET_SIMPLE_APPLET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Nugget Y1 SimpleApplet In-Process Plugin ABI (v1)
 *
 * Applets declaring `plugin=<name>.so` in APPLET_MANIFEST.NUG are loaded
 * directly inside ConfigApp via dlopen() with zero duplicate UI/liby1 code,
 * instant launch/slide transitions, and full access to ConfigApp's renderer,
 * fonts, Lucide SVG icons, modals, viewers, and clickwheel controls.
 *
 * Complex/isolated Applets (e.g. WPE WebKit Browser) continue to declare
 * `exec=<binary>` and run out-of-process.
 * ========================================================================= */

#define SA_API_VERSION 1U

/* Button codes matching liby1 (avoids requiring liby1.h in simple plugins) */
#define SA_BTN_NONE        0U
#define SA_BTN_MENU        1U
#define SA_BTN_SELECT      2U
#define SA_BTN_LEFT        3U
#define SA_BTN_RIGHT       4U
#define SA_BTN_PLAY        5U
#define SA_BTN_SCROLL_FWD  6U
#define SA_BTN_SCROLL_BACK 7U

#define SA_TR(host, en, ko) ((host)->is_ko() ? (ko) : (en))

enum sa_row_type {
    SA_ROW_ACTION = 0,  /* Right chevron */
    SA_ROW_TOGGLE,      /* On/off pill switch (uses toggle_on) */
    SA_ROW_INFO,        /* Right-aligned dim value string (uses value) */
    SA_ROW_BADGE        /* Right-aligned accent pill (uses value) */
};

struct sa_row {
    const char      *title;
    const char      *subtitle;   /* Optional (NULL = single-line vertically centered) */
    const char      *icon;       /* Official Lucide SVG icon name */
    enum sa_row_type type;
    const char      *value;      /* For SA_ROW_INFO / SA_ROW_BADGE */
    bool             toggle_on;  /* For SA_ROW_TOGGLE */
};

struct sa_list {
    int   sel;
    int   scroll;
    float scroll_anim;
};

struct sa_host_api {
    uint32_t api_version;

    /* Environment */
    bool        (*is_ko)(void);
    bool        (*is_dark)(void);
    const char *(*sdcard_root)(void);
    uint64_t    (*now_ms)(void);

    /* ConfigApp chrome & lifecycle */
    void (*set_header)(const char *title, const char *title_ko, const char *icon);
    void (*toast)(const char *msg, int duration_ms);
    void (*request_close)(void);

    /* Scrollable list widget (renders inside ConfigApp's active frame with slide ox) */
    void (*list_clamp)(struct sa_list *list, int total);
    bool (*list_scroll)(struct sa_list *list, uint32_t btn, int total);
    void (*list_draw)(struct sa_list *list, const struct sa_row *rows, int count, int ox);

    /* Blocking modals & viewers (hosted inside ConfigApp) */
    int  (*modal_menu)(const char *title, const char *const *items, int count);
    bool (*modal_confirm)(const char *title, const char *body,
                          const char *yes_lbl, const char *no_lbl);
    void (*view_text)(const char *title, const char *text);
    void (*view_image)(const char *title, const char *image_path);
};

struct sa_applet_desc {
    uint32_t api_version;
    bool (*on_open)(void);
    void (*on_close)(void);
    void (*on_render)(int ox);
    void (*on_button)(uint32_t btn);
};

/* Required exported symbol for in-process SimpleApplet plugins */
typedef const struct sa_applet_desc *(*sa_register_fn)(const struct sa_host_api *host);

#ifdef __cplusplus
}
#endif

#endif /* NUGGET_SIMPLE_APPLET_H */
