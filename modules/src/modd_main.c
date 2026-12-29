#define _GNU_SOURCE
#include "modd.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>

#define MAX_MODULES 32
#define MAX_MOD_AUTOS 8

struct mod_auto_rule {
    char action[48];
    char trigger[48]; /* "off", "time:07:00", "event:wifi.connected", "event:bt.connected", "event:charging.change", "event:app.start", "battery_low" */
    int  last_fired_key;
};

struct mod_instance {
    char       id[64]; /* First field: used as lightuserdata key in modd_takeover */
    bool       active;
    bool       enabled;
    char       name[64];
    char       dir[320];
    char       entry[128];
    char       targets[256]; /* comma-separated app ids or "*" */
    int        tick_sec;
    time_t     last_tick;
    struct mod_auto_rule autos[MAX_MOD_AUTOS];
    int        num_autos;
    lua_State *L;
};

static volatile bool g_running = true;
static struct mod_instance g_mods[MAX_MODULES];
static int  g_mod_count = 0;
static char g_sdcard_root[256] = "/mnt/sdcard";
static char g_sock_dir[128]    = "/tmp";
static char g_active_app[64]   = "";
static int  g_sock_fd = -1;
static bool g_last_wifi = false;
static int  g_last_batt = -1;
static bool g_last_chg  = false;
static off_t g_rb_scrob_off = 0;

static struct {
    bool playing;
    char title[160];
    char artist[128];
    char album[128];
    char path[256];
    int  volume;
    int  brightness;
    bool sleeping;
    bool bt_connected;
    bool jack_inserted;
    char url[256];
} g_live = { false, "", "", "", "", -1, -1, false, false, false, "" };

static bool modd_is_charging(void)
{
    const char *paths[] = {
        "/sys/class/power_supply/battery/status",
        "/sys/class/power_supply/usb/online",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char buf[32] = "";
        if (fgets(buf, sizeof(buf), f)) {
            fclose(f);
            if (strncasecmp(buf, "Charging", 8) == 0 || buf[0] == '1')
                return true;
            return false;
        }
        fclose(f);
    }
    return false;
}

static void on_sig(int s) { (void)s; g_running = false; }

const char *modd_get_sdcard_root(void) { return g_sdcard_root; }
const char *modd_get_sock_dir(void)    { return g_sock_dir; }
const char *modd_get_active_app(void)  { return g_active_app; }

