/***************************************************************************
 * InniLib - Innioasis Y1 Hardware Backend Descriptor (MT6572 + MT6323)
 ****************************************************************************/
#include <stdio.h>
#include <string.h>

#include "inni_backend.h"

void inni_backend_fill_y1(struct inni_hal_backend *b, enum inni_kernel_kind kkind)
{
    bool nugget = (kkind == INNI_KERNEL_NUGGET_618);

    b->backend_name   = nugget ? "y1-nugget" : "y1-legacy";
    b->fb_dev         = nugget ? "/dev/fb0" : "/dev/graphics/fb0";
    b->backlight_dir  = nugget ? "/sys/class/backlight/y1-backlight"
                               : "/sys/class/leds/lcd-backlight";
    b->battery_dir    = "/sys/class/power_supply/battery";
    b->usb_power_dir  = "/sys/class/power_supply/usb";
    b->ac_power_dir   = "/sys/class/power_supply/ac";
    b->vibrator_path  = "/sys/class/timed_output/vibrator/enable";
    b->alsa_pcm_dev   = nugget ? "/dev/snd/pcmC0D0p" : NULL;
    b->legacy_eac_dev = "/dev/eac";
    b->speaker_ctl_name = nugget ? "Speaker Playback Switch" : NULL;
    b->legacy_usb_dir = "/sys/class/android_usb/android0";
    b->video_dev      = "/dev/Vcodec";
    b->video_helper   = "/mnt/sdcard/.system/mtk_bionic/bin/y1_vdec_hw";
    b->wheel_pads_proc  = "/proc/y1_wheel_pads";
    b->refresh_proc     = "/proc/y1_refresh";
    b->eco_mode_proc    = "/proc/dispsys/eco_mode";
    b->vsync_proc       = nugget ? "/proc/y1_vsync" : NULL;
    b->ipod_vpd_proc    = "/proc/y1_ipod_vpd";
    b->wifi_ifname      = "wlan0";
    b->bt_hci_index     = nugget ? 0 : -1;
    b->wheel_num_pads   = 8;
    b->wheel_zone_menu  = 0x000E; /* pads 1, 2, 3 */
    b->wheel_zone_right = 0x0038; /* pads 3, 4, 5 */
    b->wheel_zone_play  = 0x00E0; /* pads 5, 6, 7 */
    b->wheel_zone_left  = 0x0083; /* pads 7, 0, 1 */

    b->caps.model        = INNI_MODEL_Y1;
    b->caps.kernel_kind  = kkind;
    snprintf(b->caps.id,   sizeof(b->caps.id),   "y1");
    snprintf(b->caps.name, sizeof(b->caps.name), "Innioasis Y1");
    snprintf(b->caps.soc,  sizeof(b->caps.soc),  "MT6572");

    b->caps.fb_width     = 480;
    b->caps.fb_height    = 360;
    b->caps.fb_dpi       = 165;
    b->caps.cpu_cores    = 2;

    b->caps.has_wifi             = true;
    b->caps.has_bt               = true;
    b->caps.has_fm               = true;
    b->caps.has_speaker          = true;
    b->caps.has_haptics          = true;
    b->caps.has_clickwheel       = true;
    b->caps.has_internal_storage = false;

    snprintf(b->caps.sdcard_root,   sizeof(b->caps.sdcard_root),   "/mnt/sdcard");
    b->caps.internal_root[0] = '\0';
    snprintf(b->caps.system_dir,    sizeof(b->caps.system_dir),    "/mnt/sdcard/.system");

    b->caps.has_hw_video     = true;
    b->caps.video_codec_mask = INNI_VIDEO_CODEC_MASK_H264;
    b->caps.video_backend    = INNI_VIDEO_BACKEND_Y1_MTK;
    b->caps.video_max_width  = 1280;
    b->caps.video_max_height = 720;
    b->caps.video_max_refs   = 16;
    b->caps.video_max_frames = 16;
}
