/***************************************************************************
 * InniLib - Unified Innioasis Hardware Abstraction Layer (Y1, Y2 & Future Models)
 *
 * A lightweight, self-contained C library providing direct hardware access
 * for the Innioasis Y1 digital audio player without requiring Rockbox.
 *
 * Subsystems covered:
 *   - Core / System / Logging / Power / Battery (/mnt/sdcard/.system)
 *   - Framebuffer Display (480x360 native & 320x240 classic area-scaled)
 *   - Backlight & Kernel Early-Suspend / Late-Resume Power Management
 *   - CPU Frequency Scaling & Dual-Core Hotplug Control
 *   - Click-Wheel, Keypad, 3.5mm Jack (h2w), & Inline Remote (ACCDET) Input
 *   - MT6572 AFE (/dev/eac) + MT6323 PMIC DAC / Headphone Amp / Mic Audio
 *   - MT6627 FM Radio Tuner (/dev/fm)
 *   - Android USB Mass Storage Gadget (/sys/class/android_usb/android0)
 *   - Hardware Video Decoder (Y1 MT6572 /dev/Vcodec, Y2 MT6582 /dev/y2-vdec, future backends)
 ****************************************************************************/

#ifndef INNILIB_H
#define INNILIB_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INNILIB_VERSION_MAJOR 2
#define INNILIB_VERSION_MINOR 1
#define INNILIB_VERSION_PATCH 0

/* =========================================================================
 * System Paths on MicroSD (.system directory)
 * ========================================================================= */
#define INNI_SDCARD_ROOT          "/mnt/sdcard"
#define INNI_SYSTEM_DIR           "/mnt/sdcard/.system"
#define INNI_SYSTEM_LINK          "/.system"
#define INNI_DEBUG_LOG_PATH       "/mnt/sdcard/.system/inni_debug.txt"
#define INNI_BT_DIR               "/mnt/sdcard/.system/bt"
#define INNI_BT_PAIRED_DB_PATH    "/mnt/sdcard/.system/bt_paired.dat"
#define INNI_SYS_LIB_DIR          "/mnt/sdcard/.system/lib"
#define INNI_SYS_BIN_DIR          "/mnt/sdcard/.system/bin"
#define INNI_VIDEO_CACHE_DIR      "/mnt/sdcard/.system/video_cache"
#define INNI_ANDROID_RAMDISK_PATH "/mnt/sdcard/.system/ramdisk_android.cpio.gz"

/* =========================================================================
 * 1. Core, Sysfs, Logging, Power & Battery
 * ========================================================================= */

/** Initialize all basic liby1 subsystems (display, backlight, input, audio). */
int  inni_init(void);

/** Shut down liby1 subsystems cleanly. */
void inni_shutdown(void);

/** Runtime device identity (e.g. "y1"/"Innioasis Y1", "y2"/"Innioasis Y2"). */
const char *inni_device_id(void);
const char *inni_device_name(void);

/** Supported Innioasis hardware models. */
enum inni_device_model {
    INNI_MODEL_UNKNOWN = 0,
    INNI_MODEL_Y1      = 1, /* MediaTek MT6572 + MT6323 + MT6627 */
    INNI_MODEL_Y2      = 2, /* MediaTek MT6582 + MT6323 + MT6627 + CS43131 */
    INNI_MODEL_GENERIC = 99 /* Future / generic Linux DAP fallback */
};

/** Running Linux kernel flavor detected at runtime. */
enum inni_kernel_kind {
    INNI_KERNEL_UNKNOWN    = 0,
    INNI_KERNEL_LEGACY_34  = 1, /* Stock Android 3.4 kernel (Y1 transition fallback) */
    INNI_KERNEL_NUGGET_618 = 2  /* Nugget Linux 6.18.56 kernel (Y1 & Y2 primary) */
};

/** Hardware video decoder backend selected at runtime. */
enum inni_video_backend {
    INNI_VIDEO_BACKEND_NONE    = 0, /* No hardware video decoder backend */
    INNI_VIDEO_BACKEND_Y1_MTK  = 1, /* Y1 MT6572 /dev/Vcodec + stock Bionic helper */
    INNI_VIDEO_BACKEND_Y2_VDEC = 2  /* Y2 MT6582 /dev/y2-vdec */
};

/** Video codecs understood by the unified hardware video API. */
enum inni_video_codec {
    INNI_VIDEO_CODEC_H264  = 0,
    INNI_VIDEO_CODEC_MPEG4 = 1
};

#define INNI_VIDEO_CODEC_MASK_H264   (1u << INNI_VIDEO_CODEC_H264)
#define INNI_VIDEO_CODEC_MASK_MPEG4  (1u << INNI_VIDEO_CODEC_MPEG4)

/** Runtime hardware capability descriptor — query this instead of #ifdefs! */
struct inni_device_caps {
    enum inni_device_model model;
    enum inni_kernel_kind  kernel_kind;
    char     id[16];               /* "y1", "y2", "generic" */
    char     name[48];             /* "Innioasis Y1", "Innioasis Y2", ... */
    char     soc[32];              /* "MT6572", "MT6582", ... */
    char     kernel_release[64];   /* uname().release */
    int      fb_width;             /* Native display width (e.g. 480) */
    int      fb_height;            /* Native display height (e.g. 360) */
    int      fb_dpi;               /* Native display DPI (e.g. 165) */
    int      cpu_cores;            /* Online/present CPU count (2 on Y1, 4 on Y2) */
    bool     has_wifi;
    bool     has_bt;
    bool     has_fm;
    bool     has_speaker;          /* Internal loudspeaker (Y2) */
    bool     has_haptics;          /* Vibration motor / haptic actuator */
    bool     has_clickwheel;       /* Capacitive clickwheel */
    bool     has_internal_storage; /* Dedicated internal storage partition (Y2) */
    char     sdcard_root[64];      /* "/mnt/sdcard" or "/media/sd" */
    char     internal_root[64];    /* "/mnt/internal" or "/media/internal" or "" */
    char     system_dir[64];       /* "/mnt/sdcard/.system" */

