/***************************************************************************
 * InniLib - Runtime Device & Kernel Detection (Y1, Y2 & Future Models)
 ****************************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/utsname.h>

#include "inni_backend.h"

static struct inni_hal_backend g_backend;
static pthread_once_t g_backend_once = PTHREAD_ONCE_INIT;

static bool path_exists(const char *p)
{
    return p && access(p, F_OK) == 0;
}

static bool file_contains(const char *path, const char *needle)
{
    char buf[256];
    if (!inni_sysfs_read(path, buf, sizeof(buf)))
        return false;
    return strstr(buf, needle) != NULL;
}

static const char *first_existing_path(const char *const *candidates)
{
    for (int i = 0; candidates[i] != NULL; i++) {
        if (path_exists(candidates[i]))
            return candidates[i];
    }
    return candidates[0];
}

static enum inni_kernel_kind detect_kernel_kind(char *rel_out, size_t rel_sz)
{
    struct utsname uts;
    if (rel_out && rel_sz > 0)
        rel_out[0] = '\0';

    if (uname(&uts) == 0) {
        if (rel_out && rel_sz > 0)
            snprintf(rel_out, rel_sz, "%s", uts.release);

        if (strstr(uts.release, "nugget") != NULL ||
            strstr(uts.release, "y1linux") != NULL ||
            strstr(uts.release, "y2linux") != NULL) {
            return INNI_KERNEL_NUGGET_618;
        }
        int maj = atoi(uts.release);
        if (maj >= 6)
            return INNI_KERNEL_NUGGET_618;
        if (maj == 3)
            return INNI_KERNEL_LEGACY_34;
    }

    if (path_exists("/dev/eac") && path_exists("/sys/class/android_usb/android0"))
        return INNI_KERNEL_LEGACY_34;
    return INNI_KERNEL_NUGGET_618;
}

static enum inni_device_model detect_device_model(void)
{
    /* 1. Device Tree compatible/model (authoritative on Nugget 6.18 kernels) */
    if (file_contains("/proc/device-tree/compatible", "innioasis,y2") ||
        file_contains("/proc/device-tree/compatible", "mt6582") ||
        file_contains("/proc/device-tree/model", "Y2")) {
        return INNI_MODEL_Y2;
    }
    if (file_contains("/proc/device-tree/compatible", "innioasis,y1") ||
        file_contains("/proc/device-tree/compatible", "mt6572") ||
        file_contains("/proc/device-tree/model", "Y1")) {
        return INNI_MODEL_Y1;
    }

    /* 2. Kernel cmdline / release override (e.g. QEMU -M virt full-system emulation) */
    if (file_contains("/proc/cmdline", "nugget.device=y2"))
        return INNI_MODEL_Y2;
    if (file_contains("/proc/cmdline", "nugget.device=y1"))
        return INNI_MODEL_Y1;

    /* 3. Sysfs hardware heuristics */
    if (path_exists("/sys/class/backlight/y2-backlight") ||
        path_exists("/sys/class/power_supply/y2-usb-presence") ||
        path_exists("/sys/class/power_supply/BAT0")) {
        return INNI_MODEL_Y2;
    }
    if (path_exists("/sys/class/backlight/y1-backlight") ||
        path_exists("/dev/eac") ||
        path_exists("/dev/stpbt")) {
        return INNI_MODEL_Y1;
    }

    /* 3. Compile-time target fallback */
#if defined(INNI_DEVICE_Y2) || defined(Y1_DEVICE_Y2)
    return INNI_MODEL_Y2;
#elif defined(INNI_DEVICE_Y1) || defined(Y1_DEVICE_Y1)
    return INNI_MODEL_Y1;
#else
    return INNI_MODEL_GENERIC;
#endif
}

