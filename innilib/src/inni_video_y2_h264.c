/***************************************************************************
 * InniLib - Y2 (MT6582) H.264 Parser + /dev/y2-vdec Picture Driver
 *
 * Progressive 4:2:0 8-bit frames only. Parses SPS/PPS, picture order,
 * reference marking and DPB state in userspace, then sends one picture per
 * Y2_VDEC_H264_DECODE ioctl. Unsupported modes return -ENOTSUP so callers
 * can fall back to software decoding.
 ****************************************************************************/
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "inni_video_bits.h"
#include "inni_video_y2.h"

#define Y2_VDEC_H264_DECODE _IOWR('y', 2, struct y2_vdec_h264)
#define Y2_H264_BITSTREAM_TAIL 0x104u
#define Y2_H264_MAX_REFS 16

struct h264_sps {
    bool valid;
    int profile_idc;
    int sps_id;
    int chroma_format_idc;
    int log2_max_frame_num;
    int poc_type;
    int log2_max_poc_lsb;
    bool delta_pic_order_always_zero;
    int max_num_ref_frames;
    bool gaps_allowed;
    int mb_width, mb_height;
    int coded_w, coded_h;
    int crop_left, crop_right, crop_top, crop_bottom;
    int visible_w, visible_h;
    bool direct_8x8;
};

struct h264_pps {
    bool valid;
    int sps_id;
    bool cabac;
    bool pic_order_present;
    int l0_default_minus1;
    int l1_default_minus1;
    bool weighted_pred;
    int weighted_bipred_idc;
    int pic_init_qp_minus26;
    int pic_init_qs_minus26;
    int chroma_qp_offset;
    int second_chroma_qp_offset;
    bool deblocking_control;
    bool constrained_intra;
    bool redundant_pic_cnt;
    bool transform_8x8;
};

struct h264_dpb_entry {
    bool used;
    int slot;
    bool is_long;
    int long_idx;
    uint16_t frame_num;
    int32_t top_poc, bottom_poc;
    uint64_t order;
};

struct h264_mmco {
    uint8_t op;
    uint32_t arg0, arg1;
};

struct h264_slice_info {
    uint8_t nal_ref_idc;
    uint8_t nal_unit_type;
    bool idr;
    uint32_t first_mb;
    uint32_t slice_type;
    uint32_t kind; /* 0=P, 1=B, 2=I */
    uint32_t pps_id;
    uint32_t frame_num;
    int32_t top_poc, bottom_poc;
    int32_t poc_msb, poc_lsb;
    int frame_num_offset;
    bool adaptive_marking;
    bool no_output_prior;
    bool long_term_idr;
    bool has_mmco5;
    int mmco_count;
    struct h264_mmco mmco[66];
};

struct h264_state {
    struct h264_sps sps[32];
    struct h264_pps pps[256];
    struct h264_dpb_entry dpb[Y2_H264_MAX_REFS];
    int dpb_count;

    int32_t prev_poc_msb;
    int32_t prev_poc_lsb;
    int prev_frame_num;
    int prev_frame_num_offset;

    bool need_keyframe;
    uint64_t decode_order;

    uint8_t *scratch;
    size_t   scratch_cap;
    uint8_t *slice_buf;
    size_t   slice_len;
    size_t   slice_cap;
};

static int h264_unescape(struct h264_state *h, const uint8_t *src, size_t len,
                         const uint8_t **out, size_t *out_len)
{
    if (len > h->scratch_cap) {
        uint8_t *nb = (uint8_t *)realloc(h->scratch, len);
        if (!nb)
            return -ENOMEM;
        h->scratch = nb;
        h->scratch_cap = len;
    }
    size_t n = 0;
    int zeros = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = src[i];
        if (zeros >= 2 && c == 3) {
            /* Emulation prevention byte: drop it and restart the zero count. */
            zeros = 0;
            continue;
        }
        h->scratch[n++] = c;
        if (c == 0)
            zeros++;
        else
            zeros = 0;
    }
    *out = h->scratch;
    *out_len = n;
    return 0;
}

static size_t h264_find_start(const uint8_t *buf, size_t len, size_t from)
{
    for (size_t i = from; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
            return i;
    }
    return SIZE_MAX;
}

static bool h264_is_high_profile(int profile)
{
    switch (profile) {
        case 100: case 110: case 122: case 244: case 44:
        case 83: case 86: case 118: case 128: case 138:
        case 139: case 134: case 135:
            return true;
        default:
            return false;
    }
}