    /* Hardware video decoder capabilities (appended for ABI compatibility). */
    bool     has_hw_video;         /* SoC has a supported hardware video decoder */
    uint32_t video_codec_mask;     /* INNI_VIDEO_CODEC_MASK_* bits */
    enum inni_video_backend video_backend; /* Selected runtime backend */
    int      video_max_width;      /* Maximum coded width */
    int      video_max_height;     /* Maximum coded height */
    int      video_max_refs;       /* Maximum reference frames kept by decoder */
    int      video_max_frames;     /* Maximum frame slots available */
};

/** Query runtime device & kernel capabilities (safe before inni_init()). */
const struct inni_device_caps *inni_get_caps(void);
enum inni_device_model inni_device_model(void);
enum inni_kernel_kind  inni_kernel_kind(void);
bool        inni_kernel_is_nugget(void);
const char *inni_backend_name(void);
const char *inni_sdcard_root(void);
const char *inni_internal_root(void);
const char *inni_system_dir(void);

/** Low-level sysfs/procfs helpers. */
bool inni_sysfs_write(const char *path, const char *val);
bool inni_sysfs_write_int(const char *path, int val);
bool inni_sysfs_read(const char *path, char *buf, size_t size);
bool inni_sysfs_read_int(const char *path, int *out_val);

/** Debug logging (writes to stdout, /dev/kmsg, and /mnt/sdcard/.system/inni_debug.txt). */
void inni_log_set_enabled(bool enabled);
bool inni_log_is_enabled(void);
void inni_log_raw(const char *msg, size_t len);
void inni_log(const char *msg);
void inni_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Battery and power supply telemetry. */
int  inni_battery_percent(void);       /* 0..100 % */
int  inni_battery_voltage_mv(void);    /* Millivolts (e.g. 3850) */
int  inni_battery_current_ma(void);    /* Milliamps */
bool inni_battery_is_charging(void);
bool inni_power_usb_online(void);      /* True if USB or AC power is connected */
bool inni_power_usb_data_online(void); /* True only if USB data port (/sys/class/power_supply/usb/online) is connected */
bool inni_vibrate_available(void);
void inni_vibrate(int ms);

/** System power control. */
void inni_sys_poweroff(void) __attribute__((noreturn));
void inni_sys_reboot(void) __attribute__((noreturn));

/* =========================================================================
 * 2. Display (Framebuffer) & Backlight / Sleep Management
 * ========================================================================= */

#define INNI_FB_WIDTH         480
#define INNI_FB_HEIGHT        360
#define INNI_CLASSIC_WIDTH    320
#define INNI_CLASSIC_HEIGHT   240

/** Pixel blend callback used for optional UI transition fading. */
typedef uint16_t (*inni_pixel_blend_fn)(int x, int y, uint16_t cur_px, void *user);

/** Open and map /dev/graphics/fb0 and power on the MT6572 display controller. */
int  inni_fb_init(void);
void inni_fb_close(void);
bool inni_fb_is_ready(void);

/** Get hardware framebuffer geometry and direct pointer. */
int      inni_fb_width(void);
int      inni_fb_height(void);
int      inni_fb_bpp(void);
int      inni_fb_stride(void);
uint8_t *inni_fb_mmap_ptr(void);

/** Trigger MTK hardware overlay pan/refresh (FBIOPAN_DISPLAY). */
void inni_fb_flip(void);

/** Enable/disable display controller eco_mode (/proc/dispsys/eco_mode). */
void inni_fb_set_eco_mode(bool eco_on);

/** Set display refresh FPS cap (<0 = uncapped, 0 = static/0 FPS, 1..60 = cap). */
void inni_fb_set_fps_cap(int fps);
int  inni_fb_get_fps_cap(void);

/** Night Shift (mode: 0=Off, 1=On, 2=Auto; intensity: 0..100%; start/end: 0..23h). */
void inni_display_set_night_shift(int mode, int intensity_pct, int start_hour, int end_hour);
void inni_display_get_night_shift(int *mode, int *intensity_pct, int *start_hour, int *end_hour);

/** Extra software dimming (0..80%) for lower brightness below hardware 1/255. */
void inni_display_set_extra_dim(int pct);
int  inni_display_get_extra_dim(void);

/**
 * Display accessibility & software picture controls (applied to RGB565 & XRGB8888):
 * - invert: 0=Off, 1=Invert colors
 * - color_filter: 0=Off, 1=Grayscale, 2=Protanopia, 3=Deuteranopia, 4=Tritanopia
 * - overlay_mode: 0=Off, 1=Red, 2=Amber, 3=Green, 4=Blue, 5=Sepia
 * - overlay_opacity: 0..80%
 * - sw_contrast: 50..200% (100=normal)
 * - sw_brightness: -50..+50 (0=normal)
 */
void inni_display_set_color_fx(int invert, int color_filter, int overlay_mode,
                             int overlay_opacity, int sw_contrast, int sw_brightness);
void inni_display_get_color_fx(int *invert, int *color_filter, int *overlay_mode,
                             int *overlay_opacity, int *sw_contrast, int *sw_brightness);

/** Convert 16-bit RGB565 pixel to 32-bit hardware XRGB8888 format via LUT. */
uint32_t inni_fb_rgb565_to_xrgb8888(uint16_t px);

/**
 * Blit a 16-bit RGB565 source buffer (stride = src_stride_px pixels) to the
 * 480x360 hardware framebuffer and trigger a display refresh.
 */
void inni_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px,
                            int x, int y, int width, int height,
                            inni_pixel_blend_fn blend_cb, void *blend_user);

/**
 * Blit a 320x240 16-bit RGB565 buffer scaled smoothly (2x2 -> 3x3 area average)
 * onto the 480x360 hardware framebuffer.
 */
void inni_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px,
                                      int x, int y, int width, int height,
                                      inni_pixel_blend_fn blend_cb, void *blend_user);

/** Blit a full 480x360 16-bit RGB565 frame. */
void inni_fb_present_rgb565(const uint16_t *pixels_480x360);

