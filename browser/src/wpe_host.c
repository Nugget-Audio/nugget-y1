#include "wpe_host.h"
#include "wpe_backend_y1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "innilib.h"

#ifdef HAVE_WPE_WEBKIT
#include <glib.h>
#include <wpe/webkit.h>
#endif

static struct y1_browser_state g_state;
static struct y1_browser_perms g_perms = { true, false, false, false, false };
static struct y1_browser_a11y  g_a11y  = { 0, false, false, true };
static bool g_dark_theme = false;
static y1_web_text_input_cb g_on_text_input = NULL;
static y1_web_visited_cb    g_on_visited = NULL;

#ifdef HAVE_WPE_WEBKIT
static WebKitWebView *g_webview = NULL;
static GMainContext  *g_main_ctx = NULL;
static WebKitUserContentManager *g_ucm = NULL;
static WebKitNetworkSession *g_net_session = NULL;
static bool g_editable_focused = false;
static char g_sd_root[256] = "/mnt/sdcard";

static void copy_file_simple(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return; }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(out);
    fclose(in);
}

static void copy_dir_recursive(const char *src, const char *dst)
{
    DIR *d = opendir(src);
    if (!d) return;
    mkdir(dst, 0755);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        /* Skip SQLite lock/shm/wal transient files when syncing to FAT32 */
        size_t nl = strlen(ent->d_name);
        if ((nl > 4 && strcmp(ent->d_name + nl - 4, "-shm") == 0) ||
            (nl > 4 && strcmp(ent->d_name + nl - 4, "-wal") == 0) ||
            (nl > 5 && strcmp(ent->d_name + nl - 5, ".lock") == 0))
            continue;
        char sp[512], dp[512];
        snprintf(sp, sizeof(sp), "%s/%s", src, ent->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", dst, ent->d_name);
        struct stat st;
        if (stat(sp, &st) != 0) continue;
        if (S_ISDIR(st.st_mode))
            copy_dir_recursive(sp, dp);
        else if (S_ISREG(st.st_mode))
            copy_file_simple(sp, dp);
    }
    closedir(d);
}

static void rm_dir_contents(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            rm_dir_contents(p);
            rmdir(p);
        } else {
            unlink(p);
        }
    }
    closedir(d);
}

static void on_focus_message(WebKitUserContentManager *ucm, JSCValue *val, gpointer ud)
{
    (void)ucm; (void)ud;
    if (val && jsc_value_is_boolean(val))
        g_editable_focused = jsc_value_to_boolean(val);
}

static void rebuild_user_content(void)
{
    if (!g_ucm) return;
    webkit_user_content_manager_remove_all_scripts(g_ucm);
    webkit_user_content_manager_remove_all_style_sheets(g_ucm);

    /* Communicate browser Light/Dark preference to webpages (color-scheme + matchMedia) */
    const char *theme_js = g_dark_theme
        ? "try{"
          "var m=document.createElement('meta');m.name='color-scheme';m.content='dark';"
          "(document.head||document.documentElement).appendChild(m);"
          "document.documentElement.style.colorScheme='dark';"
          "var _om=window.matchMedia;window.matchMedia=function(q){"
          "if(q&&q.indexOf('prefers-color-scheme')>=0){"
          "var isD=q.indexOf('dark')>=0;"
          "return {matches:isD,media:q,onchange:null,addListener:function(){},removeListener:function(){},addEventListener:function(){},removeEventListener:function(){},dispatchEvent:function(){return false;}};}"
          "return _om.call(window,q);};}catch(e){}"
        : "try{"
          "var m=document.createElement('meta');m.name='color-scheme';m.content='light';"
          "(document.head||document.documentElement).appendChild(m);"
          "document.documentElement.style.colorScheme='light';"
          "var _om=window.matchMedia;window.matchMedia=function(q){"
          "if(q&&q.indexOf('prefers-color-scheme')>=0){"
          "var isL=q.indexOf('light')>=0;"
          "return {matches:isL,media:q,onchange:null,addListener:function(){},removeListener:function(){},addEventListener:function(){},removeEventListener:function(){},dispatchEvent:function(){return false;}};}"
          "return _om.call(window,q);};}catch(e){}";

    WebKitUserScript *script = webkit_user_script_new(
        theme_js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    webkit_user_content_manager_add_script(g_ucm, script);
    webkit_user_script_unref(script);

    /* Lightweight focus tracker: notifies C host via y1Focus message handler whenever
     * an editable element (<input>, <textarea>, [contenteditable]) gains or loses focus.
     * That lets y1_wpe_host_send_key() dispatch arrow keys with 0ms latency (zero JS/IPC
     * overhead) during normal browsing, while still escaping text fields deterministically. */
    static const char *focus_track_js =
        "(function(){"
        "if(window.__y1FocusInstalled)return;window.__y1FocusInstalled=true;"
        "function isEd(e){"
        "  if(!e||e===document.body||e===document.documentElement)return false;"
        "  var t=(e.tagName||'').toLowerCase();"
        "  if(t==='textarea')return true;"
        "  if(t==='input'){"
        "    var ty=(e.type||'text').toLowerCase();"
        "    return ['button','submit','reset','checkbox','radio','file','image','range','color','hidden'].indexOf(ty)<0;"
        "  }"
        "  return !!e.isContentEditable;"
        "}"
        "function report(){"
        "  try{if(window.webkit&&window.webkit.messageHandlers&&window.webkit.messageHandlers.y1Focus)"
        "    window.webkit.messageHandlers.y1Focus.postMessage(isEd(document.activeElement));}catch(x){}"
        "}"
        "document.addEventListener('focusin',report,true);"
        "document.addEventListener('focusout',function(){setTimeout(report,0);},true);"
        "window.addEventListener('load',report,true);"
        "})();";

    WebKitUserScript *nav_script = webkit_user_script_new(
        focus_track_js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    webkit_user_content_manager_add_script(g_ucm, nav_script);
    webkit_user_script_unref(nav_script);

    char css[1024] = "";
    snprintf(css, sizeof(css), ":root { color-scheme: %s; } ", g_dark_theme ? "dark" : "light");
    if (g_a11y.high_contrast) {
        strncat(css,
                "*:focus { outline: 3px solid #FF9500 !important; outline-offset: 2px !important; } "
                "body { filter: contrast(1.25) !important; } ",
                sizeof(css) - strlen(css) - 1);
    }
    if (g_a11y.force_dark_pages) {
        strncat(css,
                "html { filter: invert(0.92) hue-rotate(180deg) !important; background: #111 !important; } "
                "img, video, picture { filter: invert(1) hue-rotate(180deg) !important; } ",
                sizeof(css) - strlen(css) - 1);
    }
    WebKitUserStyleSheet *sheet = webkit_user_style_sheet_new(
        css, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_STYLE_LEVEL_USER, NULL, NULL);
    webkit_user_content_manager_add_style_sheet(g_ucm, sheet);
    webkit_user_style_sheet_unref(sheet);
}

static gboolean on_permission_request(WebKitWebView *view, WebKitPermissionRequest *req, gpointer ud)
{
    (void)view; (void)ud;
    bool allow = false;
    if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(req))
        allow = g_perms.allow_geolocation;
    else if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req))
        allow = g_perms.allow_media;
    else if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(req))
        allow = g_perms.allow_notifications;

    if (allow)
        webkit_permission_request_allow(req);
    else
        webkit_permission_request_deny(req);
    return TRUE;
}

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
        g_editable_focused = false;
    } else if (event == WEBKIT_LOAD_COMMITTED) {
        g_state.load_pct = 60;
    } else if (event == WEBKIT_LOAD_FINISHED) {
        g_state.is_loading = false;
        g_state.load_pct = 100;
        if (g_on_visited && g_state.url[0])
            g_on_visited(g_state.title[0] ? g_state.title : g_state.url, g_state.url);
    }
}

