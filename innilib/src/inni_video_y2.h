/***************************************************************************
 * InniLib - Y2 (MT6582) /dev/y2-vdec Backend Internals
 *
 * UAPI structures mirror kernels/y2/platform/y2-vdec.h.
 ****************************************************************************/
#ifndef INNI_VIDEO_Y2_H
#define INNI_VIDEO_Y2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "inni_video_internal.h"

#define Y2_VDEC_MAX_FRAMES 24
#define Y2_VDEC_CODEC_H264 1
#define Y2_VDEC_CODEC_MPEG4 2

#define Y2_VDEC_MAP_BITSTREAM 0
#define Y2_VDEC_MAP_FRAME(n) (1 + (n))

struct y2_vdec_config {
    uint32_t codec;
    uint32_t width, height;
    uint32_t frames;
    uint32_t y_size, c_size;
    uint32_t bitstream_size;
    uint32_t reserved;
};

#define Y2_VDEC_H264_REF_LONG   0x01
#define Y2_VDEC_H264_REF_TOP    0x02
#define Y2_VDEC_H264_REF_BOTTOM 0x04
#define Y2_VDEC_H264_REF_FIELDS 0x08
#define Y2_VDEC_H264_REF_MBAFF  0x10

struct y2_vdec_h264_ref {
    uint8_t  frame;
    uint8_t  flags;
    uint16_t number;
    int32_t  top_poc, bottom_poc;
};

#define Y2_VDEC_H264_CABAC             0x0001
#define Y2_VDEC_H264_PIC_ORDER_PRESENT 0x0002
#define Y2_VDEC_H264_WEIGHTED_PRED     0x0004
#define Y2_VDEC_H264_DEBLOCKING_CONTROL 0x0008
#define Y2_VDEC_H264_CONSTRAINED_INTRA 0x0010
#define Y2_VDEC_H264_TRANSFORM_8X8     0x0020
#define Y2_VDEC_H264_REDUNDANT_PIC_CNT 0x0040
#define Y2_VDEC_H264_SCALING           0x0080
#define Y2_VDEC_H264_DELTA_POC_ZERO    0x0100
#define Y2_VDEC_H264_DIRECT_8X8        0x0200
#define Y2_VDEC_H264_FIELDS            0x0400
#define Y2_VDEC_H264_MBAFF             0x0800

#define Y2_VDEC_H264_TOP_FIELD    1
#define Y2_VDEC_H264_BOTTOM_FIELD 2
#define Y2_VDEC_H264_FRAME        3

struct y2_vdec_h264 {
    uint32_t size;
    uint8_t  frame;
    uint8_t  nal_ref_idc, nal_unit_type;
    uint8_t  refs;
    uint16_t flags;
    uint16_t frame_num;
    int32_t  top_poc, bottom_poc;
    uint8_t  log2_max_frame_num, poc_type, log2_max_poc_lsb, max_ref_frames;
    uint8_t  weighted_bipred_idc, ref_l0_default, ref_l1_default;
    int8_t   pic_init_qp, chroma_qp_offset, second_chroma_qp_offset;
    uint8_t  structure;
    uint8_t  reserved;
    struct y2_vdec_h264_ref ref[16];
    uint8_t  scaling4[6][16], scaling8[2][64];
    uint32_t error;
    uint32_t complete;
    uint32_t mb_x, mb_y;
};

#define Y2_VDEC_MPEG4_INTERLACED      0x0001
#define Y2_VDEC_MPEG4_TOP_FIELD_FIRST 0x0002
#define Y2_VDEC_MPEG4_ALTERNATE_SCAN  0x0004
#define Y2_VDEC_MPEG4_QUARTER_SAMPLE  0x0008
#define Y2_VDEC_MPEG4_MPEG_QUANT      0x0010
#define Y2_VDEC_MPEG4_RESYNC_DISABLE  0x0020
#define Y2_VDEC_MPEG4_DATA_PARTITIONED 0x0040
#define Y2_VDEC_MPEG4_REVERSIBLE_VLC  0x0080
#define Y2_VDEC_MPEG4_ROUNDING        0x0100
#define Y2_VDEC_MPEG4_BACKWARD_INTRA  0x0200

#define Y2_VDEC_MPEG4_I 0
#define Y2_VDEC_MPEG4_P 1
#define Y2_VDEC_MPEG4_B 2

struct y2_vdec_mpeg4 {
    uint32_t size;
    uint32_t header_bits;
    uint8_t  frame;
    uint8_t  forward, backward;
    uint8_t  coding_type;
    uint16_t flags;
    uint16_t time_increment_resolution;
    uint16_t width, height;
    uint8_t  quant, intra_dc_vlc_thr, fcode_forward, fcode_backward;
    int32_t  trd, trb, trd_field, trb_field;
    uint8_t  intra_matrix[64], inter_matrix[64];
    uint32_t error;
    uint32_t complete;
    uint32_t mb_x, mb_y;
};

struct y2_video_state {
    int      fd;
    bool     configured;
    uint32_t codec;
    uint32_t frame_count;
    uint32_t y_size;
    uint32_t c_size;
    uint32_t bitstream_size;
    size_t   frame_size;

    uint8_t *bitstream;
    uint8_t *frames[Y2_VDEC_MAX_FRAMES];
    bool     slot_busy[Y2_VDEC_MAX_FRAMES];

    uint8_t *out_buf;
    size_t   out_cap;
    int      want_frames;
    int      configured_width;
    int      configured_height;

    void    *h264_state;
    void    *mpeg4_state;
};

int  y2_device_configure(struct y2_video_state *st, uint32_t codec,
                         int width, int height, int want_frames);
void y2_device_close(struct y2_video_state *st);
int  y2_unpack_frame(struct y2_video_state *st, int frame_index,
                     int src_x, int src_y, int width, int height,
                     uint32_t flags, struct inni_video_frame *out);
int  y2_alloc_slot(struct y2_video_state *st, int exclude_a, int exclude_b);
void y2_free_slot(struct y2_video_state *st, int slot);

/* H.264 backend state lives in inni_video_y2_h264.c. */
int  y2_h264_open(struct y2_video_state *st, const struct inni_video_config *cfg);
int  y2_h264_decode(struct y2_video_state *st, const uint8_t *au, size_t au_size,
                    int64_t pts_ms, struct inni_video_frame *out);
int  y2_h264_flush(struct y2_video_state *st);
void y2_h264_close(struct y2_video_state *st);

#endif /* INNI_VIDEO_Y2_H */