/** Blit a full 480x360 32-bit XRGB8888 frame. */
void inni_fb_present_xrgb8888(const uint32_t *pixels_480x360);

/**
 * Load and display a 480x360x4 (.raw BGRA) splash screen by name.
 * Searches /.system/<name>.raw, /mnt/sdcard/.system/<name>.raw,
 * /.rockbox/<name>.raw, and /etc/<name>.raw.
 * Optionally copies a downsampled RGB565 representation into out_fb16.
 */
bool inni_fb_display_raw_screen(const char *name, uint16_t *out_fb16,
                              int fb16_stride_px, bool classic_320x240);

/** Hardware backlight control (/sys/class/leds/lcd-backlight/brightness). */
void inni_backlight_set_raw(int val_0_to_255);     /* Direct 0..255 */
void inni_backlight_set_percent(int pct_0_to_100); /* 0..100% */
int  inni_backlight_get_raw(void);

/** Kernel early_suspend ('mem') and late_resume ('on') screen power state. */
void inni_display_enter_early_suspend(void);
void inni_display_exit_early_suspend(void);
bool inni_display_is_early_suspended(void);

/**
 * Dynamic Refresh Rate (/proc/y1_refresh via nugget_refresh.ko).
 * When enabled, runs 60 Hz during UI activity/flips and drops to 20 Hz
 * when static/idle. Restores stock boot timings when disabled or suspended.
 */
void inni_display_set_dynamic_refresh(bool enabled);
bool inni_display_get_dynamic_refresh(void);
void inni_display_set_refresh_hz(int hz); /* 0 = restore stock default */
void inni_display_notify_activity(void);
void inni_power_set_idle_sleep(bool allow_suspend);
bool inni_power_is_mem_suspended(void);
unsigned long inni_input_read_wake_irq_count(void);

/* =========================================================================
 * 3. CPU Frequency & Core Hotplug Control
 * ========================================================================= */

enum inni_cpu_mode_id {
    INNI_CPU_MODE_DYNAMIC     = 0, /* Ondemand 390 MHz - 1001 MHz */
    INNI_CPU_MODE_POWERSAVE   = 1, /* Fixed 390 MHz (Lowest VCORE 1.05V) */
    INNI_CPU_MODE_BALANCED    = 2, /* Fixed 1001 MHz */
    INNI_CPU_MODE_PERFORMANCE = 3, /* Fixed 1209 MHz */
    INNI_CPU_MODE_TURBO       = 4  /* Fixed 1300 MHz */
};

void inni_cpu_set_mode(int mode);
int  inni_cpu_get_mode(void);
void inni_cpu_set_workload_hint(bool ui_burst, bool bt_stream);
void inni_cpu_set_dual_core(bool dual_core);
bool inni_cpu_is_dual_core(void);
int  inni_cpu_get_freq_mhz(void);
void inni_cpu_set_screen_off_clamp(bool screen_off);
void inni_cpu_boost_for_conversion(bool enable);

/* =========================================================================
 * 4. Input (Click-Wheel, Buttons, Touch Scan, Headphone Jack)
 * ========================================================================= */

/* Logical button bitmask for standalone applications */
#define INNI_BTN_NONE         0x0000
#define INNI_BTN_SELECT       0x0001
#define INNI_BTN_MENU         0x0002
#define INNI_BTN_LEFT         0x0004
#define INNI_BTN_RIGHT        0x0008
#define INNI_BTN_SCROLL_FWD   0x0010
#define INNI_BTN_SCROLL_BACK  0x0020
#define INNI_BTN_PLAY         0x0040
#define INNI_BTN_HEADSET_MFB  0x0080
#define INNI_BTN_HEADSET_LONG 0x0100
#define INNI_BTN_POWER        0x0200 /* Y2 dedicated Power button (Y1 has no Power button) */

struct inni_input_event {
    int      keycode;     /* Raw Linux input_event code */
    int      value;       /* 1 = press, 0 = release, 2 = repeat */
    uint32_t button;      /* Mapped INNI_BTN_* flag */
    bool     is_accdet;   /* True if emitted by headset ACCDET input device */
};

/** Open all /dev/input/event* devices for standalone polling. */
int  inni_input_init(void);
void inni_input_close(void);

/** Poll for the next button or wheel event (timeout_ms: 0=non-blocking, -1=infinite). */
int  inni_input_poll(struct inni_input_event *out_ev, int timeout_ms);

/** Map a raw Linux keycode on the Y1 to a INNI_BTN_* mask. */
uint32_t inni_input_map_keycode(int keycode);

/** Enable or disable touch-wheel scanning (/proc/tpd_keys_enable). */
void inni_input_set_touch_scanning(bool enabled);

/**
 * 8-pad capacitive wheel sensing (/proc/y1_wheel_pads, 16 half-pad steps/turn).
 * Enabling selects live pad mode; disabling explicitly puts the wheel MCU to
 * sleep. Falls back transparently to standard EV_KEY step keys when unavailable.
 */
bool inni_wheel_pads_available(void);
void inni_wheel_pads_set_enabled(bool enable);
bool inni_wheel_pads_is_enabled(void);
int  inni_wheel_pads_read_mask(void);
bool inni_wheel_pads_is_touched(void);
int  inni_wheel_pads_poll_delta(int *out_steps, int steps_per_rev);
int  inni_wheel_pads_get_angle_q4(void);  /* 0..4095 (0..360 deg), -1 if untouched */
int  inni_wheel_pads_get_angle_deg(void); /* 0..359 deg, -1 if untouched */
int  inni_wheel_pads_get_raw_velocity(void);
bool inni_wheel_pads_is_fast_scroll(void);
int  inni_wheel_pads_abc_step_divider(void);
uint32_t inni_wheel_pads_get_touch_gen(void);
void inni_wheel_pads_flush_pending(void);

/**
 * System-wide Smooth Clickwheel configuration (managed by ConfigApp,
 * enforced centrally by liby1 across Rockbox, MeUI, and ConfigApp).
 */