static gboolean on_load_failed(WebKitWebView *view, WebKitLoadEvent event,
                               const gchar *failing_uri, GError *error, gpointer ud)
{
    (void)event; (void)ud;
    const char *msg = (error && error->message) ? error->message : "Unable to load page";
    const char *uri = failing_uri ? failing_uri : "";
    inni_logf("[browser] load-failed (%s): %s", uri, msg);
    /* Ignore cancelled loads (e.g. user clicked a new link mid-load) */
    if (error && error->domain == WEBKIT_NETWORK_ERROR &&
        error->code == WEBKIT_NETWORK_ERROR_CANCELLED)
        return TRUE;

    char html[1536];
    snprintf(html, sizeof(html),
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
        "<body style='font-family:sans-serif;padding:18px;background:%s;color:%s;'>"
        "<h3 style='margin:0 0 8px 0;'>Page Failed to Load</h3>"
        "<p style='font-size:13px;word-break:break-all;opacity:0.75;margin:0 0 10px 0;'>%s</p>"
        "<div style='padding:10px 12px;border-radius:10px;background:%s;font-size:13px;'>%s</div>"
        "<p style='font-size:12px;opacity:0.65;margin-top:12px;'>"
        "Check Wi-Fi connection and Date &amp; Time in Settings.</p>"
        "</body></html>",
        g_dark_theme ? "#141416" : "#ffffff",
        g_dark_theme ? "#f4f4f5" : "#18181b",
        uri,
        g_dark_theme ? "#27272a" : "#f4f4f5",
        msg);
    webkit_web_view_load_alternate_html(view, html, uri, NULL);
    return TRUE;
}

static gboolean on_load_failed_tls(WebKitWebView *view, const gchar *failing_uri,
                                   GTlsCertificate *cert, GTlsCertificateFlags errors, gpointer ud)
{
    (void)cert; (void)ud;
    const char *uri = failing_uri ? failing_uri : "";
    inni_logf("[browser] TLS error (%s): flags=0x%x", uri, (unsigned)errors);
    char html[1536];
    snprintf(html, sizeof(html),
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
        "<body style='font-family:sans-serif;padding:18px;background:%s;color:%s;'>"
        "<h3 style='margin:0 0 8px 0;'>Secure Connection Failed (TLS)</h3>"
        "<p style='font-size:13px;word-break:break-all;opacity:0.75;margin:0 0 10px 0;'>%s</p>"
        "<div style='padding:10px 12px;border-radius:10px;background:%s;font-size:13px;'>"
        "Certificate verification failed (flags 0x%x).<br>"
        "Make sure the Y1 Date &amp; Time is set to the current date in ConfigApp.</div>"
        "</body></html>",
        g_dark_theme ? "#141416" : "#ffffff",
        g_dark_theme ? "#f4f4f5" : "#18181b",
        uri,
        g_dark_theme ? "#27272a" : "#f4f4f5",
        (unsigned)errors);
    webkit_web_view_load_alternate_html(view, html, uri, NULL);
    return TRUE;
}

static void on_web_process_terminated(WebKitWebView *view,
                                      WebKitWebProcessTerminationReason reason,
                                      gpointer ud)
{
    (void)view; (void)ud;
    const char *rstr = (reason == WEBKIT_WEB_PROCESS_CRASHED) ? "CRASHED"
                     : (reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT) ? "EXCEEDED_MEMORY_LIMIT"
                     : "TERMINATED_BY_API";
    fprintf(stderr, "[browser] WPEWebProcess terminated: %s\n", rstr);
    inni_logf("[browser] WPEWebProcess terminated: %s", rstr);
}

