/***************************************************************************
 * InniLib - Y1 (MT6572) Hardware H.264 Decoder Backend
 *
 * Launches the stock MTK Bionic helper (/mnt/sdcard/.system/mtk_bionic/bin/
 * y1_vdec_hw) and talks to it over a shared-memory packet/YUV buffer and a
 * pair of pipes. The helper owns /dev/Vcodec and the stock MTK decoder.
 ****************************************************************************/
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "inni_video_internal.h"

#define Y1_VCODEC_DEV      "/dev/Vcodec"
#define Y1_BIONIC_HELPER   "/mnt/sdcard/.system/mtk_bionic/bin/y1_vdec_hw"
#define Y1_BIONIC_LINKER   "/mnt/sdcard/.system/mtk_bionic/bin/linker"
#define Y1_BIONIC_LIBDIR   "/mnt/sdcard/.system/mtk_bionic/lib"
#define Y1_BIONIC_DRV      "/mnt/sdcard/.system/mtk_bionic/lib/libvcodecdrv.so"

#define Y1_VDEC_IPC_MAGIC  0x59315648U /* "Y1VH" */
#define Y1_VDEC_CMD_INIT   1
#define Y1_VDEC_CMD_DECODE 2
#define Y1_VDEC_CMD_FLUSH  3
#define Y1_VDEC_CMD_CLOSE  4

#define Y1_VDEC_SHM_MAX_PKT (512 * 1024)
#define Y1_VDEC_SHM_MAX_YUV (1280 * 736 * 3 / 2)
#define Y1_VDEC_SHM_TOTAL   (Y1_VDEC_SHM_MAX_PKT + Y1_VDEC_SHM_MAX_YUV)

struct y1_vdec_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t pkt_size;
    int64_t  pts_ms;
};

struct y1_vdec_rsp {
    uint32_t magic;
    int32_t  status;    /* 0 = no frame, 1 = frame ready, <0 = error */
    uint32_t width;
    uint32_t height;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t buf_height;
    int64_t  pts_ms;
};

struct y1_video_state {
    int      to_child_fd;
    int      from_child_fd;
    pid_t    pid;
    uint8_t *shm;
    char     shm_path[128];
    bool     inited;
    uint8_t *config_extra;   /* Normalized Annex B SPS/PPS from config */
    size_t   config_extra_size;
};

static unsigned g_y1_shm_seq;

static void ensure_char_dev_from_proc(const char *dev_path, const char *proc_name)
{
    if (access(dev_path, F_OK) == 0) {
        (void)chmod(dev_path, 0666);
        return;
    }
    FILE *fp = fopen("/proc/devices", "r");
    if (!fp)
        return;
    char line[128];
    int in_char = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Character devices:", 18) == 0) { in_char = 1; continue; }
        if (strncmp(line, "Block devices:", 14) == 0) { in_char = 0; continue; }
        if (in_char) {
            int maj = 0;
            char name[64] = {0};
            if (sscanf(line, " %d %63s", &maj, name) == 2 &&
                strcasecmp(name, proc_name) == 0) {
                (void)mknod(dev_path, S_IFCHR | 0666, makedev((unsigned int)maj, 0));
                (void)chmod(dev_path, 0666);
                break;
            }
        }
    }
    fclose(fp);
}

static void ensure_y1_vcodec_ready(void)
{
    ensure_char_dev_from_proc(Y1_VCODEC_DEV, "Vcodec");
    (void)chmod(Y1_VCODEC_DEV, 0666);

    /* The Bionic helper uses the /system/bin/linker interpreter path. */
    if (access("/system/bin/linker", X_OK) != 0 && access(Y1_BIONIC_LINKER, X_OK) == 0) {
        (void)mkdir("/system", 0755);
        (void)mkdir("/system/bin", 0755);
        (void)unlink("/system/bin/linker");
        (void)symlink(Y1_BIONIC_LINKER, "/system/bin/linker");
    }
}

