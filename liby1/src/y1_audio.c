/***************************************************************************
 * liby1 - MT6572 AFE (/dev/eac) & MT6323 PMIC DAC / Headphone Amp / ADC
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <poll.h>
#include <pthread.h>

#ifndef makedev
#define makedev(maj, min) (((maj) << 8) | (min))
#endif

#include "liby1.h"

#define SET_SPEAKER_OFF          0x400443a2
#define SET_HEADPHONE_ON         0x400443a4
#define SET_HEADPHONE_OFF        0x400443a5
#define SET_EARPIECE_OFF         0x400443a7
#define AUDDRV_ALLOCATE_DL1_BUF  0xc0044310
#define AUDDRV_FREE_DL1_BUF      0xc0044311
#define AUDDRV_ALLOCATE_AWB_BUF  0xc0044314
#define AUDDRV_FREE_AWB_BUF      0xc0044315
#define AUDDRV_ALLOCATE_VUL_BUF  0xc0044316
#define AUDDRV_FREE_VUL_BUF      0xc0044317
#define FREE_MEMIF_BUF           0xc004431f
#define SET_MEMIF_FP             0xc0044320
#define FREE_MEMIF_FP            0xc0044321
#define AUDDRV_SET_AFEREG        0xc0044300
#define AUDDRV_SET_ANAREG        0xc0044302
#define AUDDRV_GET_ANAREG        0xc0044303
#define AUD_DRV_AIF_CLK          0xc0044351
#define AUD_DRV_AFE_CLK          0xc0044355
#define AUD_DRV_FM_I2S_OFF       0xc0044360
#define AUD_DRV_FM_I2S_ON        0xc0044362

#define MEM_TYPE_VUL             2
#define MEM_TYPE_AWB             5

#define MT6323_AUDTOP_CON5       0x070a

struct y1_reg_ctl {
    uint32_t offset;
    uint32_t value;
    uint32_t mask;
};

static pthread_mutex_t audio_mtx = PTHREAD_MUTEX_INITIALIZER;
static int eac_fd = -1;
static unsigned long current_sampr = 44100;
static unsigned long programmed_sampr = 0;
static int current_hp_idx_l = -1;
static int current_hp_idx_r = -1;
static int saved_hp_idx_l = 7;
static int saved_hp_idx_r = 7;
static bool dma_is_running = false;
static bool audio_needs_resync = false;
static bool audio_needs_full_reinit = false;
static int wakelock_fd = -1;

struct kernel_audio_state {
    bool valid;
    bool afe_clk_off;
    bool ana_clk_off;
    bool dl_src2_off;
    bool irq1_off;
};

static inline int set_afereg(int fd, uint32_t offset, uint32_t val, uint32_t mask)
{
    struct y1_reg_ctl reg = { offset, val, mask };
    return ioctl(fd, AUDDRV_SET_AFEREG, &reg);
}

static inline int set_anareg(int fd, uint32_t offset, uint32_t val, uint32_t mask)
{
    struct y1_reg_ctl reg = { offset, val, mask };
    return ioctl(fd, AUDDRV_SET_ANAREG, &reg);
}

static inline bool try_get_anareg(int fd, uint32_t offset, uint32_t *out)
{
    struct y1_reg_ctl reg = { offset, 0, ~0U };
    if (ioctl(fd, AUDDRV_GET_ANAREG, &reg) == 0) {
        if (out)
            *out = reg.value;
        return true;
    }
    return false;
}

static inline uint32_t get_anareg(int fd, uint32_t offset)
{
    uint32_t val = 0;
    if (try_get_anareg(fd, offset, &val))
        return val;
    return 0;
}

static inline void top_ctl_trigger(int fd)
{
    uint32_t val = get_anareg(fd, 0x4016);
    uint32_t toggle = (val ^ 0x300) & 0x300;
    set_anareg(fd, 0x4016, toggle, 0x300);
}

static void pmic_enable_audio_clocks_locked(int fd)
{
    /* Clear both TOP_CKPDN_CON0/CON1 directly and via their CLR regs so MT6323
     * audio & 13MHz clocks are guaranteed ON even after y1_audio_close() or
     * kernel mem suspend. Mask 0xffff on _CLR regs prevents clearing unrelated
     * bits if a _CLR register reads back as CON. */
    set_anareg(fd, 0x0102, 0x0000, 0x0001); /* PMIC TOP_CKPDN_CON0 bit 0 = 0 (audio clock ON) */
    set_anareg(fd, 0x0106, 0x0001, 0xffff); /* PMIC TOP_CKPDN_CON0_CLR bit 0 */
    set_anareg(fd, 0x0108, 0x0000, 0x0100); /* PMIC TOP_CKPDN_CON1 bit 8 = 0 (13M audio clock ON) */
    set_anareg(fd, 0x010c, 0x0100, 0xffff); /* PMIC TOP_CKPDN_CON1_CLR bit 8 */
}

static void read_kernel_audio_state(struct kernel_audio_state *st)
{
    memset(st, 0, sizeof(*st));
    FILE *fp = fopen("/proc/audio", "r");
    if (!fp)
        fp = fopen("/proc/Audio", "r");
    if (!fp)
        return;

    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        unsigned int val = 0;
        if (sscanf(line, "Aud_AFE_Clk_cntr = 0x%x", &val) == 1) {
            /* AudDrv_Read_Procmem calls AudDrv_Clk_On() before printing, so a
             * resting counter of 0 prints as 0x1 while an open session prints >= 0x2. */
            st->valid = true;
            st->afe_clk_off = (val <= 1U);
        } else if (sscanf(line, "Aud_ANA_Clk_cntr = 0x%x", &val) == 1) {
            st->valid = true;
            st->ana_clk_off = (val == 0U);
        } else if (sscanf(line, "AFE_ADDA_DL_SRC2_CON0 = 0x%x", &val) == 1) {
            st->valid = true;
            st->dl_src2_off = ((val & 1U) == 0U);
        } else if (sscanf(line, "AFE_IRQ_MCU_CON = 0x%x", &val) == 1) {
            st->valid = true;
            st->irq1_off = ((val & 1U) == 0U);
        }
    }
    fclose(fp);
}

static void audio_clocks(int on)
{
    if (eac_fd < 0)
        return;
    ioctl(eac_fd, AUD_DRV_AFE_CLK, on);
    ioctl(eac_fd, AUD_DRV_AIF_CLK, on);
}

static void ensure_eac_node(void)
{
    int maj = 10, min = -1;
    FILE *fp = fopen("/sys/class/misc/eac/dev", "r");
    if (fp) {
        if (fscanf(fp, "%d:%d", &maj, &min) == 2 && min >= 0) {
            struct stat st;
            if (stat("/dev/eac", &st) != 0 || !S_ISCHR(st.st_mode) || st.st_rdev != (dev_t)makedev(maj, min)) {
                y1_logf("[liby1-audio] Discovered /sys/class/misc/eac/dev: major %d, minor %d\n", maj, min);
                unlink("/dev/eac");
                mknod("/dev/eac", S_IFCHR | 0666, makedev(maj, min));
            }
        }
        fclose(fp);
    }
}

static void calc_rate_params(unsigned long sampr, uint32_t *dac_con1, uint32_t *rate_code, uint32_t *pmic_newif_rate)
{
    switch (sampr) {
    case 48000:
        *dac_con1 = 0x83001803;
        *rate_code = 10;
        *pmic_newif_rate = 8;
        break;
    case 32000:
        *dac_con1 = 0x63001803;
        *rate_code = 8;
        *pmic_newif_rate = 6;
        break;
    case 24000:
        *dac_con1 = 0x53001803;
        *rate_code = 6;
        *pmic_newif_rate = 5;
        break;
    case 22050:
        *dac_con1 = 0x43001803;
        *rate_code = 5;
        *pmic_newif_rate = 4;
        break;
    case 16000:
        *dac_con1 = 0x33001823;
        *rate_code = 4;
        *pmic_newif_rate = 3;
        break;
    case 12000:
        *dac_con1 = 0x23001803;
        *rate_code = 2;
        *pmic_newif_rate = 2;
        break;
    case 11025:
        *dac_con1 = 0x13001803;
        *rate_code = 1;
        *pmic_newif_rate = 1;
        break;
    case 8000:
        *dac_con1 = 0x03001823;
        *rate_code = 0;
        *pmic_newif_rate = 0;
        break;
    case 44100:
    default:
        *dac_con1 = 0x73001803;
        *rate_code = 9;
        *pmic_newif_rate = 7;
        break;
    }
}

int y1_pmic_read_reg(uint32_t offset)
{
    pthread_mutex_lock(&audio_mtx);
    int fd = eac_fd;
    bool temp_fd = false;
    if (fd < 0) {
        ensure_eac_node();
        fd = open("/dev/eac", O_RDWR | O_CLOEXEC);
        temp_fd = (fd >= 0);
    }
    int ret = -1;
    if (fd >= 0) {
        struct y1_reg_ctl reg = { offset, 0, ~0U };
        if (ioctl(fd, AUDDRV_GET_ANAREG, &reg) == 0)
            ret = (int)reg.value;
        if (temp_fd)
            close(fd);
    }
    pthread_mutex_unlock(&audio_mtx);
    return ret;
}

int y1_pmic_write_reg(uint32_t offset, uint32_t val, uint32_t mask)
{
    pthread_mutex_lock(&audio_mtx);
    int fd = eac_fd;
    bool temp_fd = false;
    if (fd < 0) {
        ensure_eac_node();
        fd = open("/dev/eac", O_RDWR | O_CLOEXEC);
        temp_fd = (fd >= 0);
    }
    int ret = -1;
    if (fd >= 0) {
        ret = set_anareg(fd, offset, val, mask);
        if (temp_fd)
            close(fd);
    }
    pthread_mutex_unlock(&audio_mtx);
    return ret;
}