struct inni_wheel_config {
    int smooth_enabled; /* 0 = Off, 1 = On */
    int touch_for_btn;  /* 0 = Off, 1 = Require capacitive touch for wheel buttons */
    int speed;          /* 1..5 (default 3 = Normal / 16 steps per revolution) */
    int accel;          /* 0..3 (0=Off, 1=Low, 2=Medium, 3=High) */
    int inertia;        /* 0..3 (0=Off, 1=Low, 2=Medium, 3=High) */
};
void inni_wheel_reload_config(void);
void inni_wheel_get_config(struct inni_wheel_config *out);
bool inni_wheel_button_allowed(uint32_t btn);

/** Headphone jack detection (/sys/class/switch/h2w/state: 0=none, 1=4-pole mic, 2=3-pole). */
int  inni_jack_get_raw_state(void);
bool inni_jack_is_inserted(void);
bool inni_jack_has_mic(void);
bool inni_jack_is_settled(uint32_t settle_ms);

/* =========================================================================
 * 5. Audio (MT6572 /dev/eac AFE + MT6323 PMIC DAC / Headphone Amp / ADC)
 * ========================================================================= */

enum inni_audio_rec_source {
    INNI_REC_SOURCE_INTERNAL_MIC  = 0,
    INNI_REC_SOURCE_HEADPHONE_MIC = 1,
    INNI_REC_SOURCE_LINE_FM       = 2
};

/** Open and configure /dev/eac, AFE clocks, 64KB DL1 DMA, and MT6323 Headphone Amp. */
int  inni_audio_open(unsigned long sample_rate);
void inni_audio_close(void);
void inni_audio_reinit_if_open(void);
void inni_audio_mark_suspended(bool full_mem_suspend);
bool inni_audio_is_open(void);
int  inni_audio_get_fd(void);

/** Program hardware sample rate (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000). */
bool inni_audio_set_sample_rate(unsigned long sample_rate);
unsigned long inni_audio_get_sample_rate(void);

/** Set MT6323 PMIC Headphone Amplifier analog PGA gain index (0..7, 2dB/step). */
void inni_audio_set_hp_analog_gain(int idx_l, int idx_r);

/** Pause or resume AFE DL1 DMA transfer without powering down the headphone amp. */
void inni_audio_set_dma_running(bool running);

/** Immediately flush/discard stale queued PCM in the hardware DMA buffer without closing the DAC. */
void inni_audio_flush(void);

/** Write 16-bit stereo interleaved PCM frames to /dev/eac with 4-byte frame alignment. */
ssize_t inni_audio_write_pcm(const void *pcm_stereo_s16, size_t bytes);

/** Configure MT6572 SPM deep-idle CPU powerdown state (disable cpupdn during active DMA). */
bool inni_audio_set_deep_idle(bool allow_cpu_powerdown);

/** Hold or release the "y1play" kernel wakelock. */
void inni_audio_wake_lock(bool hold);

/** Configure MT6323 PMIC analog recording mux & mic bias. */
void inni_audio_enable_recording_path(enum inni_audio_rec_source source);
void inni_audio_disable_recording_path(void);
void inni_audio_set_recording_pga_db(int gain_db);

/** Start/read/stop MT6572 AFE Uplink (VUL / AWB) PCM recording via /dev/eac. */
bool inni_audio_rec_start(enum inni_audio_rec_source source, unsigned long sample_rate);
ssize_t inni_audio_rec_read(void *pcm_stereo_s16, size_t bytes);
void inni_audio_rec_stop(void);
bool inni_audio_rec_is_active(void);

/** Route MT6627 FM I2S / MRG audio to MT6572 AFE Downlink (headphones). */
void inni_audio_set_fm_route(bool enable);
/** Set FM digital gain in centibels (-740 = mute .. 0 = 0 dB). */
void inni_audio_set_fm_volume_cb(int vol_cb);

/** Low-latency hardware Transparency Mode (wired earphone TRRS mic -> headphone DAC).
 *  Does not support Bluetooth; returns false if BT TX is connected or no wired headphones. */
bool inni_audio_set_transparency(bool enable, int level_pct);
bool inni_audio_get_transparency(void);
void inni_audio_set_transparency_volume(int level_pct);
void inni_audio_on_jack_unplug(void);
void inni_audio_on_jack_settled(void);

/** Active audio output route (Headphone, Bluetooth, or External Speaker). */
enum inni_audio_route {
    INNI_AUDIO_ROUTE_HEADPHONE = 0,
    INNI_AUDIO_ROUTE_BLUETOOTH = 1,
    INNI_AUDIO_ROUTE_SPEAKER   = 2
};

/** External Speaker HAL (disabled by default; when disabled, device support is removed
 *  so no app or driver path can enable it). Separate volume from Headphone & Bluetooth. */
bool inni_audio_speaker_is_supported(void);
void inni_audio_set_speaker_support_enabled(bool enabled);
bool inni_audio_set_speaker_active(bool active);
bool inni_audio_is_speaker_active(void);
void inni_audio_set_speaker_volume_pct(int pct);
int  inni_audio_get_speaker_volume_pct(void);
enum inni_audio_route inni_audio_get_active_route(void);

/** Unified per-route volume HAL (Headphone, Bluetooth, External Speaker).
 *  Keeps each output route's volume independent and notifies apps on route switch. */
int  inni_audio_get_route_volume_pct(enum inni_audio_route route);
void inni_audio_set_route_volume_pct(enum inni_audio_route route, int pct);
int  inni_audio_get_active_volume_pct(void);
void inni_audio_set_active_volume_pct(int pct);
bool inni_audio_poll_route_change(enum inni_audio_route *new_route_out, int *new_vol_pct_out);

/** Direct MT6323 PMIC analog register & MT6572 AFE register access via /dev/eac. */
int  inni_pmic_read_reg(uint32_t offset);
int  inni_pmic_write_reg(uint32_t offset, uint32_t val, uint32_t mask);
int  inni_afe_write_reg(uint32_t offset, uint32_t val, uint32_t mask);
void inni_pmic_tune_accdet_debounce(void);

/* =========================================================================
 * 6. FM Radio Tuner (MT6572 / MT6627 /dev/fm)
 * ========================================================================= */

