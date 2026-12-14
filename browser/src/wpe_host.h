#ifndef Y1_WPE_HOST_H
#define Y1_WPE_HOST_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum y1_browser_key {
    Y1_BKEY_UP = 0,
    Y1_BKEY_DOWN,
    Y1_BKEY_LEFT,
    Y1_BKEY_RIGHT,
    Y1_BKEY_OK
};

struct y1_browser_state {
    char  url[512];
    char  title[256];
    float zoom;         /* 0.50 .. 1.50 (default 1.00) */
    int   load_pct;     /* 0 .. 100 */
    bool  is_loading;
    bool  can_go_back;
    bool  can_go_forward;
};

bool y1_wpe_host_init(const char *initial_url);
void y1_wpe_host_shutdown(void);

/* Pump GLib / WPE main loop without blocking the input loop. */
void y1_wpe_host_step(void);

void y1_wpe_host_load_url(const char *url);
void y1_wpe_host_reload(void);
void y1_wpe_host_go_back(void);
void y1_wpe_host_go_forward(void);
void y1_wpe_host_adjust_zoom(float delta);
void y1_wpe_host_set_zoom(float zoom);
void y1_wpe_host_send_key(enum y1_browser_key key);
void y1_wpe_host_send_keysym(uint32_t keysym, uint32_t hw_code);
void y1_wpe_host_send_pointer_move(int x, int y, uint32_t buttons_mask);
void y1_wpe_host_send_pointer_button(int x, int y, uint32_t button, bool pressed, uint32_t buttons_mask);
void y1_wpe_host_send_pointer_wheel(int x, int y, int delta_y);

void y1_wpe_host_sync_storage(void);
void y1_wpe_host_clear_page_cookies(void);
void y1_wpe_host_clear_cache(void);

struct y1_browser_perms {
    bool allow_js;
    bool allow_popups;
    bool allow_geolocation;
    bool allow_media;
    bool allow_notifications;
};

struct y1_browser_a11y {
    int  min_font_size;   /* 0, 10, 12, 14, 16, 18, 20 */
    bool high_contrast;
    bool force_dark_pages;
    bool spatial_nav;
};

void y1_wpe_host_set_dark_theme(bool dark);
void y1_wpe_host_apply_perms(const struct y1_browser_perms *perms);
void y1_wpe_host_apply_a11y(const struct y1_browser_a11y *a11y);

typedef void (*y1_web_text_input_cb)(const char *current_value);
typedef void (*y1_web_visited_cb)(const char *title, const char *url);

void y1_wpe_host_set_callbacks(y1_web_text_input_cb on_text_input,
                               y1_web_visited_cb on_visited);
void y1_wpe_host_probe_text_input(void);
void y1_wpe_host_commit_text_input(const char *text, bool submit_form);

const struct y1_browser_state *y1_wpe_host_get_state(void);

#ifdef __cplusplus
}
#endif

#endif /* Y1_WPE_HOST_H */
