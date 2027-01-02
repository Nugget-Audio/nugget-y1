/***************************************************************************
 * InniLib - Y2 (MT6582) Hardware Video Decoder Backend (/dev/y2-vdec)
 *
 * Device lifecycle, planar frame unpacking, and MPEG-4 Part 2 picture parser.
 * H.264 parsing lives in inni_video_y2_h264.c.
 ****************************************************************************/
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "inni_video_bits.h"
#include "inni_video_y2.h"

#define Y2_VDEC_CONFIGURE    _IOWR('y', 1, struct y2_vdec_config)
#define Y2_VDEC_H264_DECODE  _IOWR('y', 2, struct y2_vdec_h264)
#define Y2_VDEC_MPEG4_DECODE _IOWR('y', 3, struct y2_vdec_mpeg4)
#define Y2_VDEC_DEVICE       "/dev/y2-vdec"

#define Y2_H264_BITSTREAM_TAIL  0x104u
#define Y2_MPEG4_BITSTREAM_TAIL 0x400u

bool inni_video_y2_probe(void)
{
    return access(Y2_VDEC_DEVICE, F_OK) == 0;
}

void y2_device_close(struct y2_video_state *st)
{
    if (!st)
        return;
    for (int i = 0; i < Y2_VDEC_MAX_FRAMES; i++) {
        if (st->frames[i]) {
            munmap(st->frames[i], st->frame_size);
            st->frames[i] = NULL;
        }
        st->slot_busy[i] = false;
    }
    if (st->bitstream) {
        munmap(st->bitstream, st->bitstream_size);
        st->bitstream = NULL;
    }
    if (st->fd >= 0) {
        close(st->fd);
        st->fd = -1;
    }
    st->configured = false;
    st->frame_count = 0;
}

int y2_device_configure(struct y2_video_state *st, uint32_t codec,
                        int width, int height, int want_frames)
{
    if (!st)
        return -EINVAL;
    if (codec != Y2_VDEC_CODEC_H264 && codec != Y2_VDEC_CODEC_MPEG4)
        return -ENOTSUP;
    if (width < 64 || height < 64 || width > 1920 || height > 1920 ||
        (width & 15) || (height & 15) ||
        (uint64_t)width * (uint64_t)height > 1920u * 1088u)
        return -ENOTSUP;

    if (st->configured) {
        if (st->codec == codec && st->configured_width == width &&
            st->configured_height == height)
            return 0;
        return -ENOTSUP;
    }
    if (st->fd >= 0)
        return -EINVAL;

    int frames = want_frames > 0 ? want_frames : st->want_frames;
    if (frames <= 0)
        frames = 6;
    if (codec == Y2_VDEC_CODEC_MPEG4 && frames < 3)
        frames = 3; /* forward + backward anchor + current picture */
    if (frames < 2)
        frames = 2;
    if (frames > Y2_VDEC_MAX_FRAMES)
        frames = Y2_VDEC_MAX_FRAMES;

    int fd = open(Y2_VDEC_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    struct y2_vdec_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = codec;
    cfg.width = (uint32_t)width;
    cfg.height = (uint32_t)height;
    cfg.frames = (uint32_t)frames;
    if (ioctl(fd, Y2_VDEC_CONFIGURE, &cfg) != 0) {
        int err = errno;
        close(fd);
        return err ? -err : -EIO;
    }
    if (!cfg.y_size || !cfg.c_size || !cfg.bitstream_size ||
        cfg.frames < 2 || cfg.frames > Y2_VDEC_MAX_FRAMES) {
        close(fd);
        return -EIO;
    }

    size_t frame_size = (size_t)cfg.y_size + (size_t)cfg.c_size;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        close(fd);
        return -EIO;
    }

    uint8_t *bitstream = (uint8_t *)mmap(NULL, cfg.bitstream_size,
                                         PROT_READ | PROT_WRITE, MAP_SHARED,
                                         fd, (off_t)Y2_VDEC_MAP_BITSTREAM * page);
    if (bitstream == MAP_FAILED) {
        int err = errno;
        close(fd);
        return err ? -err : -EIO;
    }

    uint8_t *maps[Y2_VDEC_MAX_FRAMES];
    memset(maps, 0, sizeof(maps));
    for (uint32_t i = 0; i < cfg.frames; i++) {
        maps[i] = (uint8_t *)mmap(NULL, frame_size, PROT_READ, MAP_SHARED, fd,
                                  (off_t)Y2_VDEC_MAP_FRAME(i) * (off_t)page);
        if (maps[i] == MAP_FAILED) {
            int err = errno;
            maps[i] = NULL;
            for (uint32_t j = 0; j < i; j++)
                munmap(maps[j], frame_size);
            munmap(bitstream, cfg.bitstream_size);
            close(fd);
            return err ? -err : -EIO;
        }
    }

    st->fd = fd;
    st->frame_count = cfg.frames;
    st->y_size = cfg.y_size;
    st->c_size = cfg.c_size;
    st->bitstream_size = cfg.bitstream_size;
    st->frame_size = frame_size;
    st->bitstream = bitstream;
    for (uint32_t i = 0; i < cfg.frames; i++) {
        st->frames[i] = maps[i];
        st->slot_busy[i] = false;
    }
    st->codec = codec;
    st->configured_width = width;
    st->configured_height = height;
    st->configured = true;
    return 0;
}

