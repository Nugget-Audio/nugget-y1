#include "wpe_backend_y1.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "innilib.h"

#ifdef HAVE_WPE_WEBKIT
#include <wpe/wpe.h>
#include <wpe/fdo.h>
#include <wpe/unstable/fdo-shm.h>
#include <wayland-server.h>
#endif

static uint32_t g_page_fb[UI_W * UI_H];
static bool g_frame_dirty = true;

#ifdef HAVE_WPE_WEBKIT
static struct wpe_view_backend_exportable_fdo *g_exportable = NULL;

#define PAGE_TOP_Y 20
#define PAGE_H     (UI_H - PAGE_TOP_Y)

static void on_export_shm_buffer(void *data, struct wpe_fdo_shm_exported_buffer *buffer)
{
    (void)data;
    struct wl_shm_buffer *shm = wpe_fdo_shm_exported_buffer_get_shm_buffer(buffer);
    if (shm) {
        wl_shm_buffer_begin_access(shm);
        int w = wl_shm_buffer_get_width(shm);
        int h = wl_shm_buffer_get_height(shm);
        int stride = wl_shm_buffer_get_stride(shm);
        const uint8_t *src = (const uint8_t *)wl_shm_buffer_get_data(shm);

        int copy_w = (w < UI_W) ? w : UI_W;
        int copy_h = (h < PAGE_H) ? h : PAGE_H;
        for (int y = 0; y < copy_h; y++) {
            memcpy(&g_page_fb[(y + PAGE_TOP_Y) * UI_W], src + y * stride, (size_t)copy_w * sizeof(uint32_t));
        }
        wl_shm_buffer_end_access(shm);
        g_frame_dirty = true;
    }

    if (g_exportable) {
        wpe_view_backend_exportable_fdo_dispatch_frame_complete(g_exportable);
        wpe_view_backend_exportable_fdo_dispatch_release_shm_exported_buffer(g_exportable, buffer);
    }
}

static const struct wpe_view_backend_exportable_fdo_client k_fdo_client = {
    .export_buffer_resource = NULL,
    .export_dmabuf_resource = NULL,
    .export_shm_buffer = on_export_shm_buffer,
};
#endif

bool y1_wpe_backend_init(void)
{
    for (int i = 0; i < UI_W * UI_H; i++)
        g_page_fb[i] = 0xFFFFFFFFu;
    g_frame_dirty = true;

#ifdef HAVE_WPE_WEBKIT
    /* Must match the exact SONAME (libWPEBackend-fdo-1.0.so.1) linked by browser so
     * dlopen() returns the same loaded instance that wpe_fdo_initialize_shm() initializes
     * (critical on FAT32 where .so and .so.1 are separate dereferenced files). */
    if (!wpe_loader_init("libWPEBackend-fdo-1.0.so.1")) {
        fprintf(stderr, "[browser] wpe_loader_init(libWPEBackend-fdo-1.0.so.1) failed\n");
        inni_log("[browser] wpe_loader_init(libWPEBackend-fdo-1.0.so.1) failed");
        return false;
    }
    if (!wpe_fdo_initialize_shm()) {
        fprintf(stderr, "[browser] wpe_fdo_initialize_shm() failed\n");
        inni_log("[browser] wpe_fdo_initialize_shm() failed");
        return false;
    }

    g_exportable = wpe_view_backend_exportable_fdo_create(&k_fdo_client, NULL, UI_W, PAGE_H);
    if (!g_exportable) {
        fprintf(stderr, "[browser] wpe_view_backend_exportable_fdo_create() failed\n");
        inni_log("[browser] wpe_view_backend_exportable_fdo_create() failed");
        return false;
    }
#endif
    return true;
}

void y1_wpe_backend_shutdown(void)
{
    /* Exportable backend is owned and freed by WebKitWebViewBackend's destroy notify */
#ifdef HAVE_WPE_WEBKIT
    g_exportable = NULL;
#endif
}

void *y1_wpe_backend_get_exportable(void)
{
#ifdef HAVE_WPE_WEBKIT
    return g_exportable;
#else
    return NULL;
#endif
}

void y1_wpe_backend_destroy_exportable(void *exp)
{
#ifdef HAVE_WPE_WEBKIT
    if (exp) {
        wpe_view_backend_exportable_fdo_destroy((struct wpe_view_backend_exportable_fdo *)exp);
        if (exp == g_exportable)
            g_exportable = NULL;
    }
#else
    (void)exp;
#endif
}

struct wpe_view_backend *y1_wpe_backend_get_view(void)
{
#ifdef HAVE_WPE_WEBKIT
    return g_exportable ? wpe_view_backend_exportable_fdo_get_view_backend(g_exportable) : NULL;
#else
    return NULL;
#endif
}

const uint32_t *y1_wpe_backend_get_frame(bool *out_dirty)
{
    if (out_dirty)
        *out_dirty = g_frame_dirty;
    return g_page_fb;
}

void y1_wpe_backend_mark_presented(void)
{
    g_frame_dirty = false;
}