static void on_load_progress(WebKitWebView *view, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec; (void)user_data;
    gdouble p = webkit_web_view_get_estimated_load_progress(view);
    int pct = (int)(p * 100.0 + 0.5);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_state.load_pct = pct;
}
#endif

static void setup_fontconfig(const char *sd_root)
{
    mkdir("/tmp/y1_browser_cache/fontconfig", 0755);
    const char *fc_path = "/tmp/y1_browser_fonts.conf";
    FILE *f = fopen(fc_path, "w");
    if (!f)
        return;
    fprintf(f,
        "<?xml version=\"1.0\"?>\n"
        "<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n"
        "<fontconfig>\n"
        "  <dir>%s/.applet/browser/fonts</dir>\n"
        "  <dir>/mnt/sdcard/.system/fonts</dir>\n"
        "  <dir>/usr/share/fonts</dir>\n"
        "  <cachedir>/tmp/y1_browser_cache/fontconfig</cachedir>\n"
        "  <alias><family>sans-serif</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>serif</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>monospace</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>system-ui</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Apple SD Gothic Neo</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Malgun Gothic</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Noto Sans KR</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>NanumGothic</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Gulim</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Dotum</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <alias><family>Batang</family><prefer><family>Wanted Sans</family></prefer></alias>\n"
        "  <match target=\"pattern\">\n"
        "    <test name=\"lang\" compare=\"contains\"><string>ko</string></test>\n"
        "    <edit name=\"family\" mode=\"prepend\" binding=\"strong\"><string>Wanted Sans</string></edit>\n"
        "  </match>\n"
        "  <match target=\"font\">\n"
        "    <edit name=\"antialias\" mode=\"assign\"><bool>true</bool></edit>\n"
        "    <edit name=\"hinting\" mode=\"assign\"><bool>true</bool></edit>\n"
        "    <edit name=\"hintstyle\" mode=\"assign\"><const>hintslight</const></edit>\n"
        "  </match>\n"
        "</fontconfig>\n",
        sd_root);
    fclose(f);
    setenv("FONTCONFIG_FILE", fc_path, 1);
    setenv("FONTCONFIG_PATH", "/tmp", 1);
}

static void setup_wpe_helper_wrappers(void)
{
    static const char *const helpers[] = { "WPENetworkProcess", "WPEWebProcess" };
    const char *dir = "/tmp/y1_wpe_libexec";
    mkdir(dir, 0755);

    /* Also link /usr/libexec/wpe-webkit-2.0 -> /tmp/y1_wpe_libexec when running as root on Y1 */
    mkdir("/usr/libexec", 0755);
    unlink("/usr/libexec/wpe-webkit-2.0");
    (void)symlink(dir, "/usr/libexec/wpe-webkit-2.0");

    const char *emu_sd = getenv("Y1_EMU_SDCARD");
    const char *sd_root = (emu_sd && emu_sd[0]) ? emu_sd : "/mnt/sdcard";
    const char *qemu_pfx = (emu_sd && emu_sd[0]) ? "qemu-arm " : "";

    for (int i = 0; i < 2; i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", dir, helpers[i]);
        FILE *f = fopen(path, "w");
        if (!f) continue;
        fprintf(f,
            "#!/bin/sh\n"
            "exec %s\"%s/.applet/browser/lib/ld-linux-armhf.so.3\" "
            "--preload \"%s/.applet/browser/lib/liby1_compat.so\" "
            "--library-path \"%s/.applet/browser/lib\" "
            "\"%s/.applet/browser/libexec/wpe-webkit-2.0/%s\" \"$@\"\n",
            qemu_pfx, sd_root, sd_root, sd_root, sd_root, helpers[i]);
        fclose(f);
        chmod(path, 0755);
    }
    setenv("WEBKIT_EXEC_PATH", dir, 1);
}

bool y1_wpe_host_init(const char *initial_url)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.zoom = 1.0f;
    snprintf(g_state.url, sizeof(g_state.url), "%s",
             initial_url ? initial_url : "https://lite.duckduckgo.com/lite/");
    snprintf(g_state.title, sizeof(g_state.title), "Y1 Browser");

    /* Ensure required environment vars exist when launched from PID 1 / ConfigApp */
    setenv("HOME", "/tmp", 0);
    setenv("TMPDIR", "/tmp", 0);
    setenv("PATH", "/sbin:/usr/sbin:/bin:/usr/bin", 0);
    mkdir("/tmp/y1_browser_cache", 0755);
    setenv("XDG_CACHE_HOME", "/tmp/y1_browser_cache", 0);
    setenv("XDG_CONFIG_HOME", "/mnt/sdcard/.applet/browser", 0);
    setenv("XDG_DATA_HOME", "/mnt/sdcard/.applet/browser", 0);

    /* Ensure Wayland/FDO SHM socket has a valid XDG_RUNTIME_DIR */
    mkdir("/tmp/y1_browser_run", 0700);
    setenv("XDG_RUNTIME_DIR", "/tmp/y1_browser_run", 0);

    /* Ensure /dev/shm and /dev/random exist on Y1 Linux 3.4.5 initramfs:
     * glibc 2.38's arc4random() polls /dev/random when getrandom() returns ENOSYS,
     * and aborts WPEWebProcess if /dev/random is missing! */
    mkdir("/dev/shm", 01777);
    chmod("/dev/shm", 01777);
    if (access("/dev/random", F_OK) != 0)
        mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
    if (access("/dev/urandom", F_OK) != 0)
        mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
    chmod("/dev/random", 0666);
    chmod("/dev/urandom", 0666);

    /* Linux 3.4.5 /proc/meminfo lacks MemAvailable:, which causes WebKit's memory
     * pressure monitor to read 0 available RAM and kill WPEWebProcess after ~5s. */
    setenv("WEBKIT_DISABLE_MEMORY_PRESSURE_MONITOR", "1", 1);

    /* Ensure glibc DNS resolver config exists on minimal Y1 initramfs */
    if (access("/etc/nsswitch.conf", R_OK) != 0) {
        FILE *nf = fopen("/etc/nsswitch.conf", "w");
        if (nf) { fprintf(nf, "hosts: files dns\n"); fclose(nf); }
    }
    struct stat rst;
    if (stat("/etc/resolv.conf", &rst) != 0 || rst.st_size == 0) {
        FILE *rf = fopen("/etc/resolv.conf", "w");
        if (rf) { fprintf(rf, "nameserver 1.1.1.1\nnameserver 8.8.8.8\n"); fclose(rf); }
    }

    /* Configure fontconfig with bundled Wanted Sans (full Korean/Hangul + Latin) */
    const char *emu_sd = getenv("Y1_EMU_SDCARD");
    const char *sd_root = (emu_sd && emu_sd[0]) ? emu_sd : "/mnt/sdcard";