int y2_alloc_slot(struct y2_video_state *st, int exclude_a, int exclude_b)
{
    for (uint32_t i = 0; i < st->frame_count; i++) {
        if (st->slot_busy[i])
            continue;
        if ((int)i == exclude_a || (int)i == exclude_b)
            continue;
        st->slot_busy[i] = true;
        return (int)i;
    }
    return -ENOMEM;
}

void y2_free_slot(struct y2_video_state *st, int slot)
{
    if (slot >= 0 && (uint32_t)slot < st->frame_count)
        st->slot_busy[slot] = false;
}

/* Unpack the Y2 block layout (luma 16x32 tiles, CbCr 16x16 tiles) into
 * visible-size planar YUV420P. `src_x`/`src_y` are cropped top-left
 * coordinates in the coded frame (pixels). */
int y2_unpack_frame(struct y2_video_state *st, int frame_index,
                    int src_x, int src_y, int width, int height,
                    uint32_t flags, struct inni_video_frame *out)
{
    if (!st || !st->configured || frame_index < 0 ||
        (uint32_t)frame_index >= st->frame_count || !st->frames[frame_index])
        return -EINVAL;
    if (width <= 0 || height <= 0 || src_x < 0 || src_y < 0 ||
        src_x + width > st->configured_width ||
        src_y + height > st->configured_height)
        return -EINVAL;

    int cw = (width + 1) / 2;
    int ch = (height + 1) / 2;
    size_t y_planes = (size_t)width * (size_t)height;
    size_t c_planes = (size_t)cw * (size_t)ch;
    size_t need = y_planes + 2 * c_planes;
    if (need > st->out_cap) {
        uint8_t *nb = (uint8_t *)realloc(st->out_buf, need);
        if (!nb)
            return -ENOMEM;
        st->out_buf = nb;
        st->out_cap = need;
    }

    int mb_w = st->configured_width / 16;
    int coded_h = st->configured_height;
    int tall = (coded_h + 31) & ~31;
    size_t y_need = (size_t)mb_w * (size_t)(tall / 32) * 512u;
    size_t c_need = (size_t)mb_w * (size_t)(tall / 32) * 256u;
    if (st->y_size < y_need || st->c_size < c_need ||
        st->frame_size < (size_t)st->y_size + (size_t)st->c_size)
        return -EIO;

    const uint8_t *frame = st->frames[frame_index];
    const uint8_t *src_y_plane = frame;
    const uint8_t *src_c_plane = frame + st->y_size;
    uint8_t *dst_y = st->out_buf;
    uint8_t *dst_u = dst_y + y_planes;
    uint8_t *dst_v = dst_u + c_planes;

    for (int y = 0; y < height; y++) {
        int sy = src_y + y;
        int by = sy / 32;
        int ry = sy % 32;
        int x = 0;
        while (x < width) {
            int sx = src_x + x;
            int bx = sx / 16;
            int rx = sx % 16;
            int n = 16 - rx;
            if (n > width - x)
                n = width - x;
            const uint8_t *src = src_y_plane +
                ((size_t)(by * mb_w + bx) * 512u) + (size_t)ry * 16u + (size_t)rx;
            memcpy(dst_y + (size_t)y * width + x, src, (size_t)n);
            x += n;
        }
    }

    for (int cy = 0; cy < ch; cy++) {
        int scy = src_y / 2 + cy;
        int tile_row = scy / 16;
        int ry = scy % 16;
        int cx = 0;
        while (cx < cw) {
            int scx = src_x / 2 + cx;
            int tile_col = scx / 8;
            int rx = scx % 8;
            int n = 8 - rx;
            if (n > cw - cx)
                n = cw - cx;
            const uint8_t *src = src_c_plane +
                ((size_t)(tile_row * mb_w + tile_col) * 256u) +
                (size_t)ry * 16u + (size_t)rx * 2u;
            uint8_t *du = dst_u + (size_t)cy * cw + cx;
            uint8_t *dv = dst_v + (size_t)cy * cw + cx;
            for (int i = 0; i < n; i++) {
                du[i] = src[i * 2];
                dv[i] = src[i * 2 + 1];
            }
            cx += n;
        }
    }

    if (out) {
        memset(out, 0, sizeof(*out));
        out->format = INNI_VIDEO_FMT_YUV420P;
        out->y = st->out_buf;
        out->u = dst_u;
        out->v = dst_v;
        out->y_stride = width;
        out->u_stride = cw;
        out->v_stride = cw;
        out->width = width;
        out->height = height;
        out->coded_width = st->configured_width;
        out->coded_height = st->configured_height;
        out->flags = flags;
    }
    return 0;
}