static void trim_line(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

bool modd_is_wifi_connected(char *ssid_out, size_t ssid_sz)
{
    if (ssid_out && ssid_sz > 0) ssid_out[0] = '\0';
    if (getenv("Y1_EMU_DIR")) {
        if (ssid_out && ssid_sz > 0) snprintf(ssid_out, ssid_sz, "QEMU-WiFi");
        return true;
    }
    /* Check /sys/class/net/wlan0/operstate and /proc/net/route */
    FILE *f = fopen("/sys/class/net/wlan0/operstate", "r");
    if (!f) return false;
    char st[32] = "";
    if (fgets(st, sizeof(st), f)) trim_line(st);
    fclose(f);
    if (strcmp(st, "up") != 0) return false;

    /* Verify an IP/route exists on wlan0 */
    FILE *rf = fopen("/proc/net/route", "r");
    bool has_route = false;
    if (rf) {
        char line[256];
        while (fgets(line, sizeof(line), rf)) {
            if (strncmp(line, "wlan0\t", 6) == 0) { has_route = true; break; }
        }
        fclose(rf);
    }
    if (has_route && ssid_out && ssid_sz > 0)
        snprintf(ssid_out, ssid_sz, "Wi-Fi");
    return has_route;
}

int modd_get_battery_pct(void)
{
    char p[256];
    const char *emu = getenv("Y1_EMU_DIR");
    if (emu && emu[0])
        snprintf(p, sizeof(p), "%s/bat_cap", emu);
    else
        snprintf(p, sizeof(p), "/sys/class/power_supply/battery/capacity");
    FILE *f = fopen(p, "r");
    if (!f) return 100;
    int pct = 100;
    if (fscanf(f, "%d", &pct) != 1) pct = 100;
    fclose(f);
    return pct;
}

static void mod_append_log(struct mod_instance *m, const char *msg)
{
    if (!m || !msg) return;
    char p[384];
    snprintf(p, sizeof(p), "%s/module.log", m->dir);

    /* Cap log at 32 KB by truncating if oversized */
    struct stat st;
    if (stat(p, &st) == 0 && st.st_size > 32768) {
        FILE *tf = fopen(p, "w");
        if (tf) fclose(tf);
    }
    FILE *f = fopen(p, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    fprintf(f, "[%02d:%02d:%02d] %s\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msg);
    fclose(f);
}

static void mod_write_status(struct mod_instance *m, const char *status)
{
    if (!m) return;
    char p[384];
    snprintf(p, sizeof(p), "%s/status.txt", m->dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%s\n", status ? status : "");
    fclose(f);
}

static bool mod_read_config_val(const struct mod_instance *m, const char *key,
                                char *out, size_t out_sz)
{
    if (!m || !key || !out || out_sz == 0) return false;
    out[0] = '\0';
    char p[384];
    snprintf(p, sizeof(p), "%s/config.ini", m->dir);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    size_t klen = strlen(key);
    char line[512];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        trim_line(line);
        if (line[0] == '#' || line[0] == '\0') continue;
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, out_sz, "%s", line + klen + 1);
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

static void mod_write_config_val(const struct mod_instance *m, const char *key, const char *val)
{
    if (!m || !key) return;
    char p[384], tmp[400];
    snprintf(p, sizeof(p), "%s/config.ini", m->dir);
    snprintf(tmp, sizeof(tmp), "%s/config.ini.tmp", m->dir);

    FILE *in = fopen(p, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) { if (in) fclose(in); return; }

    size_t klen = strlen(key);
    bool replaced = false;
    if (in) {
        char line[512];
        while (fgets(line, sizeof(line), in)) {
            char copy[512];
            snprintf(copy, sizeof(copy), "%s", line);
            trim_line(copy);
            if (strncmp(copy, key, klen) == 0 && copy[klen] == '=') {
                fprintf(out, "%s=%s\n", key, val ? val : "");
                replaced = true;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    if (!replaced)
        fprintf(out, "%s=%s\n", key, val ? val : "");
    fclose(out);
    rename(tmp, p);
}

/* =========================================================================
 * Send Command from Module -> Running Software App
 * ========================================================================= */
bool modd_send_app_cmd(const char *app_id, const char *from_mod,
                       const char *cmd, const char *arg, int ival)
{
    const char *target = (app_id && app_id[0]) ? app_id : g_active_app;
    if (!target || !target[0] || !cmd || !cmd[0]) return false;

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path),
             "%s/nugget_app_%s.sock", g_sock_dir, target);

    char earg[512] = "";
    if (arg) {
        size_t o = 0;
        for (size_t i = 0; arg[i] && o + 2 < sizeof(earg); i++) {
            if (arg[i] == '"' || arg[i] == '\\') earg[o++] = '\\';
            earg[o++] = arg[i];
        }
        earg[o] = '\0';
    }

    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"cmd\":\"%s\",\"arg\":\"%s\",\"ival\":%d,\"from\":\"%s\"}",
             cmd, earg, ival, from_mod ? from_mod : "");

    ssize_t r = sendto(fd, buf, strlen(buf), MSG_DONTWAIT,
                       (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    return r > 0;
}

/* =========================================================================
 * Lua 5.4 `nugget.*` Native Host API
 * ========================================================================= */
static struct mod_instance *get_lua_mod(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "nugget_mod_ptr");
    struct mod_instance *m = (struct mod_instance *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    return m;
}

static int l_log(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *msg = luaL_checkstring(L, 1);
    mod_append_log(m, msg);
    return 0;
}

static int l_set_status(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *st = luaL_optstring(L, 1, "");
    mod_write_status(m, st);
    return 0;
}

static int l_get_config(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *key = luaL_checkstring(L, 1);
    const char *def = luaL_optstring(L, 2, "");
    char val[512];
    if (mod_read_config_val(m, key, val, sizeof(val)))
        lua_pushstring(L, val);
    else
        lua_pushstring(L, def);
    return 1;
}

static int l_set_config(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *key = luaL_checkstring(L, 1);
    const char *val = luaL_optstring(L, 2, "");
    mod_write_config_val(m, key, val);
    return 0;
}

static bool resolve_mod_path(const struct mod_instance *m, const char *rel,
                             char *out, size_t out_sz, bool allow_abs)
{
    if (!m || !rel || !rel[0]) return false;
    if (strstr(rel, "..")) return false;
    if (rel[0] == '/') {
        if (!allow_abs) return false;
        snprintf(out, out_sz, "%s", rel);
        return true;
    }
    snprintf(out, out_sz, "%s/%s", m->dir, rel);
    return true;
}

static int l_read_file(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *rel = luaL_checkstring(L, 1);
    char p[512];
    if (!resolve_mod_path(m, rel, p, sizeof(p), true)) { lua_pushnil(L); return 1; }
    FILE *f = fopen(p, "rb");
    if (!f) { lua_pushnil(L); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 2 * 1024 * 1024) { fclose(f); lua_pushnil(L); return 1; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); lua_pushnil(L); return 1; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    lua_pushlstring(L, buf, n);
    free(buf);
    return 1;
}

static int l_write_file(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *rel = luaL_checkstring(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    char p[512];
    if (!resolve_mod_path(m, rel, p, sizeof(p), false)) { lua_pushboolean(L, 0); return 1; }
    FILE *f = fopen(p, "wb");
    if (!f) { lua_pushboolean(L, 0); return 1; }
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    lua_pushboolean(L, w == len);
    return 1;
}

static int l_append_file(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *rel = luaL_checkstring(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    char p[512];
    if (!resolve_mod_path(m, rel, p, sizeof(p), false)) { lua_pushboolean(L, 0); return 1; }
    FILE *f = fopen(p, "ab");
    if (!f) { lua_pushboolean(L, 0); return 1; }
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    lua_pushboolean(L, w == len);
    return 1;
}

static void build_hdrs_from_lua(lua_State *L, int idx, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!lua_istable(L, idx)) return;
    size_t pos = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING) {
            const char *k = lua_tostring(L, -2);
            const char *v = lua_tostring(L, -1);
            pos += (size_t)snprintf(out + pos, out_sz - pos, "%s: %s\r\n", k, v);
        }
        lua_pop(L, 1);
    }
}

static int l_http_get(lua_State *L)
{
    const char *url = luaL_checkstring(L, 1);
    char hdrs[2048] = "";
    if (lua_gettop(L) >= 2 && lua_istable(L, 2))
        build_hdrs_from_lua(L, 2, hdrs, sizeof(hdrs));

    int status = 0;
    char *body = NULL;
    size_t blen = 0;
    if (!modd_http_request("GET", url, hdrs, NULL, 0, &status, &body, &blen)) {
        lua_pushinteger(L, 0);
        lua_pushnil(L);
        return 2;
    }
    lua_pushinteger(L, status);
    lua_pushlstring(L, body ? body : "", blen);
    free(body);
    return 2;
}

static int l_http_post(lua_State *L)
{
    const char *url = luaL_checkstring(L, 1);
    size_t plen = 0;
    const char *payload = luaL_optlstring(L, 2, "", &plen);
    char hdrs[2048] = "";
    if (lua_gettop(L) >= 3 && lua_istable(L, 3))
        build_hdrs_from_lua(L, 3, hdrs, sizeof(hdrs));
    if (!strcasestr(hdrs, "Content-Type:")) {
        size_t hl = strlen(hdrs);
        snprintf(hdrs + hl, sizeof(hdrs) - hl, "Content-Type: application/x-www-form-urlencoded\r\n");
    }

    int status = 0;
    char *body = NULL;
    size_t blen = 0;
    if (!modd_http_request("POST", url, hdrs, payload, plen, &status, &body, &blen)) {
        lua_pushinteger(L, 0);
        lua_pushnil(L);
        return 2;
    }
    lua_pushinteger(L, status);
    lua_pushlstring(L, body ? body : "", blen);
    free(body);
    return 2;
}

static int l_hash_common(lua_State *L, const EVP_MD *md)
{
    size_t len = 0;
    const char *s = luaL_checklstring(L, 1, &len);
    unsigned char dig[EVP_MAX_MD_SIZE];
    unsigned int dlen = 0;
    EVP_Digest(s, len, dig, &dlen, md, NULL);
    char hex[EVP_MAX_MD_SIZE * 2 + 1];
    for (unsigned int i = 0; i < dlen; i++)
        snprintf(hex + i * 2, 3, "%02x", dig[i]);
    hex[dlen * 2] = '\0';
    lua_pushstring(L, hex);
    return 1;
}

static int l_md5(lua_State *L)    { return l_hash_common(L, EVP_md5()); }
static int l_sha1(lua_State *L)   { return l_hash_common(L, EVP_sha1()); }
static int l_sha256(lua_State *L) { return l_hash_common(L, EVP_sha256()); }

static int l_url_encode(lua_State *L)
{
    size_t len = 0;
    const unsigned char *s = (const unsigned char *)luaL_checklstring(L, 1, &len);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = s[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            luaL_addchar(&b, (char)c);
        } else {
            char enc[4];
            snprintf(enc, sizeof(enc), "%%%02X", c);
            luaL_addstring(&b, enc);
        }
    }
    luaL_pushresult(&b);
    return 1;
}

static int l_send_cmd(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *app  = luaL_optstring(L, 1, "");
    const char *cmd  = luaL_checkstring(L, 2);
    const char *arg  = luaL_optstring(L, 3, "");
    int         ival = (int)luaL_optinteger(L, 4, 0);
    lua_pushboolean(L, modd_send_app_cmd(app, m ? m->id : "", cmd, arg, ival));
    return 1;
}

static int l_toast(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *msg = luaL_checkstring(L, 1);
    lua_pushboolean(L, modd_send_app_cmd(g_active_app, m ? m->id : "", "toast", msg, 2200));
    return 1;
}

static int l_wifi_connected(lua_State *L)
{
    lua_pushboolean(L, modd_is_wifi_connected(NULL, 0));
    return 1;
}

static int l_wifi_ssid(lua_State *L)
{
    char ssid[64] = "";
    modd_is_wifi_connected(ssid, sizeof(ssid));
    lua_pushstring(L, ssid);
    return 1;
}

static int l_battery_pct(lua_State *L)
{
    lua_pushinteger(L, modd_get_battery_pct());
    return 1;
}

static int l_active_app(lua_State *L)
{
    lua_pushstring(L, g_active_app);
    return 1;
}

static int l_time(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)time(NULL));
    return 1;
}

static int l_sdcard_dir(lua_State *L)
{
    lua_pushstring(L, g_sdcard_root);
    return 1;
}

static int l_is_charging(lua_State *L)
{
    lua_pushboolean(L, modd_is_charging());
    return 1;
}

static int l_get_time_parts(lua_State *L)
{
    time_t now = time(NULL);
    struct tm tm_buf;
    struct tm *t = localtime_r(&now, &tm_buf);
    lua_newtable(L);
    if (t) {
        lua_pushinteger(L, t->tm_year + 1900); lua_setfield(L, -2, "year");
        lua_pushinteger(L, t->tm_mon + 1);     lua_setfield(L, -2, "month");
        lua_pushinteger(L, t->tm_mday);        lua_setfield(L, -2, "day");
        lua_pushinteger(L, t->tm_hour);        lua_setfield(L, -2, "hour");
        lua_pushinteger(L, t->tm_min);         lua_setfield(L, -2, "min");
        lua_pushinteger(L, t->tm_sec);         lua_setfield(L, -2, "sec");
        lua_pushinteger(L, t->tm_wday);        lua_setfield(L, -2, "wday");
    }
    return 1;
}

static int l_get_state(lua_State *L)
{
    char ssid[64] = "";
    bool wifi = modd_is_wifi_connected(ssid, sizeof(ssid));
    lua_newtable(L);
    lua_pushstring(L, g_active_app);         lua_setfield(L, -2, "app");
    lua_pushboolean(L, g_live.playing);      lua_setfield(L, -2, "playing");
    lua_pushstring(L, g_live.title);         lua_setfield(L, -2, "title");
    lua_pushstring(L, g_live.artist);        lua_setfield(L, -2, "artist");
    lua_pushstring(L, g_live.album);         lua_setfield(L, -2, "album");
    lua_pushstring(L, g_live.path);          lua_setfield(L, -2, "path");
    lua_pushinteger(L, g_live.volume);       lua_setfield(L, -2, "volume");
    lua_pushinteger(L, g_live.brightness);   lua_setfield(L, -2, "brightness");
    lua_pushboolean(L, g_live.sleeping);     lua_setfield(L, -2, "sleeping");
    lua_pushboolean(L, g_live.bt_connected); lua_setfield(L, -2, "bt_connected");
    lua_pushboolean(L, g_live.jack_inserted);lua_setfield(L, -2, "jack_inserted");
    lua_pushstring(L, g_live.url);           lua_setfield(L, -2, "url");
    lua_pushboolean(L, wifi);                lua_setfield(L, -2, "wifi_connected");
    lua_pushstring(L, ssid);                 lua_setfield(L, -2, "wifi_ssid");
    lua_pushinteger(L, modd_get_battery_pct()); lua_setfield(L, -2, "battery");
    lua_pushboolean(L, modd_is_charging());  lua_setfield(L, -2, "charging");
    return 1;
}

static int l_set_brightness(lua_State *L)
{
    int pct = (int)luaL_checkinteger(L, 1);
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    int raw = (pct * 255) / 100;
    const char *dirs[] = {
        "/sys/class/backlight/y1-backlight",
        "/sys/class/backlight/y2-backlight",
        "/sys/class/backlight/backlight",
        "/sys/class/leds/lcd-backlight",
        "/sys/class/backlight/lcd-backlight",
        NULL
    };
    bool ok = false;
    for (int i = 0; dirs[i]; i++) {
        char bpath[128], mpath[128];
        snprintf(bpath, sizeof(bpath), "%s/brightness", dirs[i]);
        snprintf(mpath, sizeof(mpath), "%s/max_brightness", dirs[i]);
        int max_hw = 255;
        FILE *mf = fopen(mpath, "r");
        if (mf) {
            if (fscanf(mf, "%d", &max_hw) != 1 || max_hw <= 0)
                max_hw = 255;
            fclose(mf);
        }
        int hw_val = (raw * max_hw + 127) / 255;
        if (raw > 0 && hw_val == 0) hw_val = 1;
        FILE *f = fopen(bpath, "w");
        if (f) {
            fprintf(f, "%d\n", hw_val);
            fclose(f);
            ok = true;
            break;
        }
    }
    g_live.brightness = pct;
    struct mod_instance *m = get_lua_mod(L);
    if (g_active_app[0])
        modd_send_app_cmd(g_active_app, m ? m->id : "", "set_brightness", "", pct);
    lua_pushboolean(L, ok);
    return 1;
}

static int l_vibrate(lua_State *L)
{
    int ms = (int)luaL_optinteger(L, 1, 30);
    if (ms < 10) ms = 10;
    if (ms > 500) ms = 500;
    FILE *f = fopen("/sys/class/timed_output/vibrator/enable", "w");
    if (f) {
        fprintf(f, "%d\n", ms);
        fclose(f);
        lua_pushboolean(L, 1);
    } else if ((f = fopen("/sys/class/leds/vibrator/brightness", "w")) != NULL) {
        fprintf(f, "1\n");
        fclose(f);
        usleep((useconds_t)ms * 1000U);
        f = fopen("/sys/class/leds/vibrator/brightness", "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}

static int l_list_dir(lua_State *L)
{
    const char *rel = luaL_optstring(L, 1, "");
    if (strstr(rel, "..")) { lua_newtable(L); return 1; }
    char full[512];
    if (!rel[0] || strcmp(rel, "/") == 0)
        snprintf(full, sizeof(full), "%s", g_sdcard_root);
    else if (rel[0] == '/')
        snprintf(full, sizeof(full), "%s%s", g_sdcard_root, rel);
    else
        snprintf(full, sizeof(full), "%s/%s", g_sdcard_root, rel);

    lua_newtable(L);
    DIR *d = opendir(full);
    if (!d) return 1;
    struct dirent *de;
    int idx = 1;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        lua_pushstring(L, de->d_name);
        lua_rawseti(L, -2, idx++);
    }
    closedir(d);
    return 1;
}

static int l_broadcast_cmd(lua_State *L)
{
    struct mod_instance *m = get_lua_mod(L);
    const char *cmd  = luaL_checkstring(L, 1);
    const char *arg  = luaL_optstring(L, 2, "");
    int         ival = (int)luaL_optinteger(L, 3, 0);
    const char *apps[] = { "rockbox", "meui", "ytm", "browser", NULL };
    int sent = 0;
    for (int i = 0; apps[i]; i++) {
        if (modd_send_app_cmd(apps[i], m ? m->id : "", cmd, arg, ival))
            sent++;
    }
    lua_pushinteger(L, sent);
    return 1;
}

static const luaL_Reg k_nugget_lib[] = {
    { "log",            l_log            },
    { "set_status",     l_set_status     },
    { "get_config",     l_get_config     },
    { "set_config",     l_set_config     },
    { "read_file",      l_read_file      },
    { "write_file",     l_write_file     },
    { "append_file",    l_append_file    },
    { "list_dir",       l_list_dir       },
    { "http_get",       l_http_get       },
    { "http_post",      l_http_post      },
    { "json_encode",    modd_lua_json_encode },
    { "json_decode",    modd_lua_json_decode },
    { "md5",            l_md5            },
    { "sha1",           l_sha1           },
    { "sha256",         l_sha256         },
    { "url_encode",     l_url_encode     },
    { "send_cmd",       l_send_cmd       },
    { "broadcast_cmd",  l_broadcast_cmd  },
    { "toast",          l_toast          },
    { "set_brightness", l_set_brightness },
    { "vibrate",        l_vibrate        },
    { "wifi_connected", l_wifi_connected },
    { "wifi_ssid",      l_wifi_ssid      },
    { "battery_pct",    l_battery_pct    },
    { "is_charging",    l_is_charging    },
    { "active_app",     l_active_app     },
    { "get_state",      l_get_state      },
    { "get_time_parts", l_get_time_parts },
    { "time",           l_time           },
    { "sdcard_dir",     l_sdcard_dir     },
    { NULL, NULL }
};

/* =========================================================================
 * Module Lifecycle (Discover, Start, Stop, Event/Tick/Action Dispatch)
 * ========================================================================= */
static void stop_module(struct mod_instance *m)
{
    if (!m || !m->L) return;
    modd_takeover_force_release(m->id);
    lua_getglobal(m->L, "on_stop");
    if (lua_isfunction(m->L, -1)) {
        if (lua_pcall(m->L, 0, 0, 0) != LUA_OK) {
            mod_append_log(m, lua_tostring(m->L, -1));
            lua_pop(m->L, 1);
        }
    } else {
        lua_pop(m->L, 1);
    }
    lua_close(m->L);
    m->L = NULL;
    m->active = false;
    mod_write_status(m, "Stopped");
}

static bool start_module(struct mod_instance *m)
{
    if (!m) return false;
    stop_module(m);

    char script[448];
    snprintf(script, sizeof(script), "%s/%s", m->dir, m->entry[0] ? m->entry : "main.lua");
    if (access(script, R_OK) != 0) {
        mod_append_log(m, "Entry script not found");
        mod_write_status(m, "Error: missing script");
        return false;
    }

    lua_State *L = luaL_newstate();
    if (!L) return false;
    luaL_openlibs(L);

    lua_pushlightuserdata(L, m);
    lua_setfield(L, LUA_REGISTRYINDEX, "nugget_mod_ptr");

    luaL_newlib(L, k_nugget_lib);
    modd_register_takeover_lua(L);
    lua_setglobal(L, "nugget");

    if (luaL_dofile(L, script) != LUA_OK) {
        const char *err = lua_tostring(L, -1);
        mod_append_log(m, err ? err : "Lua load error");
        mod_write_status(m, "Error: script failed");
        lua_close(L);
        return false;
    }

    m->L = L;
    m->active = true;
    m->last_tick = time(NULL);
    mod_write_status(m, "Running");

    lua_getglobal(L, "on_start");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            mod_append_log(m, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    return true;
}

static bool module_matches_app(const struct mod_instance *m, const char *app)
{
    if (!m->targets[0] || strcmp(m->targets, "*") == 0) return true;
    if (!app || !app[0] || strcmp(app, "system") == 0 || strcmp(app, "configapp") == 0) return true;
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", m->targets);
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        if (strcmp(tok, "*") == 0 || strcasecmp(tok, app) == 0) return true;
    }
    return false;
}

static void dispatch_event_json(const char *json, const char *app_hint)
{
    for (int i = 0; i < g_mod_count; i++) {
        struct mod_instance *m = &g_mods[i];
        if (!m->active || !m->L) continue;
        if (!module_matches_app(m, app_hint)) continue;

        lua_getglobal(m->L, "on_event");
        if (!lua_isfunction(m->L, -1)) { lua_pop(m->L, 1); continue; }
        if (!modd_push_json_str(m->L, json)) { lua_pop(m->L, 1); continue; }
        if (lua_pcall(m->L, 1, 0, 0) != LUA_OK) {
            mod_append_log(m, lua_tostring(m->L, -1));
            lua_pop(m->L, 1);
        }
    }
}

static void dispatch_action(const char *mod_id, const char *action)
{
    for (int i = 0; i < g_mod_count; i++) {
        struct mod_instance *m = &g_mods[i];
        if (strcmp(m->id, mod_id) != 0) continue;
        if (!m->active || !m->L) {
            if (!start_module(m)) return;
        }
        lua_getglobal(m->L, "on_action");
        if (!lua_isfunction(m->L, -1)) { lua_pop(m->L, 1); return; }
        lua_pushstring(m->L, action ? action : "");
        if (lua_pcall(m->L, 1, 0, 0) != LUA_OK) {
            mod_append_log(m, lua_tostring(m->L, -1));
            lua_pop(m->L, 1);
        }
        return;
    }
}

static void scan_and_load_modules(void)
{
    for (int i = 0; i < g_mod_count; i++)
        stop_module(&g_mods[i]);
    g_mod_count = 0;

    char mod_root[320];
    snprintf(mod_root, sizeof(mod_root), "%s/.modules", g_sdcard_root);
    DIR *d = opendir(mod_root);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL && g_mod_count < MAX_MODULES) {
        if (de->d_name[0] == '.') continue;
        char dir[320], mf[384];
        snprintf(dir, sizeof(dir), "%s/%s", mod_root, de->d_name);
        snprintf(mf, sizeof(mf), "%s/MODULE_MANIFEST.NUG", dir);
        if (access(mf, R_OK) != 0) continue;

        struct mod_instance *m = &g_mods[g_mod_count];
        memset(m, 0, sizeof(*m));
        snprintf(m->id, sizeof(m->id), "%s", de->d_name);
        snprintf(m->name, sizeof(m->name), "%s", de->d_name);
        snprintf(m->dir, sizeof(m->dir), "%s", dir);
        snprintf(m->entry, sizeof(m->entry), "main.lua");
        snprintf(m->targets, sizeof(m->targets), "*");
        m->tick_sec = 10;

        FILE *f = fopen(mf, "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                trim_line(line);
                if (line[0] == '#' || !line[0]) continue;
                char *eq = strchr(line, '=');
                if (!eq) continue;
                *eq = '\0';
                const char *k = line, *v = eq + 1;
                if (strcmp(k, "id") == 0 && v[0]) snprintf(m->id, sizeof(m->id), "%s", v);
                else if (strcmp(k, "name") == 0 && v[0]) snprintf(m->name, sizeof(m->name), "%s", v);
                else if (strcmp(k, "entry") == 0 && v[0]) snprintf(m->entry, sizeof(m->entry), "%s", v);
                else if (strcmp(k, "targets") == 0 && v[0]) snprintf(m->targets, sizeof(m->targets), "%s", v);
                else if (strcmp(k, "enabled") == 0) {
                    m->enabled = (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0);
                }
                else if (strcmp(k, "tick_sec") == 0) {
                    int ts = atoi(v);
                    if (ts >= 2 && ts <= 3600) m->tick_sec = ts;
                }
            }
            fclose(f);
        }

        char en[16] = "";
        if (mod_read_config_val(m, "enabled", en, sizeof(en)))
            m->enabled = (strcmp(en, "1") == 0 || strcasecmp(en, "true") == 0);

        /* Load per-action Automation rules from config.ini (auto.<action>=<trigger>) */
        {
            char cfgp[384];
            snprintf(cfgp, sizeof(cfgp), "%s/config.ini", m->dir);
            FILE *cf = fopen(cfgp, "r");
            if (cf) {
                char cl[256];
                while (fgets(cl, sizeof(cl), cf) && m->num_autos < MAX_MOD_AUTOS) {
                    trim_line(cl);
                    if (strncmp(cl, "auto.", 5) != 0) continue;
                    char *eq = strchr(cl, '=');
                    if (!eq) continue;
                    *eq = '\0';
                    const char *act_k = cl + 5;
                    const char *trig  = eq + 1;
                    if (!act_k[0] || !trig[0] || strcmp(trig, "off") == 0) continue;
                    struct mod_auto_rule *r = &m->autos[m->num_autos++];
                    snprintf(r->action, sizeof(r->action), "%s", act_k);
                    snprintf(r->trigger, sizeof(r->trigger), "%s", trig);
                    r->last_fired_key = -1;
                }
                fclose(cf);
            }
        }

        if (m->enabled)
            start_module(m);
        else
            mod_write_status(m, "Disabled");
        g_mod_count++;
    }
    closedir(d);
}

/* Watch Rockbox's .scrobbler.log as an automatic bridge for Rockbox tracks */
static void poll_rockbox_scrobbler_log(void)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/.scrobbler.log", g_sdcard_root);
    struct stat st;
    if (stat(p, &st) != 0) return;
    if (g_rb_scrob_off == 0) {
        g_rb_scrob_off = st.st_size; /* Start tailing from current EOF */
        return;
    }
    if (st.st_size < g_rb_scrob_off) g_rb_scrob_off = 0;
    if (st.st_size == g_rb_scrob_off) return;

    FILE *f = fopen(p, "r");
    if (!f) return;
    fseeko(f, g_rb_scrob_off, SEEK_SET);
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        trim_line(line);
        if (!line[0] || line[0] == '#') continue;
        /* Audioscrobbler TSV: artist \t album \t title \t tracknum \t length_sec \t rating(L/S) \t timestamp */
        char *cols[8] = {0};
        int nc = 0;
        char *s = line;
        while (s && nc < 8) {
            cols[nc++] = s;
            char *t = strchr(s, '\t');
            if (!t) break;
            *t = '\0';
            s = t + 1;
        }
        if (nc >= 7 && strcmp(cols[5], "L") == 0) {
            int dur_ms = atoi(cols[4]) * 1000;
            long ts = atol(cols[6]);
            char ev[1536];
            snprintf(ev, sizeof(ev),
                     "{\"event\":\"track.complete\",\"app\":\"rockbox\",\"ts\":%ld,"
                     "\"artist\":\"%s\",\"album\":\"%s\",\"title\":\"%s\","
                     "\"track_num\":%d,\"duration_ms\":%d,\"position_ms\":%d,\"playing\":false}",
                     ts > 0 ? ts : (long)time(NULL),
                     cols[0], cols[1], cols[2], atoi(cols[3]), dur_ms, dur_ms);
            dispatch_event_json(ev, "rockbox");
        }
    }
    g_rb_scrob_off = ftello(f);
    fclose(f);
}