int  inni_fm_power(bool on);
bool inni_fm_is_powered(void);
int  inni_fm_tune(int freq_hz); /* e.g. 87500000 to 108000000 */
int  inni_fm_seek(int freq_hz, bool up);
int  inni_fm_get_freq(void);
int  inni_fm_set_volume(int vol_0_15);
int  inni_fm_set_mute(bool mute);
bool inni_fm_is_muted(void);
int  inni_fm_get_rssi(void);
bool inni_fm_is_tuned(void);
int  inni_fm_set_mono(bool mono);
bool inni_fm_is_stereo(void);

/* =========================================================================
 * 7. USB Mass Storage Gadget (/sys/class/android_usb/android0)
 * ========================================================================= */

bool inni_usb_attach_mass_storage(void);
void inni_usb_detach_mass_storage(void);
bool inni_usb_is_storage_attached(void);
bool inni_usb_check_host_ejected(void);
bool inni_usb_reattach_if_ejected(void);
bool inni_usb_is_serial_active(void);
void inni_usb_tune_performance(bool enable);
/* Set system clock, hardware RTC, and 64-bit persistent rtc.dat (Y2038-safe). */
bool inni_rtc_set_time(int64_t t);
/* Read current 64-bit Unix epoch seconds (Y2038-safe even on 32-bit Linux 3.4). */
int64_t inni_rtc_get_time(void);
bool inni_usb_sync_clock_from_sdcard(void);

/* =========================================================================
 * 8. iPod USB Mode (iPod 5.5G Spoofing & Native iTunesDB Support)
 * ========================================================================= */

void inni_usb_set_ipod_mode(bool enabled);
bool inni_usb_get_ipod_mode(void);

bool inni_ipod_ensure_device_files(void);

struct inni_ipod_ramcache_tag {
    int      tag;
    int32_t  entry_count;
    uint8_t *data;
    size_t   size;
};

struct inni_ipod_ramcache_data {
    int32_t  entry_count;
    void    *indices;
    size_t   indices_size;
    struct inni_ipod_ramcache_tag tags[24];
    int      num_tags;
    size_t   total_datasize;
};

bool inni_ipod_native_is_active(void);
void inni_ipod_native_invalidate(void);

bool inni_ipod_native_load_ramcache(struct inni_ipod_ramcache_data *out);
void inni_ipod_native_free_ramcache(struct inni_ipod_ramcache_data *data);

bool inni_ipod_native_record_play(const char *rb_path, uint32_t play_delta,
                                uint32_t unix_time, uint32_t bookmark_ms);
bool inni_ipod_native_record_rating(const char *rb_path, int rating_rb);
bool inni_ipod_native_record_favorite(const char *rb_path, bool is_favorite);

bool inni_ipod_native_has_albumart(const char *rb_path);
bool inni_ipod_native_load_albumart_rgb565(const char *rb_path,
                                          uint16_t **out_rgb565,
                                          int *out_w, int *out_h);

int inni_ipod_native_playlist_count(void);
const char *inni_ipod_native_playlist_name(int pl_idx);
int inni_ipod_native_playlist_track_count(int pl_idx);
const char *inni_ipod_native_playlist_track_path(int pl_idx, int tr_idx);
bool inni_ipod_native_save_playlist(int pl_idx, const char **track_paths, int track_count);

struct inni_ipod_video_info {
    char     rb_path[256];
    char     title[128];
    char     tv_show[128];
    char     artist[128];
    uint32_t duration_ms;
    uint32_t media_type; /* 0x02=Movie, 0x40=TV Show, 0x20=Music Video */
    uint16_t season;
    uint16_t episode;
    uint16_t year;
};

int  inni_ipod_native_video_count(void);
bool inni_ipod_native_video_get(int idx, struct inni_ipod_video_info *out);

struct inni_ipod_photo_info {
    uint32_t photo_id;
    uint16_t width;
    uint16_t height;
    uint32_t timestamp;
    char     name[64];
};

struct inni_ipod_photo_album_info {
    char     name[96];
    int      photo_count;
    bool     is_master;
};

int  inni_ipod_photo_count(void);
bool inni_ipod_photo_get_info(int idx, struct inni_ipod_photo_info *out);
bool inni_ipod_photo_load_rgb565(int idx, uint16_t **out_rgb565, int *out_w, int *out_h);
int  inni_ipod_photo_album_count(void);
bool inni_ipod_photo_album_get_info(int album_idx, struct inni_ipod_photo_album_info *out);
int  inni_ipod_photo_album_get_photo_index(int album_idx, int item_idx);

/* =========================================================================
 * 9. Bluetooth (MT6572 CONNSYS /dev/stpwmt & /dev/stpbt)
 * ========================================================================= */

#define INNI_BT_MAX_DEVICES 16
#define INNI_BT_RECEIVER_ART_PATH "/mnt/sdcard/.rockbox/albumart/bt-receiver.jpg"

enum inni_bt_state {
    INNI_BT_STATE_OFF = 0,
    INNI_BT_STATE_INIT,
    INNI_BT_STATE_IDLE,
    INNI_BT_STATE_SCANNING,
    INNI_BT_STATE_CONNECTING,
    INNI_BT_STATE_CONNECTED,
    INNI_BT_STATE_STREAMING,
    INNI_BT_STATE_ERROR
};

enum inni_bt_codec {
    INNI_BT_CODEC_SBC = 0,
    INNI_BT_CODEC_SBC_XQ = 1,
    INNI_BT_CODEC_AAC = 2
};

struct inni_bt_device {
    uint8_t bdaddr[6]; /* Little-endian HCI order */
    char    name[64];
    int8_t  rssi;
    bool    paired;
    bool    connected;
    uint8_t link_key[16];
    uint8_t key_type;
    char    pin[16];
    int     volume;          /* Remembered source volume for this device (-1000 = unset) */
    int     receiver_volume; /* Remembered receiver volume for this device (-1000 = unset) */
    uint8_t codec;           /* Remembered codec (enum inni_bt_codec, default INNI_BT_CODEC_SBC) */
};