#ifdef HAVE_WPE_WEBKIT
    snprintf(g_sd_root, sizeof(g_sd_root), "%.*s", (int)sizeof(g_sd_root) - 1, sd_root);
#endif
    setup_fontconfig(sd_root);

    /* Ensure WPE helper processes run with Buildroot's matching ld-linux-armhf.so.3 */
    setup_wpe_helper_wrappers();

    /* Force WPE WebKit 2.44 onto Mesa software rasterizer (swrast_dri.so) + SHM export */
    char dri_path[256];
    snprintf(dri_path, sizeof(dri_path), "%s/.applet/browser/lib/dri", sd_root);
    setenv("LIBGL_DRIVERS_PATH", dri_path, 1);

    /* Enable GLib GIO TLS backend (glib-networking / libgioopenssl.so) */
    char gio_mod_path[256];
    snprintf(gio_mod_path, sizeof(gio_mod_path), "%s/.applet/browser/lib/gio/modules", sd_root);
    setenv("GIO_EXTRA_MODULES", gio_mod_path, 1);

    setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 1);
    setenv("WEBKIT_DISABLE_COMPOSITING_MODE", "1", 1);
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    setenv("LP_NUM_THREADS", "2", 1);

    char ca_bundle[256];
    snprintf(ca_bundle, sizeof(ca_bundle), "%s/.applet/browser/certs/ca-certificates.crt", sd_root);
    if (access(ca_bundle, R_OK) == 0) {
        setenv("SSL_CERT_FILE", ca_bundle, 1);
        setenv("CURL_CA_BUNDLE", ca_bundle, 1);
    }

    if (!y1_wpe_backend_init())
        return false;

#ifdef HAVE_WPE_WEBKIT
    g_main_ctx = g_main_context_default();
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    WebKitWebViewBackend *wk_backend = webkit_web_view_backend_new(
        backend, y1_wpe_backend_destroy_exportable, y1_wpe_backend_get_exportable());

    /* Persistent WebKit session: live SQLite/cache runs in fast POSIX tmpfs (/tmp)
     * and syncs with SD card (.browser/webdata, .browser/webcache); cookies persist
     * directly in Mozilla cookies.txt format on SD card (FAT32-safe, zero lock hangs). */
    mkdir("/tmp/y1_browser_data", 0755);
    mkdir("/tmp/y1_browser_cache", 0755);
    char sd_data[320], sd_cache[320], sd_cookies[320];
    snprintf(sd_data, sizeof(sd_data), "%s/.applet/browser/webdata", g_sd_root);
    snprintf(sd_cache, sizeof(sd_cache), "%s/.applet/browser/webcache", g_sd_root);
    snprintf(sd_cookies, sizeof(sd_cookies), "%s/.applet/browser/cookies.txt", g_sd_root);
    copy_dir_recursive(sd_data, "/tmp/y1_browser_data");
    copy_dir_recursive(sd_cache, "/tmp/y1_browser_cache");

    g_net_session = webkit_network_session_new("/tmp/y1_browser_data", "/tmp/y1_browser_cache");
    if (g_net_session) {
        webkit_network_session_set_tls_errors_policy(g_net_session, WEBKIT_TLS_ERRORS_POLICY_FAIL);
        webkit_network_session_set_persistent_credential_storage_enabled(g_net_session, TRUE);
        WebKitCookieManager *cm = webkit_network_session_get_cookie_manager(g_net_session);
        if (cm) {
            webkit_cookie_manager_set_accept_policy(cm, WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS);
            webkit_cookie_manager_set_persistent_storage(cm, sd_cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_TEXT);
        }
    }

    /* Configure explicit memory pressure limits (kill_threshold=0 disables premature
     * SIGKILL on Linux 3.4.5 where /proc/meminfo lacks MemAvailable:) */
    WebKitMemoryPressureSettings *mps = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(mps, 360);
    webkit_memory_pressure_settings_set_strict_threshold(mps, 0.90);
    webkit_memory_pressure_settings_set_conservative_threshold(mps, 0.75);
    webkit_memory_pressure_settings_set_kill_threshold(mps, 0.0);
    webkit_memory_pressure_settings_set_poll_interval(mps, 30.0);
    webkit_network_session_set_memory_pressure_settings(mps);

    WebKitWebContext *wctx = WEBKIT_WEB_CONTEXT(g_object_new(
        WEBKIT_TYPE_WEB_CONTEXT,
        "memory-pressure-settings", mps,
        NULL));
    webkit_memory_pressure_settings_free(mps);
    if (wctx)
        webkit_web_context_set_cache_model(wctx, WEBKIT_CACHE_MODEL_WEB_BROWSER);

    WebKitSettings *settings = webkit_settings_new();
    webkit_settings_set_enable_javascript(settings, TRUE);
    webkit_settings_set_enable_spatial_navigation(settings, TRUE);
    webkit_settings_set_enable_smooth_scrolling(settings, FALSE);
    webkit_settings_set_enable_webgl(settings, FALSE);
    webkit_settings_set_enable_developer_extras(settings, FALSE);
    webkit_settings_set_enable_write_console_messages_to_stdout(settings, FALSE);
    webkit_settings_set_enable_dns_prefetching(settings, TRUE);
    webkit_settings_set_enable_page_cache(settings, TRUE);
    webkit_settings_set_default_font_family(settings, "Wanted Sans");
    webkit_settings_set_sans_serif_font_family(settings, "Wanted Sans");
    /* Modern Android Mobile User-Agent so sites always serve lightweight mobile layouts */
    webkit_settings_set_user_agent(settings,
        "Mozilla/5.0 (Linux; Android 13; Pixel 6) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.6367.82 Mobile Safari/537.36");

    g_ucm = webkit_user_content_manager_new();
    webkit_user_content_manager_register_script_message_handler(g_ucm, "y1Focus", NULL);
    g_signal_connect(g_ucm, "script-message-received::y1Focus", G_CALLBACK(on_focus_message), NULL);
    rebuild_user_content();

    g_webview = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
        "backend", wk_backend,
        "web-context", wctx,
        "network-session", g_net_session,
        "settings", settings,
        "user-content-manager", g_ucm,
        NULL));
    g_signal_connect(g_webview, "load-changed", G_CALLBACK(on_load_changed), NULL);
    g_signal_connect(g_webview, "load-failed", G_CALLBACK(on_load_failed), NULL);
    g_signal_connect(g_webview, "load-failed-with-tls-errors", G_CALLBACK(on_load_failed_tls), NULL);
    g_signal_connect(g_webview, "web-process-terminated", G_CALLBACK(on_web_process_terminated), NULL);
    g_signal_connect(g_webview, "notify::estimated-load-progress", G_CALLBACK(on_load_progress), NULL);
    g_signal_connect(g_webview, "permission-request", G_CALLBACK(on_permission_request), NULL);
    y1_wpe_host_set_dark_theme(g_dark_theme);
    y1_wpe_host_apply_perms(&g_perms);
    y1_wpe_host_apply_a11y(&g_a11y);
    webkit_web_view_load_uri(g_webview, g_state.url);