/* =========================================================================
 * MPEG-4 Part 2 (progressive, 4:2:0, 8-bit, rectangular, Simple/AS)
 * ========================================================================= */

static const uint8_t mpeg4_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* ISO/IEC 14496-2 default matrices, by raster rows. */
static const uint8_t mpeg4_default_intra[64] = {
     8, 17, 18, 19, 21, 23, 25, 27,
    17, 18, 19, 21, 23, 25, 27, 28,
    20, 21, 22, 23, 24, 26, 28, 30,
    21, 22, 23, 24, 26, 28, 30, 32,
    22, 23, 24, 26, 28, 30, 32, 35,
    23, 24, 26, 28, 30, 32, 35, 38,
    25, 26, 28, 30, 32, 35, 38, 41,
    27, 28, 30, 32, 35, 38, 41, 45
};
static const uint8_t mpeg4_default_inter[64] = {
    16, 17, 18, 19, 20, 21, 22, 23,
    17, 18, 19, 20, 21, 22, 23, 24,
    18, 19, 20, 21, 22, 23, 24, 25,
    19, 20, 21, 22, 23, 24, 26, 27,
    20, 21, 22, 23, 25, 26, 27, 28,
    21, 22, 23, 24, 26, 27, 28, 30,
    22, 23, 24, 26, 27, 28, 30, 31,
    23, 24, 25, 27, 28, 30, 31, 33
};

struct mpeg4_state {
    bool have_vol;
    int verid;
    int width, height;
    bool low_delay;
    bool quant_type;
    bool quarter_sample;
    bool resync_disabled;
    uint16_t time_res;
    int quant_precision;
    uint8_t intra_matrix[64], inter_matrix[64];

    int64_t time_base;
    int64_t last_time_base;
    int64_t last_ref_time;
    int64_t ref_distance;

    int anchor_prev;
    int anchor_next;
    bool anchor_next_is_i;
    uint8_t *cut_buf;
    size_t cut_cap;
};

static int mpeg4_time_bits(uint32_t res)
{
    if (res <= 1)
        return 1;
    int bits = 0;
    uint32_t v = res - 1;
    while (v) {
        bits++;
        v >>= 1;
    }
    return bits < 1 ? 1 : bits;
}

static void mpeg4_default_matrices(struct mpeg4_state *m)
{
    for (int i = 0; i < 64; i++) {
        m->intra_matrix[i] = mpeg4_default_intra[mpeg4_zigzag[i]];
        m->inter_matrix[i] = mpeg4_default_inter[mpeg4_zigzag[i]];
    }
}

static size_t mpeg4_find_start(const uint8_t *buf, size_t len, size_t from)
{
    for (size_t i = from; i + 4 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
            return i;
    }
    return SIZE_MAX;
}

