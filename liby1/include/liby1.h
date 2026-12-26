/***************************************************************************
 * liby1 - Innioasis Y1 Hardware Abstraction Layer (MediaTek MT6572 / MT6323)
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
 ****************************************************************************/

#ifndef LIBY1_H
#define LIBY1_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LIBY1_VERSION_MAJOR 1
#define LIBY1_VERSION_MINOR 0
#define LIBY1_VERSION_PATCH 0

/* =========================================================================
 * System Paths on MicroSD (.system directory)
 * ========================================================================= */
#define Y1_SDCARD_ROOT          "/mnt/sdcard"
#define Y1_SYSTEM_DIR           "/mnt/sdcard/.system"
#define Y1_SYSTEM_LINK          "/.system"
#define Y1_DEBUG_LOG_PATH       "/mnt/sdcard/.system/y1_debug.txt"
#define Y1_BT_DIR               "/mnt/sdcard/.system/bt"
#define Y1_BT_PAIRED_DB_PATH    "/mnt/sdcard/.system/bt_paired.dat"
#define Y1_SYS_LIB_DIR          "/mnt/sdcard/.system/lib"
#define Y1_SYS_BIN_DIR          "/mnt/sdcard/.system/bin"
#define Y1_VIDEO_CACHE_DIR      "/mnt/sdcard/.system/video_cache"
#define Y1_ANDROID_RAMDISK_PATH "/mnt/sdcard/.system/ramdisk_android.cpio.gz"

/* =========================================================================
 * 1. Core, Sysfs, Logging, Power & Battery
 * ========================================================================= */

/** Initialize all basic liby1 subsystems (display, backlight, input, audio). */
int  y1_init(void);

/** Shut down liby1 subsystems cleanly. */
void y1_shutdown(void);

/** Runtime device identity (e.g. "y1"/"Innioasis Y1", "y2"/"Innioasis Y2"). */
const char *y1_device_id(void);
const char *y1_device_name(void);

/** Low-level sysfs/procfs helpers. */
bool y1_sysfs_write(const char *path, const char *val);
bool y1_sysfs_write_int(const char *path, int val);
bool y1_sysfs_read(const char *path, char *buf, size_t size);
bool y1_sysfs_read_int(const char *path, int *out_val);

/** Debug logging (writes to stdout, /dev/kmsg, and /mnt/sdcard/.system/y1_debug.txt). */
void y1_log_set_enabled(bool enabled);
bool y1_log_is_enabled(void);
void y1_log_raw(const char *msg, size_t len);
void y1_log(const char *msg);
void y1_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Battery and power supply telemetry. */
int  y1_battery_percent(void);       /* 0..100 % */
int  y1_battery_voltage_mv(void);    /* Millivolts (e.g. 3850) */
int  y1_battery_current_ma(void);    /* Milliamps */
bool y1_battery_is_charging(void);
bool y1_power_usb_online(void);      /* True if USB or AC power is connected */
bool y1_power_usb_data_online(void); /* True only if USB data port (/sys/class/power_supply/usb/online) is connected */
bool y1_vibrate_available(void);
void y1_vibrate(int ms);

/** System power control. */
void y1_sys_poweroff(void) __attribute__((noreturn));
void y1_sys_reboot(void) __attribute__((noreturn));

/* =========================================================================
 * 2. Display (Framebuffer) & Backlight / Sleep Management
 * ========================================================================= */

#define Y1_FB_WIDTH         480
#define Y1_FB_HEIGHT        360
#define Y1_CLASSIC_WIDTH    320
#define Y1_CLASSIC_HEIGHT   240

/** Pixel blend callback used for optional UI transition fading. */
typedef uint16_t (*y1_pixel_blend_fn)(int x, int y, uint16_t cur_px, void *user);

/** Open and map /dev/graphics/fb0 and power on the MT6572 display controller. */
int  y1_fb_init(void);
void y1_fb_close(void);
bool y1_fb_is_ready(void);

/** Get hardware framebuffer geometry and direct pointer. */
int      y1_fb_width(void);
int      y1_fb_height(void);
int      y1_fb_bpp(void);
int      y1_fb_stride(void);
uint8_t *y1_fb_mmap_ptr(void);

/** Trigger MTK hardware overlay pan/refresh (FBIOPAN_DISPLAY). */
void y1_fb_flip(void);

/** Enable/disable display controller eco_mode (/proc/dispsys/eco_mode). */
void y1_fb_set_eco_mode(bool eco_on);

