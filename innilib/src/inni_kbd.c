#define _GNU_SOURCE
#include "innilib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

static struct inni_kbd_config g_kbd = {
    .layout             = INNI_KBD_QWERTY,
    .enabled_langs_mask = (1u << INNI_KBD_LANG_ID_EN) | (1u << INNI_KBD_LANG_ID_KO),
};
static bool   g_kbd_loaded = false;
static time_t g_kbd_last_check = 0;
static time_t g_kbd_mtime = 0;

struct inni_kbd_lang_desc {
    const char *name;
    const char *short_lbl;
};

static const struct inni_kbd_lang_desc k_kbd_langs[INNI_KBD_LANG_ID_COUNT] = {
    [INNI_KBD_LANG_ID_EN] = { "English", "ABC" },
    [INNI_KBD_LANG_ID_KO] = { "한국어",   "한글" },
    [INNI_KBD_LANG_ID_ZH] = { "简体中文", "中文" },
};

static void get_kbd_conf_path(char *out, size_t sz)
{
    const char *emu_sd = getenv("INNI_EMU_SDCARD");
    if (emu_sd && emu_sd[0])
        snprintf(out, sz, "%s/.system/keyboard.conf", emu_sd);
    else
        snprintf(out, sz, "/mnt/sdcard/.system/keyboard.conf");
}

static void clamp_kbd(struct inni_kbd_config *c)
{
    uint32_t valid_mask = (1u << INNI_KBD_LANG_ID_COUNT) - 1u;
    if (c->layout < 0 || c->layout > INNI_KBD_DVORAK) c->layout = INNI_KBD_QWERTY;
    c->enabled_langs_mask &= valid_mask;
    if (c->enabled_langs_mask == 0)
        c->enabled_langs_mask = (1u << INNI_KBD_LANG_ID_EN);
}

static void reload_kbd(void)
{
    char path[320];
    get_kbd_conf_path(path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0) g_kbd_mtime = st.st_mtime;
    g_kbd_loaded = true;
    g_kbd_last_check = time(NULL);

    FILE *f = fopen(path, "r");
    if (!f) return;
    struct inni_kbd_config tmp = g_kbd;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        int v = atoi(eq + 1);
        if (strcmp(line, "layout") == 0) tmp.layout = v;
        else if (strcmp(line, "enabled_langs_mask") == 0) tmp.enabled_langs_mask = (uint32_t)strtoul(eq + 1, NULL, 10);
        else if (strcmp(line, "languages") == 0) {
            /* Legacy migration */
            if (v == 1) tmp.enabled_langs_mask = (1u << INNI_KBD_LANG_ID_EN);
            else if (v == 2) tmp.enabled_langs_mask = (1u << INNI_KBD_LANG_ID_KO);
            else tmp.enabled_langs_mask = (1u << INNI_KBD_LANG_ID_EN) | (1u << INNI_KBD_LANG_ID_KO);
        }
    }
    fclose(f);
    clamp_kbd(&tmp);
    g_kbd = tmp;
}

void inni_kbd_get(struct inni_kbd_config *out)
{
    if (!g_kbd_loaded) reload_kbd();
    else {
        time_t now = time(NULL);
        if (now - g_kbd_last_check >= 2) {
            g_kbd_last_check = now;
            char path[320];
            get_kbd_conf_path(path, sizeof(path));
            struct stat st;
            if (stat(path, &st) == 0 && st.st_mtime != g_kbd_mtime)
                reload_kbd();
        }
    }
    if (out) *out = g_kbd;
}

void inni_kbd_set(const struct inni_kbd_config *cfg)
{
    if (!cfg) return;
    g_kbd = *cfg;
    clamp_kbd(&g_kbd);
    g_kbd_loaded = true;
    g_kbd_last_check = time(NULL);

    char path[320], dir[320];
    get_kbd_conf_path(path, sizeof(path));
    const char *emu_sd = getenv("INNI_EMU_SDCARD");
    snprintf(dir, sizeof(dir), "%s/.system", (emu_sd && emu_sd[0]) ? emu_sd : "/mnt/sdcard");
    mkdir(dir, 0777);

    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "layout=%d\n", g_kbd.layout);
        fprintf(f, "enabled_langs_mask=%u\n", g_kbd.enabled_langs_mask);
        fclose(f);
        struct stat st;
        if (stat(path, &st) == 0) g_kbd_mtime = st.st_mtime;
    }
}

