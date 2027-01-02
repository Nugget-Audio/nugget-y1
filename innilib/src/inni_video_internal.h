/***************************************************************************
 * InniLib - Internal Hardware Video Decoder Dispatcher
 ****************************************************************************/
#ifndef INNI_VIDEO_INTERNAL_H
#define INNI_VIDEO_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "inni_backend.h"
#include "innilib.h"

struct inni_video_decoder {
    enum inni_video_backend backend;
    enum inni_video_codec   codec;
    int      width;
    int      height;
    int      max_frames;
    uint8_t *extradata;
    size_t   extradata_size;
    uint32_t sequence;
    void    *priv;
};

#endif /* INNI_VIDEO_INTERNAL_H */