static int mpeg4_parse_vol(struct mpeg4_state *m, const uint8_t *payload, size_t len)
{
    struct inni_bits b;
    inni_bits_init(&b, payload, len);

    (void)inni_bits_get(&b, 1); /* random_accessible_vol */
    (void)inni_bits_get(&b, 8); /* video_object_type_indication */
    int verid = 1;
    if (inni_bits_flag(&b)) { /* is_object_layer_identifier */
        verid = (int)inni_bits_get(&b, 4);
        (void)inni_bits_get(&b, 3); /* video_object_layer_priority */
    }
    if (verid <= 0)
        return -EINVAL;
    unsigned aspect = inni_bits_get(&b, 4);
    if (aspect == 15) {
        (void)inni_bits_get(&b, 8);
        (void)inni_bits_get(&b, 8);
    }

    int chroma_format = 1;
    bool low_delay = false;
    if (inni_bits_flag(&b)) { /* vol_control_parameters */
        chroma_format = (int)inni_bits_get(&b, 2);
        low_delay = inni_bits_flag(&b);
        if (inni_bits_flag(&b)) { /* vbv_parameters */
            (void)inni_bits_get(&b, 15);
            (void)inni_bits_get(&b, 1);
            (void)inni_bits_get(&b, 15);
            (void)inni_bits_get(&b, 1);
            (void)inni_bits_get(&b, 15);
            (void)inni_bits_get(&b, 1);
            (void)inni_bits_get(&b, 3);
            (void)inni_bits_get(&b, 11);
            (void)inni_bits_get(&b, 1);
            (void)inni_bits_get(&b, 15);
            (void)inni_bits_get(&b, 1);
        }
    }
    if (chroma_format != 1)
        return -ENOTSUP;

    unsigned shape = inni_bits_get(&b, 2);
    if (shape != 0)
        return -ENOTSUP;
    if (!inni_bits_flag(&b)) /* marker */
        return -EINVAL;
    unsigned time_res = inni_bits_get(&b, 16);
    if (time_res == 0)
        return -EINVAL;
    if (!inni_bits_flag(&b)) /* marker */
        return -EINVAL;
    bool fixed_vop_rate = inni_bits_flag(&b);
    int time_bits = mpeg4_time_bits(time_res);
    if (fixed_vop_rate)
        (void)inni_bits_get(&b, (unsigned)time_bits);

    if (!inni_bits_flag(&b)) /* marker before width */
        return -EINVAL;
    unsigned width = inni_bits_get(&b, 13);
    if (!inni_bits_flag(&b))
        return -EINVAL;
    unsigned height = inni_bits_get(&b, 13);
    if (!inni_bits_flag(&b))
        return -EINVAL;
    if (width == 0 || height == 0)
        return -EINVAL;

    if (inni_bits_flag(&b)) /* interlaced */
        return -ENOTSUP;
    if (!inni_bits_flag(&b)) /* obmc_disable must be 1 */
        return -ENOTSUP;
    unsigned sprite_bits = (verid == 1) ? 1u : 2u;
    if (inni_bits_get(&b, sprite_bits) != 0)
        return -ENOTSUP;

    int quant_precision = 5;
    if (inni_bits_flag(&b)) { /* not_8_bit */
        quant_precision = (int)inni_bits_get(&b, 4);
        int bpp = (int)inni_bits_get(&b, 4);
        if (bpp != 8 || quant_precision != 5)
            return -ENOTSUP;
    }
    bool quant_type = inni_bits_flag(&b);
    mpeg4_default_matrices(m);
    uint8_t intra[64], inter[64];
    memcpy(intra, m->intra_matrix, 64);
    memcpy(inter, m->inter_matrix, 64);
    if (quant_type) {
        if (inni_bits_flag(&b)) { /* load_intra_quant_mat */
            uint8_t last = 0;
            int i = 0;
            for (; i < 64; i++) {
                unsigned v = inni_bits_get(&b, 8);
                if (b.error)
                    return -EINVAL;
                if (v == 0)
                    break;
                last = (uint8_t)v;
                intra[i] = last;
            }
            if (i == 0)
                return -EINVAL;
            for (; i < 64; i++)
                intra[i] = last;
        }
        if (inni_bits_flag(&b)) { /* load_inter_quant_mat */
            uint8_t last = 0;
            int i = 0;
            for (; i < 64; i++) {
                unsigned v = inni_bits_get(&b, 8);
                if (b.error)
                    return -EINVAL;
                if (v == 0)
                    break;
                last = (uint8_t)v;
                inter[i] = last;
            }
            if (i == 0)
                return -EINVAL;
            for (; i < 64; i++)
                inter[i] = last;
        }
    }

    bool quarter = false;
    if (verid != 1)
        quarter = inni_bits_flag(&b);

    bool complexity_disabled = inni_bits_flag(&b);
    if (!complexity_disabled)
        return -ENOTSUP;
    bool resync_disabled = inni_bits_flag(&b);
    if (inni_bits_flag(&b)) /* data_partitioned */
        return -ENOTSUP;
    if (verid != 1) {
        if (inni_bits_flag(&b)) /* newpred_enable */
            return -ENOTSUP;
        if (inni_bits_flag(&b)) /* reduced_resolution_vop_enable */
            return -ENOTSUP;
    }
    if (inni_bits_flag(&b)) /* scalability */
        return -ENOTSUP;
    if (b.error)
        return -EINVAL;

    int aligned_w = ((int)width + 15) & ~15;
    int aligned_h = ((int)height + 15) & ~15;
    if (aligned_w < 64 || aligned_h < 64 || aligned_w > 1920 || aligned_h > 1920 ||
        (uint64_t)aligned_w * (uint64_t)aligned_h > 1920u * 1088u)
        return -ENOTSUP;

    bool changed = m->have_vol && (m->width != (int)width || m->height != (int)height ||
                                   m->time_res != (uint16_t)time_res);
    m->verid = verid;
    m->width = (int)width;
    m->height = (int)height;
    m->low_delay = low_delay;
    m->quant_type = quant_type;
    m->quarter_sample = quarter;
    m->resync_disabled = resync_disabled;
    m->time_res = (uint16_t)time_res;
    m->quant_precision = quant_precision;
    memcpy(m->intra_matrix, intra, 64);
    memcpy(m->inter_matrix, inter, 64);
    m->have_vol = true;
    if (changed) {
        m->anchor_prev = -1;
        m->anchor_next = -1;
        m->anchor_next_is_i = false;
        m->time_base = 0;
        m->last_time_base = 0;
        m->last_ref_time = 0;
        m->ref_distance = 0;
    }
    return 0;
}

static int mpeg4_parse_headers(struct mpeg4_state *m, const uint8_t *buf, size_t len)
{
    if (len == 0)
        return 0;
    if (mpeg4_find_start(buf, len, 0) == SIZE_MAX)
        return mpeg4_parse_vol(m, buf, len);
    size_t pos = 0;
    while (pos + 4 <= len) {
        size_t sc = mpeg4_find_start(buf, len, pos);
        if (sc == SIZE_MAX)
            break;
        uint8_t code = buf[sc + 3];
        size_t payload = sc + 4;
        size_t next = mpeg4_find_start(buf, len, payload);
        size_t end = (next == SIZE_MAX) ? len : next;
        if (code >= 0x20 && code <= 0x2F) {
            if (end <= payload)
                return -EINVAL;
            int rc = mpeg4_parse_vol(m, buf + payload, end - payload);
            if (rc != 0)
                return rc;
        }
        pos = (next == SIZE_MAX) ? len : next;
    }
    return 0;
}