int y1_afe_write_reg(uint32_t offset, uint32_t val, uint32_t mask)
{
    pthread_mutex_lock(&audio_mtx);
    int ret = (eac_fd >= 0) ? set_afereg(eac_fd, offset, val, mask) : -1;
    pthread_mutex_unlock(&audio_mtx);
    return ret;
}

static bool read_h2w_has_mic_direct(void)
{
    int state = 0;
    if (y1_sysfs_read_int("/sys/class/switch/h2w/state", &state))
        return state == 1;
    return false;
}

static void pmic_tune_accdet_debounce_locked(void)
{
    static int accdet_fd = -1;
    /* Read h2w sysfs directly instead of calling y1_jack_has_mic():
     * y1_jack_get_raw_state() calls y1_pmic_tune_accdet_debounce() when
     * state transitions to 1, which would re-enter audio_mtx and deadlock. */
    bool has_mic = read_h2w_has_mic_direct();
    if (accdet_fd < 0) {
        accdet_fd = open("/dev/accdet", O_RDWR | O_CLOEXEC);
        if (accdet_fd < 0) {
            int dfd = open("/sys/class/misc/accdet/dev", O_RDONLY | O_CLOEXEC);
            if (dfd >= 0) {
                char buf[32];
                ssize_t n = read(dfd, buf, sizeof(buf) - 1);
                close(dfd);
                if (n > 0) {
                    buf[n] = '\0';
                    unsigned int maj = 0, min = 0;
                    if (sscanf(buf, "%u:%u", &maj, &min) == 2 && maj > 0) {
                        dev_t dev = (dev_t)(((maj & 0xfffU) << 8) | (min & 0xffU));
                        mknod("/dev/accdet", S_IFCHR | 0666, dev);
                        accdet_fd = open("/dev/accdet", O_RDWR | O_CLOEXEC);
                    }
                }
            }
        }
    }
    if (accdet_fd >= 0) {
        /* ACCDET_IOC_SET_CALL_STATE (0x4101) = 1 keeps MICBIAS and ACCDET
         * polling active past 5s idle and across screen-off/suspend when a
         * 4-pole mic headset is inserted; clear it to 0 otherwise to avoid
         * unnecessary MICBIAS drain in deep sleep. */
        ioctl(accdet_fd, 0x4101, has_mic ? 1 : 0);
    }

    int fd = eac_fd;
    bool temp_fd = false;
    if (fd < 0) {
        ensure_eac_node();
        fd = open("/dev/eac", O_RDWR | O_CLOEXEC);
        temp_fd = (fd >= 0);
    }
    if (fd >= 0) {
        static bool boot_analog_pdn_done = false;
        if (temp_fd && !boot_analog_pdn_done) {
            /* Preloader/kernel leaves MT6323 AUDTOP_CON0..6 and PMIC DL (0x4014)
             * non-zero at boot. Power them down once at startup so idle and BT-only
             * sessions don't keep analog DAC/charge-pump/HP mux rails energized. */
            set_anareg(fd, 0x4014, 0x0000, 0x0001);
            set_anareg(fd, 0x4000, 0x0000, 0x0001);
            set_anareg(fd, 0x070a, 0x0000, 0xffff);
            set_anareg(fd, 0x0708, 0x0000, 0xffff);
            set_anareg(fd, 0x070c, 0x0000, 0xffff);
            set_anareg(fd, 0x0704, 0x0000, 0x00ff);
            set_anareg(fd, 0x0702, 0x0000, 0x0700);
            set_anareg(fd, 0x0700, 0x0000, 0xfffa);
            set_anareg(fd, 0x0710, 0x0000, 0x0008);
            set_anareg(fd, 0x010a, 0x0100, 0x0100);
            boot_analog_pdn_done = true;
        }
        if (has_mic) {
            set_anareg(fd, 0x010c, 0x0200, 0x0200); /* Clear RG_ACCDET_CK_PDN */
            set_anareg(fd, 0x077e, 0x0007, 0x0007); /* Enable ACCDET PWM & MICBIAS */
            set_anareg(fd, 0x077c, 0x0001, 0x0001); /* Enable ACCDET module */
            set_anareg(fd, 0x0786, 0x0180, 0xffff); /* Fast hook-key debounce0 (~12ms) */
            set_anareg(fd, 0x0788, 0x0180, 0xffff); /* Fast hook-key debounce1 (~12ms) */
        } else {
            /* No 4-pole mic headset: power down ACCDET PWM, MICBIAS, and ACCDET clock */
            set_anareg(fd, 0x077e, 0x0000, 0x0007);
            set_anareg(fd, 0x077c, 0x0000, 0x0001);
            set_anareg(fd, 0x010a, 0x0200, 0x0200); /* Set RG_ACCDET_CK_PDN */
        }
        if (temp_fd)
            close(fd);
    }
}

void y1_pmic_tune_accdet_debounce(void)
{
    pthread_mutex_lock(&audio_mtx);
    pmic_tune_accdet_debounce_locked();
    pthread_mutex_unlock(&audio_mtx);
}

bool y1_audio_is_open(void)
{
    return eac_fd >= 0;
}

int y1_audio_get_fd(void)
{
    return eac_fd;
}

static bool audio_set_sample_rate_locked(unsigned long sampr);
static int y1_audio_dma_buf_kb_cfg = 64;
static int y1_audio_active_dma_bytes = 65536;

static int y1_audio_load_dma_kb_from_conf(void)
{
    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (!f)
        return y1_audio_dma_buf_kb_cfg;
    char line[128];
    int kb = y1_audio_dma_buf_kb_cfg;
    while (fgets(line, sizeof(line), f)) {
        char k[64];
        int v = 0;
        if (sscanf(line, "%63[^=]=%d", k, &v) == 2 && strcmp(k, "audio_dma_kb") == 0) {
            if (v == 32 || v == 64 || v == 128 || v == 256)
                kb = v;
        }
    }
    fclose(f);
    y1_audio_dma_buf_kb_cfg = kb;
    return kb;
}

void y1_audio_set_dma_buffer_kb(int kb)
{
    if (kb != 32 && kb != 64 && kb != 128 && kb != 256)
        kb = 64;
    y1_audio_dma_buf_kb_cfg = kb;
}

int y1_audio_get_dma_buffer_kb(void)
{
    return y1_audio_dma_buf_kb_cfg;
}

