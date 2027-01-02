/***************************************************************************
 * InniLib - Generic Linux DAP Hardware Backend (Future Innioasis Models)
 ****************************************************************************/
#include <stdio.h>
#include <string.h>

#include "inni_backend.h"

void inni_backend_fill_generic(struct inni_hal_backend *b, enum inni_kernel_kind kkind)
{
    b->backend_name   = "generic-linux";
    b->fb_dev         = "/dev/fb0";
    b->backlight_dir  = "/sys/class/backlight/backlight";
    b->battery_dir    = "/sys/class/power_supply/BAT0";
    b->usb_power_dir  = "/sys/class/power_supply/usb";
    b->ac_power_dir   = "/sys/class/power_supply/ac";
    b->vibrator_path  = "/sys/class/leds/vibrator/brightness";
    b->alsa_pcm_dev   = "/dev/snd/pcmC0D0p";
    b->legacy_eac_dev = NULL;
    b->speaker_ctl_name = NULL;
    b->legacy_usb_dir = NULL;
    b->video_dev      = NULL;
    b->video_helper   = NULL;
    b->wheel_pads_proc  = "/proc/y1_wheel_pads";
    b->refresh_proc     = NULL;
    b->eco_mode_proc    = NULL;
    b->vsync_proc       = NULL;
    b->ipod_vpd_proc    = "/proc/y1_ipod_vpd";
    b->wifi_ifname      = "wlan0";
    b->bt_hci_index     = 0;
    b->wheel_num_pads   = 8;
    b->wheel_zone_menu  = 0x000E;
    b->wheel_zone_right = 0x0038;
    b->wheel_zone_play  = 0x00E0;
    b->wheel_zone_left  = 0x0083;

    b->caps.model        = INNI_MODEL_GENERIC;
    b->caps.kernel_kind  = kkind;
    snprintf(b->caps.id,   sizeof(b->caps.id),   "generic");
    snprintf(b->caps.name, sizeof(b->caps.name), "Innioasis Linux DAP");
    snprintf(b->caps.soc,  sizeof(b->caps.soc),  "ARM");

    b->caps.fb_width     = 480;
    b->caps.fb_height    = 360;
    b->caps.fb_dpi       = 165;
    b->caps.cpu_cores    = 2;

    b->caps.has_wifi             = true;
    b->caps.has_bt               = true;
    b->caps.has_fm               = false;
    b->caps.has_speaker          = false;
    b->caps.has_haptics          = false;
    b->caps.has_clickwheel       = true;
    b->caps.has_internal_storage = false;

    snprintf(b->caps.sdcard_root,   sizeof(b->caps.sdcard_root),   "/mnt/sdcard");
    b->caps.internal_root[0] = '\0';
    snprintf(b->caps.system_dir,    sizeof(b->caps.system_dir),    "/mnt/sdcard/.system");

    b->caps.has_hw_video     = false;
    b->caps.video_codec_mask = 0;
    b->caps.video_backend    = INNI_VIDEO_BACKEND_NONE;
    b->caps.video_max_width  = 0;
    b->caps.video_max_height = 0;
    b->caps.video_max_refs   = 0;
    b->caps.video_max_frames = 0;
}