struct mpeg4_vop {
    uint8_t coding_type;
    uint8_t rounding;
    uint8_t intra_dc;
    uint8_t quant;
    uint8_t fcode_forward;
    uint8_t fcode_backward;
    uint32_t seconds;
    uint32_t time_increment;
    size_t   header_bytes;
    unsigned header_bits;
};

static int mpeg4_parse_vop(struct mpeg4_state *m, const uint8_t *payload, size_t len,
                           struct mpeg4_vop *v)
{
    memset(v, 0, sizeof(*v));
    struct inni_bits b;
    inni_bits_init(&b, payload, len);
    unsigned type = inni_bits_get(&b, 2);
    if (type > 2)
        return -ENOTSUP;
    v->coding_type = (uint8_t)type;
    uint32_t seconds = 0;
    while (!b.error && inni_bits_get(&b, 1) == 1) {
        if (++seconds > 3600u * 24u)
            return -EINVAL;
    }
    v->seconds = seconds;
    if (!inni_bits_flag(&b)) /* marker */
        return -EINVAL;
    v->time_increment = inni_bits_get(&b, (unsigned)mpeg4_time_bits(m->time_res));
    if (!inni_bits_flag(&b)) /* marker */
        return -EINVAL;
    bool coded = inni_bits_flag(&b);
    if (b.error)
        return -EINVAL;
    if (!coded)
        return 1; /* not coded: no picture */

    if (type == 1) /* P-VOP */
        v->rounding = inni_bits_flag(&b) ? 1 : 0;
    v->intra_dc = (uint8_t)inni_bits_get(&b, 3);
    v->quant = (uint8_t)inni_bits_get(&b, (unsigned)m->quant_precision);
    if (type != 0)
        v->fcode_forward = (uint8_t)inni_bits_get(&b, 3);
    if (type == 2)
        v->fcode_backward = (uint8_t)inni_bits_get(&b, 3);
    if (b.error)
        return -EINVAL;
    if (v->quant == 0 || v->quant > 31 ||
        (type != 0 && (v->fcode_forward == 0 || v->fcode_forward > 7)) ||
        (type == 2 && (v->fcode_backward == 0 || v->fcode_backward > 7)))
        return -EINVAL;
    if ((b.bitpos >> 3) >= len)
        return -EINVAL;
    v->header_bytes = b.bitpos >> 3;
    v->header_bits = (unsigned)(b.bitpos & 7);
    return 0;
}

static int32_t clamp_i32(int64_t v)
{
    if (v > INT32_MAX)
        return INT32_MAX;
    if (v < INT32_MIN)
        return INT32_MIN;
    return (int32_t)v;
}

static unsigned mp4_bit(const uint8_t *data, size_t at)
{
    return (data[at >> 3] >> (7 - (at & 7))) & 1u;
}

static uint32_t mp4_read_bits(const uint8_t *data, size_t at, unsigned n)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v = (v << 1) | (uint32_t)mp4_bit(data, at + i);
    return v;
}

struct mp4_bitw {
    uint8_t *buf;
    size_t cap;
    size_t bitpos;
    bool err;
};

static void mp4_bw_put(struct mp4_bitw *w, unsigned bit)
{
    if (w->bitpos / 8 >= w->cap) {
        w->err = true;
        return;
    }
    uint8_t mask = (uint8_t)(1u << (7 - (w->bitpos & 7)));
    if (bit)
        w->buf[w->bitpos >> 3] |= mask;
    else
        w->buf[w->bitpos >> 3] &= (uint8_t)~mask;
    w->bitpos++;
}

static void mp4_bw_copy(struct mp4_bitw *w, const uint8_t *from,
                        size_t from_bit, size_t to_bit)
{
    while (from_bit < to_bit && !w->err) {
        if ((w->bitpos & 7) == 0 && (from_bit & 7) == 0 &&
            to_bit - from_bit >= 8) {
            size_t bytes = (to_bit - from_bit) / 8;
            if (w->bitpos / 8 + bytes > w->cap) {
                w->err = true;
                return;
            }
            memcpy(w->buf + (w->bitpos >> 3), from + (from_bit >> 3), bytes);
            w->bitpos += bytes * 8;
            from_bit += bytes * 8;
        } else {
            mp4_bw_put(w, mp4_bit(from, from_bit));
            from_bit++;
        }
    }
}

/* Remove video packet headers from a B picture. The Y2 hardware loses the rest
 * of a B picture when a packet header sits in front of a skipped macroblock.
 * Only headers at the start of a macroblock row with the picture quantiser are
 * removed; any other header leaves the picture unchanged. */
