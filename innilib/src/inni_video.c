/***************************************************************************
 * InniLib - Unified Hardware Video Decoder Dispatch
 *
 * Selects the device-appropriate video backend at runtime:
 *   Y1 (MT6572): stock Bionic helper over /dev/Vcodec (H.264)
 *   Y2 (MT6582): /dev/y2-vdec raw per-picture stateless driver (H.264/MPEG-4)
 *   Future/generic: clean -ENODEV fallback (applications use software)
 ****************************************************************************/
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "inni_video_internal.h"

static bool backend_available(enum inni_video_backend backend)
{
    switch (backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            return inni_video_y1_probe();
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            return inni_video_y2_probe();
        default:
            return false;
    }
}

bool inni_video_available(void)
{
    const struct inni_device_caps *caps = inni_get_caps();
    if (!caps->has_hw_video || caps->video_backend == INNI_VIDEO_BACKEND_NONE)
        return false;
    return backend_available(caps->video_backend);
}

bool inni_video_codec_supported(enum inni_video_codec codec)
{
    const struct inni_device_caps *caps = inni_get_caps();
    if ((int)codec < 0 || (int)codec >= 32)
        return false;
    if (!(caps->video_codec_mask & (1u << (unsigned)codec)))
        return false;
    return inni_video_available();
}

enum inni_video_backend inni_video_backend(void)
{
    return inni_get_caps()->video_backend;
}

const char *inni_video_backend_name(void)
{
    switch (inni_get_caps()->video_backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            return "y1-mtk";
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            return "y2-vdec";
        default:
            return "none";
    }
}

inni_video_decoder *inni_video_open(const struct inni_video_config *cfg)
{
    if (!cfg || cfg->flags != 0)
        return NULL;

    const struct inni_device_caps *caps = inni_get_caps();
    if (!caps->has_hw_video || caps->video_backend == INNI_VIDEO_BACKEND_NONE)
        return NULL;
    if ((int)cfg->codec < 0 || (int)cfg->codec >= 32 ||
        !(caps->video_codec_mask & (1u << (unsigned)cfg->codec)))
        return NULL;
    if (!backend_available(caps->video_backend))
        return NULL;
    if (cfg->max_frames < 0 || cfg->max_frames > 64)
        return NULL;
    if (cfg->extradata_size > 0 && !cfg->extradata)
        return NULL;
    if (cfg->extradata_size > 4u * 1024u * 1024u)
        return NULL;

    inni_video_decoder *dec = (inni_video_decoder *)calloc(1, sizeof(*dec));
    if (!dec)
        return NULL;

    dec->backend = caps->video_backend;
    dec->codec = cfg->codec;
    dec->width = cfg->width;
    dec->height = cfg->height;
    dec->max_frames = cfg->max_frames;

    if (cfg->extradata_size > 0) {
        dec->extradata = (uint8_t *)malloc(cfg->extradata_size);
        if (!dec->extradata) {
            free(dec);
            return NULL;
        }
        memcpy(dec->extradata, cfg->extradata, cfg->extradata_size);
        dec->extradata_size = cfg->extradata_size;
    }

    int rc;
    switch (dec->backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            rc = inni_video_y1_open(dec, cfg);
            break;
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            rc = inni_video_y2_open(dec, cfg);
            break;
        default:
            rc = -ENODEV;
            break;
    }
    if (rc != 0) {
        free(dec->extradata);
        free(dec);
        return NULL;
    }
    return dec;
}

int inni_video_decode(inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                      int64_t pts_ms, struct inni_video_frame *out_frame)
{
    if (!dec || !out_frame)
        return -EINVAL;
    if (au_size > 0 && !au)
        return -EINVAL;

    memset(out_frame, 0, sizeof(*out_frame));
    int rc;
    switch (dec->backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            rc = inni_video_y1_decode(dec, au, au_size, pts_ms, out_frame);
            break;
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            rc = inni_video_y2_decode(dec, au, au_size, pts_ms, out_frame);
            break;
        default:
            return -ENODEV;
    }
    if (rc == 1) {
        out_frame->pts_ms = pts_ms;
        out_frame->sequence = dec->sequence++;
    }
    return rc;
}

int inni_video_flush(inni_video_decoder *dec)
{
    if (!dec)
        return -EINVAL;
    switch (dec->backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            return inni_video_y1_flush(dec);
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            return inni_video_y2_flush(dec);
        default:
            return -ENODEV;
    }
}

void inni_video_close(inni_video_decoder *dec)
{
    if (!dec)
        return;
    switch (dec->backend) {
        case INNI_VIDEO_BACKEND_Y1_MTK:
            inni_video_y1_close(dec);
            break;
        case INNI_VIDEO_BACKEND_Y2_VDEC:
            inni_video_y2_close(dec);
            break;
        default:
            break;
    }
    free(dec->extradata);
    free(dec);
}

const char *inni_video_strerror(int rc)
{
    if (rc >= 0)
        return "ok";
    switch (-rc) {
        case ENODEV:   return "video device not available";
        case ENOTSUP:  return "stream mode not supported by hardware decoder";
        case EINVAL:   return "invalid video stream or configuration";
        case ENOMEM:   return "out of memory";
        case ENOBUFS:  return "video buffer too small";
        case EMSGSIZE: return "video packet too large";
        case EIO:      return "video decoder I/O error";
        case EAGAIN:   return "decoder busy";
        case EBUSY:    return "decoder device busy";
        case ENODATA:  return "keyframe required before decoding";
        case EPERM:    return "video decoder permission denied";
        default:       return "video decode error";
    }
}