#endif

    return true;
}

void y1_wpe_host_sync_storage(void)
{
#ifdef HAVE_WPE_WEBKIT
    char sd_data[320], sd_cache[320];
    snprintf(sd_data, sizeof(sd_data), "%s/.applet/browser/webdata", g_sd_root);
    snprintf(sd_cache, sizeof(sd_cache), "%s/.applet/browser/webcache", g_sd_root);
    copy_dir_recursive("/tmp/y1_browser_data", sd_data);
    copy_dir_recursive("/tmp/y1_browser_cache", sd_cache);
#endif
}

void y1_wpe_host_shutdown(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_webview) {
        g_object_unref(g_webview);
        g_webview = NULL;
    }
    if (g_net_session) {
        g_object_unref(g_net_session);
        g_net_session = NULL;
    }
    y1_wpe_host_sync_storage();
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

void y1_wpe_host_set_zoom(float zoom)
{
    if (zoom < 0.50f) zoom = 0.50f;
    if (zoom > 1.50f) zoom = 1.50f;
    g_state.zoom = zoom;
#ifdef HAVE_WPE_WEBKIT
    if (g_webview)
        webkit_web_view_set_zoom_level(g_webview, (gdouble)g_state.zoom);
#endif
}

void y1_wpe_host_adjust_zoom(float delta)
{
    y1_wpe_host_set_zoom(g_state.zoom + delta);
}

void y1_wpe_host_send_keysym(uint32_t keysym, uint32_t hw_code)
{
#ifdef HAVE_WPE_WEBKIT
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    if (!backend || !keysym)
        return;

    struct wpe_input_keyboard_event ev_down = {
        .time = 0,
        .key_code = keysym,
        .hardware_key_code = hw_code,
        .pressed = true,
        .modifiers = 0
    };
    struct wpe_input_keyboard_event ev_up = ev_down;
    ev_up.pressed = false;

    if (keysym == 0xff1bu /* WPE_KEY_Escape */ && g_webview) {
        webkit_web_view_evaluate_javascript(
            g_webview,
            "try{if(document.activeElement&&document.activeElement.blur)document.activeElement.blur();}catch(e){}",
            -1, NULL, NULL, NULL, NULL, NULL);
    }

    wpe_view_backend_dispatch_keyboard_event(backend, &ev_down);
    wpe_view_backend_dispatch_keyboard_event(backend, &ev_up);
#else
    (void)keysym;
    (void)hw_code;
#endif
}

#ifdef HAVE_WPE_WEBKIT
struct nav_key_ctx {
    uint32_t key_code;
    uint32_t hw_code;
};

static void on_nav_escape_done(GObject *obj, GAsyncResult *res, gpointer ud)
{
    struct nav_key_ctx *ctx = (struct nav_key_ctx *)ud;
    bool escaped = false;
    GError *err = NULL;
    JSCValue *val = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(obj), res, &err);
    if (err) {
        g_error_free(err);
    } else if (val) {
        if (jsc_value_is_boolean(val) && jsc_value_to_boolean(val))
            escaped = true;
        g_object_unref(val);
    }
    if (!escaped && ctx)
        y1_wpe_host_send_keysym(ctx->key_code, ctx->hw_code);
    free(ctx);
}
#endif