enum inni_bt_receiver_command {
    INNI_BT_RECEIVER_PLAY_PAUSE,
    INNI_BT_RECEIVER_NEXT,
    INNI_BT_RECEIVER_PREVIOUS,
    INNI_BT_RECEIVER_SEEK_FORWARD,
    INNI_BT_RECEIVER_SEEK_BACKWARD
};

struct inni_bt_callbacks {
    void   (*on_audio_connect)(void);
    void   (*on_audio_disconnect)(void);
    void   (*on_receiver_mode_changed)(bool enabled);
    void   (*on_receiver_stream_state)(bool active, unsigned long sample_rate);
    size_t (*on_receiver_pcm)(const int16_t *samples, size_t frames);
    void   (*on_avrcp_passthrough)(uint8_t op_id);
};

void inni_bt_set_callbacks(const struct inni_bt_callbacks *cbs);
void inni_bt_set_receiver_auto_connect(bool enable);

void inni_bt_init(void);
void inni_bt_set_enabled(bool enable);
bool inni_bt_is_enabled(void);
void inni_bt_set_receiver_mode(bool enable);
bool inni_bt_is_receiver_mode(void);
bool inni_bt_receiver_send_control(enum inni_bt_receiver_command command);
enum inni_bt_state inni_bt_get_state(void);
const char *inni_bt_get_status_str(void);
const char *inni_bt_get_connected_name(void);

int  inni_bt_start_scan(void);
bool inni_bt_is_scanning(void);
int  inni_bt_get_devices(struct inni_bt_device *out_devs, int max_devs);
int  inni_bt_get_paired_devices(struct inni_bt_device *out_devs, int max_devs);
int  inni_bt_get_new_devices(struct inni_bt_device *out_devs, int max_devs);

int  inni_bt_connect_device(const uint8_t bdaddr[6]);
int  inni_bt_connect_device_with_pin(const uint8_t bdaddr[6], const char *pin);
void inni_bt_disconnect(void);
void inni_bt_forget_device(const uint8_t bdaddr[6]);

bool inni_bt_a2dp_is_streaming(void);
void inni_bt_a2dp_request_resume(void);
uint8_t inni_bt_receiver_get_play_status(void);
uint32_t inni_bt_receiver_art_generation(void);
void inni_bt_a2dp_write_pcm(const void *buf, size_t bytes, unsigned long sampr);
size_t inni_bt_a2dp_get_ring_free(void);

void inni_bt_store_active_volume(int vol);
int  inni_bt_get_active_device_volume(void);
int  inni_bt_get_device_codec(const uint8_t bdaddr[6]);
void inni_bt_set_device_codec(const uint8_t bdaddr[6], int codec);
int  inni_bt_get_active_device_codec(void);
void inni_bt_set_active_device_codec(int codec);
void inni_bt_update_metadata(const char *title, const char *artist,
                           const char *album, uint32_t duration_ms,
                           uint32_t position_ms, uint8_t play_status);
void inni_bt_get_receiver_metadata(char *title, size_t title_size,
                                 char *artist, size_t artist_size,
                                 char *album, size_t album_size);
void inni_bt_get_receiver_play_info(uint8_t *play_status, uint32_t *position_ms,
                                  uint32_t *duration_ms);

bool inni_bt_poll_connection_notify(bool *connected, char *name_buf, size_t name_sz);
bool inni_bt_get_active_bdaddr(uint8_t out_bd[6]);

bool inni_bt_is_connected(void);
void inni_bt_start_mic(void);
void inni_bt_stop_mic(void);
ssize_t inni_bt_read_mic_pcm(void *out_buf, size_t max_bytes);

/* AVRCP 1.4/1.5 Absolute Volume Sync (0..127) */
void inni_bt_set_volume_callback(void (*cb)(uint8_t abs_vol));
bool inni_bt_set_absolute_volume(uint8_t abs_vol);
uint8_t inni_bt_get_absolute_volume(void);
bool inni_bt_has_absolute_volume(void);
int  inni_bt_get_battery_percent(void);
bool inni_bt_get_airpods_battery(int *left_pct, int *right_pct, int *case_pct);
void inni_cpu_set_dynamic_max_mhz(int mhz);
int  inni_cpu_get_dynamic_max_mhz(void);
void inni_power_set_fast_charge(bool enable);
void inni_power_set_charge_limit(int pct);
void inni_power_apply_charge_policy(void);
void inni_audio_set_dma_buffer_kb(int kb);
int  inni_audio_get_dma_buffer_kb(void);

/* UI Sound Effects (Keyclick / Wrap / End / Alert) */
enum inni_sfx_id {
    INNI_SFX_CLICK = 0,
    INNI_SFX_WRAP  = 1,
    INNI_SFX_END   = 2,
    INNI_SFX_ALERT = 3,
};

void inni_sfx_set_config(bool enabled, int volume_pct);
void inni_sfx_get_config(bool *enabled_out, int *volume_pct_out);
void inni_sfx_reload_config(void);
void inni_sfx_play(enum inni_sfx_id id);
void inni_sfx_release_audio(void);

/* Multi-device Connection Management (up to INNI_BT_MAX_CONNECTIONS concurrent links) */
#define INNI_BT_MAX_CONNECTIONS 4

struct inni_bt_conn_info {
    uint8_t  bdaddr[6];
    char     name[64];
    uint16_t handle;
    bool     is_le;
    uint8_t  addr_type; /* 0 = public, 1 = random (LE only) */
    bool     is_audio;  /* true for primary A2DP/AVRCP audio link */
};

int  inni_bt_get_connected_devices(struct inni_bt_conn_info *out_conns, int max_conns);
int  inni_bt_get_connected_count(void);
int  inni_bt_connect_aux_device(const uint8_t bdaddr[6]);
void inni_bt_disconnect_device(const uint8_t bdaddr[6]);

/* Bluetooth 4.0 Low Energy (BLE) + GATT / HOGP (HID over GATT) */
#define INNI_BT_BLE_MAX_DEVICES 24

