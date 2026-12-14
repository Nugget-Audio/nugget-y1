#include "simple_applet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>

#define HTTP_PORT 8080

static const struct sa_host_api *g_host = NULL;
static struct sa_list            g_list;
static pthread_mutex_t g_srv_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_srv_thread;
static volatile bool   g_srv_running = false;
static int             g_srv_fd = -1;
static int             g_uploads = 0;
static int             g_downloads = 0;
static char            g_last_event[96] = "";

static void set_last_event(const char *ev)
{
    pthread_mutex_lock(&g_srv_mtx);
    snprintf(g_last_event, sizeof(g_last_event), "%s", ev ? ev : "");
    pthread_mutex_unlock(&g_srv_mtx);
}

static void get_local_ip(char *out, size_t out_sz)
{
    out[0] = '\0';
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == 0) {
        char fallback[64] = "";
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
            char ip[64] = "";
            inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
            if (strcmp(ip, "127.0.0.1") == 0) continue;
            if (strncmp(ifa->ifa_name, "wlan", 4) == 0) {
                snprintf(out, out_sz, "%s", ip);
                break;
            }
            if (!fallback[0])
                snprintf(fallback, sizeof(fallback), "%s", ip);
        }
        if (!out[0] && fallback[0])
            snprintf(out, out_sz, "%s", fallback);
        freeifaddrs(ifaddr);
    }
    if (!out[0])
        snprintf(out, out_sz, "127.0.0.1");
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

static bool query_param(const char *query, const char *key, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!query || !key) return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *amp = strchr(v, '&');
            size_t vlen = amp ? (size_t)(amp - v) : strlen(v);
            char raw[512];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, v, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_sz);
            return true;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static bool safe_join_sd(const char *rel, char *out, size_t out_sz)
{
    if (!rel) rel = "";
    while (*rel == '/') rel++;
    /* Block path traversal */
    if (strstr(rel, "..") != NULL) return false;
    const char *root = g_host ? g_host->sdcard_root() : "/mnt/sdcard";
    if (rel[0])
        snprintf(out, out_sz, "%s/%s", root, rel);
    else
        snprintf(out, out_sz, "%s", root);
    return true;
}

static void send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) break;
        p += n;
        len -= (size_t)n;
    }
}

static void send_text_resp(int fd, int code, const char *status, const char *ctype, const char *body)
{
    size_t blen = body ? strlen(body) : 0;
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        code, status, ctype, blen);
    send_all(fd, hdr, (size_t)hlen);
    if (blen > 0)
        send_all(fd, body, blen);
}

static void send_json_list(int fd, const char *rel_dir)
{
    char full[512];
    if (!safe_join_sd(rel_dir, full, sizeof(full))) {
        send_text_resp(fd, 400, "Bad Request", "application/json", "{\"error\":\"bad path\"}");
        return;
    }
    DIR *d = opendir(full);
    if (!d) {
        send_text_resp(fd, 404, "Not Found", "application/json", "{\"error\":\"not found\"}");
        return;
    }

    size_t cap = 16384, len = 0;
    char *json = (char *)malloc(cap);
    if (!json) { closedir(d); return; }
    len += (size_t)snprintf(json + len, cap - len, "[");

    bool first = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char fp[768];
        snprintf(fp, sizeof(fp), "%s/%s", full, de->d_name);
        struct stat st;
        if (stat(fp, &st) != 0) continue;

        if (len + 512 >= cap) {
            cap *= 2;
            char *nj = (char *)realloc(json, cap);
            if (!nj) break;
            json = nj;
        }
        /* Escape quotes/backslashes in filename */
        char esc[384];
        size_t ej = 0;
        for (size_t i = 0; de->d_name[i] && ej + 2 < sizeof(esc); i++) {
            char c = de->d_name[i];
            if (c == '"' || c == '\\') esc[ej++] = '\\';
            if ((unsigned char)c >= 0x20) esc[ej++] = c;
        }
        esc[ej] = '\0';

        len += (size_t)snprintf(json + len, cap - len,
            "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lld}",
            first ? "" : ",", esc, S_ISDIR(st.st_mode) ? "true" : "false",
            (long long)st.st_size);
        first = false;
    }
    closedir(d);
    len += (size_t)snprintf(json + len, cap - len, "]");
    send_text_resp(fd, 200, "OK", "application/json; charset=utf-8", json);
    free(json);
}