static size_t mpeg4_cut_packet_headers(struct mpeg4_state *m, const uint8_t *from,
                                       size_t size, unsigned skip, int fcode_f,
                                       int fcode_b, int quant, int width, int height)
{
    if (size < 8 || skip > 7)
        return 0;
    int across = (width + 15) / 16;
    int down = (height + 15) / 16;
    int mb_num = across * down;
    if (across <= 0 || mb_num <= 0)
        return 0;
    int number_bits = 1;
    for (int t = mb_num - 1; t > 1; t >>= 1)
        number_bits++;
    int zeros = fcode_f > fcode_b ? fcode_f : fcode_b;
    if (zeros < 2)
        zeros = 2;
    zeros += 15;
    size_t header = (size_t)zeros + 1 + (size_t)number_bits + 5 + 1;

    size_t need = size + 16;
    if (need > m->cut_cap) {
        uint8_t *nb = (uint8_t *)realloc(m->cut_buf, need);
        if (!nb)
            return 0;
        m->cut_buf = nb;
        m->cut_cap = need;
    }
    memset(m->cut_buf, 0, need);
    struct mp4_bitw bw = { m->cut_buf, need, 0, false };
    for (unsigned i = 0; i < skip; i++)
        mp4_bw_put(&bw, 0);

    size_t at = skip;
    size_t bytes = size;
    int cut = 0;
    for (size_t byte = (skip + 7) / 8; byte * 8 + header <= size * 8; byte++) {
        if (from[byte] || from[byte + 1] || byte * 8 <= at)
            continue;
        if (byte + 2 < size && from[byte + 2] == 1) {
            bytes = byte;
            break;
        }
        size_t bit = byte * 8;
        if (mp4_read_bits(from, bit, (unsigned)zeros) != 0)
            continue;
        if (mp4_bit(from, bit + (size_t)zeros) != 1)
            continue;
        size_t hp = bit + (size_t)zeros + 1;
        unsigned number = mp4_read_bits(from, hp, (unsigned)number_bits);
        hp += (size_t)number_bits;
        unsigned q = mp4_read_bits(from, hp, 5);
        hp += 5;
        unsigned ext = mp4_read_bits(from, hp, 1);
        hp += 1;
        size_t stuffing = bit - 1;
        while (stuffing > at && bit - stuffing < 8 && mp4_bit(from, stuffing))
            stuffing--;
        if (number % (unsigned)across || number >= (unsigned)mb_num ||
            q != (unsigned)quant || ext || mp4_bit(from, stuffing))
            return 0;
        mp4_bw_copy(&bw, from, at, stuffing);
        at = hp;
        cut++;
    }

    size_t end = bytes * 8 - 1;
    while (end > at && bytes * 8 - end < 8 && mp4_bit(from, end))
        end--;
    if (!cut || mp4_bit(from, end))
        return 0;
    mp4_bw_copy(&bw, from, at, end);
    mp4_bw_put(&bw, 0);
    while (bw.bitpos & 7)
        mp4_bw_put(&bw, 1);
    if (bytes < size)
        mp4_bw_copy(&bw, from, bytes * 8, size * 8);
    if (bw.err || bw.bitpos == 0)
        return 0;
    return bw.bitpos / 8;
}

static void mpeg4_reset_anchors(struct y2_video_state *st, struct mpeg4_state *m)
{
    if (st) {
        for (uint32_t i = 0; i < st->frame_count; i++)
            st->slot_busy[i] = false;
    }
    m->anchor_prev = -1;
    m->anchor_next = -1;
    m->anchor_next_is_i = false;
}

static int mpeg4_decode(struct y2_video_state *st, struct mpeg4_state *m,
                        const uint8_t *au, size_t au_size, int64_t pts_ms,
                        struct inni_video_frame *out)
{
    if (au_size == 0)
        return 0;

    size_t vop_sc = SIZE_MAX;
    size_t pos = 0;
    while (pos + 4 <= au_size) {
        size_t sc = mpeg4_find_start(au, au_size, pos);
        if (sc == SIZE_MAX)
            break;
        uint8_t code = au[sc + 3];
        size_t payload = sc + 4;
        size_t next = mpeg4_find_start(au, au_size, payload);
        size_t end = (next == SIZE_MAX) ? au_size : next;
        if (code >= 0x20 && code <= 0x2F) {
            if (end <= payload)
                return -EINVAL;
            int rc = mpeg4_parse_vol(m, au + payload, end - payload);
            if (rc != 0)
                return rc;
        } else if (code == 0xB6 && vop_sc == SIZE_MAX) {
            vop_sc = sc;
        }
        pos = (next == SIZE_MAX) ? au_size : next;
    }
    if (vop_sc == SIZE_MAX)
        return 0; /* headers only */
    if (!m->have_vol)
        return -EINVAL;

    size_t payload = vop_sc + 4;
    size_t next = mpeg4_find_start(au, au_size, payload);
    size_t vop_end = (next == SIZE_MAX) ? au_size : next;
    if (vop_end <= payload)
        return -EINVAL;

    struct mpeg4_vop v;
    int prc = mpeg4_parse_vop(m, au + payload, vop_end - payload, &v);
    if (prc != 0)
        return prc > 0 ? 0 : prc;