/** Set display refresh FPS cap (<0 = uncapped, 0 = static/0 FPS, 1..60 = cap). */
void y1_fb_set_fps_cap(int fps);
int  y1_fb_get_fps_cap(void);

/** Night Shift (mode: 0=Off, 1=On, 2=Auto; intensity: 0..100%; start/end: 0..23h). */
void y1_display_set_night_shift(int mode, int intensity_pct, int start_hour, int end_hour);
void y1_display_get_night_shift(int *mode, int *intensity_pct, int *start_hour, int *end_hour);

/** Extra software dimming (0..80%) for lower brightness below hardware 1/255. */
void y1_display_set_extra_dim(int pct);
int  y1_display_get_extra_dim(void);

/**
 * Display accessibility & software picture controls (applied to RGB565 & XRGB8888):
 * - invert: 0=Off, 1=Invert colors
 * - color_filter: 0=Off, 1=Grayscale, 2=Protanopia, 3=Deuteranopia, 4=Tritanopia
 * - overlay_mode: 0=Off, 1=Red, 2=Amber, 3=Green, 4=Blue, 5=Sepia
 * - overlay_opacity: 0..80%
 * - sw_contrast: 50..200% (100=normal)
 * - sw_brightness: -50..+50 (0=normal)
 */
void y1_display_set_color_fx(int invert, int color_filter, int overlay_mode,
                             int overlay_opacity, int sw_contrast, int sw_brightness);
void y1_display_get_color_fx(int *invert, int *color_filter, int *overlay_mode,
                             int *overlay_opacity, int *sw_contrast, int *sw_brightness);

/** Convert 16-bit RGB565 pixel to 32-bit hardware XRGB8888 format via LUT. */
uint32_t y1_fb_rgb565_to_xrgb8888(uint16_t px);

/**
 * Blit a 16-bit RGB565 source buffer (stride = src_stride_px pixels) to the
 * 480x360 hardware framebuffer and trigger a display refresh.
 */
void y1_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px,
                            int x, int y, int width, int height,
                            y1_pixel_blend_fn blend_cb, void *blend_user);

/**
 * Blit a 320x240 16-bit RGB565 buffer scaled smoothly (2x2 -> 3x3 area average)
 * onto the 480x360 hardware framebuffer.
 */
void y1_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px,
                                      int x, int y, int width, int height,
                                      y1_pixel_blend_fn blend_cb, void *blend_user);

/** Blit a full 480x360 16-bit RGB565 frame. */
void y1_fb_present_rgb565(const uint16_t *pixels_480x360);

/** Blit a full 480x360 32-bit XRGB8888 frame. */
void y1_fb_present_xrgb8888(const uint32_t *pixels_480x360);

/**
 * Load and display a 480x360x4 (.raw BGRA) splash screen by name.
 * Searches /.system/<name>.raw, /mnt/sdcard/.system/<name>.raw,
 * /.rockbox/<name>.raw, and /etc/<name>.raw.
 * Optionally copies a downsampled RGB565 representation into out_fb16.
 */
bool y1_fb_display_raw_screen(const char *name, uint16_t *out_fb16,
                              int fb16_stride_px, bool classic_320x240);

/** Hardware backlight control (/sys/class/leds/lcd-backlight/brightness). */
void y1_backlight_set_raw(int val_0_to_255);     /* Direct 0..255 */
void y1_backlight_set_percent(int pct_0_to_100); /* 0..100% */
int  y1_backlight_get_raw(void);

/** Kernel early_suspend ('mem') and late_resume ('on') screen power state. */
void y1_display_enter_early_suspend(void);
void y1_display_exit_early_suspend(void);
bool y1_display_is_early_suspended(void);

/**
 * Dynamic Refresh Rate (/proc/y1_refresh via nugget_refresh.ko).
 * When enabled, runs 60 Hz during UI activity/flips and drops to 20 Hz
 * when static/idle. Restores stock boot timings when disabled or suspended.
 */
void y1_display_set_dynamic_refresh(bool enabled);
bool y1_display_get_dynamic_refresh(void);
void y1_display_set_refresh_hz(int hz); /* 0 = restore stock default */
void y1_display_notify_activity(void);
void y1_power_set_idle_sleep(bool allow_suspend);
bool y1_power_is_mem_suspended(void);
unsigned long y1_input_read_wake_irq_count(void);

/* =========================================================================
 * 3. CPU Frequency & Core Hotplug Control
 * ========================================================================= */