/* Layouts: 0=QWERTY, 1=AZERTY, 2=QWERTZ, 3=DVORAK; Modes: 0=lower, 1=upper, 2=symbols, 3=hangul, 4=hangul_shift */
static const char *const k_r0[4][5][10] = {
    /* QWERTY */
    {
        {"q","w","e","r","t","y","u","i","o","p"},
        {"Q","W","E","R","T","Y","U","I","O","P"},
        {"1","2","3","4","5","6","7","8","9","0"},
        {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"},
        {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"},
    },
    /* AZERTY */
    {
        {"a","z","e","r","t","y","u","i","o","p"},
        {"A","Z","E","R","T","Y","U","I","O","P"},
        {"1","2","3","4","5","6","7","8","9","0"},
        {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"},
        {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"},
    },
    /* QWERTZ */
    {
        {"q","w","e","r","t","z","u","i","o","p"},
        {"Q","W","E","R","T","Z","U","I","O","P"},
        {"1","2","3","4","5","6","7","8","9","0"},
        {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"},
        {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"},
    },
    /* DVORAK */
    {
        {"'",",",".","p","y","f","g","c","r","l"},
        {"\"","<",">","P","Y","F","G","C","R","L"},
        {"1","2","3","4","5","6","7","8","9","0"},
        {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"},
        {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"},
    },
};

static const char *const k_r1[4][5][9] = {
    /* QWERTY */
    {
        {"a","s","d","f","g","h","j","k","l"},
        {"A","S","D","F","G","H","J","K","L"},
        {"-","/",":",";","(",")","$","&","@"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
    },
    /* AZERTY */
    {
        {"q","s","d","f","g","h","j","k","l"},
        {"Q","S","D","F","G","H","J","K","L"},
        {"-","/",":",";","(",")","$","&","@"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
    },
    /* QWERTZ */
    {
        {"a","s","d","f","g","h","j","k","l"},
        {"A","S","D","F","G","H","J","K","L"},
        {"-","/",":",";","(",")","$","&","@"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
    },
    /* DVORAK */
    {
        {"a","o","e","u","i","d","h","t","n"},
        {"A","O","E","U","I","D","H","T","N"},
        {"-","/",":",";","(",")","$","&","@"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
        {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"},
    },
};

static const char *const k_r2[4][5][7] = {
    /* QWERTY */
    {
        {"z","x","c","v","b","n","m"},
        {"Z","X","C","V","B","N","M"},
        {".",",","?","!","'","\"","_"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
    },
    /* AZERTY */
    {
        {"w","x","c","v","b","n","m"},
        {"W","X","C","V","B","N","M"},
        {".",",","?","!","'","\"","_"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
    },
    /* QWERTZ */
    {
        {"y","x","c","v","b","n","m"},
        {"Y","X","C","V","B","N","M"},
        {".",",","?","!","'","\"","_"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
    },
    /* DVORAK */
    {
        {"s","q","j","k","x","b","m"},
        {"S","Q","J","K","X","B","M"},
        {".",",","?","!","'","\"","_"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
        {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"},
    },
};

int inni_kbd_lang_count(void)
{
    return INNI_KBD_LANG_ID_COUNT;
}

const char *inni_kbd_lang_name(int lang_id)
{
    if (lang_id < 0 || lang_id >= INNI_KBD_LANG_ID_COUNT) return "English";
    return k_kbd_langs[lang_id].name;
}

const char *inni_kbd_lang_short(int lang_id)
{
    if (lang_id < 0 || lang_id >= INNI_KBD_LANG_ID_COUNT) return "ABC";
    return k_kbd_langs[lang_id].short_lbl;
}

int inni_kbd_enabled_count(uint32_t mask)
{
    int cnt = 0;
    for (int i = 0; i < INNI_KBD_LANG_ID_COUNT; i++)
        if (mask & (1u << i)) cnt++;
    return cnt;
}

int inni_kbd_first_enabled_lang(uint32_t mask)
{
    for (int i = 0; i < INNI_KBD_LANG_ID_COUNT; i++)
        if (mask & (1u << i)) return i;
    return INNI_KBD_LANG_ID_EN;
}

int inni_kbd_next_enabled_lang(uint32_t mask, int cur_lang)
{
    if (cur_lang < 0 || cur_lang >= INNI_KBD_LANG_ID_COUNT) cur_lang = 0;
    for (int step = 1; step <= INNI_KBD_LANG_ID_COUNT; step++) {
        int cand = (cur_lang + step) % INNI_KBD_LANG_ID_COUNT;
        if (mask & (1u << cand)) return cand;
    }
    return cur_lang;
}

static const char *const k_sym_r0[10] = {"[","]","{","}","#","%","^","*","+","="};
static const char *const k_sym_r1[9]  = {"_","\\","|","~","<",">","`","@","&"};
static const char *const k_sym_r2[7]  = {".",",","?","!","'","\"","-"};

const char *const *inni_kbd_row_keys_lang(int layout, int lang_id, int page, int shift_state,
                                        int row, int *out_count)
{
    if (layout < 0 || layout > 3) layout = 0;
    bool shifted = (shift_state > 0);
    if (page == 1) {
        if (shifted) {
            if (row == 0) { if (out_count) *out_count = 10; return k_sym_r0; }
            if (row == 1) { if (out_count) *out_count = 9;  return k_sym_r1; }
            if (row == 2) { if (out_count) *out_count = 7;  return k_sym_r2; }
            if (out_count) *out_count = 0;
            return NULL;
        }
        if (row == 0) { if (out_count) *out_count = 10; return k_r0[layout][2]; }
        if (row == 1) { if (out_count) *out_count = 9;  return k_r1[layout][2]; }
        if (row == 2) { if (out_count) *out_count = 7;  return k_r2[layout][2]; }
        if (out_count) *out_count = 0;
        return NULL;
    }

    int mode = 0;
    if (lang_id == INNI_KBD_LANG_ID_KO)
        mode = shifted ? 4 : 3;
    else
        mode = shifted ? 1 : 0;

    if (row == 0) { if (out_count) *out_count = 10; return k_r0[layout][mode]; }
    if (row == 1) { if (out_count) *out_count = 9;  return k_r1[layout][mode]; }
    if (row == 2) { if (out_count) *out_count = 7;  return k_r2[layout][mode]; }
    if (out_count) *out_count = 0;
    return NULL;
}