static int audio_open_locked(unsigned long sample_rate)
{
    if (sample_rate == 0)
        sample_rate = current_sampr ? current_sampr : 44100;
    current_sampr = sample_rate;

    if (eac_fd >= 0)
        return 0;

    bool want_dma = dma_is_running;
    dma_is_running = false; /* Keep DL1 DMA off until analog + digital paths are synced */

    ensure_eac_node();
    eac_fd = open("/dev/eac", O_RDWR | O_CLOEXEC);
    if (eac_fd < 0) {
        dma_is_running = want_dma;
        y1_logf("[liby1-audio] ERROR: open(/dev/eac) failed: %s (errno=%d)\n", strerror(errno), errno);
        return -1;
    }
    y1_logf("[liby1-audio] open(/dev/eac) SUCCESS (fd=%d)\n", eac_fd);

    /* 1. Turn on Audio Clocks ONCE (reference-counted in kernel AudDrv_Clk_On)
     *    and allocate coherent DL1 DMA ring buffer */
    audio_clocks(1);
    ioctl(eac_fd, FREE_MEMIF_FP, 0);
    ioctl(eac_fd, AUDDRV_FREE_DL1_BUF, 0);
    ioctl(eac_fd, FREE_MEMIF_BUF, 0);

    /* Always use smallest DMA buffer (32 KB) in Transparency Mode for lowest latency */
    int req_kb = y1_audio_get_transparency() ? 32 : y1_audio_load_dma_kb_from_conf();
    int req_bytes = req_kb * 1024;
    int ret_alloc = ioctl(eac_fd, AUDDRV_ALLOCATE_DL1_BUF, req_bytes);
    if (ret_alloc < 0 && req_bytes != 65536) {
        req_bytes = 65536;
        ret_alloc = ioctl(eac_fd, AUDDRV_ALLOCATE_DL1_BUF, req_bytes);
    }
    y1_audio_active_dma_bytes = (ret_alloc >= 0) ? req_bytes : 65536;
    y1_logf("[liby1-audio] AUDDRV_ALLOCATE_DL1_BUF(%d) returned %d (errno=%d %s)\n",
            req_bytes, ret_alloc, errno, ret_alloc < 0 ? strerror(errno) : "OK");

    int ret_fp = ioctl(eac_fd, SET_MEMIF_FP, 0);
    y1_logf("[liby1-audio] SET_MEMIF_FP(0) returned %d (errno=%d %s)\n",
            ret_fp, errno, ret_fp < 0 ? strerror(errno) : "OK");

    /* 2. Set up AFE Digital Interconnections & mute unused endpoints */
    set_afereg(eac_fd, 0x24, 1 << 21, 1 << 21); /* DL1 Left -> I2S Out Left (CONN1 bit 21) */
    set_afereg(eac_fd, 0x28, 1 << 6,  1 << 6);  /* DL1 Right -> I2S Out Right (CONN2 bit 6) */
    set_afereg(eac_fd, 0x10c, 0xf74f0000, ~0U); /* AFE_ADDA_DL_SRC2_CON1 (0 dB gain) */
    set_afereg(eac_fd, 0x124, 1, 1);            /* AFE_ADDA_UL_DL_CON0: Enable ADDA AFE */
    set_afereg(eac_fd, 0x4c4, 0, 0x10);         /* Clear bit 4 of 0x4c4 */
    ioctl(eac_fd, SET_SPEAKER_OFF, 0);
    ioctl(eac_fd, SET_EARPIECE_OFF, 0);
    programmed_sampr = 0;

    /* 3. Power up MT6323 PMIC Audio Clocks & AFE Master Switch (keep DL1 DMA OFF) */
    pmic_enable_audio_clocks_locked(eac_fd);
    set_afereg(eac_fd, 0x10, 1, (1 << 0) | (1 << 1)); /* AFE_ON = 1, DL1_ON = 0 */

    /* Keep PMIC digital downlink muted and gated off while analog DAC & HP amp power up */
    set_anareg(eac_fd, 0x4006, 0xffff, 0xffff);
    set_anareg(eac_fd, 0x4008, 0xffff, 0xffff);
    set_anareg(eac_fd, 0x4014, 0, 1);
    set_anareg(eac_fd, 0x4000, 0, 1);
    top_ctl_trigger(eac_fd);

    /* 4. Power up Downlink DAC & analog L/R paths with clean unity preamp gain (2 instead of 5) */
    set_anareg(eac_fd, 0x700, 0x7800, 0x7f80);
    set_anareg(eac_fd, 0x704, 0x00f0, 0x00ff);
    set_anareg(eac_fd, 0x702, 0x0200, 0x0700); /* Clean unity preamp buffer gain Right (2 << 8) */
    set_anareg(eac_fd, 0x700, 0x0020, 0x0070); /* Clean unity preamp buffer gain Left (2 << 4) */
    set_anareg(eac_fd, 0x710, 0x0008, 0x0008);
    set_anareg(eac_fd, 0x700, 0x0180, 0x0180);
    set_anareg(eac_fd, 0x704, 0x0003, 0x0003);

    /* 5. Configure MT6323 PMIC Headphone Amplifier with pop suppression and target PGA gain */
    uint32_t init_con5_gain = ((uint32_t)(saved_hp_idx_l & 0x7) << 12) |
                              ((uint32_t)(saved_hp_idx_r & 0x7) << 8);
    current_hp_idx_l = saved_hp_idx_l;
    current_hp_idx_r = saved_hp_idx_r;
    set_anareg(eac_fd, 0x70c, 0xf7f2, 0xffff);
    set_anareg(eac_fd, 0x700, 0x7000, 0xf000);
    set_anareg(eac_fd, 0x70a, 0x0014 | init_con5_gain, 0xffff);
    set_anareg(eac_fd, 0x708, 0x007c, 0xffff);
    usleep(12000); /* 12ms depop settling time */
    set_anareg(eac_fd, 0x70c, 0xf5ba, 0xffff);

    /* 6. Unmute headphone amp path and ensure kernel/PMIC clocks are ON before
     *    programming and synchronizing the AFE <-> PMIC NewIF digital link. */
    ioctl(eac_fd, SET_HEADPHONE_ON, 3);
    {
        struct kernel_audio_state kst;
        read_kernel_audio_state(&kst);
        if (kst.valid) {
            if (kst.afe_clk_off) {
                y1_log("[liby1-audio] Aud_AFE_Clk_cntr off after open; re-enabling AFE clock\n");
                ioctl(eac_fd, AUD_DRV_AFE_CLK, 1);
            }
            if (kst.ana_clk_off) {
                y1_log("[liby1-audio] Aud_ANA_Clk_cntr off after open; re-enabling AIF/ANA clock\n");
                ioctl(eac_fd, AUD_DRV_AIF_CLK, 1);
            }
        }
    }
    pmic_enable_audio_clocks_locked(eac_fd);

    /* 7. Program hardware sample rate, reset & prefill DL1 ring buffer, latch
     *    PMIC digital clock domain (0x4014 -> top_ctl_trigger -> 0x4000),
     *    start DL1 DMA if requested, and unmute PMIC digital downlink (0 dB).
     *    Running this AFTER analog DAC, HP amp, and SET_HEADPHONE_ON ensures
     *    the MT6572 AFE <-> MT6323 NewIF link locks cleanly after sleep. */
    dma_is_running = want_dma;
    programmed_sampr = 0;
    audio_set_sample_rate_locked(current_sampr);

    audio_needs_resync = false;
    audio_needs_full_reinit = false;
    y1_log("[liby1-audio] MT6323 PMIC Digital Audio Codec & Headphone Amp fully configured.\n");
    return 0;
}

int y1_audio_open(unsigned long sample_rate)
{
    pthread_mutex_lock(&audio_mtx);
    int ret = audio_open_locked(sample_rate);
    pthread_mutex_unlock(&audio_mtx);
    return ret;
}

void y1_audio_close(void)
{
    pthread_mutex_lock(&audio_mtx);
    if (eac_fd < 0) {
        audio_needs_resync = false;
        audio_needs_full_reinit = false;
        pthread_mutex_unlock(&audio_mtx);
        return;
    }

    /* Mute PMIC digital downlink and ramp down headphone amp with depop before power-off */
    set_anareg(eac_fd, 0x4006, 0xffff, 0xffff);
    set_anareg(eac_fd, 0x4008, 0xffff, 0xffff);
    usleep(2000);
    set_afereg(eac_fd, 0x10, 0, 1 << 1);
    set_anareg(eac_fd, 0x70c, 0xf7f2, 0xffff);
    usleep(5000);
    ioctl(eac_fd, SET_HEADPHONE_OFF, 0);
    set_anareg(eac_fd, 0x4014, 0, 1);
    set_anareg(eac_fd, 0x4000, 0, 1);
    top_ctl_trigger(eac_fd);

    /* Power down MT6323 analog headphone amp, charge pump, preamps, and DACs */
    set_anareg(eac_fd, 0x70a, 0x0000, 0xffff);
    set_anareg(eac_fd, 0x708, 0x0000, 0xffff);
    set_anareg(eac_fd, 0x70c, 0x0000, 0xffff);
    set_anareg(eac_fd, 0x704, 0x0000, 0x00ff);
    set_anareg(eac_fd, 0x702, 0x0000, 0x0700);
    set_anareg(eac_fd, 0x700, 0x0000, 0xfffa);
    set_anareg(eac_fd, 0x710, 0x0000, 0x0008);

    /* Only keep PMIC ACCDET/MICBIAS active if a 4-pole mic headset is actually inserted */
    pmic_tune_accdet_debounce_locked();
    /* Power down MT6323 PMIC 13MHz audio clock (matches 0x10c bit 8 CLR in audio_open_locked) */
    set_anareg(eac_fd, 0x010a, 0x0100, 0x0100);
    set_afereg(eac_fd, 0x10, 0, 1 << 0);

    /* Release DL1 DMA buffer and close /dev/eac so AudDrv_release() drops kernel audio wakelocks */
    ioctl(eac_fd, FREE_MEMIF_FP, 0);
    ioctl(eac_fd, AUDDRV_FREE_DL1_BUF, 0);
    ioctl(eac_fd, FREE_MEMIF_BUF, 0);
    audio_clocks(0);
    close(eac_fd);
    eac_fd = -1;

    programmed_sampr = 0;
    current_hp_idx_l = -1;
    current_hp_idx_r = -1;
    dma_is_running = false;
    audio_needs_resync = false;
    audio_needs_full_reinit = false;
    pthread_mutex_unlock(&audio_mtx);
}

static void audio_reinit_locked(void)
{
    if (eac_fd < 0)
        return;
    unsigned long saved_sr = current_sampr ? current_sampr : 44100;
    bool saved_dma = dma_is_running;

    /* Tear down stale /dev/eac state left over from kernel mem suspend */
    set_anareg(eac_fd, 0x4006, 0xffff, 0xffff);
    set_anareg(eac_fd, 0x4008, 0xffff, 0xffff);
    set_afereg(eac_fd, 0x10, 0, (1 << 0) | (1 << 1));
    ioctl(eac_fd, SET_HEADPHONE_OFF, 0);
    ioctl(eac_fd, FREE_MEMIF_FP, 0);
    ioctl(eac_fd, AUDDRV_FREE_DL1_BUF, 0);
    ioctl(eac_fd, FREE_MEMIF_BUF, 0);
    audio_clocks(0);
    close(eac_fd);
    eac_fd = -1;
    programmed_sampr = 0;
    current_hp_idx_l = -1;
    current_hp_idx_r = -1;
    dma_is_running = saved_dma;

    y1_log("[liby1-audio] Re-initializing wired audio codec after sleep resume\n");
    audio_open_locked(saved_sr);
}

void y1_audio_mark_suspended(bool full_mem_suspend)
{
    pthread_mutex_lock(&audio_mtx);
    if (eac_fd >= 0) {
        if (full_mem_suspend) {
            audio_needs_full_reinit = true;
            audio_needs_resync = true;
        } else if (!dma_is_running) {
            audio_needs_resync = true;
        }
    }
    pthread_mutex_unlock(&audio_mtx);
}

void y1_audio_reinit_if_open(void)
{
    pthread_mutex_lock(&audio_mtx);
    audio_reinit_locked();
    pthread_mutex_unlock(&audio_mtx);
}