static int h264_parse_sps(struct h264_state *h, const uint8_t *nal, size_t len)
{
    const uint8_t *buf;
    size_t n;
    int rc = h264_unescape(h, nal, len, &buf, &n);
    if (rc != 0)
        return rc;
    if (n < 4)
        return -EINVAL;

    struct inni_bits b;
    inni_bits_init(&b, buf, n);
    (void)inni_bits_get(&b, 8); /* NAL header */
    int profile = (int)inni_bits_get(&b, 8);
    (void)inni_bits_get(&b, 8); /* constraint flags */
    (void)inni_bits_get(&b, 8); /* level_idc */
    uint32_t sps_id_u = inni_bits_ue(&b);
    if (b.error || sps_id_u >= 32)
        return -EINVAL;
    int sps_id = (int)sps_id_u;

    int chroma = 1;
    if (h264_is_high_profile(profile)) {
        chroma = (int)inni_bits_ue(&b);
        if (chroma == 3)
            (void)inni_bits_flag(&b); /* separate_colour_plane_flag */
        int bit_depth_luma = (int)inni_bits_ue(&b);
        int bit_depth_chroma = (int)inni_bits_ue(&b);
        (void)inni_bits_flag(&b); /* qpprime_y_zero_transform_bypass_flag */
        bool scaling_present = inni_bits_flag(&b);
        if (chroma != 1 || bit_depth_luma != 0 || bit_depth_chroma != 0 ||
            scaling_present)
            return -ENOTSUP;
    }
    uint32_t l2fn = inni_bits_ue(&b);
    if (b.error || l2fn > 12)
        return -EINVAL;
    int log2_max_frame_num = (int)l2fn + 4;
    uint32_t poc_u = inni_bits_ue(&b);
    if (b.error || poc_u > 2)
        return -EINVAL;
    int poc_type = (int)poc_u;
    if (poc_type == 1)
        return -ENOTSUP; /* offset cycle POC streams use software fallback */
    int log2_max_poc_lsb = 0;
    if (poc_type == 0) {
        uint32_t l2poc = inni_bits_ue(&b);
        if (b.error || l2poc > 12)
            return -EINVAL;
        log2_max_poc_lsb = (int)l2poc + 4;
    }
    uint32_t max_refs_u = inni_bits_ue(&b);
    if (b.error)
        return -EINVAL;
    if (max_refs_u > Y2_H264_MAX_REFS)
        return -ENOTSUP;
    int max_refs = (int)max_refs_u;
    bool gaps = inni_bits_flag(&b);
    uint32_t mb_w_u = inni_bits_ue(&b);
    uint32_t mb_h_u = inni_bits_ue(&b);
    if (b.error || mb_w_u > 119 || mb_h_u > 119)
        return -ENOTSUP;
    int mb_width = (int)mb_w_u + 1;
    int mb_height_map = (int)mb_h_u + 1;
    bool frame_mbs_only = inni_bits_flag(&b);
    if (!frame_mbs_only)
        return -ENOTSUP; /* field/MBAFF streams use software fallback */
    bool direct_8x8 = inni_bits_flag(&b);
    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    if (inni_bits_flag(&b)) {
        crop_l = inni_bits_ue(&b);
        crop_r = inni_bits_ue(&b);
        crop_t = inni_bits_ue(&b);
        crop_b = inni_bits_ue(&b);
    }
    (void)inni_bits_flag(&b); /* vui_parameters_present_flag */
    if (b.error)
        return -EINVAL;
    if (crop_l > 8192 || crop_r > 8192 || crop_t > 8192 || crop_b > 8192)
        return -EINVAL;
    int crop_left = (int)crop_l, crop_right = (int)crop_r;
    int crop_top = (int)crop_t, crop_bottom = (int)crop_b;

    int coded_w = mb_width * 16;
    int coded_h = mb_height_map * 16;
    if (coded_w < 64 || coded_h < 64 || coded_w > 1920 || coded_h > 1920 ||
        (uint64_t)coded_w * (uint64_t)coded_h > 1920u * 1088u)
        return -ENOTSUP;
    uint64_t crop_x = ((uint64_t)crop_left + (uint64_t)crop_right) * 2u;
    uint64_t crop_y = ((uint64_t)crop_top + (uint64_t)crop_bottom) * 2u;
    if (crop_x >= (uint64_t)coded_w || crop_y >= (uint64_t)coded_h)
        return -EINVAL;
    int visible_w = coded_w - (int)crop_x;
    int visible_h = coded_h - (int)crop_y;
    if (visible_w < 2 || visible_h < 2)
        return -EINVAL;

    struct h264_sps *s = &h->sps[sps_id];
    memset(s, 0, sizeof(*s));
    s->valid = true;
    s->profile_idc = profile;
    s->sps_id = sps_id;
    s->chroma_format_idc = chroma;
    s->log2_max_frame_num = log2_max_frame_num;
    s->poc_type = poc_type;
    s->log2_max_poc_lsb = log2_max_poc_lsb;
    s->delta_pic_order_always_zero = false;
    s->max_num_ref_frames = max_refs;
    s->gaps_allowed = gaps;
    s->mb_width = mb_width;
    s->mb_height = mb_height_map;
    s->coded_w = coded_w;
    s->coded_h = coded_h;
    s->crop_left = crop_left;
    s->crop_right = crop_right;
    s->crop_top = crop_top;
    s->crop_bottom = crop_bottom;
    s->visible_w = visible_w;
    s->visible_h = visible_h;
    s->direct_8x8 = direct_8x8;
    return 0;
}