static bool json_get_simple_str(const char *json, const char *key, char *out, size_t sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < sz) out[o++] = *p++;
    out[o] = '\0';
    return true;
}

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *emu_sd = getenv("Y1_EMU_SDCARD");
    if (emu_sd && emu_sd[0]) snprintf(g_sdcard_root, sizeof(g_sdcard_root), "%s", emu_sd);
    const char *emu_dir = getenv("Y1_EMU_DIR");
    if (emu_dir && emu_dir[0]) snprintf(g_sock_dir, sizeof(g_sock_dir), "%s", emu_dir);

    /* Find CA cert bundle for HTTPS */
    char ca_p[320];
    snprintf(ca_p, sizeof(ca_p), "%s/.ytm/certs/ca-certificates.crt", g_sdcard_root);
    if (access(ca_p, R_OK) != 0)
        snprintf(ca_p, sizeof(ca_p), "%s/.applet/browser/certs/ca-certificates.crt", g_sdcard_root);
    if (access(ca_p, R_OK) != 0)
        snprintf(ca_p, sizeof(ca_p), "/etc/ssl/certs/ca-certificates.crt");
    modd_http_init(ca_p);

    /* Bind Unix DGRAM event socket */
    char sock_path[192];
    snprintf(sock_path, sizeof(sock_path), "%s/nugget_mod.sock", g_sock_dir);
    unlink(sock_path);
    g_sock_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_sock_fd < 0) return 1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(g_sock_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(g_sock_fd);
        return 1;
    }
    chmod(sock_path, 0666);

    {
        char pid_path[192];
        snprintf(pid_path, sizeof(pid_path), "%s/nugget_modd.pid", g_sock_dir);
        FILE *pf = fopen(pid_path, "w");
        if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    }

    scan_and_load_modules();
    g_last_wifi = modd_is_wifi_connected(NULL, 0);
    g_last_batt = modd_get_battery_pct();

    time_t last_sys_check = 0;

    while (g_running) {
        struct pollfd pfd = { g_sock_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 1000);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char buf[4097];
            ssize_t n;
            while ((n = recv(g_sock_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) > 0) {
                buf[n] = '\0';
                char ev_name[64] = "", app[64] = "", mod_id[64] = "", act[64] = "";
                json_get_simple_str(buf, "event", ev_name, sizeof(ev_name));
                json_get_simple_str(buf, "app", app, sizeof(app));

                if (strcmp(ev_name, "mod.ping") == 0) {
                    continue;
                } else if (strcmp(ev_name, "mod.reload") == 0) {
                    scan_and_load_modules();
                    continue;
                } else if (strcmp(ev_name, "mod.enable") == 0) {
                    json_get_simple_str(buf, "module", mod_id, sizeof(mod_id));
                    for (int i = 0; i < g_mod_count; i++) {
                        if (strcmp(g_mods[i].id, mod_id) == 0) {
                            g_mods[i].enabled = true;
                            mod_write_config_val(&g_mods[i], "enabled", "1");
                            start_module(&g_mods[i]);
                        }
                    }
                    continue;
                } else if (strcmp(ev_name, "mod.disable") == 0) {
                    json_get_simple_str(buf, "module", mod_id, sizeof(mod_id));
                    for (int i = 0; i < g_mod_count; i++) {
                        if (strcmp(g_mods[i].id, mod_id) == 0) {
                            g_mods[i].enabled = false;
                            mod_write_config_val(&g_mods[i], "enabled", "0");
                            stop_module(&g_mods[i]);
                        }
                    }
                    continue;
                } else if (strcmp(ev_name, "mod.action") == 0) {
                    json_get_simple_str(buf, "module", mod_id, sizeof(mod_id));
                    json_get_simple_str(buf, "action", act, sizeof(act));
                    dispatch_action(mod_id, act);
                    continue;
                }

                if (strcmp(ev_name, "app.start") == 0 && app[0] && strcmp(app, "configapp") != 0)
                    snprintf(g_active_app, sizeof(g_active_app), "%s", app);

                /* Keep live state mirror synchronized */
                if (strcmp(ev_name, "track.start") == 0 || strcmp(ev_name, "track.resume") == 0) {
                    g_live.playing = true;
                    json_get_simple_str(buf, "title",  g_live.title,  sizeof(g_live.title));
                    json_get_simple_str(buf, "artist", g_live.artist, sizeof(g_live.artist));
                    json_get_simple_str(buf, "album",  g_live.album,  sizeof(g_live.album));
                    json_get_simple_str(buf, "path",   g_live.path,   sizeof(g_live.path));
                } else if (strcmp(ev_name, "track.pause") == 0) {
                    g_live.playing = false;
                } else if (strcmp(ev_name, "sleep.enter") == 0) {
                    g_live.sleeping = true;
                } else if (strcmp(ev_name, "sleep.exit") == 0) {
                    g_live.sleeping = false;
                } else if (strcmp(ev_name, "bt.connected") == 0) {
                    g_live.bt_connected = true;
                } else if (strcmp(ev_name, "bt.disconnected") == 0) {
                    g_live.bt_connected = false;
                } else if (strcmp(ev_name, "jack.plugged") == 0) {
                    g_live.jack_inserted = true;
                } else if (strcmp(ev_name, "jack.unplugged") == 0) {
                    g_live.jack_inserted = false;
                } else if (strcmp(ev_name, "page.load") == 0) {
                    json_get_simple_str(buf, "url", g_live.url, sizeof(g_live.url));
                }

                dispatch_event_json(buf, app);

                /* Evaluate per-module event automations */
                if (ev_name[0]) {
                    char want[80];
                    snprintf(want, sizeof(want), "event:%s", ev_name);
                    for (int mi = 0; mi < g_mod_count; mi++) {
                        struct mod_instance *mm = &g_mods[mi];
                        if (!mm->enabled) continue;
                        for (int ai = 0; ai < mm->num_autos; ai++) {
                            if (strcmp(mm->autos[ai].trigger, want) == 0) {
                                mod_append_log(mm, "Automation fired on event");
                                dispatch_action(mm->id, mm->autos[ai].action);
                            }
                        }
                    }
                }
            }
        }

        time_t now = time(NULL);
        if (now - last_sys_check >= 3) {
            last_sys_check = now;
            bool wifi = modd_is_wifi_connected(NULL, 0);
            if (wifi != g_last_wifi) {
                g_last_wifi = wifi;
                char wev[128];
                snprintf(wev, sizeof(wev),
                         "{\"event\":\"%s\",\"app\":\"system\",\"ts\":%ld}",
                         wifi ? "wifi.connected" : "wifi.disconnected", (long)now);
                dispatch_event_json(wev, "system");
            }
            int batt = modd_get_battery_pct();
            if (batt != g_last_batt && abs(batt - g_last_batt) >= 2) {
                g_last_batt = batt;
                char bev[128];
                snprintf(bev, sizeof(bev),
                         "{\"event\":\"battery.change\",\"app\":\"system\",\"battery\":%d,\"ts\":%ld}",
                         batt, (long)now);
                dispatch_event_json(bev, "system");
            }
            bool chg = modd_is_charging();
            if (chg != g_last_chg) {
                g_last_chg = chg;
                char cev[128];
                snprintf(cev, sizeof(cev),
                         "{\"event\":\"charging.change\",\"app\":\"system\",\"charging\":%s,\"ts\":%ld}",
                         chg ? "true" : "false", (long)now);
                dispatch_event_json(cev, "system");
            }
            poll_rockbox_scrobbler_log();

            /* Evaluate time-based & battery-threshold module automations */
            struct tm tm_b;
            struct tm *lt = localtime_r(&now, &tm_b);
            char hhmm[16] = "";
            int day_min_key = 0;
            if (lt) {
                snprintf(hhmm, sizeof(hhmm), "time:%02d:%02d", lt->tm_hour, lt->tm_min);
                day_min_key = lt->tm_yday * 1440 + lt->tm_hour * 60 + lt->tm_min;
            }
            for (int mi = 0; mi < g_mod_count; mi++) {
                struct mod_instance *mm = &g_mods[mi];
                if (!mm->enabled) continue;
                for (int ai = 0; ai < mm->num_autos; ai++) {
                    struct mod_auto_rule *ar = &mm->autos[ai];
                    if (hhmm[0] && strcmp(ar->trigger, hhmm) == 0 && ar->last_fired_key != day_min_key) {
                        ar->last_fired_key = day_min_key;
                        mod_append_log(mm, "Scheduled automation fired");
                        dispatch_action(mm->id, ar->action);
                    } else if (strcmp(ar->trigger, "battery_low") == 0 && batt > 0 && batt <= 15 && !chg && ar->last_fired_key != 1) {
                        ar->last_fired_key = 1;
                        mod_append_log(mm, "Low-battery automation fired");
                        dispatch_action(mm->id, ar->action);
                    } else if (strcmp(ar->trigger, "battery_low") == 0 && (batt > 20 || chg)) {
                        ar->last_fired_key = 0;
                    }
                }
            }
        }

        for (int i = 0; i < g_mod_count; i++) {
            struct mod_instance *m = &g_mods[i];
            if (!m->active || !m->L) continue;
            if (now - m->last_tick >= m->tick_sec) {
                m->last_tick = now;
                lua_getglobal(m->L, "on_tick");
                if (lua_isfunction(m->L, -1)) {
                    if (lua_pcall(m->L, 0, 0, 0) != LUA_OK) {
                        mod_append_log(m, lua_tostring(m->L, -1));
                        lua_pop(m->L, 1);
                    }
                } else {
                    lua_pop(m->L, 1);
                }
            }
        }
    }

    for (int i = 0; i < g_mod_count; i++)
        stop_module(&g_mods[i]);
    if (g_sock_fd >= 0) close(g_sock_fd);
    unlink(sock_path);
    modd_http_shutdown();
    return 0;
}
