🌐 [한국어](kr/ACCESSIBILITY.md) | **English**

# System-Wide Accessibility Subsystem

Built into `liby1`. Shared by **ConfigApp**, **MeUI**, **Browser**, **YTm**, and **Rockbox**. Configured in **ConfigApp → Settings → Accessibility**.

---

## 1. Configuration Storage

Stored as `key=value` pairs:

```text
/mnt/sdcard/.system/accessibility.conf
```

- `y1_a11y_set()` saves
- `y1_a11y_reload()` re-reads changes while running

---

## 2. Supported Accessibility Options

| Option | Config Key | Range / Values | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| **High Contrast** | `high_contrast_mode` | `0` Off, `1` Light, `2` Dark, `3` Amber, `4` Monochrome | `0` | High-contrast color schemes |
| **Reduce Motion** | `reduce_motion` | `0` / `1` | `0` | Slide transitions become crossfades |
| **Highlight / Underline Buttons** | `button_shapes` | `0` / `1` | `0` | Borders/underlines on buttons |
| **Font Size** | `font_scale_pct` | `85` – `130` (%) | `100` | Global text scale |
| **Marquee Text Speed** | `marquee_speed_px` | `45` – `180` (px/s) | `90` | Long text scroll speed |
| **Audio Output Limit** | `audio_limit_pct` | `30` – `100` (%) | `100` | Max output volume |
| **Mono Audio** | `mono_audio` | `0` / `1` | `0` | Mixes L+R to mono |
| **L/R Balance** | `audio_balance` | `-100` (L) … `+100` (R) | `0` | Stereo balance |
| **Long Press Time** | `long_press_ms` | `300` – `2000` (ms) | `600` | Hold time for long press |

---

## 3. `liby1` C API Reference

Header: [`liby1/include/liby1.h`](../liby1/include/liby1.h)

```c
enum y1_hc_mode {
    Y1_HC_OFF   = 0,
    Y1_HC_LIGHT = 1,
    Y1_HC_DARK  = 2,
    Y1_HC_AMBER = 3,
    Y1_HC_MONO  = 4
};

struct y1_a11y_config {
    int  high_contrast_mode; /* 0..4 (enum y1_hc_mode) */
    bool reduce_motion;
    bool button_shapes;
    int  font_scale_pct;     /* 85..130 (default 100) */
    int  marquee_speed_px;   /* 45..180 (default 90) */
    int  audio_limit_pct;    /* 30..100 (default 100) */
    bool mono_audio;
    int  audio_balance;      /* -100..+100 (default 0) */
    int  long_press_ms;      /* 300..2000 (default 600) */
};

void  y1_a11y_get(struct y1_a11y_config *out);
void  y1_a11y_set(const struct y1_a11y_config *cfg);
void  y1_a11y_reload(void);

bool  y1_a11y_high_contrast(void);
int   y1_a11y_high_contrast_mode(void);
bool  y1_a11y_reduce_motion(void);
bool  y1_a11y_button_shapes(void);
int   y1_a11y_font_scale_pct(void);
float y1_a11y_font_scale(void);
int   y1_a11y_marquee_speed_px(void);
int   y1_a11y_long_press_ms(void);

bool  y1_a11y_audio_dsp_active(void);
void  y1_a11y_process_pcm(int16_t *stereo_s16, size_t frames);
```

### Audio
- `liby1` applies Audio Output Limit, Mono Audio, and L/R Balance automatically
- Custom audio paths: call `y1_a11y_process_pcm(buf, frames)` (interleaved 16-bit stereo)

### Marquee
- Long text scrolls across the full available width
- Speed follows `y1_a11y_marquee_speed_px()`