static int h264_parse_pps(struct h264_state *h, const uint8_t *nal, size_t len)
{
    const uint8_t *buf;
    size_t n;
    int rc = h264_unescape(h, nal, len, &buf, &n);
    if (rc != 0)
        return rc;
    if (n < 2)
        return -EINVAL;

    struct inni_bits b;
    inni_bits_init(&b, buf, n);
    (void)inni_bits_get(&b, 8); /* NAL header */
    uint32_t pps_id_u = inni_bits_ue(&b);
    uint32_t sps_id_u = inni_bits_ue(&b);
    if (b.error || pps_id_u >= 256 || sps_id_u >= 32)
        return -EINVAL;
    int pps_id = (int)pps_id_u;
    int sps_id = (int)sps_id_u;
    bool cabac = inni_bits_flag(&b);
    bool pic_order_present = inni_bits_flag(&b);
    uint32_t slice_groups = inni_bits_ue(&b);
    if (b.error)
        return -EINVAL;
    if (slice_groups != 0)
        return -ENOTSUP;
    uint32_t l0_u = inni_bits_ue(&b);
    uint32_t l1_u = inni_bits_ue(&b);
    if (b.error || l0_u > 31 || l1_u > 31)
        return -EINVAL;
    int l0 = (int)l0_u;
    int l1 = (int)l1_u;
    bool weighted_pred = inni_bits_flag(&b);
    int weighted_bipred = (int)inni_bits_get(&b, 2);
    if (weighted_bipred > 2)
        return -EINVAL;
    int pic_init_qp = (int)inni_bits_se(&b);
    int pic_init_qs = (int)inni_bits_se(&b);
    int chroma_qp = (int)inni_bits_se(&b);
    bool deblocking = inni_bits_flag(&b);
    bool constrained = inni_bits_flag(&b);
    bool redundant = inni_bits_flag(&b);
    bool transform_8x8 = false;
    int second_chroma = chroma_qp;
    if (!b.error && inni_bits_more_rbsp(&b)) {
        transform_8x8 = inni_bits_flag(&b);
        if (inni_bits_flag(&b)) /* pic_scaling_matrix_present_flag */
            return -ENOTSUP;
        second_chroma = (int)inni_bits_se(&b);
    }
    if (b.error)
        return -EINVAL;
    if (pic_init_qp < -26 || pic_init_qp > 25 ||
        pic_init_qs < -26 || pic_init_qs > 25 ||
        chroma_qp < -12 || chroma_qp > 12 ||
        second_chroma < -12 || second_chroma > 12)
        return -EINVAL;

    struct h264_pps *p = &h->pps[pps_id];
    memset(p, 0, sizeof(*p));
    p->valid = true;
    p->sps_id = sps_id;
    p->cabac = cabac;
    p->pic_order_present = pic_order_present;
    p->l0_default_minus1 = l0;
    p->l1_default_minus1 = l1;
    p->weighted_pred = weighted_pred;
    p->weighted_bipred_idc = weighted_bipred;
    p->pic_init_qp_minus26 = pic_init_qp;
    p->pic_init_qs_minus26 = pic_init_qs;
    p->chroma_qp_offset = chroma_qp;
    p->second_chroma_qp_offset = second_chroma;
    p->deblocking_control = deblocking;
    p->constrained_intra = constrained;
    p->redundant_pic_cnt = redundant;
    p->transform_8x8 = transform_8x8;
    return 0;
}

static int h264_parse_headers(struct h264_state *h, const uint8_t *buf, size_t len)
{
    size_t pos = 0;
    while (pos + 3 <= len) {
        size_t sc = h264_find_start(buf, len, pos);
        if (sc == SIZE_MAX)
            break;
        size_t ns = sc + 3;
        if (ns >= len)
            break;
        size_t next = h264_find_start(buf, len, ns);
        size_t ne = (next == SIZE_MAX) ? len : next;
        uint8_t type = buf[ns] & 0x1F;
        if (type == 7) {
            int rc = h264_parse_sps(h, buf + ns, ne - ns);
            if (rc != 0)
                return rc;
        } else if (type == 8) {
            int rc = h264_parse_pps(h, buf + ns, ne - ns);
            if (rc != 0)
                return rc;
        }
        pos = (next == SIZE_MAX) ? len : next;
    }
    return 0;
}

static int h264_parse_extradata(struct h264_state *h, const uint8_t *in, size_t size)
{
    if (!in || size == 0)
        return 0;
    /* avcC configuration record. */
    if (size >= 7 && in[0] == 1 && (in[5] & 0xE0) == 0xE0) {
        const uint8_t *p = in + 6;
        const uint8_t *end = in + size;
        int nsps = in[5] & 0x1F;
        for (int i = 0; i < nsps; i++) {
            if (end - p < 2)
                return -EINVAL;
            size_t n = ((size_t)p[0] << 8) | p[1];
            p += 2;
            if (n == 0 || (size_t)(end - p) < n)
                return -EINVAL;
            int rc = h264_parse_sps(h, p, n);
            if (rc != 0)
                return rc;
            p += n;
        }
        if (p >= end)
            return -EINVAL;
        int npps = *p++;
        for (int i = 0; i < npps; i++) {
            if (end - p < 2)
                return -EINVAL;
            size_t n = ((size_t)p[0] << 8) | p[1];
            p += 2;
            if (n == 0 || (size_t)(end - p) < n)
                return -EINVAL;
            int rc = h264_parse_pps(h, p, n);
            if (rc != 0)
                return rc;
            p += n;
        }
        return 0;
    }
    /* Annex B SPS/PPS (or a single raw NAL). */
    if (h264_find_start(in, size, 0) != SIZE_MAX)
        return h264_parse_headers(h, in, size);
    uint8_t type = in[0] & 0x1F;
    if (type == 7)
        return h264_parse_sps(h, in, size);
    if (type == 8)
        return h264_parse_pps(h, in, size);
    return -EINVAL;
}

