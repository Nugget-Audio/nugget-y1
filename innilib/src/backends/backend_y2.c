/***************************************************************************
 * InniLib - Innioasis Y2 Hardware Backend Descriptor (MT6582 + MT6323 + CS43131)
 ****************************************************************************/
#include <stdio.h>
#include <string.h>

#include "inni_backend.h"

void inni_backend_fill_y2(struct inni_hal_backend *b, enum inni_kernel_kind kkind)
{
    b->backend_name   = "y2-nugget";
    b->fb_dev         = "/dev/fb0";
    b->backlight_dir  = "/sys/class/backlight/y2-backlight";
    b->battery_dir    = "/sys/class/power_supply/BAT0";
    b->usb_power_dir  = "/sys/class/power_supply/y2-usb-presence";
    b->ac_power_dir   = "/sys/class/power_supply/ac";
    b->vibrator_path  = "/sys/class/leds/vibrator/brightness";
    b->alsa_pcm_dev   = "/dev/snd/pcmC0D0p";
    b->legacy_eac_dev = NULL;
    b->speaker_ctl_name = "Speaker Playback Switch";
    b->legacy_usb_dir = NULL;
    b->video_dev      = "/dev/y2-vdec";
    b->video_helper   = NULL;
    b->wheel_pads_proc  = "/proc/y1_wheel_pads";
    b->refresh_proc     = NULL;
    b->eco_mode_proc    = NULL;
    b->vsync_proc       = NULL;
    b->ipod_vpd_proc    = "/proc/y1_ipod_vpd";
    b->wifi_ifname      = "wlan0";
    b->bt_hci_index     = 0;
    b->wheel_num_pads   = 12;
    b->wheel_zone_menu  = 0x001C; /* pads 2, 3, 4 */
    b->wheel_zone_right = 0x00E0; /* pads 5, 6, 7 */
    b->wheel_zone_play  = 0x0700; /* pads 8, 9, 10 */
    b->wheel_zone_left  = 0x0803; /* pads 11, 0, 1 */

    b->caps.model        = INNI_MODEL_Y2;
    b->caps.kernel_kind  = (kkind == INNI_KERNEL_UNKNOWN) ? INNI_KERNEL_NUGGET_618 : kkind;
    snprintf(b->caps.id,   sizeof(b->caps.id),   "y2");
    snprintf(b->caps.name, sizeof(b->caps.name), "Innioasis Y2");
    snprintf(b->caps.soc,  sizeof(b->caps.soc),  "MT6582");

    b->caps.fb_width     = 480;
    b->caps.fb_height    = 360;
    b->caps.fb_dpi       = 165;
    b->caps.cpu_cores    = 4;

    b->caps.has_wifi             = true;
    b->caps.has_bt               = true;
    b->caps.has_fm               = true;
    b->caps.has_speaker          = true;
    b->caps.has_haptics          = true;
    b->caps.has_clickwheel       = true;
    b->caps.has_internal_storage = true;

    snprintf(b->caps.sdcard_root,   sizeof(b->caps.sdcard_root),   "/mnt/sdcard");
    snprintf(b->caps.internal_root, sizeof(b->caps.internal_root), "/mnt/internal");
    snprintf(b->caps.system_dir,    sizeof(b->caps.system_dir),    "/mnt/sdcard/.system");

    b->caps.has_hw_video     = true;
    b->caps.video_codec_mask = INNI_VIDEO_CODEC_MASK_H264 | INNI_VIDEO_CODEC_MASK_MPEG4;
    b->caps.video_backend    = INNI_VIDEO_BACKEND_Y2_VDEC;
    b->caps.video_max_width  = 1920;
    b->caps.video_max_height = 1088;
    b->caps.video_max_refs   = 16;
    b->caps.video_max_frames = 24;
}