bool inni_video_y1_probe(void)
{
    const char *env = getenv("Y1_DISABLE_HW_VDEC");
    if (env && env[0] == '1')
        return false;

    ensure_y1_vcodec_ready();
    if (access(Y1_VCODEC_DEV, R_OK | W_OK) != 0)
        return false;
    if (access(Y1_BIONIC_HELPER, X_OK) != 0)
        return false;
    if (access(Y1_BIONIC_LINKER, X_OK) != 0)
        return false;
    if (access(Y1_BIONIC_DRV, R_OK) != 0)
        return false;
    return true;
}

static int append_bytes(uint8_t **buf, size_t *len, size_t *cap,
                        const uint8_t *data, size_t n)
{
    if (n == 0)
        return 0;
    if (*len + n > *cap) {
        size_t ncap = *cap ? *cap : 1024;
        while (ncap < *len + n)
            ncap *= 2;
        uint8_t *nb = (uint8_t *)realloc(*buf, ncap);
        if (!nb)
            return -ENOMEM;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    return 0;
}

static int append_annexb_nal(uint8_t **buf, size_t *len, size_t *cap,
                             const uint8_t *nal, size_t n)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    int rc = append_bytes(buf, len, cap, sc, sizeof(sc));
    if (rc == 0)
        rc = append_bytes(buf, len, cap, nal, n);
    return rc;
}

/* Convert an avcC configuration record (or Annex B / raw NAL extradata) to
 * Annex B SPS/PPS for the stock helper. */
static int normalize_h264_extra(const uint8_t *in, size_t in_size,
                                uint8_t **out, size_t *out_size)
{
    *out = NULL;
    *out_size = 0;
    if (!in || in_size < 4)
        return -EINVAL;

    /* MP4 avcC: version 1, profile, compat, level, lengthSize, numSPS... */
    if (in[0] == 1 && in_size >= 7 && (in[5] & 0xE0) == 0xE0) {
        const uint8_t *p = in + 6;
        const uint8_t *end = in + in_size;
        if (p >= end)
            return -EINVAL;
        int num_sps = in[5] & 0x1F;
        uint8_t *buf = NULL;
        size_t len = 0, cap = 0;
        for (int i = 0; i < num_sps; i++) {
            if (end - p < 2)
                goto bad;
            size_t n = ((size_t)p[0] << 8) | p[1];
            p += 2;
            if (n == 0 || (size_t)(end - p) < n)
                goto bad;
            if (append_annexb_nal(&buf, &len, &cap, p, n) != 0)
                goto bad;
            p += n;
        }
        if (p >= end)
            goto bad;
        int num_pps = *p++;
        for (int i = 0; i < num_pps; i++) {
            if (end - p < 2)
                goto bad;
            size_t n = ((size_t)p[0] << 8) | p[1];
            p += 2;
            if (n == 0 || (size_t)(end - p) < n)
                goto bad;
            if (append_annexb_nal(&buf, &len, &cap, p, n) != 0)
                goto bad;
            p += n;
        }
        if (!buf)
            goto bad;
        *out = buf;
        *out_size = len;
        return 0;
    bad:
        free(buf);
        return -EINVAL;
    }

    /* Already Annex B (or a single raw SPS/PPS NAL). */
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    bool has_sc = false;
    for (size_t i = 0; i + 2 < in_size; i++) {
        if (in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 1) {
            has_sc = true;
            break;
        }
    }
    if (has_sc) {
        if (append_bytes(&buf, &len, &cap, in, in_size) != 0)
            return -ENOMEM;
    } else {
        if (append_annexb_nal(&buf, &len, &cap, in, in_size) != 0)
            return -ENOMEM;
    }
    *out = buf;
    *out_size = len;
    return 0;
}