enum y1_cpu_mode_id {
    Y1_CPU_MODE_DYNAMIC     = 0, /* Ondemand 390 MHz - 1001 MHz */
    Y1_CPU_MODE_POWERSAVE   = 1, /* Fixed 390 MHz (Lowest VCORE 1.05V) */
    Y1_CPU_MODE_BALANCED    = 2, /* Fixed 1001 MHz */
    Y1_CPU_MODE_PERFORMANCE = 3, /* Fixed 1209 MHz */
    Y1_CPU_MODE_TURBO       = 4  /* Fixed 1300 MHz */
};

void y1_cpu_set_mode(int mode);
int  y1_cpu_get_mode(void);
void y1_cpu_set_dual_core(bool dual_core);
bool y1_cpu_is_dual_core(void);
int  y1_cpu_get_freq_mhz(void);
void y1_cpu_set_screen_off_clamp(bool screen_off);
void y1_cpu_boost_for_conversion(bool enable);

/* =========================================================================
 * 4. Input (Click-Wheel, Buttons, Touch Scan, Headphone Jack)
 * ========================================================================= */

/* Logical button bitmask for standalone applications */
#define Y1_BTN_NONE         0x0000
#define Y1_BTN_SELECT       0x0001
#define Y1_BTN_MENU         0x0002
#define Y1_BTN_LEFT         0x0004
#define Y1_BTN_RIGHT        0x0008
#define Y1_BTN_SCROLL_FWD   0x0010
#define Y1_BTN_SCROLL_BACK  0x0020
#define Y1_BTN_PLAY         0x0040
#define Y1_BTN_HEADSET_MFB  0x0080
#define Y1_BTN_HEADSET_LONG 0x0100

struct y1_input_event {
    int      keycode;     /* Raw Linux input_event code */
    int      value;       /* 1 = press, 0 = release, 2 = repeat */
    uint32_t button;      /* Mapped Y1_BTN_* flag */
    bool     is_accdet;   /* True if emitted by headset ACCDET input device */
};

/** Open all /dev/input/event* devices for standalone polling. */
int  y1_input_init(void);
void y1_input_close(void);

/** Poll for the next button or wheel event (timeout_ms: 0=non-blocking, -1=infinite). */
int  y1_input_poll(struct y1_input_event *out_ev, int timeout_ms);

/** Map a raw Linux keycode on the Y1 to a Y1_BTN_* mask. */
uint32_t y1_input_map_keycode(int keycode);

/** Enable or disable touch-wheel scanning (/proc/tpd_keys_enable). */
void y1_input_set_touch_scanning(bool enabled);

/**
 * 8-pad capacitive wheel sensing (/proc/y1_wheel_pads, 16 half-pad steps/turn).
 * Enabling selects live pad mode; disabling explicitly puts the wheel MCU to
 * sleep. Falls back transparently to standard EV_KEY step keys when unavailable.
 */
bool y1_wheel_pads_available(void);
void y1_wheel_pads_set_enabled(bool enable);
bool y1_wheel_pads_is_enabled(void);
int  y1_wheel_pads_read_mask(void);
bool y1_wheel_pads_is_touched(void);
int  y1_wheel_pads_poll_delta(int *out_steps, int steps_per_rev);
int  y1_wheel_pads_get_angle_q4(void);  /* 0..4095 (0..360 deg), -1 if untouched */
int  y1_wheel_pads_get_angle_deg(void); /* 0..359 deg, -1 if untouched */
int  y1_wheel_pads_get_raw_velocity(void);
bool y1_wheel_pads_is_fast_scroll(void);
int  y1_wheel_pads_abc_step_divider(void);
uint32_t y1_wheel_pads_get_touch_gen(void);
void y1_wheel_pads_flush_pending(void);

/**
 * System-wide Smooth Clickwheel configuration (managed by ConfigApp,
 * enforced centrally by liby1 across Rockbox, MeUI, and ConfigApp).
 */
struct y1_wheel_config {
    int smooth_enabled; /* 0 = Off, 1 = On */
    int touch_for_btn;  /* 0 = Off, 1 = Require capacitive touch for wheel buttons */
    int speed;          /* 1..5 (default 3 = Normal / 16 steps per revolution) */
    int accel;          /* 0..3 (0=Off, 1=Low, 2=Medium, 3=High) */
    int inertia;        /* 0..3 (0=Off, 1=Low, 2=Medium, 3=High) */
};
void y1_wheel_reload_config(void);
void y1_wheel_get_config(struct y1_wheel_config *out);
bool y1_wheel_button_allowed(uint32_t btn);

