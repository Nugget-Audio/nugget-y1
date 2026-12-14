#include "modd.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Lightweight JSON -> Lua table parser
 * ========================================================================= */
static void skip_ws(const char **p)
{
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') (*p)++;
}

static bool parse_value(lua_State *L, const char **p, int depth);

static bool parse_string(lua_State *L, const char **p)
{
    if (**p != '"') return false;
    (*p)++;
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    while (**p && **p != '"') {
        if (**p == '\\' && (*p)[1]) {
            (*p)++;
            char c = *(*p)++;
            switch (c) {
            case '"':  luaL_addchar(&b, '"');  break;
            case '\\': luaL_addchar(&b, '\\'); break;
            case '/':  luaL_addchar(&b, '/');  break;
            case 'b':  luaL_addchar(&b, '\b'); break;
            case 'f':  luaL_addchar(&b, '\f'); break;
            case 'n':  luaL_addchar(&b, '\n'); break;
            case 'r':  luaL_addchar(&b, '\r'); break;
            case 't':  luaL_addchar(&b, '\t'); break;
            case 'u': {
                unsigned int cp = 0;
                for (int i = 0; i < 4 && **p; i++, (*p)++) {
                    char h = **p;
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned int)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned int)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned int)(h - 'A' + 10);
                }
                if (cp < 0x80) {
                    luaL_addchar(&b, (char)cp);
                } else if (cp < 0x800) {
                    luaL_addchar(&b, (char)(0xC0 | (cp >> 6)));
                    luaL_addchar(&b, (char)(0x80 | (cp & 0x3F)));
                } else {
                    luaL_addchar(&b, (char)(0xE0 | (cp >> 12)));
                    luaL_addchar(&b, (char)(0x80 | ((cp >> 6) & 0x3F)));
                    luaL_addchar(&b, (char)(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default: luaL_addchar(&b, c); break;
            }
        } else {
            luaL_addchar(&b, *(*p)++);
        }
    }
    if (**p == '"') (*p)++;
    luaL_pushresult(&b);
    return true;
}

static bool parse_value(lua_State *L, const char **p, int depth)
{
    if (depth > 32) return false;
    skip_ws(p);
    char c = **p;
    if (!c) return false;

    if (c == '"') return parse_string(L, p);
    if (c == '{') {
        (*p)++;
        lua_newtable(L);
        skip_ws(p);
        if (**p == '}') { (*p)++; return true; }
        while (**p) {
            skip_ws(p);
            if (!parse_string(L, p)) return false;
            skip_ws(p);
            if (**p != ':') return false;
            (*p)++;
            if (!parse_value(L, p, depth + 1)) return false;
            lua_rawset(L, -3);
            skip_ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == '}') { (*p)++; return true; }
            return false;
        }
        return false;
    }
    if (c == '[') {
        (*p)++;
        lua_newtable(L);
        skip_ws(p);
        if (**p == ']') { (*p)++; return true; }
        lua_Integer idx = 1;
        while (**p) {
            if (!parse_value(L, p, depth + 1)) return false;
            lua_rawseti(L, -2, idx++);
            skip_ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == ']') { (*p)++; return true; }
            return false;
        }
        return false;
    }
    if (strncmp(*p, "true", 4) == 0)  { *p += 4; lua_pushboolean(L, 1); return true; }
    if (strncmp(*p, "false", 5) == 0) { *p += 5; lua_pushboolean(L, 0); return true; }
    if (strncmp(*p, "null", 4) == 0)  { *p += 4; lua_pushnil(L); return true; }
    if (c == '-' || isdigit((unsigned char)c)) {
        char *end = NULL;
        double num = strtod(*p, &end);
        if (end == *p) return false;
        bool is_int = true;
        for (const char *q = *p; q < end; q++) {
            if (*q == '.' || *q == 'e' || *q == 'E') { is_int = false; break; }
        }
        if (is_int) lua_pushinteger(L, (lua_Integer)strtoll(*p, NULL, 10));
        else lua_pushnumber(L, num);
        *p = end;
        return true;
    }
    return false;
}