struct inni_bt_ble_device {
    uint8_t  bdaddr[6];
    uint8_t  addr_type; /* 0 = public, 1 = random */
    char     name[64];
    int8_t   rssi;
    bool     has_hid;   /* Advertises HID-over-GATT service (0x1812) */
    bool     connected;
    uint16_t handle;
};

int  inni_bt_ble_start_scan(void);
void inni_bt_ble_stop_scan(void);
bool inni_bt_ble_is_scanning(void);
int  inni_bt_ble_get_devices(struct inni_bt_ble_device *out_devs, int max_devs);
int  inni_bt_ble_connect(const uint8_t bdaddr[6], uint8_t addr_type);
void inni_bt_ble_disconnect(const uint8_t bdaddr[6]);
bool inni_bt_ble_gatt_write(const uint8_t bdaddr[6], uint16_t handle,
                          const uint8_t *data, size_t len, bool without_response);
bool inni_bt_ble_gatt_read(const uint8_t bdaddr[6], uint16_t handle);
void inni_bt_set_ble_notify_callback(void (*cb)(const uint8_t bdaddr[6],
                                              uint16_t handle,
                                              const uint8_t *data,
                                              size_t len));

/* =========================================================================
 * 10. Wi-Fi (MT6572 CONNSYS /dev/wmtWifi & wlan0)
 * ========================================================================= */

#define INNI_WIFI_MAX_NETWORKS 24
#define INNI_WIFI_DB_PATH      "/mnt/sdcard/.system/wifi_networks.dat"

enum inni_wifi_state {
    INNI_WIFI_STATE_OFF = 0,
    INNI_WIFI_STATE_INIT,
    INNI_WIFI_STATE_DISCONNECTED,
    INNI_WIFI_STATE_SCANNING,
    INNI_WIFI_STATE_CONNECTING,
    INNI_WIFI_STATE_CONNECTED,
    INNI_WIFI_STATE_ERROR
};

struct inni_wifi_network {
    char    ssid[64];
    uint8_t bssid[6];
    int     rssi;       /* dBm, e.g. -55 */
    bool    secured;
    bool    saved;
    bool    connected;
    char    psk[128];
};

void inni_wifi_init(void);
void inni_wifi_set_enabled(bool enable);
bool inni_wifi_is_enabled(void);
enum inni_wifi_state inni_wifi_get_state(void);
const char *inni_wifi_get_status_str(void);
void inni_wifi_get_connected_ssid(char *buf, size_t size);
void inni_wifi_get_ip(char *buf, size_t size);
int  inni_wifi_get_rssi(void);

int  inni_wifi_start_scan(void);
bool inni_wifi_is_scanning(void);
int  inni_wifi_get_networks(struct inni_wifi_network *out_nets, int max_nets);

int  inni_wifi_connect(const char *ssid, const char *psk);
void inni_wifi_disconnect(void);
void inni_wifi_forget(const char *ssid);
void inni_wifi_set_power_save(bool aggressive);

/* =========================================================================
 * 11. Nugget Modules IPC Bus (Software <-> Background Lua Modules Daemon)
 * ========================================================================= */

#define INNI_MOD_EVENT_SOCK_NAME "nugget_mod.sock"

struct inni_mod_track {
    char     title[160];
    char     artist[128];
    char     album[128];
    char     album_artist[128];
    char     path[256];      /* File path or video_id / URI */
    uint32_t duration_ms;
    uint32_t position_ms;
    uint32_t track_num;
    bool     playing;
    bool     explicit_flag;
};

struct inni_mod_cmd {
    char cmd[32];    /* "play","pause","toggle","next","prev","seek","volume","toast","open_url","custom" */
    char arg[256];   /* String argument (toast text, URL, custom payload) */
    int  ival;       /* Integer argument (seek_ms, volume_pct, etc.) */
    char from[48];   /* Source module id */
};

/* Initialize module bus for a Software app (e.g. "meui", "rockbox", "ytm", "browser") */
void inni_mod_init(const char *app_id);
void inni_mod_shutdown(void);

/* Ensure nugget-modd background daemon is running (safe to call from init/ConfigApp/apps) */
void inni_mod_ensure_daemon(void);

/* Publish arbitrary JSON event to nugget-modd (non-blocking, fire-and-forget) */
void inni_mod_publish_raw(const char *json_payload);

/* Publish structured playback & lifecycle events */
void inni_mod_publish_track(const char *event_name, const struct inni_mod_track *tr);
void inni_mod_publish_kv(const char *event_name, const char *key, const char *val);
void inni_mod_publish_int(const char *event_name, const char *key, int val);

/* Control commands for ConfigApp -> nugget-modd */
void inni_mod_send_control(const char *event_name, const char *module_id, const char *action_name);

/* Poll incoming command sent by a Module to this Software app (non-blocking, returns true if cmd received) */
bool inni_mod_poll_cmd(struct inni_mod_cmd *out_cmd);

/* Clean Screen/Input/Audio Takeover handoff between Software and a Module */
bool inni_mod_is_screen_taken(void);
void inni_mod_ack_takeover(void);

/* =========================================================================
 * 12. System-Wide Accessibility Settings (shared across all software)
 * ========================================================================= */
enum inni_hc_mode {
    INNI_HC_OFF   = 0,
    INNI_HC_LIGHT = 1,
    INNI_HC_DARK  = 2,
    INNI_HC_AMBER = 3,
    INNI_HC_MONO  = 4
};

struct inni_a11y_config {
    int  high_contrast_mode; /* 0=Off, 1=Light HC, 2=Dark HC, 3=Amber HC, 4=Monochrome */
    bool reduce_motion;      /* Replace sliding animations with subtle crossfades */
    bool button_shapes;      /* Highlight/underline interactive buttons */
    int  font_scale_pct;     /* 85..130% global font size scale (default 100) */
    int  marquee_speed_px;   /* 45..180 px/s marquee scroll speed (default 90) */
    int  audio_limit_pct;    /* 30..100% max audio output level (default 100) */
    bool mono_audio;         /* Sum L+R channels to mono */
    int  audio_balance;      /* -100 (Left) .. 0 (Center) .. +100 (Right) */
    int  long_press_ms;      /* 300..2000 ms (default 600) */
};