void y1_wpe_host_send_key(enum y1_browser_key key)
{
#ifdef HAVE_WPE_WEBKIT
    uint32_t key_code = 0;
    uint32_t hw_code = 0;
    const char *dir = NULL;
    switch (key) {
    case Y1_BKEY_UP:    key_code = WPE_KEY_Up;     hw_code = 103; dir = "up";    break;
    case Y1_BKEY_DOWN:  key_code = WPE_KEY_Down;   hw_code = 108; dir = "down";  break;
    case Y1_BKEY_LEFT:  key_code = WPE_KEY_Left;   hw_code = 105; dir = "left";  break;
    case Y1_BKEY_RIGHT: key_code = WPE_KEY_Right;  hw_code = 106; dir = "right"; break;
    case Y1_BKEY_OK:    key_code = WPE_KEY_Return; hw_code = 28;  break;
    default: return;
    }

    /* Zero-latency fast path: when focus is NOT in an editable text field (99% of browsing),
     * dispatch the hardware key directly to WPE with zero JS/IPC round-trip!
     * Only run the spatial escape JS when an <input>/<textarea>/[contenteditable] is focused. */
    if (dir && g_editable_focused && g_webview) {
        struct nav_key_ctx *ctx = (struct nav_key_ctx *)malloc(sizeof(*ctx));
        if (ctx) {
            ctx->key_code = key_code;
            ctx->hw_code = hw_code;
            char js[2560];
            snprintf(js, sizeof(js),
                "(function(dir){"
                "var cur=document.activeElement;"
                "if(!cur||cur===document.body||cur===document.documentElement)return false;"
                "var t=(cur.tagName||'').toLowerCase();"
                "var isEd=(t==='textarea')||!!cur.isContentEditable;"
                "if(t==='input'){var ty=(cur.type||'text').toLowerCase();"
                "isEd=['button','submit','reset','checkbox','radio','file','image','range','color','hidden'].indexOf(ty)<0;}"
                "if(!isEd)return false;"
                "var cr=cur.getBoundingClientRect();"
                "var cx=cr.left+cr.width*0.5,cy=cr.top+cr.height*0.5;"
                "var all=document.querySelectorAll('a[href],button:not([disabled]),input:not([disabled]):not([type=\"hidden\"]),select:not([disabled]),textarea:not([disabled]),[tabindex]:not([tabindex=\"-1\"]),[role=\"button\"],[role=\"link\"]');"
                "var list=[],best=null,bestScore=1e18;"
                "for(var i=0;i<all.length;i++){var el=all[i],r=el.getBoundingClientRect();"
                "if(r.width>0&&r.height>0){var cs=getComputedStyle(el);if(cs&&cs.visibility!=='hidden'&&cs.display!=='none')list.push({el:el,r:r});}}"
                "for(var i=0;i<list.length;i++){var it=list[i];if(it.el===cur)continue;"
                "var nx=it.r.left+it.r.width*0.5,ny=it.r.top+it.r.height*0.5,dx=nx-cx,dy=ny-cy;"
                "if(dir==='down'&&(it.r.top<cr.top+4||dy<=2))continue;"
                "if(dir==='up'&&(it.r.bottom>cr.bottom-4||dy>=-2))continue;"
                "if(dir==='right'&&(it.r.left<cr.left+4||dx<=2))continue;"
                "if(dir==='left'&&(it.r.right>cr.right-4||dx>=-2))continue;"
                "var p=(dir==='down'||dir==='up')?Math.abs(dy):Math.abs(dx);"
                "var c=(dir==='down'||dir==='up')?Math.abs(dx):Math.abs(dy);"
                "var sc=p+c*2.5;if(sc<bestScore){bestScore=sc;best=it.el;}}"
                "if(!best&&list.length>1){var idx=-1;for(var j=0;j<list.length;j++){if(list[j].el===cur){idx=j;break;}}"
                "if(idx>=0){var ni=idx+((dir==='down'||dir==='right')?1:-1);if(ni>=0&&ni<list.length)best=list[ni].el;}}"
                "cur.blur();"
                "if(best){best.focus();try{best.scrollIntoView({block:'nearest',inline:'nearest'});}catch(e){}}"
                "else{window.scrollBy(0,(dir==='down'||dir==='right')?90:-90);}"
                "return true;})('%s')", dir);
            webkit_web_view_evaluate_javascript(g_webview, js, -1, NULL, NULL, NULL,
                                                on_nav_escape_done, ctx);
            return;
        }
    }

    y1_wpe_host_send_keysym(key_code, hw_code);
#else
    (void)key;
#endif
}

void y1_wpe_host_set_dark_theme(bool dark)
{
    g_dark_theme = dark;
#ifdef HAVE_WPE_WEBKIT
    rebuild_user_content();
    if (g_webview) {
        WebKitColor bg = dark
            ? (WebKitColor){ 0.08, 0.08, 0.09, 1.0 }
            : (WebKitColor){ 1.0,  1.0,  1.0,  1.0 };
        webkit_web_view_set_background_color(g_webview, &bg);
        webkit_web_view_evaluate_javascript(
            g_webview,
            dark ? "document.documentElement.style.colorScheme='dark';"
                 : "document.documentElement.style.colorScheme='light';",
            -1, NULL, NULL, NULL, NULL, NULL);
    }
#endif
}

void y1_wpe_host_apply_perms(const struct y1_browser_perms *perms)
{
    if (!perms) return;
    g_perms = *perms;
#ifdef HAVE_WPE_WEBKIT
    if (g_webview) {
        WebKitSettings *s = webkit_web_view_get_settings(g_webview);
        if (s) {
            webkit_settings_set_enable_javascript(s, g_perms.allow_js ? TRUE : FALSE);
            webkit_settings_set_javascript_can_open_windows_automatically(
                s, g_perms.allow_popups ? TRUE : FALSE);
        }
    }
#endif
}