static bool audio_set_sample_rate_locked(unsigned long sampr)
{
    current_sampr = sampr;
    if (eac_fd < 0)
        return true;
    if (sampr == programmed_sampr && !audio_needs_resync)
        return true;

    uint32_t dac_con1;
    uint32_t rate_code;
    uint32_t pmic_newif_rate;
    calc_rate_params(sampr, &dac_con1, &rate_code, &pmic_newif_rate);

    y1_logf("[liby1-audio] program_hw_sampr: %lu Hz\n", sampr);

    /* Ensure PMIC audio clocks and AFE master are active before re-syncing */
    pmic_enable_audio_clocks_locked(eac_fd);
    set_afereg(eac_fd, 0x10, 1, 1);

    /* 1. Soft-mute PMIC digital downlink and pause AFE DL1 DMA, SRC2, and I2S Out */
    set_anareg(eac_fd, 0x4006, 0xffff, 0xffff);
    set_anareg(eac_fd, 0x4008, 0xffff, 0xffff);
    usleep(1500);
    set_afereg(eac_fd, 0x10, 0, 1 << 1);
    set_afereg(eac_fd, 0x108, 0, ~0U);
    set_afereg(eac_fd, 0x34, 0, 1);

    /* 2. Gate PMIC digital audio paths and latch via top_ctl_trigger() BEFORE
     * reconfiguring clock dividers. MT6323 internal digital FIR interpolation
     * filters corrupt their history state and lose I2S phase sync if sample
     * rate dividers change before the disable is latched into the PMIC clock domain. */
    set_anareg(eac_fd, 0x4014, 0, 1);  /* Disable PMIC downlink channel */
    set_anareg(eac_fd, 0x4000, 0, 1);  /* Disable PMIC Audio Digital Master */
    top_ctl_trigger(eac_fd);
    usleep(2000);

    /* 3. Reset DL1 DMA ring buffer pointers to byte 0 and clear residual samples
     * without freeing/shrinking the 65536-byte kernel DMA buffer. */
    ioctl(eac_fd, FREE_MEMIF_FP, 0);
    ioctl(eac_fd, SET_MEMIF_FP, 0);
    {
        static const uint8_t zero_buf[1024] = { 0 };
        (void)write(eac_fd, zero_buf, sizeof(zero_buf));
    }

    /* 4. Configure AFE digital interconnections: DL1 -> I2S Out & ADDA DL SRC2 */
    set_afereg(eac_fd, 0x24, 1 << 21, 1 << 21);
    set_afereg(eac_fd, 0x28, 1 << 6,  1 << 6);
    set_afereg(eac_fd, 0x10c, 0xf74f0000, ~0U);
    set_afereg(eac_fd, 0x124, 1, 1);
    set_afereg(eac_fd, 0x4c4, 0, 0x10);

    bool ok = true;
    if (set_afereg(eac_fd, 0x14, rate_code, 0x0f) < 0) ok = false;
    if (set_afereg(eac_fd, 0x3a0, (rate_code << 4) | 1, 0xf1) < 0) ok = false;
    /* Program AFE IRQ1 counter to 3/8 of active DL1 DMA ring (or 1024 frames in
     * Transparency Mode for minimal mic-to-headphone latency). */
    unsigned int irq1_frames = y1_audio_get_transparency()
                                   ? 1024U
                                   : (unsigned int)((y1_audio_active_dma_bytes / 4) * 3 / 8);
    if (irq1_frames < 1024U) irq1_frames = 1024U;
    if (irq1_frames > 24576U) irq1_frames = 24576U;
    if (set_afereg(eac_fd, 0x3ac, irq1_frames, ~0U) < 0) ok = false;
    if (set_anareg(eac_fd, 0x4024, (pmic_newif_rate << 12) | 0x330, 0xffff) < 0) ok = false;
    if (set_anareg(eac_fd, 0x4002, rate_code, 0x0f) < 0) ok = false;
    if (set_afereg(eac_fd, 0x34, (rate_code << 8) | 0x09, ~0U) < 0) ok = false;
    if (set_afereg(eac_fd, 0x108, dac_con1, ~0U) < 0) ok = false;

    set_anareg(eac_fd, 0x4014, 1, 1);
    top_ctl_trigger(eac_fd);
    set_anareg(eac_fd, 0x4000, 1, 1);

    usleep(3000);

    /* Resume DL1 DMA if active, then unmute PMIC digital downlink */
    if (dma_is_running) {
        set_afereg(eac_fd, 0x10, (1 << 0) | (1 << 1), (1 << 0) | (1 << 1));
    }
    set_anareg(eac_fd, 0x4006, 0, 0xffff);
    set_anareg(eac_fd, 0x4008, 0, 0xffff);

    if (ok) {
        programmed_sampr = sampr;
        audio_needs_resync = false;
    }
    return ok;
}

bool y1_audio_set_sample_rate(unsigned long sampr)
{
    pthread_mutex_lock(&audio_mtx);
    bool ok = audio_set_sample_rate_locked(sampr);
    pthread_mutex_unlock(&audio_mtx);
    return ok;
}

unsigned long y1_audio_get_sample_rate(void)
{
    return current_sampr;
}

void y1_audio_set_hp_analog_gain(int idx_l, int idx_r)
{
    if (idx_l < 0) idx_l = 0;
    if (idx_l > 7) idx_l = 7;
    if (idx_r < 0) idx_r = 0;
    if (idx_r > 7) idx_r = 7;

    pthread_mutex_lock(&audio_mtx);
    saved_hp_idx_l = idx_l;
    saved_hp_idx_r = idx_r;

    if (eac_fd < 0) {
        pthread_mutex_unlock(&audio_mtx);
        return;
    }

    if (idx_l == current_hp_idx_l && idx_r == current_hp_idx_r) {
        pthread_mutex_unlock(&audio_mtx);
        return;
    }

    if (current_hp_idx_l < 0 || current_hp_idx_r < 0) {
        current_hp_idx_l = idx_l;
        current_hp_idx_r = idx_r;
        uint32_t con5_gain = ((uint32_t)(idx_l & 0x7) << 12) |
                             ((uint32_t)(idx_r & 0x7) << 8);
        set_anareg(eac_fd, MT6323_AUDTOP_CON5, con5_gain, 0x7700);
        pthread_mutex_unlock(&audio_mtx);
        return;
    }

    /* Step 1 PGA index at a time to avoid analog DC step pops.
     * Bits [14:12] = HPL Gain (0..7), Bits [10:8] = HPR Gain (0..7).
     * Mask 0x7700 preserves HP mux/power bits [4:0] (0x0014) without pop. */
    while (current_hp_idx_l != idx_l || current_hp_idx_r != idx_r) {
        if (current_hp_idx_l < idx_l) current_hp_idx_l++;
        else if (current_hp_idx_l > idx_l) current_hp_idx_l--;
        if (current_hp_idx_r < idx_r) current_hp_idx_r++;
        else if (current_hp_idx_r > idx_r) current_hp_idx_r--;

        uint32_t con5_gain = ((uint32_t)(current_hp_idx_l & 0x7) << 12) |
                             ((uint32_t)(current_hp_idx_r & 0x7) << 8);
        set_anareg(eac_fd, MT6323_AUDTOP_CON5, con5_gain, 0x7700);
        if (current_hp_idx_l != idx_l || current_hp_idx_r != idx_r)
            usleep(500);
    }
    pthread_mutex_unlock(&audio_mtx);
}

void y1_audio_set_dma_running(bool running)
{
    pthread_mutex_lock(&audio_mtx);
    bool changed = (dma_is_running != running);
    dma_is_running = running;
    if (eac_fd >= 0 && running) {
        struct kernel_audio_state kst;
        read_kernel_audio_state(&kst);
        bool clk_off = kst.valid && (kst.afe_clk_off || kst.ana_clk_off);
        bool afe_off = kst.valid && (kst.dl_src2_off || kst.irq1_off);

        uint32_t reg_val = 0;
        bool pmic_off = false;
        if (try_get_anareg(eac_fd, 0x0102, &reg_val) && ((reg_val & 0x0001U) != 0U))
            pmic_off = true;
        if (try_get_anareg(eac_fd, 0x0108, &reg_val) && ((reg_val & 0x0100U) != 0U))
            pmic_off = true;
        if (try_get_anareg(eac_fd, 0x4000, &reg_val) && ((reg_val & 0x0001U) == 0U))
            pmic_off = true;
        if (try_get_anareg(eac_fd, 0x4014, &reg_val) && ((reg_val & 0x0001U) == 0U))
            pmic_off = true;

        if (audio_needs_full_reinit || clk_off) {
            y1_logf("[liby1-audio] Restoring codec on DMA start (reinit=%d afe_clk_off=%d ana_clk_off=%d)\n",
                    audio_needs_full_reinit ? 1 : 0,
                    kst.afe_clk_off ? 1 : 0, kst.ana_clk_off ? 1 : 0);
            audio_reinit_locked();
            pthread_mutex_unlock(&audio_mtx);
            return;
        }
        if (audio_needs_resync || afe_off || pmic_off) {
            y1_logf("[liby1-audio] Resyncing digital pipeline on DMA start (resync=%d afe_off=%d pmic_off=%d)\n",
                    audio_needs_resync ? 1 : 0,
                    afe_off ? 1 : 0, pmic_off ? 1 : 0);
            programmed_sampr = 0;
            audio_set_sample_rate_locked(current_sampr ? current_sampr : 44100);
            pthread_mutex_unlock(&audio_mtx);
            return;
        }
    }
    if (eac_fd >= 0 && changed) {
        if (running)
            set_afereg(eac_fd, 0x10, (1 << 0) | (1 << 1), (1 << 0) | (1 << 1));
        else
            set_afereg(eac_fd, 0x10, 0, 1 << 1);
    }
    pthread_mutex_unlock(&audio_mtx);
}

