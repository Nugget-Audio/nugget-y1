#ifndef Y1_WPE_BACKEND_H
#define Y1_WPE_BACKEND_H

#include <stdbool.h>
#include <stdint.h>
#include "ui_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Software/SHM WPE backend bridge for Innioasis Y1 (480x360 XRGB8888).
 * Receives rendered frames from WPE WebKit and exposes a linear XRGB8888
 * pixel buffer that main.c blits to liby1 before compositing UI overlays.
 */
struct wpe_view_backend;

bool y1_wpe_backend_init(void);
void y1_wpe_backend_shutdown(void);

struct wpe_view_backend *y1_wpe_backend_get_view(void);
void *y1_wpe_backend_get_exportable(void);
void y1_wpe_backend_destroy_exportable(void *exp);

/* Returns pointer to the latest 480x360 XRGB8888 webpage framebuffer. */
const uint32_t *y1_wpe_backend_get_frame(bool *out_dirty);
void y1_wpe_backend_mark_presented(void);

#ifdef __cplusplus
}
#endif

#endif /* Y1_WPE_BACKEND_H */