    int width = m->width;
    int height = m->height;
    int aligned_w = (width + 15) & ~15;
    int aligned_h = (height + 15) & ~15;
    int want = st->want_frames > 0 ? st->want_frames : 6;
    if (want < 3)
        want = 3;
    int rc = y2_device_configure(st, Y2_VDEC_CODEC_MPEG4, aligned_w, aligned_h, want);
    if (rc != 0)
        return rc;

    if (v.coding_type != Y2_VDEC_MPEG4_I &&
        (m->anchor_next < 0 ||
         (v.coding_type == Y2_VDEC_MPEG4_B && m->anchor_prev < 0)))
        return -ENODATA;
    if (v.coding_type == Y2_VDEC_MPEG4_I &&
        m->anchor_next < 0 && m->anchor_prev < 0)
        mpeg4_reset_anchors(st, m);

    int slot = y2_alloc_slot(st, -1, -1);
    if (slot < 0)
        return slot;

    int forward, backward;
    if (v.coding_type == Y2_VDEC_MPEG4_I) {
        forward = slot;
        backward = slot;
    } else if (v.coding_type == Y2_VDEC_MPEG4_P) {
        forward = m->anchor_next;
        backward = slot;
    } else {
        forward = m->anchor_prev;
        backward = m->anchor_next;
    }

    /* Compute display time and B-picture TRD/TRB. */
    int64_t new_time_base = m->time_base;
    int64_t new_last_time_base = m->last_time_base;
    int64_t new_last_ref_time = m->last_ref_time;
    int64_t new_ref_distance = m->ref_distance;
    int32_t trd = 0, trb = 0;
    if (v.coding_type != Y2_VDEC_MPEG4_B) {
        new_last_time_base = m->time_base;
        new_time_base = m->time_base + (int64_t)v.seconds;
        int64_t t = new_time_base * (int64_t)m->time_res + (int64_t)v.time_increment;
        int64_t dist = t - m->last_ref_time;
        new_last_ref_time = t;
        new_ref_distance = dist > 0 ? dist : 0;
        trd = clamp_i32(new_ref_distance);
        trb = 0;
    } else {
        int64_t t = (m->last_time_base + (int64_t)v.seconds) * (int64_t)m->time_res +
                    (int64_t)v.time_increment;
        int64_t back = m->last_ref_time - t;
        int64_t distance = m->ref_distance > 0 ? m->ref_distance : 0;
        trd = clamp_i32(distance);
        trb = clamp_i32(back > 0 && back < distance ? distance - back : 0);
    }

    uint16_t flags = 0;
    if (m->resync_disabled)
        flags |= Y2_VDEC_MPEG4_RESYNC_DISABLE;
    if (m->quarter_sample)
        flags |= Y2_VDEC_MPEG4_QUARTER_SAMPLE;
    if (v.rounding)
        flags |= Y2_VDEC_MPEG4_ROUNDING;
    if (m->quant_type)
        flags |= Y2_VDEC_MPEG4_MPEG_QUANT;
    if (v.coding_type == Y2_VDEC_MPEG4_B && m->anchor_next_is_i)
        flags |= Y2_VDEC_MPEG4_BACKWARD_INTRA;

    size_t data_off = payload + v.header_bytes;
    if (data_off >= vop_end) {
        y2_free_slot(st, slot);
        return -EINVAL;
    }
    size_t data_size = vop_end - data_off;

    struct y2_vdec_mpeg4 p;
    memset(&p, 0, sizeof(p));
    p.header_bits = v.header_bits;
    p.frame = (uint8_t)slot;
    p.forward = (uint8_t)forward;
    p.backward = (uint8_t)backward;
    p.coding_type = v.coding_type;
    p.flags = flags;
    p.time_increment_resolution = m->time_res;
    p.width = (uint16_t)width;
    p.height = (uint16_t)height;
    p.quant = v.quant;
    p.intra_dc_vlc_thr = v.intra_dc;
    p.fcode_forward = v.fcode_forward;
    p.fcode_backward = v.fcode_backward;
    p.trd = trd;
    p.trb = trb;
    p.trd_field = 0; /* progressive frames only */
    p.trb_field = 0;
    if (m->quant_type) {
        memcpy(p.intra_matrix, m->intra_matrix, 64);
        memcpy(p.inter_matrix, m->inter_matrix, 64);
    }

    const uint8_t *bs_data = au + data_off;
    size_t bs_size = data_size;
    if (v.coding_type == Y2_VDEC_MPEG4_B && !m->resync_disabled) {
        size_t cut = mpeg4_cut_packet_headers(m, bs_data, bs_size, v.header_bits,
                                              v.fcode_forward, v.fcode_backward,
                                              v.quant, width, height);
        if (cut > 0) {
            bs_data = m->cut_buf;
            bs_size = cut;
        }
    }
    if (bs_size == 0 || bs_size > st->bitstream_size - Y2_MPEG4_BITSTREAM_TAIL) {
        y2_free_slot(st, slot);
        return -ENOSPC;
    }
    p.size = (uint32_t)bs_size;
    memcpy(st->bitstream, bs_data, bs_size);
    if (ioctl(st->fd, Y2_VDEC_MPEG4_DECODE, &p) != 0) {
        int err = errno;
        y2_free_slot(st, slot);
        mpeg4_reset_anchors(st, m);
        return err ? -err : -EIO;
    }