static int h264_parse_slice_header(struct h264_state *h, const uint8_t *nal, size_t len,
                                   struct h264_slice_info *si,
                                   const struct h264_sps **sps_out,
                                   const struct h264_pps **pps_out)
{
    memset(si, 0, sizeof(*si));
    const uint8_t *buf;
    size_t n;
    int rc = h264_unescape(h, nal, len, &buf, &n);
    if (rc != 0)
        return rc;
    if (n < 2)
        return -EINVAL;

    struct inni_bits b;
    inni_bits_init(&b, buf, n);
    uint32_t hdr = inni_bits_get(&b, 8);
    si->nal_ref_idc = (uint8_t)((hdr >> 5) & 3);
    si->nal_unit_type = (uint8_t)(hdr & 0x1F);
    if (si->nal_unit_type != 1 && si->nal_unit_type != 5)
        return -EINVAL;
    si->idr = (si->nal_unit_type == 5);

    uint32_t first_mb = inni_bits_ue(&b);
    if (b.error || first_mb != 0)
        return -EINVAL;
    si->first_mb = first_mb;
    uint32_t slice_type = inni_bits_ue(&b);
    if (b.error || slice_type > 9)
        return -EINVAL;
    si->slice_type = slice_type;
    si->kind = slice_type % 5;
    if (si->kind >= 3) /* SP / SI */
        return -ENOTSUP;
    uint32_t pps_id = inni_bits_ue(&b);
    if (b.error || pps_id >= 256)
        return -EINVAL;
    si->pps_id = pps_id;
    struct h264_pps *pps = &h->pps[si->pps_id];
    if (!pps->valid)
        return -EINVAL;
    struct h264_sps *sps = &h->sps[pps->sps_id];
    if (!sps->valid)
        return -EINVAL;
    *sps_out = sps;
    *pps_out = pps;

    si->frame_num = inni_bits_get(&b, (unsigned)sps->log2_max_frame_num);
    if (b.error)
        return -EINVAL;
    if (si->frame_num == (1u << sps->log2_max_frame_num) - 1u)
        return -EINVAL;
    if (si->idr) {
        (void)inni_bits_ue(&b); /* idr_pic_id */
    }

    if (sps->poc_type == 0) {
        uint32_t max_lsb = 1u << sps->log2_max_poc_lsb;
        int32_t lsb = (int32_t)inni_bits_get(&b, (unsigned)sps->log2_max_poc_lsb);
        int32_t delta_bottom = 0;
        if (pps->pic_order_present)
            delta_bottom = inni_bits_se(&b);
        if (b.error)
            return -EINVAL;
        if (si->idr) {
            si->poc_msb = 0;
            si->poc_lsb = lsb;
            si->top_poc = 0;
            si->bottom_poc = 0;
        } else {
            int32_t msb;
            if (lsb < h->prev_poc_lsb &&
                (uint32_t)(h->prev_poc_lsb - lsb) >= max_lsb / 2)
                msb = h->prev_poc_msb + (int32_t)max_lsb;
            else if (lsb > h->prev_poc_lsb &&
                     (uint32_t)(lsb - h->prev_poc_lsb) > max_lsb / 2)
                msb = h->prev_poc_msb - (int32_t)max_lsb;
            else
                msb = h->prev_poc_msb;
            si->poc_msb = msb;
            si->poc_lsb = lsb;
            si->top_poc = msb + lsb;
            si->bottom_poc = si->top_poc + delta_bottom;
        }
    } else { /* poc_type == 2 */
        int max_frame = 1 << sps->log2_max_frame_num;
        int offset;
        if (si->idr) {
            offset = 0;
        } else {
            offset = h->prev_frame_num_offset;
            if (h->prev_frame_num > (int)si->frame_num)
                offset += max_frame;
        }
        int poc = 2 * ((int)si->frame_num + offset);
        if (si->nal_ref_idc == 0)
            poc -= 1;
        si->frame_num_offset = offset;
        si->top_poc = poc;
        si->bottom_poc = poc;
        si->poc_msb = 0;
        si->poc_lsb = 0;
    }
    if (b.error)
        return -EINVAL;

    if (pps->redundant_pic_cnt) {
        (void)inni_bits_ue(&b);
        if (b.error)
            return -EINVAL;
    }
    if (si->kind == 1) /* B */
        (void)inni_bits_flag(&b); /* direct_spatial_mv_pred_flag */

    uint32_t l0 = (uint32_t)pps->l0_default_minus1 + 1u;
    uint32_t l1 = (uint32_t)pps->l1_default_minus1 + 1u;
    if (si->kind == 0 || si->kind == 1) {
        if (inni_bits_flag(&b)) {
            uint32_t l0_u = inni_bits_ue(&b);
            uint32_t l1_u = 0;
            if (si->kind == 1)
                l1_u = inni_bits_ue(&b);
            if (b.error || l0_u > 31u || l1_u > 31u)
                return -EINVAL;
            l0 = l0_u + 1u;
            if (si->kind == 1)
                l1 = l1_u + 1u;
        }
    }

    /* ref_pic_list_modification() */
    if (si->kind == 0 || si->kind == 1) {
        if (inni_bits_flag(&b)) {
            for (int n = 0; n < 64; n++) {
                uint32_t idc = inni_bits_ue(&b);
                if (b.error)
                    return -EINVAL;
                if (idc == 3)
                    break;
                if (idc > 2)
                    return -EINVAL;
                (void)inni_bits_ue(&b);
                if (n == 63)
                    return -EINVAL;
            }
        }
    }
    if (si->kind == 1) {
        if (inni_bits_flag(&b)) {
            for (int n = 0; n < 64; n++) {
                uint32_t idc = inni_bits_ue(&b);
                if (b.error)
                    return -EINVAL;
                if (idc == 3)
                    break;
                if (idc > 2)
                    return -EINVAL;
                (void)inni_bits_ue(&b);
                if (n == 63)
                    return -EINVAL;
            }
        }
    }

    /* pred_weight_table() */
    bool weights = (pps->weighted_pred && si->kind == 0) ||
                   (pps->weighted_bipred_idc == 1 && si->kind == 1);
    if (weights) {
        uint32_t luma_den = inni_bits_ue(&b);
        uint32_t chroma_den = inni_bits_ue(&b); /* 4:2:0 */
        if (b.error || luma_den > 7 || chroma_den > 7)
            return -EINVAL;
        uint32_t counts[2] = { l0, (si->kind == 1) ? l1 : 0 };
        int lists = (si->kind == 1) ? 2 : 1;
        for (int list = 0; list < lists; list++) {
            for (uint32_t i = 0; i < counts[list]; i++) {
                if (inni_bits_flag(&b)) {
                    (void)inni_bits_se(&b);
                    (void)inni_bits_se(&b);
                }
                if (inni_bits_flag(&b)) {
                    (void)inni_bits_se(&b);
                    (void)inni_bits_se(&b);
                    (void)inni_bits_se(&b);
                    (void)inni_bits_se(&b);
                }
            }
        }
        if (b.error)
            return -EINVAL;
    }

    /* dec_ref_pic_marking() */
    if (si->nal_ref_idc != 0) {
        if (si->idr) {
            si->no_output_prior = inni_bits_flag(&b);
            si->long_term_idr = inni_bits_flag(&b);
            if (b.error)
                return -EINVAL;
        } else {
            si->adaptive_marking = inni_bits_flag(&b);
            if (b.error)
                return -EINVAL;
            if (si->adaptive_marking) {
                for (int n = 0; n < 66; n++) {
                    uint32_t op = inni_bits_ue(&b);
                    if (b.error || op > 6)
                        return -EINVAL;
                    if (op == 0)
                        break;
                    if (si->mmco_count >= 66)
                        return -EINVAL;
                    struct h264_mmco *m = &si->mmco[si->mmco_count++];
                    memset(m, 0, sizeof(*m));
                    m->op = (uint8_t)op;
                    if (op == 1 || op == 2 || op == 4 || op == 6) {
                        m->arg0 = inni_bits_ue(&b);
                    } else if (op == 3) {
                        m->arg0 = inni_bits_ue(&b);
                        m->arg1 = inni_bits_ue(&b);
                    } else if (op == 5) {
                        si->has_mmco5 = true;
                    }
                    if (b.error)
                        return -EINVAL;
                }
            }
        }
    }
    return 0;
}

