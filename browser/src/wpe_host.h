#ifndef Y1_WPE_HOST_H
#define Y1_WPE_HOST_H

#include <stdbool.h>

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
void y1_wpe_host_send_key(enum y1_browser_key key);

const struct y1_browser_state *y1_wpe_host_get_state(void);

#ifdef __cplusplus
}
#endif

#endif /* Y1_WPE_HOST_H */