void y1_wpe_host_apply_a11y(const struct y1_browser_a11y *a11y)
{
    if (!a11y) return;
    g_a11y = *a11y;
#ifdef HAVE_WPE_WEBKIT
    rebuild_user_content();
    if (g_webview) {
        WebKitSettings *s = webkit_web_view_get_settings(g_webview);
        if (s) {
            webkit_settings_set_minimum_font_size(s, (guint)g_a11y.min_font_size);
            webkit_settings_set_enable_spatial_navigation(s, g_a11y.spatial_nav ? TRUE : FALSE);
        }
    }
#endif
}

void y1_wpe_host_set_callbacks(y1_web_text_input_cb on_text_input,
                               y1_web_visited_cb on_visited)
{
    g_on_text_input = on_text_input;
    g_on_visited = on_visited;
}

#ifdef HAVE_WPE_WEBKIT
static void on_probe_editable_done(GObject *obj, GAsyncResult *res, gpointer ud)
{
    (void)ud;
    GError *err = NULL;
    JSCValue *val = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(obj), res, &err);
    if (err) {
        g_error_free(err);
        return;
    }
    if (val && jsc_value_is_string(val)) {
        char *str = jsc_value_to_string(val);
        if (str && strncmp(str, "EDIT:", 5) == 0 && g_on_text_input)
            g_on_text_input(str + 5);
        g_free(str);
    }
    if (val)
        g_object_unref(val);
}
#endif

void y1_wpe_host_probe_text_input(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (!g_webview || !g_on_text_input)
        return;
    static const char *probe_js =
        "(function(){"
        "var e=document.activeElement;if(!e)return '';"
        "var t=(e.tagName||'').toLowerCase();"
        "if(t==='textarea')return 'EDIT:'+(e.value||'');"
        "if(t==='input'){var ty=(e.type||'text').toLowerCase();"
        "if(['text','search','url','email','password','tel','number'].indexOf(ty)>=0)"
        "return 'EDIT:'+(e.value||'');}"
        "if(e.isContentEditable)return 'EDIT:'+(e.innerText||'');"
        "return '';})()";
    webkit_web_view_evaluate_javascript(g_webview, probe_js, -1, NULL, NULL, NULL,
                                        on_probe_editable_done, NULL);
#endif
}

void y1_wpe_host_commit_text_input(const char *text, bool submit_form)
{
#ifdef HAVE_WPE_WEBKIT
    if (!g_webview || !text)
        return;
    /* JSON-escape text safely into JS string */
    char esc[1024];
    size_t j = 0;
    for (size_t i = 0; text[i] && j + 4 < sizeof(esc); i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '\'' || c == '"') {
            esc[j++] = '\\'; esc[j++] = (char)c;
        } else if (c == '\n') {
            esc[j++] = '\\'; esc[j++] = 'n';
        } else if (c >= 0x20) {
            esc[j++] = (char)c;
        }
    }
    esc[j] = '\0';

    char js[1536];
    snprintf(js, sizeof(js),
        "(function(){"
        "var e=document.activeElement;if(!e)return;"
        "var v='%s';"
        "if('value' in e){e.value=v;}else if(e.isContentEditable){e.innerText=v;}"
        "e.dispatchEvent(new Event('input',{bubbles:true}));"
        "e.dispatchEvent(new Event('change',{bubbles:true}));"
        "%s e.blur();})()",
        esc,
        submit_form ? "if(e.form&&e.tagName.toLowerCase()==='input'){if(e.form.requestSubmit)e.form.requestSubmit();else e.form.submit();}" : "");
    webkit_web_view_evaluate_javascript(g_webview, js, -1, NULL, NULL, NULL, NULL, NULL);
#else
    (void)text; (void)submit_form;
#endif
}

void y1_wpe_host_send_pointer_move(int x, int y, uint32_t buttons_mask)
{
#ifdef HAVE_WPE_WEBKIT
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    if (!backend) return;
    uint32_t mods = 0;
    if (buttons_mask & 1u) mods |= wpe_input_pointer_modifier_button1;
    if (buttons_mask & 2u) mods |= wpe_input_pointer_modifier_button3;
    if (buttons_mask & 4u) mods |= wpe_input_pointer_modifier_button2;
    struct wpe_input_pointer_event ev = {
        .type = wpe_input_pointer_event_type_motion,
        .time = 0,
        .x = x,
        .y = y,
        .button = 0,
        .state = 0,
        .modifiers = mods
    };
    wpe_view_backend_dispatch_pointer_event(backend, &ev);
#else
    (void)x; (void)y; (void)buttons_mask;
#endif
}

void y1_wpe_host_send_pointer_button(int x, int y, uint32_t button, bool pressed, uint32_t buttons_mask)
{
#ifdef HAVE_WPE_WEBKIT
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    if (!backend) return;
    uint32_t mods = 0;
    if (buttons_mask & 1u) mods |= wpe_input_pointer_modifier_button1;
    if (buttons_mask & 2u) mods |= wpe_input_pointer_modifier_button3;
    if (buttons_mask & 4u) mods |= wpe_input_pointer_modifier_button2;
    struct wpe_input_pointer_event ev = {
        .type = wpe_input_pointer_event_type_button,
        .time = 0,
        .x = x,
        .y = y,
        .button = button,
        .state = pressed ? 1u : 0u,
        .modifiers = mods
    };
    wpe_view_backend_dispatch_pointer_event(backend, &ev);
#else
    (void)x; (void)y; (void)button; (void)pressed; (void)buttons_mask;
#endif
}