/** Headphone jack detection (/sys/class/switch/h2w/state: 0=none, 1=4-pole mic, 2=3-pole). */
int  y1_jack_get_raw_state(void);
bool y1_jack_is_inserted(void);
bool y1_jack_has_mic(void);
bool y1_jack_is_settled(uint32_t settle_ms);

/* =========================================================================
 * 5. Audio (MT6572 /dev/eac AFE + MT6323 PMIC DAC / Headphone Amp / ADC)
 * ========================================================================= */

enum y1_audio_rec_source {
    Y1_REC_SOURCE_INTERNAL_MIC  = 0,
    Y1_REC_SOURCE_HEADPHONE_MIC = 1,
    Y1_REC_SOURCE_LINE_FM       = 2
};

/** Open and configure /dev/eac, AFE clocks, 64KB DL1 DMA, and MT6323 Headphone Amp. */
int  y1_audio_open(unsigned long sample_rate);
void y1_audio_close(void);
void y1_audio_reinit_if_open(void);
void y1_audio_mark_suspended(bool full_mem_suspend);
bool y1_audio_is_open(void);
int  y1_audio_get_fd(void);

/** Program hardware sample rate (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000). */
bool y1_audio_set_sample_rate(unsigned long sample_rate);
unsigned long y1_audio_get_sample_rate(void);

/** Set MT6323 PMIC Headphone Amplifier analog PGA gain index (0..7, 2dB/step). */
void y1_audio_set_hp_analog_gain(int idx_l, int idx_r);

/** Pause or resume AFE DL1 DMA transfer without powering down the headphone amp. */
void y1_audio_set_dma_running(bool running);

/** Write 16-bit stereo interleaved PCM frames to /dev/eac with 4-byte frame alignment. */
ssize_t y1_audio_write_pcm(const void *pcm_stereo_s16, size_t bytes);

/** Configure MT6572 SPM deep-idle CPU powerdown state (disable cpupdn during active DMA). */
bool y1_audio_set_deep_idle(bool allow_cpu_powerdown);

/** Hold or release the "y1play" kernel wakelock. */
void y1_audio_wake_lock(bool hold);

/** Configure MT6323 PMIC analog recording mux & mic bias. */
void y1_audio_enable_recording_path(enum y1_audio_rec_source source);
void y1_audio_disable_recording_path(void);
void y1_audio_set_recording_pga_db(int gain_db);

/** Start/read/stop MT6572 AFE Uplink (VUL / AWB) PCM recording via /dev/eac. */
bool y1_audio_rec_start(enum y1_audio_rec_source source, unsigned long sample_rate);
ssize_t y1_audio_rec_read(void *pcm_stereo_s16, size_t bytes);
void y1_audio_rec_stop(void);
bool y1_audio_rec_is_active(void);

/** Route MT6627 FM I2S / MRG audio to MT6572 AFE Downlink (headphones). */
void y1_audio_set_fm_route(bool enable);
/** Set FM digital gain in centibels (-740 = mute .. 0 = 0 dB). */
void y1_audio_set_fm_volume_cb(int vol_cb);

/** Low-latency hardware Transparency Mode (wired earphone TRRS mic -> headphone DAC).
 *  Does not support Bluetooth; returns false if BT TX is connected or no wired headphones. */
bool y1_audio_set_transparency(bool enable, int level_pct);
bool y1_audio_get_transparency(void);
void y1_audio_set_transparency_volume(int level_pct);
void y1_audio_on_jack_unplug(void);
void y1_audio_on_jack_settled(void);

/** Direct MT6323 PMIC analog register & MT6572 AFE register access via /dev/eac. */
int  y1_pmic_read_reg(uint32_t offset);
int  y1_pmic_write_reg(uint32_t offset, uint32_t val, uint32_t mask);
int  y1_afe_write_reg(uint32_t offset, uint32_t val, uint32_t mask);
void y1_pmic_tune_accdet_debounce(void);

/* =========================================================================
 * 6. FM Radio Tuner (MT6572 / MT6627 /dev/fm)
 * ========================================================================= */

int  y1_fm_power(bool on);
bool y1_fm_is_powered(void);
int  y1_fm_tune(int freq_hz); /* e.g. 87500000 to 108000000 */
int  y1_fm_seek(int freq_hz, bool up);
int  y1_fm_get_freq(void);
int  y1_fm_set_volume(int vol_0_15);
int  y1_fm_set_mute(bool mute);
bool y1_fm_is_muted(void);
int  y1_fm_get_rssi(void);
bool y1_fm_is_tuned(void);
int  y1_fm_set_mono(bool mono);
bool y1_fm_is_stereo(void);