static void h264_remove_dpb(struct y2_video_state *st, struct h264_state *h, int idx)
{
    if (idx < 0 || idx >= h->dpb_count)
        return;
    y2_free_slot(st, h->dpb[idx].slot);
    for (int i = idx; i + 1 < h->dpb_count; i++)
        h->dpb[i] = h->dpb[i + 1];
    h->dpb_count--;
    memset(&h->dpb[h->dpb_count], 0, sizeof(h->dpb[h->dpb_count]));
}

static void h264_clear_dpb(struct y2_video_state *st, struct h264_state *h)
{
    while (h->dpb_count > 0)
        h264_remove_dpb(st, h, h->dpb_count - 1);
}

static int h264_short_target(int curr_frame_num, uint32_t diff_minus1, int max_frame)
{
    int target = curr_frame_num - (int)(diff_minus1 + 1u);
    target %= max_frame;
    if (target < 0)
        target += max_frame;
    return target;
}

static void h264_remove_short_target(struct y2_video_state *st, struct h264_state *h,
                                     int curr_frame_num, int max_frame,
                                     uint32_t diff_minus1)
{
    int target = h264_short_target(curr_frame_num, diff_minus1, max_frame);
    for (int i = 0; i < h->dpb_count; i++) {
        if (h->dpb[i].used && !h->dpb[i].is_long &&
            (int)h->dpb[i].frame_num == target) {
            h264_remove_dpb(st, h, i);
            return;
        }
    }
}

static int h264_find_long(struct h264_state *h, uint32_t long_idx)
{
    for (int i = 0; i < h->dpb_count; i++) {
        if (h->dpb[i].used && h->dpb[i].is_long &&
            (uint32_t)h->dpb[i].long_idx == long_idx)
            return i;
    }
    return -1;
}

