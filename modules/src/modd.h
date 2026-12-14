#ifndef NUGGET_MODD_H
#define NUGGET_MODD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

/* HTTP/HTTPS client (OpenSSL) */
void modd_http_init(const char *ca_bundle_path);
void modd_http_shutdown(void);
bool modd_http_request(const char *method, const char *url,
                       const char *extra_headers,
                       const char *body, size_t body_len,
                       int *out_status, char **out_body, size_t *out_len);

/* JSON <-> Lua table */
int  modd_lua_json_encode(lua_State *L);
int  modd_lua_json_decode(lua_State *L);
bool modd_push_json_str(lua_State *L, const char *json);

/* Send command to active software app socket */
bool modd_send_app_cmd(const char *app_id, const char *from_mod,
                       const char *cmd, const char *arg, int ival);

/* System state queries */
const char *modd_get_sdcard_root(void);
const char *modd_get_sock_dir(void);
const char *modd_get_active_app(void);
bool        modd_is_wifi_connected(char *ssid_out, size_t ssid_sz);
int         modd_get_battery_pct(void);

/* Screen & Audio Takeover (clean handoff from active Software to Module) */
void modd_register_takeover_lua(lua_State *L);
void modd_takeover_force_release(const char *mod_id);

#endif /* NUGGET_MODD_H */