/* =========================================================================
 * 7. USB Mass Storage Gadget (/sys/class/android_usb/android0)
 * ========================================================================= */

bool y1_usb_attach_mass_storage(void);
void y1_usb_detach_mass_storage(void);
bool y1_usb_is_storage_attached(void);
bool y1_usb_check_host_ejected(void);
bool y1_usb_reattach_if_ejected(void);
bool y1_usb_is_serial_active(void);
void y1_usb_tune_performance(bool enable);
/* Set system clock, hardware RTC, and 64-bit persistent rtc.dat (Y2038-safe). */
bool y1_rtc_set_time(int64_t t);
/* Read current 64-bit Unix epoch seconds (Y2038-safe even on 32-bit Linux 3.4). */
int64_t y1_rtc_get_time(void);
bool y1_usb_sync_clock_from_sdcard(void);

/* =========================================================================
 * 8. iPod USB Mode (iPod 5.5G Spoofing & Native iTunesDB Support)
 * ========================================================================= */

void y1_usb_set_ipod_mode(bool enabled);
bool y1_usb_get_ipod_mode(void);

bool y1_ipod_ensure_device_files(void);

struct y1_ipod_ramcache_tag {
    int      tag;
    int32_t  entry_count;
    uint8_t *data;
    size_t   size;
};

struct y1_ipod_ramcache_data {
    int32_t  entry_count;
    void    *indices;
    size_t   indices_size;
    struct y1_ipod_ramcache_tag tags[24];
    int      num_tags;
    size_t   total_datasize;
};

bool y1_ipod_native_is_active(void);
void y1_ipod_native_invalidate(void);

bool y1_ipod_native_load_ramcache(struct y1_ipod_ramcache_data *out);
void y1_ipod_native_free_ramcache(struct y1_ipod_ramcache_data *data);

bool y1_ipod_native_record_play(const char *rb_path, uint32_t play_delta,
                                uint32_t unix_time, uint32_t bookmark_ms);
bool y1_ipod_native_record_rating(const char *rb_path, int rating_rb);
bool y1_ipod_native_record_favorite(const char *rb_path, bool is_favorite);

bool y1_ipod_native_has_albumart(const char *rb_path);
bool y1_ipod_native_load_albumart_rgb565(const char *rb_path,
                                          uint16_t **out_rgb565,
                                          int *out_w, int *out_h);

int y1_ipod_native_playlist_count(void);
const char *y1_ipod_native_playlist_name(int pl_idx);
int y1_ipod_native_playlist_track_count(int pl_idx);
const char *y1_ipod_native_playlist_track_path(int pl_idx, int tr_idx);
bool y1_ipod_native_save_playlist(int pl_idx, const char **track_paths, int track_count);