ssize_t y1_audio_write_pcm(const void *pcm_stereo_s16, size_t bytes)
{
    if (!pcm_stereo_s16 || bytes == 0)
        return -1;

    pthread_mutex_lock(&audio_mtx);
    if (eac_fd >= 0 && (audio_needs_full_reinit || audio_needs_resync)) {
        if (audio_needs_full_reinit) {
            y1_log("[liby1-audio] Re-initializing codec before PCM write after mem suspend\n");
            audio_reinit_locked();
        } else {
            y1_log("[liby1-audio] Resyncing digital pipeline before PCM write after sleep\n");
            programmed_sampr = 0;
            audio_set_sample_rate_locked(current_sampr ? current_sampr : 44100);
        }
    }
    int fd = eac_fd;
    pthread_mutex_unlock(&audio_mtx);
    if (fd < 0)
        return -1;

    ssize_t written = 0;
    if (y1_a11y_audio_dsp_active() && bytes >= 4) {
        int16_t chunk[512]; /* 256 stereo frames = 1024 bytes */
        const uint8_t *src = (const uint8_t *)pcm_stereo_s16;
        size_t rem = bytes;
        while (rem >= 4) {
            size_t n = rem > sizeof(chunk) ? sizeof(chunk) : (rem & ~(size_t)3);
            memcpy(chunk, src, n);
            y1_a11y_process_pcm(chunk, n >> 2);
            ssize_t w = write(fd, chunk, n);
            if (w <= 0) { if (written == 0) written = w; break; }
            written += w;
            src += w;
            rem -= (size_t)w;
        }
    } else {
        written = write(fd, pcm_stereo_s16, bytes);
    }
    if (written > 0) {
        size_t unaligned = (size_t)written & 3;
        if (unaligned != 0) {
            static const uint8_t pad[4] = {0, 0, 0, 0};
            size_t pad_len = 4 - unaligned;
            (void)!write(fd, pad, pad_len);
        }
    }
    return written;
}

bool y1_audio_set_deep_idle(bool allow_cpu_powerdown)
{
    const char *cpu_powerdown = allow_cpu_powerdown ? "cpupdn 1\n" : "cpupdn 0\n";
    bool ok1 = y1_sysfs_write("/sys/power/dpidle_state", cpu_powerdown);
    bool ok2 = y1_sysfs_write("/sys/power/dpidle_state", "dpidle 1\n");
    return ok1 && ok2;
}

void y1_audio_wake_lock(bool hold)
{
    static pthread_mutex_t wl_mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&wl_mtx);
    if (wakelock_fd < 0)
        wakelock_fd = open("/sys/power/wake_lock", O_WRONLY | O_CLOEXEC);
    if (wakelock_fd < 0) {
        pthread_mutex_unlock(&wl_mtx);
        return;
    }

    if (hold) {
        (void)!write(wakelock_fd, "y1play\n", 7);
    } else {
        int ufd = open("/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
        if (ufd >= 0) {
            (void)!write(ufd, "y1play\n", 7);
            close(ufd);
        }
    }
    pthread_mutex_unlock(&wl_mtx);
}

static unsigned long rec_sample_rate = 48000;

static void pmic_configure_ul_locked(int fd, unsigned long sampr)
{
    uint32_t ul_newif = (sampr == 48000) ? 3U : 1U;
    uint32_t ul_rate_bit = (sampr == 48000) ? 0x0010U : 0x0000U;

    pmic_enable_audio_clocks_locked(fd);
    set_anareg(fd, 0x4028, 0x302fU | (ul_newif << 10), 0xffffU); /* AFE_PMIC_NEWIF_CFG2 */
    set_anareg(fd, 0x4002, ul_rate_bit, 0x0010U);                /* ABB_AFE_CON1 bit 4 (UL rate) */
    top_ctl_trigger(fd);
    set_anareg(fd, 0x4000, 0x0003U, 0x0003U);                    /* ABB_AFE_CON0: AFE_ON | UL_ON */
}

void y1_audio_enable_recording_path(enum y1_audio_rec_source source)
{
    if (eac_fd < 0)
        return;

    pmic_enable_audio_clocks_locked(eac_fd);

    if (source == Y1_REC_SOURCE_LINE_FM) {
        /* Digital FM I2S enters AFE directly via I00/I01; no analog mic preamp needed */
        return;
    }

    /* Exact MT6323 analog uplink power-up sequence (from stock AudioMachineDevice::AnalogOpen) */
    set_anareg(eac_fd, 0x0700, 0x7800U, 0x7f80U); /* AUDTOP_CON0: enable preamp/ADC analog blocks */
    set_anareg(eac_fd, 0x0704, 0x00f0U, 0x00ffU); /* AUDTOP_CON2: enable ADC modulators */
    set_anareg(eac_fd, 0x0702, 0x0200U, 0x0700U); /* AUDTOP_CON1: PREAMPR default gain (+18 dB) */
    set_anareg(eac_fd, 0x0700, 0x0020U, 0x0070U); /* AUDTOP_CON0: PREAMPL default gain (+18 dB) */
    set_anareg(eac_fd, 0x0710, 0x0008U, 0x0008U); /* AUDTOP_CON8: MICBIAS ON (bit 3) */
    set_anareg(eac_fd, 0x0700, 0x0180U, 0x0180U); /* AUDTOP_CON0: enable PREAMPL/R */
    set_anareg(eac_fd, 0x0704, 0x0003U, 0x0003U); /* AUDTOP_CON2: ADCL/ADCR ON */

    /* Select input mux (from stock AudioMachineDevice::AnalogSetMux) */
    set_anareg(eac_fd, 0x0706, 0x0000U, 0x0300U); /* AUDTOP_CON3: normal mic mux */
    if (source == Y1_REC_SOURCE_HEADPHONE_MIC) {
        /* Switch MT6323 ACCDET from PWM polling (0x0007) to clean continuous DC
         * MICBIAS1 (0x0070 = CMP_EN|VTH_EN|MBIAS_EN, PWM bits 0..2 cleared) so
         * Apple EarPods and other CTIA headsets get noise-free DC bias while MFB stays active. */
        set_anareg(eac_fd, 0x077e, 0x0070U, 0x0077U);
        /* Headphone TRRS Mic: MUX_IN_MIC2 (AIN1) */
        set_anareg(eac_fd, 0x0700, 0x0001U, 0x000fU); /* PREAMPL -> AIN1 */
        set_anareg(eac_fd, 0x0702, 0x0010U, 0x00f0U); /* PREAMPR -> AIN1 */
    } else {
        /* Built-in Main Mic: MUX_IN_MIC1 (AIN0) */
        set_anareg(eac_fd, 0x0700, 0x0000U, 0x000fU); /* PREAMPL -> AIN0 */
        set_anareg(eac_fd, 0x0702, 0x0000U, 0x00f0U); /* PREAMPR -> AIN0 */
    }

    pmic_configure_ul_locked(eac_fd, rec_sample_rate);
}

void y1_audio_disable_recording_path(void)
{
    if (eac_fd < 0)
        return;
    /* Only disable uplink ADC/Preamp/MICBIAS bits; preserve shared AUDTOP_CON0
     * (0x7800) & AUDTOP_CON2 (0x00f0) analog VREF/bias needed by the DL DAC
     * and headphone amplifier so playback audio is never disrupted. */
    set_anareg(eac_fd, 0x4000, 0x0000U, 0x0002U); /* ABB_AFE_CON0: UL_ON OFF */
    set_anareg(eac_fd, 0x0704, 0x0000U, 0x0003U); /* AUDTOP_CON2: ADCL/ADCR OFF */
    set_anareg(eac_fd, 0x0700, 0x0000U, 0x0180U); /* AUDTOP_CON0: PREAMPL/R OFF */
    set_anareg(eac_fd, 0x0710, 0x0000U, 0x0008U); /* AUDTOP_CON8: MICBIAS OFF */
    /* Restore low-power ACCDET PWM polling if a 4-pole headset is still inserted */
    if (y1_jack_has_mic())
        set_anareg(eac_fd, 0x077e, 0x0007U, 0x0077U);
    top_ctl_trigger(eac_fd);
}

void y1_audio_set_recording_pga_db(int gain_db)
{
    if (eac_fd < 0)
        return;
    /* Hardware-verified on MT6323 silicon: 0 = 0 dB .. 5 = +30 dB (6 dB/step; 6 saturates, 7 mutes).
     * PREAMPL gain is AUDTOP_CON0 bits [6:4] (0x0070); PREAMPR gain is AUDTOP_CON1 bits [10:8] (0x0700). */
    int step = gain_db / 6;
    if (step < 0) step = 0;
    if (step > 5) step = 5;
    uint32_t hw_code = (uint32_t)step;
    set_anareg(eac_fd, 0x0700, hw_code << 4, 0x0070U);
    set_anareg(eac_fd, 0x0702, hw_code << 8, 0x0700U);
}

static bool rec_active = false;
static int  rec_mem_type = -1;
static int  rec_fd = -1;
static int32_t rec_hpf_prev_x = 0;
static int32_t rec_hpf_prev_y = 0;
static int32_t rec_lpf_prev_y = 0;

static uint32_t calc_ul_src_mode(unsigned long sampr)
{
    /* Exact MT6572 AFE_ADDA_UL_SRC_CON0 bits [20:17] (L+R UL voice mode):
     * 8k -> 0x00000, 16k -> 0xa0000, 32k -> 0x140000, 48k -> 0x1e0000 */
    switch (sampr) {
        case 8000:  return 0x000000U;
        case 16000: return 0x0a0000U;
        case 32000: return 0x140000U;
        case 48000: return 0x1e0000U;
        default:    return 0x1e0000U;
    }
}

static uint32_t calc_irq_rate_code(unsigned long sampr)
{
    switch (sampr) {
        case 8000:  return 0;
        case 11025: return 1;
        case 12000: return 2;
        case 16000: return 4;
        case 22050: return 5;
        case 24000: return 6;
        case 32000: return 8;
        case 44100: return 9;
        case 48000: return 10;
        default:    return 10; /* 48 kHz */
    }
}

