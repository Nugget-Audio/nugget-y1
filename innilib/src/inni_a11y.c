#define _GNU_SOURCE
#include "innilib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>

static struct inni_a11y_config g_a11y = {
    .high_contrast_mode = INNI_HC_OFF,
    .reduce_motion      = false,
    .button_shapes      = false,
    .font_scale_pct     = 100,
    .marquee_speed_px   = 90,
    .audio_limit_pct    = 100,
    .mono_audio         = false,
    .audio_balance      = 0,
    .long_press_ms      = 600,
};

static bool     g_a11y_loaded = false;
static time_t   g_a11y_last_check = 0;
static time_t   g_a11y_mtime = 0;

static void get_a11y_conf_path(char *out, size_t sz)
{
    const char *emu_sd = getenv("INNI_EMU_SDCARD");
    if (emu_sd && emu_sd[0])
        snprintf(out, sz, "%s/.system/accessibility.conf", emu_sd);
    else
        snprintf(out, sz, "/mnt/sdcard/.system/accessibility.conf");
}

static void clamp_a11y(struct inni_a11y_config *c)
{
    if (c->high_contrast_mode < 0) c->high_contrast_mode = 0;
    if (c->high_contrast_mode > 4) c->high_contrast_mode = 4;
    if (c->font_scale_pct < 85)    c->font_scale_pct = 85;
    if (c->font_scale_pct > 130)   c->font_scale_pct = 130;
    if (c->marquee_speed_px < 45)  c->marquee_speed_px = 45;
    if (c->marquee_speed_px > 180) c->marquee_speed_px = 180;
    if (c->audio_limit_pct < 30)   c->audio_limit_pct = 30;
    if (c->audio_limit_pct > 100)  c->audio_limit_pct = 100;
    if (c->audio_balance < -100)   c->audio_balance = -100;
    if (c->audio_balance > 100)    c->audio_balance = 100;
    if (c->long_press_ms < 300)    c->long_press_ms = 300;
    if (c->long_press_ms > 2000)   c->long_press_ms = 2000;
}

void inni_a11y_reload(void)
{
    char path[320];
    get_a11y_conf_path(path, sizeof(path));

    struct stat st;
    if (stat(path, &st) == 0)
        g_a11y_mtime = st.st_mtime;

    g_a11y_loaded = true;
    g_a11y_last_check = time(NULL);

    FILE *f = fopen(path, "r");
    if (!f) return;

    struct inni_a11y_config tmp = g_a11y;
    char line[192];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        int v = atoi(eq + 1);
        if (strcmp(k, "high_contrast") == 0)        tmp.high_contrast_mode = v;
        else if (strcmp(k, "reduce_motion") == 0)   tmp.reduce_motion = (v != 0);
        else if (strcmp(k, "button_shapes") == 0)   tmp.button_shapes = (v != 0);
        else if (strcmp(k, "font_scale_pct") == 0)  tmp.font_scale_pct = v;
        else if (strcmp(k, "marquee_speed_px") == 0) tmp.marquee_speed_px = v;
        else if (strcmp(k, "audio_limit_pct") == 0) tmp.audio_limit_pct = v;
        else if (strcmp(k, "mono_audio") == 0)      tmp.mono_audio = (v != 0);
        else if (strcmp(k, "audio_balance") == 0)   tmp.audio_balance = v;
        else if (strcmp(k, "long_press_ms") == 0)   tmp.long_press_ms = v;
    }
    fclose(f);
    clamp_a11y(&tmp);
    g_a11y = tmp;
}

static void maybe_refresh_a11y(void)
{
    if (!g_a11y_loaded) {
        inni_a11y_reload();
        return;
    }
    time_t now = time(NULL);
    if (now - g_a11y_last_check < 2)
        return;
    g_a11y_last_check = now;

    char path[320];
    get_a11y_conf_path(path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0 && st.st_mtime != g_a11y_mtime)
        inni_a11y_reload();
}

void inni_a11y_get(struct inni_a11y_config *out)
{
    maybe_refresh_a11y();
    if (out) *out = g_a11y;
}