static void probe_common_paths(struct inni_hal_backend *b)
{
    static const char *const fb_paths[] = {
        "/dev/fb0",
        "/dev/graphics/fb0",
        NULL
    };
    static const char *const bl_paths[] = {
        "/sys/class/backlight/y1-backlight",
        "/sys/class/backlight/y2-backlight",
        "/sys/class/backlight/backlight",
        "/sys/class/leds/lcd-backlight",
        NULL
    };
    static const char *const bat_paths[] = {
        "/sys/class/power_supply/BAT0",
        "/sys/class/power_supply/battery",
        NULL
    };
    static const char *const usb_pwr_paths[] = {
        "/sys/class/power_supply/y2-usb-presence",
        "/sys/class/power_supply/usb",
        NULL
    };
    static const char *const vib_paths[] = {
        "/sys/class/timed_output/vibrator/enable",
        "/sys/class/leds/vibrator/brightness",
        NULL
    };
    static const char *const cfgfs_paths[] = {
        "/sys/kernel/config/usb_gadget/nugget",
        "/sys/kernel/config/usb_gadget/g1",
        NULL
    };

    if (!b->fb_dev || !path_exists(b->fb_dev))
        b->fb_dev = first_existing_path(fb_paths);
    if (!b->backlight_dir || !path_exists(b->backlight_dir))
        b->backlight_dir = first_existing_path(bl_paths);
    if (!b->battery_dir || !path_exists(b->battery_dir))
        b->battery_dir = first_existing_path(bat_paths);
    if (!b->usb_power_dir || !path_exists(b->usb_power_dir))
        b->usb_power_dir = first_existing_path(usb_pwr_paths);
    if (!b->vibrator_path || !path_exists(b->vibrator_path))
        b->vibrator_path = first_existing_path(vib_paths);
    if (path_exists("/sys/kernel/config/usb_gadget/nugget"))
        b->usb_configfs_dir = cfgfs_paths[0];
    else if (path_exists("/sys/kernel/config/usb_gadget/g1"))
        b->usb_configfs_dir = cfgfs_paths[1];
    else
        b->usb_configfs_dir = NULL;

    if (path_exists("/dev/snd/pcmC0D0p"))
        b->alsa_pcm_dev = "/dev/snd/pcmC0D0p";
    if (path_exists("/dev/eac"))
        b->legacy_eac_dev = "/dev/eac";
    if (path_exists("/sys/class/android_usb/android0"))
        b->legacy_usb_dir = "/sys/class/android_usb/android0";

    /* Resolve the device node if the backend default is not present. */
    if (b->caps.video_backend == INNI_VIDEO_BACKEND_Y1_MTK &&
        (!b->video_dev || !path_exists(b->video_dev)) && path_exists("/dev/Vcodec"))
        b->video_dev = "/dev/Vcodec";
    if (b->caps.video_backend == INNI_VIDEO_BACKEND_Y2_VDEC &&
        (!b->video_dev || !path_exists(b->video_dev)) && path_exists("/dev/y2-vdec"))
        b->video_dev = "/dev/y2-vdec";

    /* Update live CPU core count from sysconf if valid */
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu > 0 && ncpu <= 16)
        b->caps.cpu_cores = (int)ncpu;

    /* Storage mount detection */
    if (path_exists("/mnt/sdcard")) {
        snprintf(b->caps.sdcard_root, sizeof(b->caps.sdcard_root), "/mnt/sdcard");
    } else if (path_exists("/media/sd")) {
        snprintf(b->caps.sdcard_root, sizeof(b->caps.sdcard_root), "/media/sd");
    }
    if (path_exists("/mnt/internal")) {
        snprintf(b->caps.internal_root, sizeof(b->caps.internal_root), "/mnt/internal");
        b->caps.has_internal_storage = true;
    } else if (path_exists("/media/internal")) {
        snprintf(b->caps.internal_root, sizeof(b->caps.internal_root), "/media/internal");
        b->caps.has_internal_storage = true;
    }
}

static void init_backend_once(void)
{
    memset(&g_backend, 0, sizeof(g_backend));

    char rel[64] = {0};
    enum inni_kernel_kind kkind = detect_kernel_kind(rel, sizeof(rel));
    enum inni_device_model model = detect_device_model();

    switch (model) {
        case INNI_MODEL_Y1:
            inni_backend_fill_y1(&g_backend, kkind);
            break;
        case INNI_MODEL_Y2:
            inni_backend_fill_y2(&g_backend, kkind);
            break;
        default:
            inni_backend_fill_generic(&g_backend, kkind);
            break;
    }

    snprintf(g_backend.caps.kernel_release, sizeof(g_backend.caps.kernel_release), "%s", rel);
    probe_common_paths(&g_backend);

    /* External speaker support is DISABLED by default; when disabled in settings.conf,
     * device speaker capability is completely removed so no app or driver path can use it. */
    bool spk_en = false;
    {
        FILE *sf = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
        if (sf) {
            char line[128];
            while (fgets(line, sizeof(line), sf)) {
                char k[64];
                int v = 0;
                if (sscanf(line, "%63[^=]=%d", k, &v) == 2 && strcmp(k, "speaker_enabled") == 0) {
                    spk_en = (v != 0);
                }
            }
            fclose(sf);
        }
    }
    g_backend.caps.has_speaker = (g_backend.speaker_ctl_name != NULL) && spk_en;
}

void inni_backend_set_speaker_cap(bool enabled)
{
    pthread_once(&g_backend_once, init_backend_once);
    g_backend.caps.has_speaker = (g_backend.speaker_ctl_name != NULL) && enabled;
}

const struct inni_hal_backend *inni_backend_get(void)
{
    pthread_once(&g_backend_once, init_backend_once);
    return &g_backend;
}

const struct inni_device_caps *inni_get_caps(void)
{
    return &inni_backend_get()->caps;
}

enum inni_device_model inni_device_model(void)
{
    return inni_backend_get()->caps.model;
}

enum inni_kernel_kind inni_kernel_kind(void)
{
    return inni_backend_get()->caps.kernel_kind;
}

bool inni_kernel_is_nugget(void)
{
    return inni_backend_get()->caps.kernel_kind == INNI_KERNEL_NUGGET_618;
}

const char *inni_backend_name(void)
{
    return inni_backend_get()->backend_name;
}

const char *inni_sdcard_root(void)
{
    return inni_backend_get()->caps.sdcard_root;
}

const char *inni_internal_root(void)
{
    return inni_backend_get()->caps.internal_root;
}

const char *inni_system_dir(void)
{
    return inni_backend_get()->caps.system_dir;
}
