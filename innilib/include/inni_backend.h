/***************************************************************************
 * InniLib Internal Hardware Backend Interface (inni_backend.h)
 *
 * Abstracts minor hardware/sysfs differences between Innioasis Y1 (MT6572),
 * Innioasis Y2 (MT6582), and future Linux DAP models behind a single unified
 * runtime descriptor.
 ****************************************************************************/
#ifndef INNI_BACKEND_H
#define INNI_BACKEND_H

#include "innilib.h"

struct inni_hal_backend {
    const char *backend_name; /* e.g. "y1-nugget", "y1-legacy", "y2-nugget", "generic-linux" */

    /* Resolved device/sysfs paths (probed at runtime with device-specific priority) */
    const char *fb_dev;             /* "/dev/fb0" or "/dev/graphics/fb0" */
    const char *backlight_dir;      /* "/sys/class/backlight/y1-backlight", ".../y2-backlight", ".../leds/lcd-backlight" */
    const char *battery_dir;        /* "/sys/class/power_supply/battery" or ".../BAT0" */
    const char *usb_power_dir;      /* "/sys/class/power_supply/usb" or ".../y2-usb-presence" */
    const char *ac_power_dir;       /* "/sys/class/power_supply/ac" or NULL */
    const char *vibrator_path;      /* "/sys/class/timed_output/vibrator/enable" or "/sys/class/leds/vibrator/brightness" */
    const char *alsa_pcm_dev;       /* "/dev/snd/pcmC0D0p" (Nugget 6.18) or NULL */
    const char *legacy_eac_dev;     /* "/dev/eac" (Y1 legacy 3.4) or NULL */
    const char *speaker_ctl_name;   /* ALSA mixer switch name (e.g. "Speaker Playback Switch") or NULL */
    const char *usb_configfs_dir;   /* "/sys/kernel/config/usb_gadget/nugget" or ".../g1" or NULL */
    const char *legacy_usb_dir;     /* "/sys/class/android_usb/android0" or NULL */
    const char *video_dev;          /* "/dev/Vcodec" (Y1), "/dev/y2-vdec" (Y2) or NULL */
    const char *video_helper;       /* Y1 Bionic helper binary or NULL */

    /* Unified HAL proc/control paths & clickwheel geometry */
    const char *wheel_pads_proc;    /* "/proc/y1_wheel_pads" */
    const char *refresh_proc;       /* "/proc/y1_refresh" or NULL */
    const char *eco_mode_proc;      /* "/proc/dispsys/eco_mode" or NULL */
    const char *vsync_proc;         /* "/proc/y1_vsync" or NULL */
    const char *ipod_vpd_proc;      /* "/proc/y1_ipod_vpd" */
    const char *wifi_ifname;        /* "wlan0" */
    int         bt_hci_index;       /* 0 (hci0 on Linux 6.18) or -1 (legacy /dev/stpbt) */
    int         wheel_num_pads;     /* 8 (Y1), 12 (Y2) */
    uint16_t    wheel_zone_menu;    /* Pad bitmask around 12 o'clock (MENU) */
    uint16_t    wheel_zone_right;   /* Pad bitmask around 3 o'clock (RIGHT/NEXT) */
    uint16_t    wheel_zone_play;    /* Pad bitmask around 6 o'clock (PLAY/PAUSE) */
    uint16_t    wheel_zone_left;    /* Pad bitmask around 9 o'clock (LEFT/PREV) */

    struct inni_device_caps caps;
};

/* Backend descriptors registered per platform */
void inni_backend_fill_y1(struct inni_hal_backend *b, enum inni_kernel_kind kkind);
void inni_backend_fill_y2(struct inni_hal_backend *b, enum inni_kernel_kind kkind);
void inni_backend_fill_generic(struct inni_hal_backend *b, enum inni_kernel_kind kkind);

/* Singleton runtime backend accessor (probes once on first call, thread-safe) */
const struct inni_hal_backend *inni_backend_get(void);
void inni_backend_set_speaker_cap(bool enabled);

/* Hardware video backend implementations (runtime-selected by backend kind). */
struct inni_video_decoder;
struct inni_video_config;
struct inni_video_frame;

bool inni_video_y1_probe(void);
int  inni_video_y1_open(struct inni_video_decoder *dec, const struct inni_video_config *cfg);
int  inni_video_y1_decode(struct inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                          int64_t pts_ms, struct inni_video_frame *out_frame);
int  inni_video_y1_flush(struct inni_video_decoder *dec);
void inni_video_y1_close(struct inni_video_decoder *dec);

bool inni_video_y2_probe(void);
int  inni_video_y2_open(struct inni_video_decoder *dec, const struct inni_video_config *cfg);
int  inni_video_y2_decode(struct inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                          int64_t pts_ms, struct inni_video_frame *out_frame);
int  inni_video_y2_flush(struct inni_video_decoder *dec);
void inni_video_y2_close(struct inni_video_decoder *dec);

#endif /* INNI_BACKEND_H */
