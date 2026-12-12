#include "wpe_backend_y1.h"

#include <string.h>
#include <stdlib.h>

#ifdef HAVE_WPE_WEBKIT
#include <wpe/wpe.h>
#endif

static uint32_t g_page_fb[UI_W * UI_H];
static bool g_frame_dirty = true;
static struct wpe_view_backend *g_view_backend = NULL;

bool y1_wpe_backend_init(void)
{
    /* Clear to white webpage background */
    for (int i = 0; i < UI_W * UI_H; i++)
        g_page_fb[i] = 0xFFFFFFFFu;
    g_frame_dirty = true;

#ifdef HAVE_WPE_WEBKIT
    /*
     * TODO: Wire wpe_view_backend_create_with_backend_interface() to a
     * software/SHM renderer target so WPEWebProcess commits 480x360 BGRA/XRGB
     * buffers directly into g_page_fb and sets g_frame_dirty = true.
     */
    g_view_backend = NULL;
#endif
    return true;
}

void y1_wpe_backend_shutdown(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_view_backend) {
        wpe_view_backend_destroy(g_view_backend);
        g_view_backend = NULL;
    }
#endif
}

struct wpe_view_backend *y1_wpe_backend_get_view(void)
{
    return g_view_backend;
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