bool y1_audio_rec_start(enum y1_audio_rec_source source, unsigned long sample_rate)
{
    if (eac_fd < 0 && y1_audio_open(sample_rate) < 0)
        return false;

    if (rec_active)
        y1_audio_rec_stop();

    ensure_eac_node();
    rec_fd = open("/dev/eac", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (rec_fd < 0) {
        y1_logf("[liby1-audio] rec open(/dev/eac) failed: %s\n", strerror(errno));
        return false;
    }

    audio_clocks(1);
    set_afereg(eac_fd, 0x10, 1, 1); /* AFE_ON */
    rec_sample_rate = sample_rate;
    rec_hpf_prev_x = 0;
    rec_hpf_prev_y = 0;
    rec_lpf_prev_y = 0;

    if (source == Y1_REC_SOURCE_LINE_FM) {
        uint32_t awb_mode = calc_irq_rate_code(sample_rate);
        rec_mem_type = MEM_TYPE_AWB;
        ioctl(rec_fd, AUDDRV_ALLOCATE_AWB_BUF, 0x8000);
        set_afereg(eac_fd, 0x28, (1U << 16) | (1U << 22), (1U << 16) | (1U << 22)); /* AFE_CONN2: I00->O05, I01->O06 */
        set_afereg(eac_fd, 0x14, (awb_mode << 12), (0xfU << 12)); /* AFE_DAC_CON1: AWB_MODE */
        set_afereg(eac_fd, 0x10, 1U << 6, 1U << 6);   /* AFE_DAC_CON0: AWB_ON */
        y1_audio_enable_recording_path(source);
    } else {
        uint32_t ul_src_mode = calc_ul_src_mode(sample_rate);
        uint32_t newif_cfg1 = (sample_rate == 48000) ? 0x0c00U : 0x0400U;
        uint32_t vul_mode = calc_irq_rate_code(sample_rate);
        rec_mem_type = MEM_TYPE_VUL;
        ioctl(rec_fd, AUDDRV_ALLOCATE_VUL_BUF, 0x8000);

        /* Enable AFE Uplink ADC & route ADDA UL L/R -> VUL (I03->O09, I04->O10 via 0x02c) */
        set_afereg(eac_fd, 0x120, 0, 1);                     /* AFE_ADDA_TOP_CON0: internal ADC */
        set_afereg(eac_fd, 0x114, ul_src_mode | 1U, 0x1e0001U); /* AFE_ADDA_UL_SRC_CON0: rate + ON */
        set_afereg(eac_fd, 0x138, 0x03f87201U, ~0U);         /* AFE_ADDA_NEWIF_CFG0 */
        set_afereg(eac_fd, 0x13c, newif_cfg1, 0x0c00U);      /* AFE_ADDA_NEWIF_CFG1 (0xc00 for 48k) */
        set_afereg(eac_fd, 0x124, 1, 1);                     /* AFE_ADDA_UL_DL_CON0: ADDA_AFE_ON */
        set_afereg(eac_fd, 0x02c, (1U << 0) | (1U << 3), (1U << 0) | (1U << 3)); /* ADDA_UL L (I03)->O09, R (I04)->O10 */
        set_afereg(eac_fd, 0x14, (vul_mode << 16), (0xfU << 16)); /* AFE_DAC_CON1: VUL_MODE (0xA=48k) */
        set_afereg(eac_fd, 0x10, (1U << 3), (1U << 3));           /* AFE_DAC_CON0: VUL_ON */
        y1_audio_enable_recording_path(source);
    }

    /* Configure IRQ2 (0x3b0 counter, 0x3a0 enable + rate) so AudDrv_read wakes cleanly */
    uint32_t irq_rate = calc_irq_rate_code(sample_rate);
    set_afereg(eac_fd, 0x3b0, 1024, 0xffff);
    set_afereg(eac_fd, 0x3a0, (irq_rate << 8) | (1 << 1), (0xf << 8) | (1 << 1));

    if (ioctl(rec_fd, SET_MEMIF_FP, rec_mem_type) < 0) {
        y1_logf("[liby1-audio] rec SET_MEMIF_FP(%d) failed: %s\n", rec_mem_type, strerror(errno));
    }
    rec_active = true;
    y1_logf("[liby1-audio] Recording started (src=%d, mem=%d, rate=%lu, rec_fd=%d)\n",
            (int)source, rec_mem_type, sample_rate, rec_fd);
    return true;
}

ssize_t y1_audio_rec_read(void *pcm_stereo_s16, size_t bytes)
{
    if (!rec_active || rec_fd < 0 || !pcm_stereo_s16 || bytes == 0)
        return -1;
    struct pollfd pfd = { .fd = rec_fd, .events = POLLIN };
    int pr = poll(&pfd, 1, 50);
    if (pr <= 0)
        return -1;
    ssize_t n = read(rec_fd, pcm_stereo_s16, bytes);
    if (n > 0 && rec_mem_type == MEM_TYPE_VUL) {
        int16_t *s = (int16_t *)pcm_stereo_s16;
        size_t frames = (size_t)n / 4;
        /* 1st-order DC-blocking high-pass filter (~60 Hz @ 48 kHz) to strip DC offset
         * & wind rumble, followed by a gentle 1-pole low-pass (~9 kHz) to tame static/hiss. */
        int32_t px = rec_hpf_prev_x;
        int32_t py = rec_hpf_prev_y;
        int32_t lp = rec_lpf_prev_y;
        for (size_t i = 0; i < frames; i++) {
            int32_t x = s[i * 2];
            int32_t y = x - px + ((py * 32450) >> 15);
            px = x;
            py = y;
            lp = lp + (((y - lp) * 3) >> 2);
            int32_t out = lp;
            if (out > 32767) out = 32767;
            else if (out < -32768) out = -32768;
            s[i * 2]     = (int16_t)out;
            s[i * 2 + 1] = (int16_t)out;
        }
        rec_hpf_prev_x = px;
        rec_hpf_prev_y = py;
        rec_lpf_prev_y = lp;
    }
    return n;
}

void y1_audio_rec_stop(void)
{
    if (!rec_active)
        return;

    if (eac_fd >= 0) {
        set_afereg(eac_fd, 0x3a0, 0, 1 << 1); /* Disable IRQ2 */
        if (rec_mem_type == MEM_TYPE_AWB) {
            set_afereg(eac_fd, 0x10, 0, 1U << 6); /* AFE_DAC_CON0: AWB_ON off */
            set_afereg(eac_fd, 0x28, 0, (1U << 16) | (1U << 22));
        } else if (rec_mem_type == MEM_TYPE_VUL) {
            set_afereg(eac_fd, 0x10, 0, 1U << 3); /* AFE_DAC_CON0: VUL_ON off */
            set_afereg(eac_fd, 0x02c, 0, (1U << 0) | (1U << 3));
            set_afereg(eac_fd, 0x114, 0, 1);
        }
        /* Match audio_clocks(1) from y1_audio_rec_start() so Aud_AFE_Clk_cntr doesn't leak */
        audio_clocks(0);
    }
    if (rec_fd >= 0) {
        ioctl(rec_fd, FREE_MEMIF_FP, rec_mem_type);
        if (rec_mem_type == MEM_TYPE_AWB)
            ioctl(rec_fd, AUDDRV_FREE_AWB_BUF, 0);
        else if (rec_mem_type == MEM_TYPE_VUL)
            ioctl(rec_fd, AUDDRV_FREE_VUL_BUF, 0);
        close(rec_fd);
        rec_fd = -1;
    }
    y1_audio_disable_recording_path();
    rec_active = false;
    rec_mem_type = -1;
    y1_log("[liby1-audio] Recording stopped\n");
}

bool y1_audio_rec_is_active(void)
{
    return rec_active;
}

static bool fm_route_active = false;
static uint32_t fm_gain2_target = 0x00080000U;

static uint32_t fm_vol_cb_to_gain2(int vol_cb)
{
    /* Convert centibels (-740 = mute .. 0 = 0 dB) to MT6572 AFE_GAIN2_CON1 (0 .. 0x80000). */
    static const uint32_t neg_db_q19[20] = {
        524288, 467270, 416455, 371167, 330804, 294830, 262768, 234193, 208725, 186027,
        165797, 147767, 131698, 117376, 104612,  93236,  83097,  74060,  66006,  58829
    };
    if (vol_cb <= -740)
        return 0U;
    if (vol_cb >= 0)
        return 0x00080000U;
    int neg_db = (-vol_cb) / 10;
    if (neg_db > 74)
        return 0U;
    uint32_t g = neg_db_q19[neg_db % 20];
    for (int d = neg_db / 20; d > 0; d--)
        g /= 10;
    return g;
}

void y1_audio_set_fm_volume_cb(int vol_cb)
{
    pthread_mutex_lock(&audio_mtx);
    fm_gain2_target = fm_vol_cb_to_gain2(vol_cb);
    if (eac_fd >= 0 && fm_route_active) {
        set_afereg(eac_fd, 0x42c, fm_gain2_target, ~0U);
    }
    pthread_mutex_unlock(&audio_mtx);
}

void y1_audio_set_fm_route(bool enable)
{
    pthread_mutex_lock(&audio_mtx);
    if (!enable && eac_fd < 0) {
        fm_route_active = false;
        pthread_mutex_unlock(&audio_mtx);
        return;
    }
    if (eac_fd < 0 && audio_open_locked(44100) < 0) {
        pthread_mutex_unlock(&audio_mtx);
        return;
    }

    const uint32_t conn_mask = (1U << 16) | (1U << 8) | (1U << 23) | (1U << 10);

    if (enable) {
        if (!fm_route_active) {
            audio_clocks(1);
            fm_route_active = true;
        }
        ioctl(eac_fd, AUD_DRV_FM_I2S_ON, 0);

        unsigned long out_rate = (current_sampr == 48000) ? 48000 : 44100;
        uint32_t rate_code = (out_rate == 48000) ? 10U : 9U;
        if (programmed_sampr != out_rate)
            audio_set_sample_rate_locked(out_rate);

        /* Ensure PMIC audio clocks & DL DAC path are active */
        pmic_enable_audio_clocks_locked(eac_fd);
        set_anareg(eac_fd, 0x4000, 0x0001U, 0x0001U);
        set_anareg(eac_fd, 0x4014, 0x0001U, 0x0001U);
        top_ctl_trigger(eac_fd);

        /* Route FM 2nd I2S In -> HW Digital Gain 2 (O15/O16) -> DAC Out (I12/I13 -> O03/O04)
         * Use sample_per_step=1 for fast (<5 ms), click-free hardware FM volume control. */
        set_afereg(eac_fd, 0x24, 0, 1U << 16);
        set_afereg(eac_fd, 0x28, 0, 1U << 1);
        set_afereg(eac_fd, 0x438, conn_mask, conn_mask);
        set_afereg(eac_fd, 0x428, (1U << 8) | (rate_code << 4), 0xfff0U);
        set_afereg(eac_fd, 0x430, 0x0007c5e5U, ~0U); /* AFE_GAIN2_CON2 down step */
        set_afereg(eac_fd, 0x434, 0x00083bcdU, ~0U); /* AFE_GAIN2_CON3 up step */
        set_afereg(eac_fd, 0x42c, fm_gain2_target, ~0U);
        set_afereg(eac_fd, 0x43c, fm_gain2_target, ~0U);
        set_afereg(eac_fd, 0x428, 1, 1);             /* Enable HW Digital Gain 2 */

        /* Configure 2nd I2S In (MT6627 FM 32 kHz slave, I2S format) */
        set_afereg(eac_fd, 0x18, 0x8000000cU, ~1U);
        set_afereg(eac_fd, 0x4c4, 0, 0x100U);

        /* Configure & enable I2S ASRC (32 kHz FM slave -> 44.1/48 kHz AFE domain)
         * Exact values from stock AudioDigitalControl::SetI2SASRCConfig + SetI2SASRCEnable */
        set_afereg(eac_fd, 0x30, 0, 0x40000000U);                  /* AFE_CONN4 bit 30 = 0 (use ASRC) */
        set_afereg(eac_fd, 0x14, (rate_code << 8), (0xfU << 8));   /* AFE_DAC_CON1: I2S_MODE */
        set_afereg(eac_fd, 0x550, 0, 0x10000U);                    /* AFE_ASRC_CON13 bit 16 = 0 */
        if (out_rate == 44100) {
            set_afereg(eac_fd, 0x554, 0x00dc8000U, ~0U);           /* AFE_ASRC_CON14 */
            set_afereg(eac_fd, 0x558, 0x00a00000U, ~0U);           /* AFE_ASRC_CON15 */
            set_afereg(eac_fd, 0x560, 0x00001fbdU, ~0U);           /* AFE_ASRC_CON17 */
        } else {
            set_afereg(eac_fd, 0x554, 0x00600000U, ~0U);           /* AFE_ASRC_CON14 */
            set_afereg(eac_fd, 0x558, 0x00400000U, ~0U);           /* AFE_ASRC_CON15 */
            set_afereg(eac_fd, 0x560, 0x00000cb2U, ~0U);           /* AFE_ASRC_CON17 */
        }
        set_afereg(eac_fd, 0x55c, 0x00075987U, ~0U);               /* AFE_ASRC_CON16 */
        set_afereg(eac_fd, 0x56c, 0x00001b00U, ~0U);               /* AFE_ASRC_CON20 */

        /* Enable I2S DAC out, 2nd I2S In, I2S ASRC, and AFE master switch */
        set_afereg(eac_fd, 0x108, 1, 1);
        set_afereg(eac_fd, 0x34, 1, 1);
        set_afereg(eac_fd, 0x124, 1, 1);
        set_afereg(eac_fd, 0x4c4, 0, 0x10U);
        set_afereg(eac_fd, 0x18, 1, 1);
        set_afereg(eac_fd, 0x500, 0x41U, 0x41U);                   /* AFE_ASRC_CON0: ASM_ON | I2S_ASRC_ON */
        set_afereg(eac_fd, 0x10, 1, 1);
        y1_logf("[liby1-audio] FM I2S + ASRC + GAIN2 audio route enabled (%lu Hz, gain=0x%x)\n",
                out_rate, fm_gain2_target);
    } else {
        set_afereg(eac_fd, 0x500, 0, 0x41U);
        set_afereg(eac_fd, 0x30, 0x40000000U, 0x40000000U);
        set_afereg(eac_fd, 0x24, 0, 1U << 16);
        set_afereg(eac_fd, 0x28, 0, 1U << 1);
        set_afereg(eac_fd, 0x438, 0, conn_mask);
        set_afereg(eac_fd, 0x428, 0, 1);
        set_afereg(eac_fd, 0x18, 0, 1);
        ioctl(eac_fd, AUD_DRV_FM_I2S_OFF, 0);
        if (fm_route_active) {
            fm_route_active = false;
            audio_clocks(0);
        }
        y1_log("[liby1-audio] FM I2S audio route disabled\n");
    }
    pthread_mutex_unlock(&audio_mtx);
}

static bool transparency_active = false;
static bool transparency_restore_pending = false;
static int  transparency_level_pct = 50;

static void transparency_apply_gain_locked(int level_pct)
{
    if (level_pct < 0) level_pct = 0;
    if (level_pct > 100) level_pct = 100;
    transparency_level_pct = level_pct;
    if (eac_fd < 0)
        return;
    if (level_pct == 0) {
        /* 0% mutes the hardware hear-through interconnect cleanly */
        set_afereg(eac_fd, 0x024, 0, (1U << 19));
        set_afereg(eac_fd, 0x028, 0, (1U << 3));
        return;
    }
    if (transparency_active) {
        set_afereg(eac_fd, 0x024, (1U << 19), (1U << 19));
        set_afereg(eac_fd, 0x028, (1U << 3),  (1U << 3));
    }
    /* Map 1..100% -> MT6323 Mic PGA code 1..5 (+6..+30 dB, verified on live MT6323 silicon:
     * 0 = 0 dB, 5 = +30 dB max clean gain). */
    int step = 1 + ((level_pct * 4 + 50) / 100);
    if (step < 1) step = 1;
    if (step > 5) step = 5;
    uint32_t hw_code = (uint32_t)step;
    set_anareg(eac_fd, 0x0700, hw_code << 4, 0x0070U); /* PREAMPL gain bits [6:4] */
    set_anareg(eac_fd, 0x0702, hw_code << 8, 0x0700U); /* PREAMPR gain bits [10:8] */
}

bool y1_audio_set_transparency(bool enable, int level_pct)
{
    if (enable) {
        /* Require headphones to be fully plugged in for at least 1 second to prevent
         * loud jack-insertion pops/static when inserted halfway.
         * Checked before locking audio_mtx because y1_jack_is_settled() may update ACCDET. */
        if (!y1_jack_is_settled(1000)) {
            y1_log("[liby1-audio] Transparency blocked: headphones not settled for 1s\n");
            return false;
        }
    }

    pthread_mutex_lock(&audio_mtx);
    if (level_pct < 0) level_pct = 0;
    if (level_pct > 100) level_pct = 100;
    transparency_level_pct = level_pct;

    if (enable) {
        transparency_restore_pending = false;
        /* Transparency Mode only supports wired earphones (not Bluetooth TX). */
        if ((y1_bt_is_connected() && !y1_bt_is_receiver_mode()) ||
            y1_bt_a2dp_is_streaming()) {
            y1_log("[liby1-audio] Transparency blocked: Bluetooth connected\n");
            pthread_mutex_unlock(&audio_mtx);
            return false;
        }
        if (eac_fd < 0 && audio_open_locked(48000) < 0) {
            pthread_mutex_unlock(&audio_mtx);
            return false;
        }
        if (!transparency_active) {
            audio_clocks(1);
            rec_sample_rate = 48000;
            /* Ensure AFE DL DAC pipeline & PMIC DL are clocked and enabled even when music is paused */
            if (programmed_sampr != 48000)
                audio_set_sample_rate_locked(48000);
            set_anareg(eac_fd, 0x4000, 0x0001U, 0x0001U);
            set_anareg(eac_fd, 0x4014, 0x0001U, 0x0001U);
            set_afereg(eac_fd, 0x108, 1, 1);             /* AFE_ADDA_DL_SRC2_CON0 ON */
            set_afereg(eac_fd, 0x34, 1, 1);              /* AFE_I2S_CON1 ON */
            /* Enable AFE Uplink ADC (48 kHz) and route mono TRRS mic (I03)
             * directly to both Left & Right headphone DAC outputs (O03 & O04)
             * in hardware for sub-millisecond latency. */
            set_afereg(eac_fd, 0x120, 0, 1);                /* AFE_ADDA_TOP_CON0: internal ADC */
            set_afereg(eac_fd, 0x114, 0x1e0001U, 0x1e0001U);/* UL_SRC 48k (0x1e0000) + ON */
            set_afereg(eac_fd, 0x138, 0x03f87201U, ~0U);    /* AFE_ADDA_NEWIF_CFG0 */
            set_afereg(eac_fd, 0x13c, 0x0c00U, 0x0c00U);    /* AFE_ADDA_NEWIF_CFG1 (0xc00 for 48k) */
            set_afereg(eac_fd, 0x124, 1, 1);                /* ADDA_AFE_ON */
            set_afereg(eac_fd, 0x10, 1, 1);                 /* AFE_ON */
            set_afereg(eac_fd, 0x024, (1U << 19), (1U << 19)); /* AFE_CONN1: I03 -> O03 (L) */
            set_afereg(eac_fd, 0x028, (1U << 3),  (1U << 3));  /* AFE_CONN2: I03 -> O04 (R) */
            y1_audio_enable_recording_path(y1_jack_has_mic()
                                           ? Y1_REC_SOURCE_HEADPHONE_MIC
                                           : Y1_REC_SOURCE_INTERNAL_MIC);
            transparency_active = true;
            y1_logf("[liby1-audio] Transparency Mode enabled (level=%d%%)\n", level_pct);
        }
        transparency_apply_gain_locked(level_pct);
        pthread_mutex_unlock(&audio_mtx);
        return true;
    }

    if (transparency_active && eac_fd >= 0) {
        set_afereg(eac_fd, 0x024, 0, (1U << 19)); /* Disconnect I03 -> O03 */
        set_afereg(eac_fd, 0x028, 0, (1U << 3));  /* Disconnect I03 -> O04 */
        if (!rec_active) {
            set_afereg(eac_fd, 0x114, 0, 1);      /* UL_SRC_ON off */
            y1_audio_disable_recording_path();
        }
        audio_clocks(0);
        y1_log("[liby1-audio] Transparency Mode disabled\n");
    }
    transparency_active = false;
    transparency_restore_pending = false;
    pthread_mutex_unlock(&audio_mtx);
    return true;
}

void y1_audio_on_jack_unplug(void)
{
    pthread_mutex_lock(&audio_mtx);
    if (transparency_active) {
        if (eac_fd >= 0) {
            set_afereg(eac_fd, 0x024, 0, (1U << 19)); /* Disconnect I03 -> O03 */
            set_afereg(eac_fd, 0x028, 0, (1U << 3));  /* Disconnect I03 -> O04 */
            if (!rec_active) {
                set_afereg(eac_fd, 0x114, 0, 1);      /* UL_SRC_ON off */
                y1_audio_disable_recording_path();
            }
            audio_clocks(0);
        }
        transparency_active = false;
        transparency_restore_pending = true;
        y1_log("[liby1-audio] Transparency Mode paused on headphone unplug (will restore after 1s settle)\n");
    }
    pthread_mutex_unlock(&audio_mtx);
}

void y1_audio_on_jack_settled(void)
{
    if (!transparency_restore_pending || transparency_active)
        return;
    transparency_restore_pending = false;
    int vol = transparency_level_pct;
    if (y1_audio_set_transparency(true, vol)) {
        y1_logf("[liby1-audio] Transparency Mode restored after headphone settle (level=%d%%)\n", vol);
    }
}

bool y1_audio_get_transparency(void)
{
    return transparency_active;
}

void y1_audio_set_transparency_volume(int level_pct)
{
    pthread_mutex_lock(&audio_mtx);
    transparency_apply_gain_locked(level_pct);
    pthread_mutex_unlock(&audio_mtx);
}

/* ============================================================================
 * UI Sound Effects (Keyclick / Wrap / End / Alert)
 * ============================================================================ */
#include "y1_sfx_data.h"

static pthread_mutex_t sfx_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  sfx_cond = PTHREAD_COND_INITIALIZER;
static bool sfx_cfg_loaded = false;
static bool sfx_enabled = false;
static int  sfx_volume_pct = 70;
static bool sfx_thread_started = false;
static int  sfx_pending_id = -1;

static void sfx_load_config_locked(void)
{
    sfx_cfg_loaded = true;
    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        size_t vl = strlen(v);
        while (vl > 0 && (v[vl - 1] == '\n' || v[vl - 1] == '\r'))
            v[--vl] = '\0';
        if (strcmp(k, "keyclick_enabled") == 0) {
            sfx_enabled = (atoi(v) != 0);
        } else if (strcmp(k, "keyclick_volume") == 0) {
            int vol = atoi(v);
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            sfx_volume_pct = vol;
        }
    }
    fclose(f);
}

