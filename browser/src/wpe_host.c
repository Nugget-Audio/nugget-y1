#include "wpe_host.h"
#include "wpe_backend_y1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "liby1.h"

#ifdef HAVE_WPE_WEBKIT
#include <glib.h>
#include <wpe/webkit.h>
#endif

static struct y1_browser_state g_state;

#ifdef HAVE_WPE_WEBKIT
static WebKitWebView *g_webview = NULL;
static GMainContext  *g_main_ctx = NULL;

static void on_load_changed(WebKitWebView *view, WebKitLoadEvent event, gpointer user_data)
{
    (void)user_data;
    const char *uri = webkit_web_view_get_uri(view);
    if (uri)
        snprintf(g_state.url, sizeof(g_state.url), "%s", uri);

    const char *title = webkit_web_view_get_title(view);
    if (title)
        snprintf(g_state.title, sizeof(g_state.title), "%s", title);

    g_state.can_go_back = webkit_web_view_can_go_back(view);
    g_state.can_go_forward = webkit_web_view_can_go_forward(view);

    if (event == WEBKIT_LOAD_STARTED) {
        g_state.is_loading = true;
        g_state.load_pct = 10;
        y1_cpu_set_dual_core(true);
        y1_cpu_set_mode(Y1_CPU_MODE_TURBO);
    } else if (event == WEBKIT_LOAD_FINISHED) {
        g_state.is_loading = false;
        g_state.load_pct = 100;
        y1_cpu_set_mode(Y1_CPU_MODE_BALANCED);
    }
}
#endif

bool y1_wpe_host_init(const char *initial_url)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.zoom = 1.0f;
    snprintf(g_state.url, sizeof(g_state.url), "%s",
             initial_url ? initial_url : "https://lite.duckduckgo.com/lite/");
    snprintf(g_state.title, sizeof(g_state.title), "Y1 Browser");

    if (!y1_wpe_backend_init())
        return false;

    /* Point OpenSSL/GnuTLS/glib-networking at the up-to-date SD card CA bundle */
    const char *ca_bundle = "/mnt/sdcard/.browser/certs/ca-certificates.crt";
    if (access(ca_bundle, R_OK) == 0) {
        setenv("SSL_CERT_FILE", ca_bundle, 1);
        setenv("CURL_CA_BUNDLE", ca_bundle, 1);
    }

#ifdef HAVE_WPE_WEBKIT
    g_main_ctx = g_main_context_default();
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    WebKitWebViewBackend *wk_backend = webkit_web_view_backend_new(backend, NULL, NULL);

    /* Enforce strict TLS certificate verification */
    WebKitNetworkSession *net_session = webkit_network_session_get_default();
    if (net_session)
        webkit_network_session_set_tls_errors_policy(net_session, WEBKIT_TLS_ERRORS_POLICY_FAIL);

    WebKitSettings *settings = webkit_settings_new();
    webkit_settings_set_enable_javascript(settings, TRUE);
    webkit_settings_set_enable_spatial_navigation(settings, TRUE);
    webkit_settings_set_user_agent(settings,
        "Mozilla/5.0 (Linux; Mobile; Y1) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Mobile Safari/605.1.15");

    g_webview = webkit_web_view_new_with_settings(wk_backend, settings);
    g_signal_connect(g_webview, "load-changed", G_CALLBACK(on_load_changed), NULL);
    webkit_web_view_load_uri(g_webview, g_state.url);
#endif

    return true;
}

void y1_wpe_host_shutdown(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_webview) {
        g_object_unref(g_webview);
        g_webview = NULL;
    }
#endif
    y1_wpe_backend_shutdown();
}

void y1_wpe_host_step(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_main_ctx) {
        while (g_main_context_iteration(g_main_ctx, FALSE))
            ;
    }
#endif
}

void y1_wpe_host_load_url(const char *url)
{
    if (!url || !url[0])
        return;
    snprintf(g_state.url, sizeof(g_state.url), "%s", url);
#ifdef HAVE_WPE_WEBKIT
    if (g_webview)
        webkit_web_view_load_uri(g_webview, g_state.url);
#endif
}

void y1_wpe_host_reload(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_webview)
        webkit_web_view_reload(g_webview);
#endif
}

void y1_wpe_host_go_back(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_webview && webkit_web_view_can_go_back(g_webview))
        webkit_web_view_go_back(g_webview);
#endif
}

void y1_wpe_host_go_forward(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_webview && webkit_web_view_can_go_forward(g_webview))
        webkit_web_view_go_forward(g_webview);
#endif
}

void y1_wpe_host_adjust_zoom(float delta)
{
    g_state.zoom += delta;
    if (g_state.zoom < 0.50f) g_state.zoom = 0.50f;
    if (g_state.zoom > 1.50f) g_state.zoom = 1.50f;
#ifdef HAVE_WPE_WEBKIT
    if (g_webview)
        webkit_web_view_set_zoom_level(g_webview, (gdouble)g_state.zoom);
#endif
}

void y1_wpe_host_send_key(enum y1_browser_key key)
{
#ifdef HAVE_WPE_WEBKIT
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    if (!backend)
        return;

    uint32_t key_code = 0;
    uint32_t hw_code = 0;
    switch (key) {
    case Y1_BKEY_UP:    key_code = WPE_KEY_Up;     hw_code = 103; break;
    case Y1_BKEY_DOWN:  key_code = WPE_KEY_Down;   hw_code = 108; break;
    case Y1_BKEY_LEFT:  key_code = WPE_KEY_Left;   hw_code = 105; break;
    case Y1_BKEY_RIGHT: key_code = WPE_KEY_Right;  hw_code = 106; break;
    case Y1_BKEY_OK:    key_code = WPE_KEY_Return; hw_code = 28;  break;
    default: return;
    }

    struct wpe_input_keyboard_event ev_down = {
        .time = 0,
        .key_code = key_code,
        .hardware_key_code = hw_code,
        .pressed = true,
        .modifiers = 0
    };
    struct wpe_input_keyboard_event ev_up = ev_down;
    ev_up.pressed = false;

    wpe_view_backend_dispatch_keyboard_event(backend, &ev_down);
    wpe_view_backend_dispatch_keyboard_event(backend, &ev_up);
#else
    (void)key;
#endif
}

const struct y1_browser_state *y1_wpe_host_get_state(void)
{
    return &g_state;
}
