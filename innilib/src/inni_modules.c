#define _GNU_SOURCE
#include "innilib.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

static char g_app_id[48] = "";
static int  g_tx_fd = -1;
static int  g_rx_fd = -1;
static char g_rx_path[128] = "";
static struct sockaddr_un g_daemon_addr;
static bool g_daemon_addr_init = false;

static void get_sock_dir(char *out, size_t sz)
{
    const char *emu = getenv("INNI_EMU_DIR");
    if (emu && emu[0])
        snprintf(out, sz, "%s", emu);
    else
        snprintf(out, sz, "/tmp");
}

static void init_daemon_addr(void)
{
    if (g_daemon_addr_init) return;
    char dir[96];
    get_sock_dir(dir, sizeof(dir));
    memset(&g_daemon_addr, 0, sizeof(g_daemon_addr));
    g_daemon_addr.sun_family = AF_UNIX;
    snprintf(g_daemon_addr.sun_path, sizeof(g_daemon_addr.sun_path),
             "%s/%s", dir, INNI_MOD_EVENT_SOCK_NAME);
    g_daemon_addr_init = true;
}

static void ensure_tx_fd(void)
{
    init_daemon_addr();
    if (g_tx_fd >= 0) return;
    g_tx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
}

static size_t json_escape(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return 0;
    if (!src) { dst[0] = '\0'; return 0; }
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (o + 2 >= dst_sz) break;
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            if (o + 2 >= dst_sz) break;
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            if (o + 2 >= dst_sz) break;
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            if (o + 2 >= dst_sz) break;
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c >= 0x20) {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
    return o;
}

void inni_mod_publish_raw(const char *json_payload)
{
    if (!json_payload || !json_payload[0]) return;
    ensure_tx_fd();
    if (g_tx_fd < 0) return;
    size_t len = strlen(json_payload);
    if (len > 4096) len = 4096;
    (void)sendto(g_tx_fd, json_payload, len, MSG_DONTWAIT,
                 (struct sockaddr *)&g_daemon_addr, sizeof(g_daemon_addr));
}

void inni_mod_init(const char *app_id)
{
    if (!app_id || !app_id[0]) return;
    snprintf(g_app_id, sizeof(g_app_id), "%s", app_id);
    ensure_tx_fd();

    if (g_rx_fd >= 0) {
        close(g_rx_fd);
        g_rx_fd = -1;
    }
    char dir[96];
    get_sock_dir(dir, sizeof(dir));
    snprintf(g_rx_path, sizeof(g_rx_path), "%s/nugget_app_%s.sock", dir, g_app_id);
    unlink(g_rx_path);

    g_rx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_rx_fd >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_rx_path);
        if (bind(g_rx_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            chmod(g_rx_path, 0666);
        } else {
            close(g_rx_fd);
            g_rx_fd = -1;
        }
    }

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"app.start\",\"app\":\"%s\",\"pid\":%d,\"ts\":%ld}",
             g_app_id, (int)getpid(), (long)time(NULL));
    inni_mod_publish_raw(buf);
}

void inni_mod_shutdown(void)
{
    if (g_app_id[0]) {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "{\"event\":\"app.stop\",\"app\":\"%s\",\"pid\":%d,\"ts\":%ld}",
                 g_app_id, (int)getpid(), (long)time(NULL));
        inni_mod_publish_raw(buf);
    }
    if (g_rx_fd >= 0) {
        close(g_rx_fd);
        g_rx_fd = -1;
    }
    if (g_rx_path[0]) {
        unlink(g_rx_path);
        g_rx_path[0] = '\0';
    }
    if (g_tx_fd >= 0) {
        close(g_tx_fd);
        g_tx_fd = -1;
    }
    g_app_id[0] = '\0';
}

void inni_mod_ensure_daemon(void)
{
    init_daemon_addr();
    /* Check if daemon socket already responds */
    if (access(g_daemon_addr.sun_path, F_OK) == 0) {
        int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (probe >= 0) {
            const char *ping = "{\"event\":\"mod.ping\"}";
            ssize_t r = sendto(probe, ping, strlen(ping), MSG_DONTWAIT,
                               (struct sockaddr *)&g_daemon_addr, sizeof(g_daemon_addr));
            close(probe);
            if (r > 0) return; /* Daemon is alive */
        }
    }

    const char *emu_sd = getenv("INNI_EMU_SDCARD");
    char emu_bin[320] = "";
    if (emu_sd && emu_sd[0])
        snprintf(emu_bin, sizeof(emu_bin), "%s/.system/nugget-modd", emu_sd);

    const char *paths[] = {
        emu_bin[0] ? emu_bin : NULL,
        "/mnt/sdcard/.system/nugget-modd",
        "/.system/nugget-modd",
        "/usr/bin/nugget-modd",
        NULL
    };
    const char *exe = NULL;
    for (int i = 0; i < 4; i++) {
        if (paths[i] && access(paths[i], X_OK) == 0) {
            exe = paths[i];
            break;
        }
    }
    if (!exe) return;

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        pid_t pid2 = fork();
        if (pid2 == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0);
                dup2(dn, 1);
                dup2(dn, 2);
                if (dn > 2) close(dn);
            }
            char *const argv[] = { (char *)exe, NULL };
            execv(exe, argv);
            _exit(127);
        }
        _exit(0);
    }
}