struct y1_ipod_video_info {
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

int  y1_ipod_native_video_count(void);
bool y1_ipod_native_video_get(int idx, struct y1_ipod_video_info *out);

struct y1_ipod_photo_info {
    uint32_t photo_id;
    uint16_t width;
    uint16_t height;
    uint32_t timestamp;
    char     name[64];
};

struct y1_ipod_photo_album_info {
    char     name[96];
    int      photo_count;
    bool     is_master;
};

int  y1_ipod_photo_count(void);
bool y1_ipod_photo_get_info(int idx, struct y1_ipod_photo_info *out);
bool y1_ipod_photo_load_rgb565(int idx, uint16_t **out_rgb565, int *out_w, int *out_h);
int  y1_ipod_photo_album_count(void);
bool y1_ipod_photo_album_get_info(int album_idx, struct y1_ipod_photo_album_info *out);
int  y1_ipod_photo_album_get_photo_index(int album_idx, int item_idx);

/* =========================================================================
 * 9. Bluetooth (MT6572 CONNSYS /dev/stpwmt & /dev/stpbt)
 * ========================================================================= */

#define Y1_BT_MAX_DEVICES 16
#define Y1_BT_RECEIVER_ART_PATH "/mnt/sdcard/.rockbox/albumart/bt-receiver.jpg"

enum y1_bt_state {
    Y1_BT_STATE_OFF = 0,
    Y1_BT_STATE_INIT,
    Y1_BT_STATE_IDLE,
    Y1_BT_STATE_SCANNING,
    Y1_BT_STATE_CONNECTING,
    Y1_BT_STATE_CONNECTED,
    Y1_BT_STATE_STREAMING,
    Y1_BT_STATE_ERROR
};

enum y1_bt_codec {
    Y1_BT_CODEC_SBC = 0,
    Y1_BT_CODEC_SBC_XQ = 1,
    Y1_BT_CODEC_AAC = 2
};

struct y1_bt_device {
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
    uint8_t codec;           /* Remembered codec (enum y1_bt_codec, default Y1_BT_CODEC_SBC) */
};

enum y1_bt_receiver_command {
    Y1_BT_RECEIVER_PLAY_PAUSE,
    Y1_BT_RECEIVER_NEXT,
    Y1_BT_RECEIVER_PREVIOUS,
    Y1_BT_RECEIVER_SEEK_FORWARD,
    Y1_BT_RECEIVER_SEEK_BACKWARD
};

struct y1_bt_callbacks {
    void   (*on_audio_connect)(void);
    void   (*on_audio_disconnect)(void);
    void   (*on_receiver_mode_changed)(bool enabled);
    void   (*on_receiver_stream_state)(bool active, unsigned long sample_rate);
    size_t (*on_receiver_pcm)(const int16_t *samples, size_t frames);
    void   (*on_avrcp_passthrough)(uint8_t op_id);
};

void y1_bt_set_callbacks(const struct y1_bt_callbacks *cbs);
void y1_bt_set_receiver_auto_connect(bool enable);

void y1_bt_init(void);
void y1_bt_set_enabled(bool enable);
bool y1_bt_is_enabled(void);
void y1_bt_set_receiver_mode(bool enable);
bool y1_bt_is_receiver_mode(void);
bool y1_bt_receiver_send_control(enum y1_bt_receiver_command command);
enum y1_bt_state y1_bt_get_state(void);
const char *y1_bt_get_status_str(void);
const char *y1_bt_get_connected_name(void);

int  y1_bt_start_scan(void);
bool y1_bt_is_scanning(void);
int  y1_bt_get_devices(struct y1_bt_device *out_devs, int max_devs);
int  y1_bt_get_paired_devices(struct y1_bt_device *out_devs, int max_devs);
int  y1_bt_get_new_devices(struct y1_bt_device *out_devs, int max_devs);

int  y1_bt_connect_device(const uint8_t bdaddr[6]);
int  y1_bt_connect_device_with_pin(const uint8_t bdaddr[6], const char *pin);
void y1_bt_disconnect(void);
void y1_bt_forget_device(const uint8_t bdaddr[6]);

bool y1_bt_a2dp_is_streaming(void);
uint8_t y1_bt_receiver_get_play_status(void);
uint32_t y1_bt_receiver_art_generation(void);
void y1_bt_a2dp_write_pcm(const void *buf, size_t bytes, unsigned long sampr);
size_t y1_bt_a2dp_get_ring_free(void);

void y1_bt_store_active_volume(int vol);
int  y1_bt_get_active_device_volume(void);
int  y1_bt_get_device_codec(const uint8_t bdaddr[6]);
void y1_bt_set_device_codec(const uint8_t bdaddr[6], int codec);
int  y1_bt_get_active_device_codec(void);
void y1_bt_set_active_device_codec(int codec);
void y1_bt_update_metadata(const char *title, const char *artist,
                           const char *album, uint32_t duration_ms,
                           uint32_t position_ms, uint8_t play_status);
void y1_bt_get_receiver_metadata(char *title, size_t title_size,
                                 char *artist, size_t artist_size,
                                 char *album, size_t album_size);
void y1_bt_get_receiver_play_info(uint8_t *play_status, uint32_t *position_ms,
                                  uint32_t *duration_ms);

bool y1_bt_poll_connection_notify(bool *connected, char *name_buf, size_t name_sz);
bool y1_bt_get_active_bdaddr(uint8_t out_bd[6]);

bool y1_bt_is_connected(void);
void y1_bt_start_mic(void);
void y1_bt_stop_mic(void);
ssize_t y1_bt_read_mic_pcm(void *out_buf, size_t max_bytes);

/* AVRCP 1.4/1.5 Absolute Volume Sync (0..127) */
void y1_bt_set_volume_callback(void (*cb)(uint8_t abs_vol));
bool y1_bt_set_absolute_volume(uint8_t abs_vol);
uint8_t y1_bt_get_absolute_volume(void);
bool y1_bt_has_absolute_volume(void);
int  y1_bt_get_battery_percent(void);
bool y1_bt_get_airpods_battery(int *left_pct, int *right_pct, int *case_pct);
void y1_cpu_set_dynamic_max_mhz(int mhz);
int  y1_cpu_get_dynamic_max_mhz(void);
void y1_power_set_fast_charge(bool enable);
void y1_power_set_charge_limit(int pct);
void y1_power_apply_charge_policy(void);
void y1_audio_set_dma_buffer_kb(int kb);
int  y1_audio_get_dma_buffer_kb(void);

/* UI Sound Effects (Keyclick / Wrap / End / Alert) */
enum y1_sfx_id {
    Y1_SFX_CLICK = 0,
    Y1_SFX_WRAP  = 1,
    Y1_SFX_END   = 2,
    Y1_SFX_ALERT = 3,
};

void y1_sfx_set_config(bool enabled, int volume_pct);
void y1_sfx_get_config(bool *enabled_out, int *volume_pct_out);
void y1_sfx_reload_config(void);
void y1_sfx_play(enum y1_sfx_id id);
void y1_sfx_release_audio(void);

/* Multi-device Connection Management (up to Y1_BT_MAX_CONNECTIONS concurrent links) */
#define Y1_BT_MAX_CONNECTIONS 4

struct y1_bt_conn_info {
    uint8_t  bdaddr[6];
    char     name[64];
    uint16_t handle;
    bool     is_le;
    uint8_t  addr_type; /* 0 = public, 1 = random (LE only) */
    bool     is_audio;  /* true for primary A2DP/AVRCP audio link */
};

int  y1_bt_get_connected_devices(struct y1_bt_conn_info *out_conns, int max_conns);
int  y1_bt_get_connected_count(void);
int  y1_bt_connect_aux_device(const uint8_t bdaddr[6]);
void y1_bt_disconnect_device(const uint8_t bdaddr[6]);

/* Bluetooth 4.0 Low Energy (BLE) + GATT / HOGP (HID over GATT) */
#define Y1_BT_BLE_MAX_DEVICES 24

struct y1_bt_ble_device {
    uint8_t  bdaddr[6];
    uint8_t  addr_type; /* 0 = public, 1 = random */
    char     name[64];
    int8_t   rssi;
    bool     has_hid;   /* Advertises HID-over-GATT service (0x1812) */
    bool     connected;
    uint16_t handle;
};

int  y1_bt_ble_start_scan(void);
void y1_bt_ble_stop_scan(void);
bool y1_bt_ble_is_scanning(void);
int  y1_bt_ble_get_devices(struct y1_bt_ble_device *out_devs, int max_devs);
int  y1_bt_ble_connect(const uint8_t bdaddr[6], uint8_t addr_type);
void y1_bt_ble_disconnect(const uint8_t bdaddr[6]);
bool y1_bt_ble_gatt_write(const uint8_t bdaddr[6], uint16_t handle,
                          const uint8_t *data, size_t len, bool without_response);
bool y1_bt_ble_gatt_read(const uint8_t bdaddr[6], uint16_t handle);
void y1_bt_set_ble_notify_callback(void (*cb)(const uint8_t bdaddr[6],
                                              uint16_t handle,
                                              const uint8_t *data,
                                              size_t len));

/* =========================================================================
 * 10. Wi-Fi (MT6572 CONNSYS /dev/wmtWifi & wlan0)
 * ========================================================================= */

#define Y1_WIFI_MAX_NETWORKS 24
#define Y1_WIFI_DB_PATH      "/mnt/sdcard/.system/wifi_networks.dat"

enum y1_wifi_state {
    Y1_WIFI_STATE_OFF = 0,
    Y1_WIFI_STATE_INIT,
    Y1_WIFI_STATE_DISCONNECTED,
    Y1_WIFI_STATE_SCANNING,
    Y1_WIFI_STATE_CONNECTING,
    Y1_WIFI_STATE_CONNECTED,
    Y1_WIFI_STATE_ERROR
};

struct y1_wifi_network {
    char    ssid[64];
    uint8_t bssid[6];
    int     rssi;       /* dBm, e.g. -55 */
    bool    secured;
    bool    saved;
    bool    connected;
    char    psk[128];
};

void y1_wifi_init(void);
void y1_wifi_set_enabled(bool enable);
bool y1_wifi_is_enabled(void);
enum y1_wifi_state y1_wifi_get_state(void);
const char *y1_wifi_get_status_str(void);
void y1_wifi_get_connected_ssid(char *buf, size_t size);
void y1_wifi_get_ip(char *buf, size_t size);
int  y1_wifi_get_rssi(void);

int  y1_wifi_start_scan(void);
bool y1_wifi_is_scanning(void);
int  y1_wifi_get_networks(struct y1_wifi_network *out_nets, int max_nets);

int  y1_wifi_connect(const char *ssid, const char *psk);
void y1_wifi_disconnect(void);
void y1_wifi_forget(const char *ssid);

/* =========================================================================
 * 11. Nugget Modules IPC Bus (Software <-> Background Lua Modules Daemon)
 * ========================================================================= */

#define Y1_MOD_EVENT_SOCK_NAME "nugget_mod.sock"

struct y1_mod_track {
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

struct y1_mod_cmd {
    char cmd[32];    /* "play","pause","toggle","next","prev","seek","volume","toast","open_url","custom" */
    char arg[256];   /* String argument (toast text, URL, custom payload) */
    int  ival;       /* Integer argument (seek_ms, volume_pct, etc.) */
    char from[48];   /* Source module id */
};

/* Initialize module bus for a Software app (e.g. "meui", "rockbox", "ytm", "browser") */
void y1_mod_init(const char *app_id);
void y1_mod_shutdown(void);

/* Ensure nugget-modd background daemon is running (safe to call from init/ConfigApp/apps) */
void y1_mod_ensure_daemon(void);

/* Publish arbitrary JSON event to nugget-modd (non-blocking, fire-and-forget) */
void y1_mod_publish_raw(const char *json_payload);

/* Publish structured playback & lifecycle events */
void y1_mod_publish_track(const char *event_name, const struct y1_mod_track *tr);
void y1_mod_publish_kv(const char *event_name, const char *key, const char *val);
void y1_mod_publish_int(const char *event_name, const char *key, int val);

/* Control commands for ConfigApp -> nugget-modd */
void y1_mod_send_control(const char *event_name, const char *module_id, const char *action_name);

/* Poll incoming command sent by a Module to this Software app (non-blocking, returns true if cmd received) */
bool y1_mod_poll_cmd(struct y1_mod_cmd *out_cmd);

/* Clean Screen/Input/Audio Takeover handoff between Software and a Module */
bool y1_mod_is_screen_taken(void);
void y1_mod_ack_takeover(void);

/* =========================================================================
 * 12. System-Wide Accessibility Settings (shared across all software)
 * ========================================================================= */
enum y1_hc_mode {
    Y1_HC_OFF   = 0,
    Y1_HC_LIGHT = 1,
    Y1_HC_DARK  = 2,
    Y1_HC_AMBER = 3,
    Y1_HC_MONO  = 4
};

struct y1_a11y_config {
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

/* =========================================================================
 * 13. System-Wide Keyboard Configuration (shared across all software)
 * ========================================================================= */
enum y1_kbd_layout {
    Y1_KBD_QWERTY = 0,
    Y1_KBD_AZERTY = 1,
    Y1_KBD_QWERTZ = 2,
    Y1_KBD_DVORAK = 3
};

enum y1_kbd_lang_id {
    Y1_KBD_LANG_ID_EN = 0,
    Y1_KBD_LANG_ID_KO = 1,
    Y1_KBD_LANG_ID_ZH = 2,
    Y1_KBD_LANG_ID_COUNT
};

struct y1_kbd_config {
    int      layout;             /* enum y1_kbd_layout */
    uint32_t enabled_langs_mask; /* Bitmask of (1u << enum y1_kbd_lang_id) */
};

void        y1_kbd_get(struct y1_kbd_config *out);
void        y1_kbd_set(const struct y1_kbd_config *cfg);
int         y1_kbd_lang_count(void);
const char *y1_kbd_lang_name(int lang_id);
const char *y1_kbd_lang_short(int lang_id);
int         y1_kbd_enabled_count(uint32_t mask);
int         y1_kbd_first_enabled_lang(uint32_t mask);
int         y1_kbd_next_enabled_lang(uint32_t mask, int cur_lang);
/* page: 0 = typing (letters), 1 = symbols/numbers. shift_state: 0 = normal, 1/2 = shifted */
const char *const *y1_kbd_row_keys_lang(int layout, int lang_id, int page, int shift_state,
                                        int row, int *out_count);

#ifdef __cplusplus
}
#endif

#endif /* LIBY1_H */