static bool sfx_owns_audio = false;

static void sfx_play_pcm_sync(enum y1_sfx_id id, int vol_pct)
{
    const uint8_t *src = NULL;
    size_t src_len = 0;

    switch (id) {
    case Y1_SFX_CLICK:
        src = y1_sfx_click_pcm;
        src_len = sizeof(y1_sfx_click_pcm);
        break;
    case Y1_SFX_WRAP:
        src = y1_sfx_wrap_pcm;
        src_len = sizeof(y1_sfx_wrap_pcm);
        break;
    case Y1_SFX_END:
        src = y1_sfx_end_pcm;
        src_len = sizeof(y1_sfx_end_pcm);
        break;
    case Y1_SFX_ALERT:
        src = y1_sfx_alert_pcm;
        src_len = sizeof(y1_sfx_alert_pcm);
        break;
    default:
        return;
    }

    if (!src || src_len < 4 || vol_pct <= 0)
        return;

    /* Do not interrupt active music DMA playback or BT A2DP streaming */
    if (dma_is_running || y1_bt_a2dp_is_streaming())
        return;

    /* Scale S16LE samples by vol_pct (0..100) */
    int16_t *buf = (int16_t *)malloc(src_len);
    if (!buf)
        return;
    const int16_t *in = (const int16_t *)src;
    size_t samples = src_len / 2;
    for (size_t i = 0; i < samples; i++) {
        int32_t s = ((int32_t)in[i] * vol_pct) / 100;
        if (s > 32767) s = 32767;
        else if (s < -32768) s = -32768;
        buf[i] = (int16_t)s;
    }

    bool opened_here = false;
    if (eac_fd < 0) {
        if (y1_audio_open(48000) < 0) {
            free(buf);
            return;
        }
        opened_here = true;
    } else if (programmed_sampr != 48000) {
        y1_audio_set_sample_rate(48000);
    }

    size_t off = 0;
    while (off < src_len) {
        size_t chunk = src_len - off;
        if (chunk > 4096) chunk = 4096;
        ssize_t w = y1_audio_write_pcm((const uint8_t *)buf + off, chunk);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    /* Keep audio open for 30s (closed by sfx_worker_thread on idle) for instant keyclicks */
    if (opened_here)
        sfx_owns_audio = true;

    free(buf);
}

static void *sfx_worker_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&sfx_mtx);
        while (sfx_pending_id < 0) {
            if (sfx_owns_audio) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += 30;
                int rc = pthread_cond_timedwait(&sfx_cond, &sfx_mtx, &ts);
                if (rc == ETIMEDOUT && sfx_pending_id < 0) {
                    sfx_owns_audio = false;
                    pthread_mutex_unlock(&sfx_mtx);
                    y1_audio_close();
                    pthread_mutex_lock(&sfx_mtx);
                }
            } else {
                pthread_cond_wait(&sfx_cond, &sfx_mtx);
            }
        }
        int id = sfx_pending_id;
        int vol = sfx_volume_pct;
        bool en = sfx_enabled;
        sfx_pending_id = -1;
        pthread_mutex_unlock(&sfx_mtx);

        if (en && vol > 0)
            sfx_play_pcm_sync((enum y1_sfx_id)id, vol);
    }
    return NULL;
}