void  inni_a11y_get(struct inni_a11y_config *out);
void  inni_a11y_set(const struct inni_a11y_config *cfg);
void  inni_a11y_reload(void);
bool  inni_a11y_high_contrast(void);
int   inni_a11y_high_contrast_mode(void);
bool  inni_a11y_reduce_motion(void);
bool  inni_a11y_button_shapes(void);
int   inni_a11y_font_scale_pct(void);
float inni_a11y_font_scale(void);
int   inni_a11y_marquee_speed_px(void);
int   inni_a11y_long_press_ms(void);
bool  inni_a11y_audio_dsp_active(void);
void  inni_a11y_process_pcm(int16_t *stereo_s16, size_t frames);

/* =========================================================================
 * 13. System-Wide Keyboard Configuration (shared across all software)
 * ========================================================================= */
enum inni_kbd_layout {
    INNI_KBD_QWERTY = 0,
    INNI_KBD_AZERTY = 1,
    INNI_KBD_QWERTZ = 2,
    INNI_KBD_DVORAK = 3
};

enum inni_kbd_lang_id {
    INNI_KBD_LANG_ID_EN = 0,
    INNI_KBD_LANG_ID_KO = 1,
    INNI_KBD_LANG_ID_ZH = 2,
    INNI_KBD_LANG_ID_COUNT
};

struct inni_kbd_config {
    int      layout;             /* enum inni_kbd_layout */
    uint32_t enabled_langs_mask; /* Bitmask of (1u << enum inni_kbd_lang_id) */
};

void        inni_kbd_get(struct inni_kbd_config *out);
void        inni_kbd_set(const struct inni_kbd_config *cfg);
int         inni_kbd_lang_count(void);
const char *inni_kbd_lang_name(int lang_id);
const char *inni_kbd_lang_short(int lang_id);
int         inni_kbd_enabled_count(uint32_t mask);
int         inni_kbd_first_enabled_lang(uint32_t mask);
int         inni_kbd_next_enabled_lang(uint32_t mask, int cur_lang);
/* page: 0 = typing (letters), 1 = symbols/numbers. shift_state: 0 = normal, 1/2 = shifted */
const char *const *inni_kbd_row_keys_lang(int layout, int lang_id, int page, int shift_state,
                                        int row, int *out_count);

/* =========================================================================
 * 14. Hardware Video Decoder (Y1 MT6572, Y2 MT6582 & Future Backends)
 *
 * The decoder consumes one complete Annex B access unit per call and returns
 * planar YUV420P frames. Codec headers are parsed by InniLib on Y2 (H.264
 * SPS/PPS and MPEG-4 Part 2 VOL/VOP). On Y1, extradata (or the first packet)
 * must carry Annex B SPS/PPS for the stock MT6572 H.264 helper.
 *
 * Frame order follows the backend: Y1 helper output is display order; Y2
 * returns pictures in decode order (caller reorders B pictures if needed).
 * Frame pointers stay valid until the next decode, flush or close on the same
 * decoder. Buffers are visible-size planar YUV420P (cropping is applied).
 * Functions return 0 or 1 on success and negative errno values on failure.
 * ========================================================================= */

/** Pixel layout of a decoded frame. */
enum inni_video_format {
    INNI_VIDEO_FMT_NONE    = 0,
    INNI_VIDEO_FMT_YUV420P = 1
};

#define INNI_VIDEO_FRAME_CORRUPT  0x01u /* Hardware reported a partial/bad picture */
#define INNI_VIDEO_FRAME_KEYFRAME 0x02u /* IDR / I picture */

/** Decoder configuration passed to inni_video_open(). */
struct inni_video_config {
    enum inni_video_codec codec;
    int      width;              /* Optional hint; Y2 parses coded size from headers */
    int      height;             /* Optional hint */
    const uint8_t *extradata;    /* Annex B SPS/PPS, avcC box, or MPEG-4 VOL */
    size_t   extradata_size;
    int      max_frames;         /* Frame slots (0 = backend default, Y2 4..24) */
    unsigned flags;              /* Reserved, must be 0 */
};

/** One decoded picture in planar YUV420P layout. */
struct inni_video_frame {
    enum inni_video_format format;
    const uint8_t *y;
    const uint8_t *u;
    const uint8_t *v;
    int      y_stride;
    int      u_stride;
    int      v_stride;
    int      width;              /* Visible width after cropping */
    int      height;             /* Visible height after cropping */
    int      coded_width;        /* Coded/aligned width (multiple of 16) */
    int      coded_height;       /* Coded/aligned height (multiple of 16) */
    int64_t  pts_ms;             /* Caller timestamp passed to decode */
    uint32_t sequence;           /* Monotonic output counter */
    uint32_t flags;              /* INNI_VIDEO_FRAME_* */
};

typedef struct inni_video_decoder inni_video_decoder;

/** True when the runtime video backend and its device/helper are usable. */
bool inni_video_available(void);
/** True when the selected backend supports this codec. */
bool inni_video_codec_supported(enum inni_video_codec codec);
/** Selected runtime video backend, and its stable name ("y1-mtk", "y2-vdec", "none"). */
enum inni_video_backend inni_video_backend(void);
const char *inni_video_backend_name(void);

/** Create a decoder session. Returns NULL on allocation failure or unsupported config. */
inni_video_decoder *inni_video_open(const struct inni_video_config *cfg);
/** Submit one access unit (or NULL/0 to poll/drain where supported).
 *  Returns 1 when out_frame is filled, 0 when no picture is ready, <0 on error. */
int inni_video_decode(inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                      int64_t pts_ms, struct inni_video_frame *out_frame);
/** Reset decoder references (next picture should be a keyframe). */
int inni_video_flush(inni_video_decoder *dec);
/** Destroy a decoder session and release all resources. */
void inni_video_close(inni_video_decoder *dec);
/** Human-readable text for a negative return code. */
const char *inni_video_strerror(int rc);

#ifdef __cplusplus
}
#endif

#endif /* INNILIB_H */