static const char *k_index_html =
"<!doctype html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Nugget Y1 Wi-Fi Transfer</title>"
"<style>"
"body{font-family:system-ui,-apple-system,sans-serif;max-width:760px;margin:0 auto;padding:16px;background:#f4f7f8;color:#1f2937}"
"h1{font-size:1.35rem;margin:0 0 12px}.bar{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:12px}"
"button,.btn{background:#2563eb;color:#fff;border:0;border-radius:10px;padding:9px 14px;font-weight:600;cursor:pointer}"
"button.sec{background:#e5e7eb;color:#111827}button.del{background:#ef4444;padding:6px 10px;font-size:.85rem}"
".drop{border:2px dashed #93c5fd;border-radius:14px;padding:20px;text-align:center;background:#eff6ff;margin-bottom:14px;cursor:pointer}"
".list{background:#fff;border-radius:14px;overflow:hidden;box-shadow:0 1px 3px rgba(0,0,0,.08)}"
".row{display:flex;align-items:center;justify-content:space-between;padding:11px 14px;border-bottom:1px solid #f1f5f9;gap:10px}"
".row:last-child{border-bottom:0}.name{flex:1;word-break:break-all;cursor:pointer;font-weight:500}"
".meta{color:#64748b;font-size:.85rem;white-space:nowrap}#st{font-size:.9rem;color:#2563eb;min-height:1.2em;margin-bottom:8px}"
"</style></head><body>"
"<h1>Nugget Y1 Wi-Fi Transfer</h1>"
"<div id='st'></div>"
"<div class='bar'>"
"<button class='sec' onclick='goUp()'>Up</button>"
"<button onclick='document.getElementById(\"fi\").click()'>Upload Files</button>"
"<button class='sec' onclick='mkDir()'>New Folder</button>"
"<button class='sec' onclick='load(cur)'>Refresh</button>"
"<input id='fi' type='file' multiple hidden onchange='uploadFiles(this.files)'>"
"</div>"
"<div id='path' style='font-size:.9rem;color:#475569;margin-bottom:8px'>/</div>"
"<div class='drop' id='dz' onclick='document.getElementById(\"fi\").click()'>Drop files here or click to upload to current folder</div>"
"<div class='list' id='list'></div>"
"<script>"
"let cur='';"
"const dz=document.getElementById('dz');"
"dz.ondragover=e=>{e.preventDefault();dz.style.background='#dbeafe'};"
"dz.ondragleave=()=>{dz.style.background='#eff6ff'};"
"dz.ondrop=e=>{e.preventDefault();dz.style.background='#eff6ff';uploadFiles(e.dataTransfer.files)};"
"function fmt(b){if(b<1024)return b+' B';if(b<1048576)return(b/1024).toFixed(1)+' KB';return(b/1048576).toFixed(2)+' MB';}"
"async function load(d){cur=d;document.getElementById('path').textContent='/'+d;"
"const r=await fetch('/api/list?dir='+encodeURIComponent(d));const items=await r.json();"
"items.sort((a,b)=>(b.dir-a.dir)||a.name.localeCompare(b.name));"
"const el=document.getElementById('list');el.innerHTML='';"
"if(!items.length){el.innerHTML='<div class=\"row\"><span class=\"meta\">Empty folder</span></div>';return;}"
"for(const it of items){const p=(cur?cur+'/':'')+it.name;const row=document.createElement('div');row.className='row';"
"const nm=document.createElement('div');nm.className='name';nm.textContent=(it.dir?'[DIR] ':'')+it.name;"
"nm.onclick=()=>it.dir?load(p):window.open('/download?path='+encodeURIComponent(p));"
"const mt=document.createElement('div');mt.className='meta';mt.textContent=it.dir?'Folder':fmt(it.size);"
"const dl=document.createElement('button');dl.className='del';dl.textContent='Delete';"
"dl.onclick=async()=>{if(!confirm('Delete '+it.name+'?'))return;await fetch('/api/delete?path='+encodeURIComponent(p),{method:'POST'});load(cur);};"
"row.append(nm,mt,dl);el.append(row);}}"
"function goUp(){if(!cur)return;const i=cur.lastIndexOf('/');load(i>=0?cur.slice(0,i):'');}"
"async function mkDir(){const n=prompt('Folder name:');if(!n)return;"
"await fetch('/api/mkdir?dir='+encodeURIComponent(cur)+'&name='+encodeURIComponent(n),{method:'POST'});load(cur);}"
"async function uploadFiles(files){const st=document.getElementById('st');"
"for(const f of files){st.textContent='Uploading '+f.name+'...';"
"await fetch('/api/upload?dir='+encodeURIComponent(cur)+'&name='+encodeURIComponent(f.name),{method:'POST',body:f});}"
"st.textContent='Upload complete!';load(cur);}"
"load('');"
"</script></body></html>";