bool modd_push_json_str(lua_State *L, const char *json)
{
    if (!json) return false;
    const char *p = json;
    int top = lua_gettop(L);
    if (!parse_value(L, &p, 0)) {
        lua_settop(L, top);
        return false;
    }
    return true;
}

int modd_lua_json_decode(lua_State *L)
{
    const char *s = luaL_checkstring(L, 1);
    if (!modd_push_json_str(L, s)) {
        lua_pushnil(L);
        return 1;
    }
    return 1;
}

/* =========================================================================
 * Lightweight Lua table -> JSON encoder
 * ========================================================================= */
static void encode_str(luaL_Buffer *b, const char *s, size_t len)
{
    luaL_addchar(b, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  luaL_addstring(b, "\\\""); break;
        case '\\': luaL_addstring(b, "\\\\"); break;
        case '\n': luaL_addstring(b, "\\n");  break;
        case '\r': luaL_addstring(b, "\\r");  break;
        case '\t': luaL_addstring(b, "\\t");  break;
        default:
            if (c < 0x20) {
                char hex[8];
                snprintf(hex, sizeof(hex), "\\u%04x", c);
                luaL_addstring(b, hex);
            } else {
                luaL_addchar(b, (char)c);
            }
            break;
        }
    }
    luaL_addchar(b, '"');
}

static void encode_val(lua_State *L, int idx, luaL_Buffer *b, int depth)
{
    if (depth > 24) { luaL_addstring(b, "null"); return; }
    idx = lua_absindex(L, idx);
    int t = lua_type(L, idx);
    switch (t) {
    case LUA_TNIL:
        luaL_addstring(b, "null");
        break;
    case LUA_TBOOLEAN:
        luaL_addstring(b, lua_toboolean(L, idx) ? "true" : "false");
        break;
    case LUA_TNUMBER: {
        char num[64];
        if (lua_isinteger(L, idx))
            snprintf(num, sizeof(num), "%lld", (long long)lua_tointeger(L, idx));
        else {
            double d = lua_tonumber(L, idx);
            if (!isfinite(d)) strcpy(num, "null");
            else snprintf(num, sizeof(num), "%.10g", d);
        }
        luaL_addstring(b, num);
        break;
    }
    case LUA_TSTRING: {
        size_t len = 0;
        const char *s = lua_tolstring(L, idx, &len);
        encode_str(b, s, len);
        break;
    }
    case LUA_TTABLE: {
        /* Detect array vs object */
        bool is_arr = true;
        lua_Integer max_i = 0, count = 0;
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            if (lua_type(L, -2) == LUA_TNUMBER && lua_isinteger(L, -2)) {
                lua_Integer k = lua_tointeger(L, -2);
                if (k > 0) { if (k > max_i) max_i = k; count++; }
                else is_arr = false;
            } else {
                is_arr = false;
            }
            lua_pop(L, 1);
        }
        if (count == 0 || max_i != count) is_arr = false;

        if (is_arr) {
            luaL_addchar(b, '[');
            for (lua_Integer i = 1; i <= max_i; i++) {
                if (i > 1) luaL_addchar(b, ',');
                lua_rawgeti(L, idx, i);
                encode_val(L, -1, b, depth + 1);
                lua_pop(L, 1);
            }
            luaL_addchar(b, ']');
        } else {
            luaL_addchar(b, '{');
            bool first = true;
            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING) {
                    if (!first) luaL_addchar(b, ',');
                    first = false;
                    size_t klen = 0;
                    const char *ks = lua_tolstring(L, -2, &klen);
                    encode_str(b, ks, klen);
                    luaL_addchar(b, ':');
                    encode_val(L, -1, b, depth + 1);
                }
                lua_pop(L, 1);
            }
            luaL_addchar(b, '}');
        }
        break;
    }
    default:
        luaL_addstring(b, "null");
        break;
    }
}

int modd_lua_json_encode(lua_State *L)
{
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    encode_val(L, 1, &b, 0);
    luaL_pushresult(&b);
    return 1;
}