void inni_mod_publish_track(const char *event_name, const struct inni_mod_track *tr)
{
    if (!event_name || !tr) return;
    char et[320], ea[256], eal[256], eaa[256], ep[512];
    json_escape(tr->title, et, sizeof(et));
    json_escape(tr->artist, ea, sizeof(ea));
    json_escape(tr->album, eal, sizeof(eal));
    json_escape(tr->album_artist, eaa, sizeof(eaa));
    json_escape(tr->path, ep, sizeof(ep));

    char buf[2048];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"%s\",\"app\":\"%s\",\"ts\":%ld,"
             "\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\","
             "\"album_artist\":\"%s\",\"path\":\"%s\","
             "\"duration_ms\":%u,\"position_ms\":%u,\"track_num\":%u,"
             "\"playing\":%s,\"explicit\":%s}",
             event_name, g_app_id[0] ? g_app_id : "unknown", (long)time(NULL),
             et, ea, eal, eaa, ep,
             tr->duration_ms, tr->position_ms, tr->track_num,
             tr->playing ? "true" : "false",
             tr->explicit_flag ? "true" : "false");
    inni_mod_publish_raw(buf);
}

void inni_mod_publish_kv(const char *event_name, const char *key, const char *val)
{
    if (!event_name || !key) return;
    char ek[96], ev[512];
    json_escape(key, ek, sizeof(ek));
    json_escape(val ? val : "", ev, sizeof(ev));
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"%s\",\"app\":\"%s\",\"ts\":%ld,\"%s\":\"%s\"}",
             event_name, g_app_id[0] ? g_app_id : "unknown", (long)time(NULL), ek, ev);
    inni_mod_publish_raw(buf);
}

void inni_mod_publish_int(const char *event_name, const char *key, int val)
{
    if (!event_name || !key) return;
    char ek[96];
    json_escape(key, ek, sizeof(ek));
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"%s\",\"app\":\"%s\",\"ts\":%ld,\"%s\":%d}",
             event_name, g_app_id[0] ? g_app_id : "unknown", (long)time(NULL), ek, val);
    inni_mod_publish_raw(buf);
}

void inni_mod_send_control(const char *event_name, const char *module_id, const char *action_name)
{
    if (!event_name) return;
    char em[96], ea[96];
    json_escape(module_id ? module_id : "", em, sizeof(em));
    json_escape(action_name ? action_name : "", ea, sizeof(ea));
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"%s\",\"app\":\"configapp\",\"ts\":%ld,\"module\":\"%s\",\"action\":\"%s\"}",
             event_name, (long)time(NULL), em, ea);
    inni_mod_publish_raw(buf);
}

/* Tiny JSON string/int field extractor for incoming commands */
static bool extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[o++] = '\n';
            else if (*p == 't') out[o++] = '\t';
            else out[o++] = *p;
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return true;
}

static bool extract_json_int(const char *json, const char *key, int *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if ((*p >= '0' && *p <= '9') || *p == '-') {
        *out = atoi(p);
        return true;
    }
    return false;
}

bool inni_mod_poll_cmd(struct inni_mod_cmd *out_cmd)
{
    if (!out_cmd || g_rx_fd < 0) return false;
    char buf[1024];
    ssize_t n = recv(g_rx_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
    if (n <= 0) return false;
    buf[n] = '\0';

    memset(out_cmd, 0, sizeof(*out_cmd));
    if (!extract_json_str(buf, "cmd", out_cmd->cmd, sizeof(out_cmd->cmd)))
        return false;
    extract_json_str(buf, "arg", out_cmd->arg, sizeof(out_cmd->arg));
    extract_json_str(buf, "from", out_cmd->from, sizeof(out_cmd->from));
    extract_json_int(buf, "ival", &out_cmd->ival);
    return true;
}

bool inni_mod_is_screen_taken(void)
{
    char p[192], ack[192];
    const char *dir = getenv("INNI_EMU_DIR");
    const char *base = (dir && dir[0]) ? dir : "/tmp";
    snprintf(p, sizeof(p), "%s/nugget_takeover.lock", base);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    int pid = 0;
    bool ok = (fscanf(f, "%d", &pid) == 1 && pid > 1);
    fclose(f);
    if (!ok || kill((pid_t)pid, 0) != 0) {
        /* Stale lock from a dead/killed daemon — auto-recover immediately */
        unlink(p);
        snprintf(ack, sizeof(ack), "%s/nugget_takeover.ack", base);
        unlink(ack);
        return false;
    }
    return true;
}

void inni_mod_ack_takeover(void)
{
    char p[192];
    const char *dir = getenv("INNI_EMU_DIR");
    snprintf(p, sizeof(p), "%s/nugget_takeover.ack", (dir && dir[0]) ? dir : "/tmp");
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "%s\n", g_app_id[0] ? g_app_id : "app");
        fclose(f);
    }
}