static void handle_client(int cfd)
{
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char hdr[4096];
    size_t hlen = 0;
    char *body_start = NULL;
    while (hlen + 1 < sizeof(hdr)) {
        ssize_t n = recv(cfd, hdr + hlen, sizeof(hdr) - 1 - hlen, 0);
        if (n <= 0) break;
        hlen += (size_t)n;
        hdr[hlen] = '\0';
        body_start = strstr(hdr, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            break;
        }
    }
    if (!body_start) return;

    char method[16] = "", target[1024] = "";
    if (sscanf(hdr, "%15s %1023s", method, target) != 2) return;

    long long content_len = 0;
    const char *cl = strcasestr(hdr, "Content-Length:");
    if (cl) content_len = strtoll(cl + 15, NULL, 10);

    char *q = strchr(target, '?');
    const char *query = "";
    if (q) { *q = '\0'; query = q + 1; }

    if (strcmp(method, "GET") == 0 && strcmp(target, "/") == 0) {
        send_text_resp(cfd, 200, "OK", "text/html; charset=utf-8", k_index_html);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/list") == 0) {
        char dir[512] = "";
        query_param(query, "dir", dir, sizeof(dir));
        send_json_list(cfd, dir);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/download") == 0) {
        char rel[512] = "", full[768];
        query_param(query, "path", rel, sizeof(rel));
        if (!safe_join_sd(rel, full, sizeof(full))) {
            send_text_resp(cfd, 400, "Bad Request", "text/plain", "Bad path");
            return;
        }
        FILE *f = fopen(full, "rb");
        if (!f) {
            send_text_resp(cfd, 404, "Not Found", "text/plain", "Not found");
            return;
        }
        struct stat st;
        fstat(fileno(f), &st);
        const char *bn = strrchr(rel, '/');
        bn = bn ? (bn + 1) : rel;
        char rh[512];
        int rhl = snprintf(rh, sizeof(rh),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Content-Length: %lld\r\n"
            "Connection: close\r\n\r\n",
            bn, (long long)st.st_size);
        send_all(cfd, rh, (size_t)rhl);
        uint8_t buf[16384];
        size_t nr;
        while ((nr = fread(buf, 1, sizeof(buf), f)) > 0)
            send_all(cfd, buf, nr);
        fclose(f);
        pthread_mutex_lock(&g_srv_mtx);
        g_downloads++;
        snprintf(g_last_event, sizeof(g_last_event), "DL: %s", bn);
        pthread_mutex_unlock(&g_srv_mtx);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/upload") == 0) {
        char dir[512] = "", name[256] = "", rel[768], full[1024];
        query_param(query, "dir", dir, sizeof(dir));
        query_param(query, "name", name, sizeof(name));
        if (!name[0] || strchr(name, '/') || strstr(name, "..")) {
            send_text_resp(cfd, 400, "Bad Request", "text/plain", "Bad name");
            return;
        }
        if (dir[0]) snprintf(rel, sizeof(rel), "%s/%s", dir, name);
        else snprintf(rel, sizeof(rel), "%s", name);
        if (!safe_join_sd(rel, full, sizeof(full))) {
            send_text_resp(cfd, 400, "Bad Request", "text/plain", "Bad path");
            return;
        }
        FILE *f = fopen(full, "wb");
        if (!f) {
            send_text_resp(cfd, 500, "Error", "text/plain", "Cannot create file");
            return;
        }
        size_t already = hlen - (size_t)(body_start - hdr);
        long long rem = content_len;
        if (already > 0 && rem > 0) {
            size_t w = ((long long)already > rem) ? (size_t)rem : already;
            fwrite(body_start, 1, w, f);
            rem -= (long long)w;
        }
        uint8_t buf[16384];
        while (rem > 0) {
            size_t want = (rem > (long long)sizeof(buf)) ? sizeof(buf) : (size_t)rem;
            ssize_t n = recv(cfd, buf, want, 0);
            if (n <= 0) break;
            fwrite(buf, 1, (size_t)n, f);
            rem -= n;
        }
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        pthread_mutex_lock(&g_srv_mtx);
        g_uploads++;
        snprintf(g_last_event, sizeof(g_last_event), "UL: %s", name);
        pthread_mutex_unlock(&g_srv_mtx);
        send_text_resp(cfd, 200, "OK", "application/json", "{\"ok\":true}");
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/mkdir") == 0) {
        char dir[512] = "", name[256] = "", rel[768], full[1024];
        query_param(query, "dir", dir, sizeof(dir));
        query_param(query, "name", name, sizeof(name));
        if (!name[0] || strchr(name, '/') || strstr(name, "..")) {
            send_text_resp(cfd, 400, "Bad Request", "text/plain", "Bad name");
            return;
        }
        if (dir[0]) snprintf(rel, sizeof(rel), "%s/%s", dir, name);
        else snprintf(rel, sizeof(rel), "%s", name);
        if (safe_join_sd(rel, full, sizeof(full)) && mkdir(full, 0775) == 0) {
            set_last_event(name);
            send_text_resp(cfd, 200, "OK", "application/json", "{\"ok\":true}");
        } else {
            send_text_resp(cfd, 500, "Error", "text/plain", "mkdir failed");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/delete") == 0) {
        char rel[512] = "", full[768];
        query_param(query, "path", rel, sizeof(rel));
        if (rel[0] && safe_join_sd(rel, full, sizeof(full))) {
            struct stat st;
            if (stat(full, &st) == 0) {
                int rc = S_ISDIR(st.st_mode) ? rmdir(full) : unlink(full);
                if (rc == 0) {
                    send_text_resp(cfd, 200, "OK", "application/json", "{\"ok\":true}");
                    return;
                }
            }
        }
        send_text_resp(cfd, 500, "Error", "text/plain", "delete failed");
    } else {
        send_text_resp(cfd, 404, "Not Found", "text/plain", "Not found");
    }
}

static void *http_server_thread(void *arg)
{
    (void)arg;
    while (g_srv_running && g_srv_fd >= 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_srv_fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        int r = select(g_srv_fd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(g_srv_fd, &rfds)) {
            int cfd = accept(g_srv_fd, NULL, NULL);
            if (cfd >= 0) {
                handle_client(cfd);
                close(cfd);
            }
        }
    }
    return NULL;
}

static bool start_server(void)
{
    if (g_srv_running) return true;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(HTTP_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return false;
    }
    g_srv_fd = fd;
    g_srv_running = true;
    if (pthread_create(&g_srv_thread, NULL, http_server_thread, NULL) != 0) {
        g_srv_running = false;
        close(g_srv_fd);
        g_srv_fd = -1;
        return false;
    }
    return true;
}

static void stop_server(void)
{
    if (!g_srv_running) return;
    g_srv_running = false;
    if (g_srv_fd >= 0) {
        shutdown(g_srv_fd, SHUT_RDWR);
        close(g_srv_fd);
        g_srv_fd = -1;
    }
    pthread_join(g_srv_thread, NULL);
}

static bool wt_on_open(void)
{
    signal(SIGPIPE, SIG_IGN);
    g_host->set_header("Wi-Fi Transfer", "Wi-Fi 파일 전송", "wifi");
    memset(&g_list, 0, sizeof(g_list));
    if (start_server())
        g_host->toast(SA_TR(g_host, "Server started on port 8080", "8080 포트에서 서버 시작됨"), 1400);
    else
        g_host->toast(SA_TR(g_host, "Failed to start server", "서버 시작 실패"), 1600);
    return true;
}

static void wt_on_close(void)
{
    stop_server();
}

static void wt_on_render(int ox)
{
    char ip[64], url[96], stats[64], last_ev[96];
    get_local_ip(ip, sizeof(ip));
    snprintf(url, sizeof(url), "http://%s:%d", ip, HTTP_PORT);

    pthread_mutex_lock(&g_srv_mtx);
    snprintf(stats, sizeof(stats), "%d UL / %d DL", g_uploads, g_downloads);
    snprintf(last_ev, sizeof(last_ev), "%s", g_last_event);
    pthread_mutex_unlock(&g_srv_mtx);

    struct sa_row rows[4] = {
        {
            .title = SA_TR(g_host, "HTTP Server", "HTTP 서버"),
            .subtitle = g_srv_running ? url : SA_TR(g_host, "Stopped", "중지됨"),
            .icon = "wifi",
            .type = SA_ROW_TOGGLE,
            .toggle_on = g_srv_running
        },
        {
            .title = SA_TR(g_host, "Web Address", "웹 주소"),
            .subtitle = SA_TR(g_host, "Open in phone or PC browser", "스마트폰 또는 PC 브라우저에서 열기"),
            .icon = "globe",
            .type = SA_ROW_INFO,
            .value = url
        },
        {
            .title = SA_TR(g_host, "Transfers", "전송 현황"),
            .subtitle = last_ev[0] ? last_ev : SA_TR(g_host, "Waiting for connection...", "연결 대기 중..."),
            .icon = "upload",
            .type = SA_ROW_INFO,
            .value = stats
        },
        {
            .title = SA_TR(g_host, "Close Applet", "애플릿 종료"),
            .subtitle = NULL,
            .icon = "arrow-left",
            .type = SA_ROW_ACTION
        }
    };

    g_host->list_draw(&g_list, rows, 4, ox);
}

static void wt_on_button(uint32_t btn)
{
    if (g_host->list_scroll(&g_list, btn, 4))
        return;
    if (btn == SA_BTN_MENU) {
        g_host->request_close();
    } else if (btn == SA_BTN_SELECT) {
        if (g_list.sel == 0) {
            if (g_srv_running) {
                stop_server();
                g_host->toast(SA_TR(g_host, "Server stopped", "서버 중지됨"), 1200);
            } else {
                if (start_server())
                    g_host->toast(SA_TR(g_host, "Server started", "서버 시작됨"), 1200);
                else
                    g_host->toast(SA_TR(g_host, "Failed to start server", "서버 시작 실패"), 1400);
            }
        } else if (g_list.sel == 3) {
            g_host->request_close();
        }
    }
}

static const struct sa_applet_desc g_desc = {
    .api_version = SA_API_VERSION,
    .on_open     = wt_on_open,
    .on_close    = wt_on_close,
    .on_render   = wt_on_render,
    .on_button   = wt_on_button,
};

const struct sa_applet_desc *y1_applet_register(const struct sa_host_api *host)
{
    g_host = host;
    return &g_desc;
}