void y1_wpe_host_send_pointer_wheel(int x, int y, int delta_y)
{
#ifdef HAVE_WPE_WEBKIT
    struct wpe_view_backend *backend = y1_wpe_backend_get_view();
    if (!backend || delta_y == 0) return;
    struct wpe_input_axis_event ev = {
        .type = wpe_input_axis_event_type_motion,
        .time = 0,
        .x = x,
        .y = y,
        .axis = 0, /* vertical axis */
        .value = delta_y * 15,
        .modifiers = 0
    };
    wpe_view_backend_dispatch_axis_event(backend, &ev);
#else
    (void)x; (void)y; (void)delta_y;
#endif
}

#ifdef HAVE_WPE_WEBKIT
static void on_get_page_cookies_done(GObject *obj, GAsyncResult *res, gpointer ud)
{
    (void)ud;
    WebKitCookieManager *cm = WEBKIT_COOKIE_MANAGER(obj);
    GError *err = NULL;
    GList *cookies = webkit_cookie_manager_get_cookies_finish(cm, res, &err);
    if (err) {
        g_error_free(err);
        return;
    }
    for (GList *l = cookies; l != NULL; l = l->next) {
        SoupCookie *c = (SoupCookie *)l->data;
        webkit_cookie_manager_delete_cookie(cm, c, NULL, NULL, NULL);
        soup_cookie_free(c);
    }
    g_list_free(cookies);
}

static void on_fetch_domain_data_done(GObject *obj, GAsyncResult *res, gpointer ud)
{
    char *host = (char *)ud;
    WebKitWebsiteDataManager *wdm = WEBKIT_WEBSITE_DATA_MANAGER(obj);
    GError *err = NULL;
    GList *list = webkit_website_data_manager_fetch_finish(wdm, res, &err);
    if (err) {
        g_error_free(err);
        free(host);
        return;
    }
    GList *matches = NULL;
    for (GList *l = list; l != NULL; l = l->next) {
        WebKitWebsiteData *wd = (WebKitWebsiteData *)l->data;
        const char *dom = webkit_website_data_get_name(wd);
        if (dom && host && (strcmp(dom, host) == 0 || strstr(host, dom) != NULL || strstr(dom, host) != NULL))
            matches = g_list_prepend(matches, wd);
    }
    if (matches) {
        webkit_website_data_manager_remove(
            wdm,
            (WebKitWebsiteDataTypes)(WEBKIT_WEBSITE_DATA_COOKIES |
                                     WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
                                     WEBKIT_WEBSITE_DATA_SESSION_STORAGE),
            matches, NULL, NULL, NULL);
        g_list_free(matches);
    }
    g_list_free_full(list, (GDestroyNotify)webkit_website_data_unref);
    free(host);
}
#endif

void y1_wpe_host_clear_page_cookies(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (!g_net_session || !g_state.url[0]) return;
    WebKitCookieManager *cm = webkit_network_session_get_cookie_manager(g_net_session);
    if (cm)
        webkit_cookie_manager_get_cookies(cm, g_state.url, NULL, on_get_page_cookies_done, NULL);

    /* Extract host for matching domain website data (cookies + storage) */
    const char *p = strstr(g_state.url, "://");
    p = p ? (p + 3) : g_state.url;
    const char *e = p;
    while (*e && *e != '/' && *e != ':' && *e != '?') e++;
    if (e > p) {
        size_t hl = (size_t)(e - p);
        char *host = (char *)malloc(hl + 1);
        if (host) {
            memcpy(host, p, hl);
            host[hl] = '\0';
            WebKitWebsiteDataManager *wdm = webkit_network_session_get_website_data_manager(g_net_session);
            if (wdm) {
                webkit_website_data_manager_fetch(
                    wdm,
                    (WebKitWebsiteDataTypes)(WEBKIT_WEBSITE_DATA_COOKIES |
                                             WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
                                             WEBKIT_WEBSITE_DATA_SESSION_STORAGE),
                    NULL, on_fetch_domain_data_done, host);
            } else {
                free(host);
            }
        }
    }

    if (g_webview) {
        webkit_web_view_evaluate_javascript(
            g_webview,
            "try{document.cookie.split(';').forEach(function(c){var n=c.split('=')[0].trim();"
            "if(n)document.cookie=n+'=;expires=Thu, 01 Jan 1970 00:00:00 GMT;path=/';});"
            "localStorage.clear();sessionStorage.clear();}catch(e){}",
            -1, NULL, NULL, NULL, NULL, NULL);
    }
#endif
}

void y1_wpe_host_clear_cache(void)
{
#ifdef HAVE_WPE_WEBKIT
    if (g_net_session) {
        WebKitWebsiteDataManager *wdm = webkit_network_session_get_website_data_manager(g_net_session);
        if (wdm) {
            webkit_website_data_manager_clear(
                wdm,
                (WebKitWebsiteDataTypes)(WEBKIT_WEBSITE_DATA_MEMORY_CACHE |
                                         WEBKIT_WEBSITE_DATA_DISK_CACHE |
                                         WEBKIT_WEBSITE_DATA_OFFLINE_APPLICATION_CACHE |
                                         WEBKIT_WEBSITE_DATA_DOM_CACHE),
                0, NULL, NULL, NULL);
        }
    }
    rm_dir_contents("/tmp/y1_browser_cache");
    char sd_cache[320];
    snprintf(sd_cache, sizeof(sd_cache), "%s/.applet/browser/webcache", g_sd_root);
    rm_dir_contents(sd_cache);
#endif
}

const struct y1_browser_state *y1_wpe_host_get_state(void)
{
    return &g_state;
}