    uint32_t out_flags = 0;
    if (v.coding_type == Y2_VDEC_MPEG4_I)
        out_flags |= INNI_VIDEO_FRAME_KEYFRAME;
    if (p.error || !p.complete)
        out_flags |= INNI_VIDEO_FRAME_CORRUPT;

    rc = y2_unpack_frame(st, slot, 0, 0, width, height, out_flags, out);
    if (rc != 0) {
        y2_free_slot(st, slot);
        mpeg4_reset_anchors(st, m);
        return rc;
    }

    if (v.coding_type == Y2_VDEC_MPEG4_I || v.coding_type == Y2_VDEC_MPEG4_P) {
        /* The previous anchor stays as forward reference for B pictures
         * between the old and new anchor; the older one can be released. */
        if (m->anchor_prev >= 0)
            y2_free_slot(st, m->anchor_prev);
        m->anchor_prev = m->anchor_next;
        m->anchor_next = slot;
        m->anchor_next_is_i = (v.coding_type == Y2_VDEC_MPEG4_I);
    } else {
        y2_free_slot(st, slot);
    }

    if (v.coding_type != Y2_VDEC_MPEG4_B) {
        m->last_time_base = new_last_time_base;
        m->time_base = new_time_base;
        m->last_ref_time = new_last_ref_time;
        m->ref_distance = new_ref_distance;
    }
    (void)pts_ms;
    return 1;
}

int inni_video_y2_open(inni_video_decoder *dec, const struct inni_video_config *cfg)
{
    if (dec->codec != INNI_VIDEO_CODEC_H264 && dec->codec != INNI_VIDEO_CODEC_MPEG4)
        return -ENOTSUP;

    struct y2_video_state *st = (struct y2_video_state *)calloc(1, sizeof(*st));
    if (!st)
        return -ENOMEM;
    st->fd = -1;
    st->want_frames = cfg->max_frames;
    if (dec->codec == INNI_VIDEO_CODEC_H264) {
        struct inni_video_config hcfg = *cfg;
        hcfg.extradata = dec->extradata;
        hcfg.extradata_size = dec->extradata_size;
        int rc = y2_h264_open(st, &hcfg);
        if (rc != 0) {
            free(st);
            return rc;
        }
        dec->priv = st;
        return 0;
    }

    struct mpeg4_state *m = (struct mpeg4_state *)calloc(1, sizeof(*m));
    if (!m) {
        free(st);
        return -ENOMEM;
    }
    m->anchor_prev = -1;
    m->anchor_next = -1;
    mpeg4_default_matrices(m);
    st->mpeg4_state = m;
    if (dec->extradata && dec->extradata_size > 0) {
        int rc = mpeg4_parse_headers(m, dec->extradata, dec->extradata_size);
        if (rc != 0) {
            free(m->cut_buf);
            free(m);
            free(st);
            return rc;
        }
    }
    dec->priv = st;
    return 0;
}

int inni_video_y2_decode(inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                         int64_t pts_ms, struct inni_video_frame *out_frame)
{
    struct y2_video_state *st = (struct y2_video_state *)dec->priv;
    if (!st)
        return -EINVAL;
    if (dec->codec == INNI_VIDEO_CODEC_H264)
        return y2_h264_decode(st, au, au_size, pts_ms, out_frame);
    struct mpeg4_state *m = (struct mpeg4_state *)st->mpeg4_state;
    if (!m)
        return -EINVAL;
    return mpeg4_decode(st, m, au, au_size, pts_ms, out_frame);
}

int inni_video_y2_flush(inni_video_decoder *dec)
{
    struct y2_video_state *st = (struct y2_video_state *)dec->priv;
    if (!st)
        return -EINVAL;
    if (dec->codec == INNI_VIDEO_CODEC_H264)
        return y2_h264_flush(st);
    struct mpeg4_state *m = (struct mpeg4_state *)st->mpeg4_state;
    if (!m)
        return -EINVAL;
    mpeg4_reset_anchors(st, m);
    m->time_base = 0;
    m->last_time_base = 0;
    m->last_ref_time = 0;
    m->ref_distance = 0;
    return 0;
}

void inni_video_y2_close(inni_video_decoder *dec)
{
    struct y2_video_state *st = (struct y2_video_state *)dec->priv;
    if (!st)
        return;
    if (st->h264_state)
        y2_h264_close(st);
    else if (st->mpeg4_state) {
        struct mpeg4_state *m = (struct mpeg4_state *)st->mpeg4_state;
        free(m->cut_buf);
        free(m);
        st->mpeg4_state = NULL;
    }
    y2_device_close(st);
    free(st->out_buf);
    free(st);
    dec->priv = NULL;
}