void inni_a11y_set(const struct inni_a11y_config *cfg)
{
    if (!cfg) return;
    g_a11y = *cfg;
    clamp_a11y(&g_a11y);
    g_a11y_loaded = true;
    g_a11y_last_check = time(NULL);

    char path[320], dir[320];
    get_a11y_conf_path(path, sizeof(path));
    const char *emu_sd = getenv("INNI_EMU_SDCARD");
    snprintf(dir, sizeof(dir), "%s/.system", (emu_sd && emu_sd[0]) ? emu_sd : "/mnt/sdcard");
    mkdir(dir, 0777);

    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "high_contrast=%d\n",   g_a11y.high_contrast_mode);
        fprintf(f, "reduce_motion=%d\n",   g_a11y.reduce_motion ? 1 : 0);
        fprintf(f, "button_shapes=%d\n",   g_a11y.button_shapes ? 1 : 0);
        fprintf(f, "font_scale_pct=%d\n",  g_a11y.font_scale_pct);
        fprintf(f, "marquee_speed_px=%d\n",g_a11y.marquee_speed_px);
        fprintf(f, "audio_limit_pct=%d\n", g_a11y.audio_limit_pct);
        fprintf(f, "mono_audio=%d\n",      g_a11y.mono_audio ? 1 : 0);
        fprintf(f, "audio_balance=%d\n",   g_a11y.audio_balance);
        fprintf(f, "long_press_ms=%d\n",   g_a11y.long_press_ms);
        fclose(f);
        struct stat st;
        if (stat(path, &st) == 0)
            g_a11y_mtime = st.st_mtime;
    }
}

bool  inni_a11y_high_contrast(void)      { maybe_refresh_a11y(); return g_a11y.high_contrast_mode != 0; }
int   inni_a11y_high_contrast_mode(void) { maybe_refresh_a11y(); return g_a11y.high_contrast_mode; }
bool  inni_a11y_reduce_motion(void)      { maybe_refresh_a11y(); return g_a11y.reduce_motion; }
bool  inni_a11y_button_shapes(void)      { maybe_refresh_a11y(); return g_a11y.button_shapes; }
int   inni_a11y_font_scale_pct(void)     { maybe_refresh_a11y(); return g_a11y.font_scale_pct; }
float inni_a11y_font_scale(void)         { maybe_refresh_a11y(); return (float)g_a11y.font_scale_pct / 100.0f; }
int   inni_a11y_marquee_speed_px(void)   { maybe_refresh_a11y(); return g_a11y.marquee_speed_px; }
int   inni_a11y_long_press_ms(void)      { maybe_refresh_a11y(); return g_a11y.long_press_ms; }

bool inni_a11y_audio_dsp_active(void)
{
    maybe_refresh_a11y();
    return g_a11y.mono_audio || g_a11y.audio_balance != 0 || g_a11y.audio_limit_pct < 100;
}

void inni_a11y_process_pcm(int16_t *stereo_s16, size_t frames)
{
    if (!stereo_s16 || frames == 0) return;
    if (!inni_a11y_audio_dsp_active()) return;

    bool mono = g_a11y.mono_audio;
    int  lim  = g_a11y.audio_limit_pct; /* 30..100 */
    int  bal  = g_a11y.audio_balance;   /* -100..+100 */

    /* Fixed-point Q8 gains (256 = 1.0) */
    int32_t gl = (lim * 256) / 100;
    int32_t gr = gl;
    if (bal < 0)      gr = (gr * (100 + bal)) / 100;
    else if (bal > 0) gl = (gl * (100 - bal)) / 100;

    for (size_t i = 0; i < frames; i++) {
        int32_t l = stereo_s16[i * 2 + 0];
        int32_t r = stereo_s16[i * 2 + 1];
        if (mono) {
            int32_t m = (l + r) >> 1;
            l = m;
            r = m;
        }
        l = (l * gl) >> 8;
        r = (r * gr) >> 8;
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
        stereo_s16[i * 2 + 0] = (int16_t)l;
        stereo_s16[i * 2 + 1] = (int16_t)r;
    }
}