void y1_sfx_set_config(bool enabled, int volume_pct)
{
    if (volume_pct < 0) volume_pct = 0;
    if (volume_pct > 100) volume_pct = 100;
    pthread_mutex_lock(&sfx_mtx);
    sfx_cfg_loaded = true;
    sfx_enabled = enabled;
    sfx_volume_pct = volume_pct;
    pthread_mutex_unlock(&sfx_mtx);
}

void y1_sfx_get_config(bool *enabled_out, int *volume_pct_out)
{
    pthread_mutex_lock(&sfx_mtx);
    if (!sfx_cfg_loaded)
        sfx_load_config_locked();
    if (enabled_out) *enabled_out = sfx_enabled;
    if (volume_pct_out) *volume_pct_out = sfx_volume_pct;
    pthread_mutex_unlock(&sfx_mtx);
}

void y1_sfx_reload_config(void)
{
    pthread_mutex_lock(&sfx_mtx);
    sfx_load_config_locked();
    pthread_mutex_unlock(&sfx_mtx);
}

void y1_sfx_release_audio(void)
{
    bool close_now = false;
    pthread_mutex_lock(&sfx_mtx);
    sfx_pending_id = -1;
    if (sfx_owns_audio) {
        sfx_owns_audio = false;
        close_now = true;
        pthread_cond_signal(&sfx_cond);
    }
    pthread_mutex_unlock(&sfx_mtx);
    if (close_now && !y1_fm_is_powered() && !y1_audio_get_transparency() && !y1_audio_rec_is_active()) {
        y1_audio_set_dma_running(false);
        y1_audio_close();
    }
}

void y1_sfx_play(enum y1_sfx_id id)
{
    if (y1_display_is_early_suspended())
        return;
    pthread_mutex_lock(&sfx_mtx);
    if (!sfx_cfg_loaded)
        sfx_load_config_locked();
    if (!sfx_enabled || sfx_volume_pct <= 0) {
        pthread_mutex_unlock(&sfx_mtx);
        return;
    }
    if (!sfx_thread_started) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, sfx_worker_thread, NULL) == 0) {
            pthread_detach(tid);
            sfx_thread_started = true;
        }
    }
    sfx_pending_id = (int)id;
    pthread_cond_signal(&sfx_cond);
    pthread_mutex_unlock(&sfx_mtx);
}