/* Extract Annex B SPS (type 7) and PPS (type 8) NALs from an access unit. */
static int extract_sps_pps(const uint8_t *buf, size_t size,
                           uint8_t **out, size_t *out_size)
{
    *out = NULL;
    *out_size = 0;
    if (!buf || size < 4)
        return -EINVAL;

    uint8_t *dst = NULL;
    size_t len = 0, cap = 0;
    bool got_sps = false, got_pps = false;
    size_t pos = 0;
    while (pos + 3 < size) {
        size_t sc = 0;
        for (; pos + 3 <= size; pos++) {
            if (buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 1) {
                sc = 3;
                if (pos > 0 && buf[pos - 1] == 0)
                    sc = 4;
                break;
            }
        }
        if (pos + 3 > size)
            break;
        size_t nal_start = pos + 3;
        bool four_zero = (sc == 4);
        pos = nal_start;
        size_t nal_end = size;
        for (size_t i = pos; i + 2 < size; i++) {
            if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
                nal_end = i;
                break;
            }
        }
        if (four_zero && nal_end > nal_start && buf[nal_end - 1] == 0)
            nal_end--;
        if (nal_end > nal_start) {
            uint8_t type = buf[nal_start] & 0x1F;
            if (type == 7 || type == 8) {
                if (append_annexb_nal(&dst, &len, &cap, buf + nal_start,
                                      nal_end - nal_start) != 0) {
                    free(dst);
                    return -ENOMEM;
                }
                if (type == 7) got_sps = true;
                else got_pps = true;
            }
        }
        pos = nal_end;
        if (pos >= size)
            break;
        /* Leave the zero byte of a 4-byte start code for the next scan. */
    }
    if (!got_sps || !got_pps) {
        free(dst);
        return -EINVAL;
    }
    *out = dst;
    *out_size = len;
    return 0;
}

static int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
            return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void y1_helper_close(struct y1_video_state *st)
{
    if (!st)
        return;
    if (st->pid > 0) {
        if (st->to_child_fd >= 0) {
            struct y1_vdec_req req;
            memset(&req, 0, sizeof(req));
            req.magic = Y1_VDEC_IPC_MAGIC;
            req.cmd = Y1_VDEC_CMD_CLOSE;
            (void)write_full(st->to_child_fd, &req, sizeof(req));
            close(st->to_child_fd);
            st->to_child_fd = -1;
        }
        if (st->from_child_fd >= 0) {
            close(st->from_child_fd);
            st->from_child_fd = -1;
        }
        int reaped = 0;
        for (int i = 0; i < 20; i++) {
            int status = 0;
            pid_t p = waitpid(st->pid, &status, WNOHANG);
            if (p == st->pid) {
                reaped = 1;
                break;
            }
            usleep(5000);
        }
        if (!reaped) {
            (void)kill(st->pid, SIGKILL);
            (void)waitpid(st->pid, NULL, 0);
        }
        st->pid = 0;
    } else {
        if (st->to_child_fd >= 0) {
            close(st->to_child_fd);
            st->to_child_fd = -1;
        }
        if (st->from_child_fd >= 0) {
            close(st->from_child_fd);
            st->from_child_fd = -1;
        }
    }
    if (st->shm) {
        munmap(st->shm, Y1_VDEC_SHM_TOTAL);
        st->shm = NULL;
    }
    if (st->shm_path[0]) {
        unlink(st->shm_path);
        st->shm_path[0] = '\0';
    }
    st->inited = false;
}