static void h264_remove_long(struct y2_video_state *st, struct h264_state *h, uint32_t long_idx)
{
    int idx = h264_find_long(h, long_idx);
    if (idx >= 0)
        h264_remove_dpb(st, h, idx);
}

static bool h264_is_ref_slice(const struct h264_slice_info *si)
{
    return si->nal_ref_idc != 0 || si->nal_unit_type == 5;
}

static int h264_apply_marking(struct y2_video_state *st, struct h264_state *h,
                              const struct h264_sps *sps,
                              const struct h264_slice_info *si,
                              int *effective_frame_num,
                              int32_t *effective_top,
                              int32_t *effective_bottom,
                              bool *current_long,
                              int *current_long_idx)
{
    int max_frame = 1 << sps->log2_max_frame_num;
    *effective_frame_num = (int)si->frame_num;
    *effective_top = si->top_poc;
    *effective_bottom = si->bottom_poc;
    *current_long = false;
    *current_long_idx = 0;

    if (si->idr) {
        *current_long = si->long_term_idr;
        *current_long_idx = 0;
        return 0;
    }
    for (int i = 0; i < si->mmco_count; i++) {
        const struct h264_mmco *m = &si->mmco[i];
        switch (m->op) {
            case 1:
                h264_remove_short_target(st, h, (int)si->frame_num, max_frame, m->arg0);
                break;
            case 2:
                h264_remove_long(st, h, m->arg0);
                break;
            case 3: {
                int target = h264_short_target((int)si->frame_num, m->arg0, max_frame);
                int idx = -1;
                for (int j = 0; j < h->dpb_count; j++) {
                    if (h->dpb[j].used && !h->dpb[j].is_long &&
                        (int)h->dpb[j].frame_num == target) {
                        idx = j;
                        break;
                    }
                }
                h264_remove_long(st, h, m->arg1);
                /* Removal of a duplicate long entry shifts indices. */
                idx = -1;
                for (int j = 0; j < h->dpb_count; j++) {
                    if (h->dpb[j].used && !h->dpb[j].is_long &&
                        (int)h->dpb[j].frame_num == target) {
                        idx = j;
                        break;
                    }
                }
                if (idx >= 0) {
                    h->dpb[idx].is_long = true;
                    h->dpb[idx].long_idx = (int)m->arg1;
                }
                break;
            }
            case 4: {
                int max_long = (int)m->arg0 - 1;
                for (int j = h->dpb_count - 1; j >= 0; j--) {
                    if (h->dpb[j].used && h->dpb[j].is_long &&
                        h->dpb[j].long_idx > max_long)
                        h264_remove_dpb(st, h, j);
                }
                break;
            }
            case 5:
                h264_clear_dpb(st, h);
                *effective_frame_num = 0;
                *effective_top = 0;
                *effective_bottom = 0;
                break;
            case 6:
                *current_long = true;
                *current_long_idx = (int)m->arg0;
                break;
            default:
                break;
        }
    }
    return 0;
}

static int h264_append_slice(struct h264_state *h, const uint8_t *nal, size_t n)
{
    static const uint8_t sc[3] = { 0, 0, 1 };
    size_t need = h->slice_len + 3 + n;
    if (need > 16u * 1024u * 1024u)
        return -ENOSPC;
    if (need > h->slice_cap) {
        size_t cap = h->slice_cap ? h->slice_cap : 65536;
        while (cap < need)
            cap *= 2;
        uint8_t *nb = (uint8_t *)realloc(h->slice_buf, cap);
        if (!nb)
            return -ENOMEM;
        h->slice_buf = nb;
        h->slice_cap = cap;
    }
    memcpy(h->slice_buf + h->slice_len, sc, 3);
    memcpy(h->slice_buf + h->slice_len + 3, nal, n);
    h->slice_len += 3 + n;
    return 0;
}

int y2_h264_open(struct y2_video_state *st, const struct inni_video_config *cfg)
{
    struct h264_state *h = (struct h264_state *)calloc(1, sizeof(*h));
    if (!h)
        return -ENOMEM;
    h->need_keyframe = true;
    if (st->mpeg4_state == NULL)
        st->want_frames = cfg->max_frames;

    if (cfg->extradata && cfg->extradata_size > 0) {
        int rc = h264_parse_extradata(h, cfg->extradata, cfg->extradata_size);
        if (rc != 0) {
            free(h);
            return rc;
        }
    }
    st->h264_state = h;
    return 0;
}