static int y1_helper_open(struct y1_video_state *st,
                          const uint8_t *extradata, size_t extradata_size)
{
    if (!extradata || extradata_size == 0 || extradata_size > Y1_VDEC_SHM_MAX_PKT)
        return -EINVAL;

    st->to_child_fd = -1;
    st->from_child_fd = -1;
    st->pid = 0;
    st->shm = NULL;
    st->shm_path[0] = '\0';

    snprintf(st->shm_path, sizeof(st->shm_path), "/tmp/y1_vdec_%d_%u.shm",
             (int)getpid(), ++g_y1_shm_seq);
    int shm_fd = open(st->shm_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (shm_fd < 0) {
        st->shm_path[0] = '\0';
        return -EIO;
    }
    if (ftruncate(shm_fd, Y1_VDEC_SHM_TOTAL) != 0) {
        close(shm_fd);
        unlink(st->shm_path);
        st->shm_path[0] = '\0';
        return -EIO;
    }
    st->shm = (uint8_t *)mmap(NULL, Y1_VDEC_SHM_TOTAL,
                              PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (st->shm == MAP_FAILED) {
        st->shm = NULL;
        unlink(st->shm_path);
        st->shm_path[0] = '\0';
        return -EIO;
    }

    int p_to[2], p_from[2];
    if (pipe(p_to) != 0) {
        y1_helper_close(st);
        return -EIO;
    }
    if (pipe(p_from) != 0) {
        close(p_to[0]); close(p_to[1]);
        y1_helper_close(st);
        return -EIO;
    }

    (void)signal(SIGPIPE, SIG_IGN);

    pid_t pid = fork();
    if (pid < 0) {
        close(p_to[0]); close(p_to[1]);
        close(p_from[0]); close(p_from[1]);
        y1_helper_close(st);
        return -EIO;
    }
    if (pid == 0) {
        dup2(p_to[0], 0);
        dup2(p_from[1], 1);
        close(p_to[0]); close(p_to[1]);
        close(p_from[0]); close(p_from[1]);
        int errfd = open("/mnt/sdcard/.system/y1_vdec.log",
                         O_WRONLY | O_CREAT | O_APPEND, 0666);
        if (errfd < 0)
            errfd = open("/dev/null", O_WRONLY);
        if (errfd >= 0) {
            dup2(errfd, 2);
            if (errfd > 2)
                close(errfd);
        }
        char *argv[] = { (char *)Y1_BIONIC_HELPER, st->shm_path, NULL };
        char *envp[] = { (char *)("LD_LIBRARY_PATH=" Y1_BIONIC_LIBDIR), NULL };
        execve(Y1_BIONIC_HELPER, argv, envp);
        _exit(127);
    }

    close(p_to[0]);
    close(p_from[1]);
    st->pid = pid;
    st->to_child_fd = p_to[1];
    st->from_child_fd = p_from[0];

    memcpy(st->shm, extradata, extradata_size);
    struct y1_vdec_req req;
    memset(&req, 0, sizeof(req));
    req.magic = Y1_VDEC_IPC_MAGIC;
    req.cmd = Y1_VDEC_CMD_INIT;
    req.pkt_size = (uint32_t)extradata_size;

    struct y1_vdec_rsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    int wrc = write_full(st->to_child_fd, &req, sizeof(req));
    int rrc = (wrc == 0) ? read_full(st->from_child_fd, &rsp, sizeof(rsp)) : -1;
    if (wrc != 0 || rrc != 0 || rsp.magic != Y1_VDEC_IPC_MAGIC || rsp.status != 0) {
        y1_helper_close(st);
        return -EIO;
    }
    st->inited = true;
    return 0;
}

int inni_video_y1_open(inni_video_decoder *dec, const struct inni_video_config *cfg)
{
    (void)cfg;
    if (dec->codec != INNI_VIDEO_CODEC_H264)
        return -ENOTSUP;

    struct y1_video_state *st =
        (struct y1_video_state *)calloc(1, sizeof(*st));
    if (!st)
        return -ENOMEM;
    st->to_child_fd = -1;
    st->from_child_fd = -1;

    if (dec->extradata && dec->extradata_size > 0) {
        int rc = normalize_h264_extra(dec->extradata, dec->extradata_size,
                                      &st->config_extra, &st->config_extra_size);
        if (rc != 0) {
            free(st);
            return rc;
        }
    }
    dec->priv = st;
    return 0;
}

int inni_video_y1_decode(inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                         int64_t pts_ms, struct inni_video_frame *out_frame)
{
    struct y1_video_state *st = (struct y1_video_state *)dec->priv;
    if (!st)
        return -EINVAL;
    if (au_size > Y1_VDEC_SHM_MAX_PKT)
        return -EMSGSIZE;

    if (!st->inited) {
        if (au_size == 0)
            return 0;
        const uint8_t *extra = NULL;
        size_t extra_size = 0;
        uint8_t *temp_extra = NULL;
        if (st->config_extra && st->config_extra_size > 0) {
            extra = st->config_extra;
            extra_size = st->config_extra_size;
        } else {
            if (extract_sps_pps(au, au_size, &temp_extra, &extra_size) != 0)
                return -EINVAL;
            extra = temp_extra;
        }
        int rc = y1_helper_open(st, extra, extra_size);
        free(temp_extra);
        if (rc != 0)
            return rc;
    }

    if (au_size > 0)
        memcpy(st->shm, au, au_size);

    struct y1_vdec_req req;
    memset(&req, 0, sizeof(req));
    req.magic = Y1_VDEC_IPC_MAGIC;
    req.cmd = Y1_VDEC_CMD_DECODE;
    req.pkt_size = (uint32_t)au_size;
    req.pts_ms = pts_ms;

    struct y1_vdec_rsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    if (write_full(st->to_child_fd, &req, sizeof(req)) != 0 ||
        read_full(st->from_child_fd, &rsp, sizeof(rsp)) != 0 ||
        rsp.magic != Y1_VDEC_IPC_MAGIC || rsp.status < 0) {
        y1_helper_close(st);
        return -EIO;
    }
    if (rsp.status == 0)
        return 0;

    size_t y_stride = rsp.y_stride;
    size_t uv_stride = rsp.uv_stride;
    size_t buf_h = rsp.buf_height;
    if (y_stride > 4096 || buf_h > 4096 || uv_stride > 4096 ||
        rsp.width > y_stride || rsp.height > buf_h ||
        (buf_h & 1) != 0 || !rsp.width || !rsp.height ||
        !y_stride || !uv_stride || !buf_h) {
        return -EIO;
    }
    size_t y_sz = y_stride * buf_h;
    size_t total = y_sz + y_sz / 2;
    size_t uv_plane = (size_t)uv_stride * (buf_h / 2);
    if (y_sz > Y1_VDEC_SHM_MAX_YUV || total > Y1_VDEC_SHM_MAX_YUV ||
        uv_plane > y_sz / 4) {
        y1_helper_close(st);
        return -EIO;
    }

    const uint8_t *base = st->shm + Y1_VDEC_SHM_MAX_PKT;
    out_frame->format = INNI_VIDEO_FMT_YUV420P;
    out_frame->y = base;
    out_frame->u = base + y_sz;
    out_frame->v = out_frame->u + y_sz / 4;
    out_frame->y_stride = (int)y_stride;
    out_frame->u_stride = (int)uv_stride;
    out_frame->v_stride = (int)uv_stride;
    out_frame->width = (int)rsp.width;
    out_frame->height = (int)rsp.height;
    out_frame->coded_width = (int)y_stride;
    out_frame->coded_height = (int)buf_h;
    out_frame->flags = 0;
    return 1;
}

int inni_video_y1_flush(inni_video_decoder *dec)
{
    struct y1_video_state *st = (struct y1_video_state *)dec->priv;
    if (!st)
        return -EINVAL;
    if (!st->inited)
        return 0;

    struct y1_vdec_req req;
    memset(&req, 0, sizeof(req));
    req.magic = Y1_VDEC_IPC_MAGIC;
    req.cmd = Y1_VDEC_CMD_FLUSH;
    struct y1_vdec_rsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    if (write_full(st->to_child_fd, &req, sizeof(req)) != 0 ||
        read_full(st->from_child_fd, &rsp, sizeof(rsp)) != 0 ||
        rsp.magic != Y1_VDEC_IPC_MAGIC) {
        y1_helper_close(st);
        return -EIO;
    }
    return 0;
}

void inni_video_y1_close(inni_video_decoder *dec)
{
    struct y1_video_state *st = (struct y1_video_state *)dec->priv;
    if (!st)
        return;
    y1_helper_close(st);
    free(st->config_extra);
    free(st);
    dec->priv = NULL;
}