int y2_h264_decode(struct y2_video_state *st, const uint8_t *au, size_t au_size,
                   int64_t pts_ms, struct inni_video_frame *out)
{
    struct h264_state *h = (struct h264_state *)st->h264_state;
    if (!h)
        return -EINVAL;
    if (au_size == 0)
        return 0;

    /* Pass 1: parameter sets (and reject unsupported partition NAL types). */
    size_t pos = 0;
    while (pos + 3 <= au_size) {
        size_t sc = h264_find_start(au, au_size, pos);
        if (sc == SIZE_MAX)
            break;
        size_t ns = sc + 3;
        if (ns >= au_size)
            break;
        size_t next = h264_find_start(au, au_size, ns);
        size_t ne = (next == SIZE_MAX) ? au_size : next;
        uint8_t type = au[ns] & 0x1F;
        if (type == 7) {
            int rc = h264_parse_sps(h, au + ns, ne - ns);
            if (rc != 0)
                return rc;
        } else if (type == 8) {
            int rc = h264_parse_pps(h, au + ns, ne - ns);
            if (rc != 0)
                return rc;
        } else if (type == 2 || type == 3 || type == 4 ||
                   type == 14 || type == 15 || type == 19 || type == 20) {
            return -ENOTSUP;
        }
        pos = (next == SIZE_MAX) ? au_size : next;
    }

    /* Pass 2: collect slice NALs and remember the first one for header parse. */
    h->slice_len = 0;
    const uint8_t *first_slice = NULL;
    size_t first_slice_len = 0;
    pos = 0;
    while (pos + 3 <= au_size) {
        size_t sc = h264_find_start(au, au_size, pos);
        if (sc == SIZE_MAX)
            break;
        size_t ns = sc + 3;
        if (ns >= au_size)
            break;
        size_t next = h264_find_start(au, au_size, ns);
        size_t ne = (next == SIZE_MAX) ? au_size : next;
        uint8_t type = au[ns] & 0x1F;
        if (type == 1 || type == 5) {
            if (!first_slice) {
                first_slice = au + ns;
                first_slice_len = ne - ns;
            }
            int rc = h264_append_slice(h, au + ns, ne - ns);
            if (rc != 0)
                return rc;
        }
        pos = (next == SIZE_MAX) ? au_size : next;
    }
    if (!first_slice || h->slice_len == 0)
        return 0; /* parameter sets only */

    struct h264_slice_info si;
    const struct h264_sps *sps = NULL;
    const struct h264_pps *pps = NULL;
    int rc = h264_parse_slice_header(h, first_slice, first_slice_len, &si, &sps, &pps);
    if (rc != 0)
        return rc;
    (void)pps;

    if (h->need_keyframe && !si.idr && si.kind != 2)
        return -ENODATA;

    int frames = st->want_frames > 0 ? st->want_frames : sps->max_num_ref_frames + 4;
    if (frames < sps->max_num_ref_frames + 2)
        frames = sps->max_num_ref_frames + 2;
    if (frames < 2)
        frames = 2;
    if (frames > Y2_VDEC_MAX_FRAMES)
        frames = Y2_VDEC_MAX_FRAMES;

    rc = y2_device_configure(st, Y2_VDEC_CODEC_H264, sps->coded_w, sps->coded_h, frames);
    if (rc != 0)
        return rc;

    bool reset_stream = si.idr || (h->need_keyframe && si.kind == 2);
    if (reset_stream) {
        h264_clear_dpb(st, h);
        h->prev_poc_msb = 0;
        h->prev_poc_lsb = 0;
        h->prev_frame_num = 0;
        h->prev_frame_num_offset = 0;
    }

    int slot = y2_alloc_slot(st, -1, -1);
    if (slot < 0)
        return slot;

    struct y2_vdec_h264 p;
    memset(&p, 0, sizeof(p));
    p.size = (uint32_t)h->slice_len;
    p.frame = (uint8_t)slot;
    p.nal_ref_idc = si.nal_ref_idc;
    p.nal_unit_type = si.nal_unit_type;
    p.frame_num = (uint16_t)si.frame_num;
    p.top_poc = si.top_poc;
    p.bottom_poc = si.bottom_poc;
    p.structure = Y2_VDEC_H264_FRAME;
    p.log2_max_frame_num = (uint8_t)sps->log2_max_frame_num;
    p.poc_type = (uint8_t)sps->poc_type;
    p.log2_max_poc_lsb = (uint8_t)sps->log2_max_poc_lsb;
    p.max_ref_frames = (uint8_t)sps->max_num_ref_frames;
    p.weighted_bipred_idc = (uint8_t)pps->weighted_bipred_idc;
    p.ref_l0_default = (uint8_t)(pps->l0_default_minus1 + 1);
    p.ref_l1_default = (uint8_t)(pps->l1_default_minus1 + 1);
    p.pic_init_qp = (int8_t)pps->pic_init_qp_minus26;
    p.chroma_qp_offset = (int8_t)pps->chroma_qp_offset;
    p.second_chroma_qp_offset = (int8_t)pps->second_chroma_qp_offset;
    if (pps->cabac)
        p.flags |= Y2_VDEC_H264_CABAC;
    if (pps->pic_order_present)
        p.flags |= Y2_VDEC_H264_PIC_ORDER_PRESENT;
    if (pps->weighted_pred)
        p.flags |= Y2_VDEC_H264_WEIGHTED_PRED;
    if (pps->deblocking_control)
        p.flags |= Y2_VDEC_H264_DEBLOCKING_CONTROL;
    if (pps->constrained_intra)
        p.flags |= Y2_VDEC_H264_CONSTRAINED_INTRA;
    if (pps->transform_8x8)
        p.flags |= Y2_VDEC_H264_TRANSFORM_8X8;
    if (pps->redundant_pic_cnt)
        p.flags |= Y2_VDEC_H264_REDUNDANT_PIC_CNT;
    if (sps->delta_pic_order_always_zero)
        p.flags |= Y2_VDEC_H264_DELTA_POC_ZERO;
    if (sps->direct_8x8)
        p.flags |= Y2_VDEC_H264_DIRECT_8X8;

    p.refs = 0;
    for (int i = 0; i < h->dpb_count && p.refs < 16; i++) {
        const struct h264_dpb_entry *e = &h->dpb[i];
        if (!e->used)
            continue;
        struct y2_vdec_h264_ref *r = &p.ref[p.refs++];
        r->frame = (uint8_t)e->slot;
        r->flags = Y2_VDEC_H264_REF_TOP | Y2_VDEC_H264_REF_BOTTOM;
        if (e->is_long)
            r->flags |= Y2_VDEC_H264_REF_LONG;
        r->number = e->is_long ? (uint16_t)e->long_idx : e->frame_num;
        r->top_poc = e->top_poc;
        r->bottom_poc = e->bottom_poc;
    }

    if (h->slice_len > st->bitstream_size - Y2_H264_BITSTREAM_TAIL) {
        y2_free_slot(st, slot);
        return -ENOSPC;
    }
    memcpy(st->bitstream, h->slice_buf, h->slice_len);

    if (ioctl(st->fd, Y2_VDEC_H264_DECODE, &p) != 0) {
        int err = errno;
        y2_free_slot(st, slot);
        h264_clear_dpb(st, h);
        h->need_keyframe = true;
        return err ? -err : -EIO;
    }

    uint32_t out_flags = 0;
    if (si.idr || si.kind == 2)
        out_flags |= INNI_VIDEO_FRAME_KEYFRAME;
    if (p.error || !p.complete)
        out_flags |= INNI_VIDEO_FRAME_CORRUPT;

    rc = y2_unpack_frame(st, slot, sps->crop_left * 2, sps->crop_top * 2,
                         sps->visible_w, sps->visible_h, out_flags, out);
    if (rc != 0) {
        y2_free_slot(st, slot);
        h264_clear_dpb(st, h);
        h->need_keyframe = true;
        return rc;
    }

    int eff_frame_num;
    int32_t eff_top, eff_bottom;
    bool current_long;
    int current_long_idx;
    h264_apply_marking(st, h, sps, &si, &eff_frame_num, &eff_top, &eff_bottom,
                       &current_long, &current_long_idx);

    bool is_ref = h264_is_ref_slice(&si);
    if (is_ref) {
        if (current_long)
            h264_remove_long(st, h, (uint32_t)current_long_idx);
        else {
            int max_refs = sps->max_num_ref_frames > 0 ? sps->max_num_ref_frames : 1;
            while (h->dpb_count >= max_refs || h->dpb_count >= Y2_H264_MAX_REFS) {
                int oldest = -1;
                for (int i = 0; i < h->dpb_count; i++) {
                    if (h->dpb[i].is_long)
                        continue;
                    if (oldest < 0 || h->dpb[i].order < h->dpb[oldest].order)
                        oldest = i;
                }
                if (oldest < 0) {
                    oldest = 0;
                    for (int i = 1; i < h->dpb_count; i++) {
                        if (h->dpb[i].order < h->dpb[oldest].order)
                            oldest = i;
                    }
                }
                h264_remove_dpb(st, h, oldest);
            }
        }
        if (h->dpb_count >= Y2_H264_MAX_REFS)
            h264_remove_dpb(st, h, 0);
        struct h264_dpb_entry *e = &h->dpb[h->dpb_count++];
        memset(e, 0, sizeof(*e));
        e->used = true;
        e->slot = slot;
        e->is_long = current_long;
        e->long_idx = current_long_idx;
        e->frame_num = (uint16_t)eff_frame_num;
        e->top_poc = eff_top;
        e->bottom_poc = eff_bottom;
        e->order = h->decode_order++;
    } else {
        y2_free_slot(st, slot);
    }

    if (si.idr || si.has_mmco5) {
        h->prev_poc_msb = 0;
        h->prev_poc_lsb = 0;
        h->prev_frame_num = 0;
        h->prev_frame_num_offset = 0;
    } else {
        if (sps->poc_type == 0 && is_ref) {
            h->prev_poc_msb = si.poc_msb;
            h->prev_poc_lsb = si.poc_lsb;
        }
        if (sps->poc_type == 2) {
            h->prev_frame_num = (int)si.frame_num;
            h->prev_frame_num_offset = si.frame_num_offset;
        }
    }
    h->need_keyframe = false;
    (void)pts_ms;
    return 1;
}

int y2_h264_flush(struct y2_video_state *st)
{
    struct h264_state *h = (struct h264_state *)st->h264_state;
    if (!h)
        return -EINVAL;
    h264_clear_dpb(st, h);
    h->prev_poc_msb = 0;
    h->prev_poc_lsb = 0;
    h->prev_frame_num = 0;
    h->prev_frame_num_offset = 0;
    h->need_keyframe = true;
    return 0;
}

void y2_h264_close(struct y2_video_state *st)
{
    struct h264_state *h = (struct h264_state *)st->h264_state;
    if (!h)
        return;
    h264_clear_dpb(st, h);
    free(h->scratch);
    free(h->slice_buf);
    free(h);
    st->h264_state = NULL;
}
