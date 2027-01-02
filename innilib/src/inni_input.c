/***************************************************************************
 * liby1 - Click-Wheel, Buttons, Touch Scan & Headphone Jack Input (MT6572)
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "innilib.h"
#include "inni_backend.h"

#ifndef KEY_HEADSETHOOK
#define KEY_HEADSETHOOK 226
#endif
#ifndef KEY_SEND
#define KEY_SEND        231
#endif
#ifndef KEY_HANGUEL
#define KEY_HANGUEL     122
#endif
#ifndef KEY_STOPCD
#define KEY_STOPCD      166
#endif

#define INNI_MAX_EVENT_DEVS 16

static int  g_event_fds[INNI_MAX_EVENT_DEVS];
static bool g_event_is_accdet[INNI_MAX_EVENT_DEVS];
static bool g_input_inited = false;
static int  g_h2w_fd = -1;
static int  g_h2w_raw_state = -1;
static int  g_tpd_state = -1;

/* =========================================================================
 * 8-Pad Capacitive Wheel Tracker (/proc/y1_wheel_pads)
 * ========================================================================= */
#define INNI_WHEEL_PADS_PROC "/proc/y1_wheel_pads"

static int      g_pads_checked = 0;
static bool     g_pads_avail = false;
static bool     g_pads_enabled = false;
static int      g_pads_fd = -1;
static int      g_pads_raw_angle4096 = -1;
static int      g_pads_smooth_fp = 0;
static int      g_pads_accum_fp = 0;
static int      g_pads_deadband_rem = 256;
static int      g_pads_pending_steps = 0;
static uint64_t g_pads_last_touch_ms = 0;
static uint64_t g_pads_last_step_ms = 0;
static uint64_t g_pads_last_emit_ms = 0;
static int      g_pads_last_dir = 0;
static int      g_pads_fast_streak = 0;
static int      g_pads_coast_vel_fp = 0; /* Q8 steps per 25ms tick */
static int      g_pads_coast_accum_fp = 0;
static uint64_t g_pads_coast_last_ms = 0;
static uint64_t g_pads_last_poll_ms = 0;
static int      g_pads_last_mask = 0;
static int      g_pads_flick_streak = 0;
static bool     g_pads_coasting = false;
static int      g_pads_raw_vel_u256_s = 0; /* Smoothed raw physical angular speed (256 = 1 rev/sec) */
static int      g_pads_raw_vel_streak = 0; /* Consecutive raw transitions in same direction */
static int      g_pads_fast_travel4096 = 0;/* Cumulative fast angular travel (4096 = 1 rev) */
static int      g_pads_last_mult = 1;      /* Active accel multiplier from last poll */
static uint32_t g_pads_touch_gen = 0;      /* Incremented on each new finger touch-down */
static uint32_t g_suppressed_btn_mask = 0; /* Wheel buttons whose press was blocked by touch_for_btn */

static pthread_mutex_t g_pads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pads_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_pads_thread;
static bool            g_pads_thread_running = false;
static bool            g_pads_thread_stop = false;
static int             g_pads_cur_mask = 0;

static void pads_sampler_ensure_started(void);
static void pads_sampler_stop(void);

static struct inni_wheel_config g_wheel_cfg = {
    .smooth_enabled = 0,
    .touch_for_btn  = 0,
    .speed          = 3,
    .accel          = 2,
    .inertia        = 1
};
static bool g_wheel_cfg_loaded = false;

static uint64_t wheel_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int clamp_int_range(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void inni_wheel_reload_config(void)
{
    g_pads_checked = 0;
    g_wheel_cfg.smooth_enabled = 0;
    g_wheel_cfg.touch_for_btn  = 0;
    g_wheel_cfg.speed          = 3;
    g_wheel_cfg.accel          = 2;
    g_wheel_cfg.inertia        = 1;

    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (!f)
        f = fopen("/.system/configapp/settings.conf", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char key[64];
            int val = 0;
            if (sscanf(line, "%63[^=]=%d", key, &val) == 2) {
                if (strcmp(key, "smooth_wheel") == 0)
                    g_wheel_cfg.smooth_enabled = val ? 1 : 0;
                else if (strcmp(key, "wheel_touch_btn") == 0)
                    g_wheel_cfg.touch_for_btn = val ? 1 : 0;
                else if (strcmp(key, "wheel_speed") == 0)
                    g_wheel_cfg.speed = clamp_int_range(val, 1, 5);
                else if (strcmp(key, "wheel_accel") == 0)
                    g_wheel_cfg.accel = clamp_int_range(val, 0, 3);
                else if (strcmp(key, "wheel_inertia") == 0)
                    g_wheel_cfg.inertia = clamp_int_range(val, 0, 3);
            }
        }
        fclose(f);
    }
    if (access("/mnt/sdcard/.system/enable_smooth_wheel", F_OK) == 0)
        g_wheel_cfg.smooth_enabled = 1;
    g_wheel_cfg_loaded = true;
}

void inni_wheel_get_config(struct inni_wheel_config *out)
{
    if (!g_wheel_cfg_loaded)
        inni_wheel_reload_config();
    if (out)
        *out = g_wheel_cfg;
}

static int wheel_num_pads(void)
{
    int n = inni_backend_get()->wheel_num_pads;
    return (n == 12) ? 12 : 8;
}

static const char *wheel_pads_proc_path(void)
{
    const char *p = inni_backend_get()->wheel_pads_proc;
    return p ? p : INNI_WHEEL_PADS_PROC;
}

static int wheel_btn_zone_mask(uint32_t btn)
{
    const struct inni_hal_backend *b = inni_backend_get();
    switch (btn) {
    case INNI_BTN_MENU:  return b->wheel_zone_menu;
    case INNI_BTN_RIGHT: return b->wheel_zone_right;
    case INNI_BTN_PLAY:  return b->wheel_zone_play;
    case INNI_BTN_LEFT:  return b->wheel_zone_left;
    default:             return 0;
    }
}

bool inni_wheel_button_allowed(uint32_t btn)
{
    /* Center button has no capacitive touch sensor — never block it. */
    if (btn == INNI_BTN_SELECT)
        return true;

    if (!g_wheel_cfg_loaded)
        inni_wheel_reload_config();
    if (!g_pads_enabled || !g_wheel_cfg.touch_for_btn || g_tpd_state == 0)
        return true;

    int zone = wheel_btn_zone_mask(btn);
    if (zone == 0)
        return true;

    int mask = inni_wheel_pads_read_mask();
    if (mask < 0)
        return true;
    uint64_t now = wheel_now_ms();
    if (mask > 0) {
        g_pads_last_mask = mask;
        g_pads_last_touch_ms = now;
        return (mask & zone) != 0;
    }
    if ((now - g_pads_last_touch_ms) <= 70ULL && (g_pads_last_mask & zone) != 0)
        return true;
    return false;
}

bool inni_wheel_pads_available(void)
{
    if (!g_pads_checked || !g_pads_avail) {
        g_pads_checked = 1;
        g_pads_avail = (access(wheel_pads_proc_path(), R_OK | W_OK) == 0);
    }
    return g_pads_avail;
}

bool inni_wheel_pads_is_enabled(void)
{
    return g_pads_enabled && g_tpd_state != 0;
}

void inni_wheel_pads_set_enabled(bool enable)
{
    if (!g_wheel_cfg_loaded)
        inni_wheel_reload_config();

    pthread_mutex_lock(&g_pads_lock);
    g_pads_raw_angle4096 = -1;
    g_pads_smooth_fp = 0;
    g_pads_accum_fp = 0;
    g_pads_deadband_rem = 256;
    g_pads_pending_steps = 0;
    g_pads_fast_streak = 0;
    g_pads_coast_vel_fp = 0;
    g_pads_coast_accum_fp = 0;
    g_pads_last_mask = 0;
    g_pads_cur_mask = 0;
    g_pads_last_touch_ms = 0;
    g_pads_last_emit_ms = 0;
    g_pads_flick_streak = 0;
    g_pads_coasting = false;
    g_pads_raw_vel_u256_s = 0;
    g_pads_raw_vel_streak = 0;
    g_pads_fast_travel4096 = 0;
    g_pads_last_mult = 1;
    g_suppressed_btn_mask = 0;

    if (!inni_wheel_pads_available()) {
        g_pads_enabled = false;
        if (g_pads_fd >= 0) {
            close(g_pads_fd);
            g_pads_fd = -1;
        }
        pthread_cond_broadcast(&g_pads_cond);
        pthread_mutex_unlock(&g_pads_lock);
        return;
    }

    if (!enable) {
        g_pads_enabled = false;
        if (g_pads_fd >= 0) {
            close(g_pads_fd);
            g_pads_fd = -1;
        }
        pthread_cond_broadcast(&g_pads_cond);
    }
    pthread_mutex_unlock(&g_pads_lock);

    /* The kernel write can transiently fail (-EIO) if the touch I2C bus is busy.
     * A failed "off" write would leave the MCU in raw-pad mode (reg5 = 2), which
     * keeps it awake and blocks SPM deep idle / mem suspend, so retry it. */
    bool wrote = false;
    for (int attempt = 0; attempt < 4 && !wrote; attempt++) {
        int fd = open(wheel_pads_proc_path(), O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t w = write(fd, enable ? "1\n" : "0\n", 2);
            close(fd);
            wrote = (w > 0);
        }
        if (!wrote)
            usleep(4000);
    }
    pthread_mutex_lock(&g_pads_lock);
    if (wrote && enable)
        g_pads_enabled = true;
    if (!wrote && !enable)
        inni_log("[liby1-input] WARNING: failed to power down wheel pads before suspend\n");
    pthread_cond_broadcast(&g_pads_cond);
    pthread_mutex_unlock(&g_pads_lock);
    if (enable && wrote)
        pads_sampler_ensure_started();
}

static int pads_read_fd(int *pfd)
{
    if (*pfd < 0)
        *pfd = open(wheel_pads_proc_path(), O_RDONLY | O_CLOEXEC);
    if (*pfd < 0)
        return -1;

    char buf[64];
    lseek(*pfd, 0, SEEK_SET);
    ssize_t n = read(*pfd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        close(*pfd);
        *pfd = -1;
        return -1;
    }
    buf[n] = '\0';
    unsigned int val = 0;
    if (sscanf(buf, "0x%x", &val) == 1) {
        unsigned int pad_mask = (wheel_num_pads() == 12) ? 0x0fffU : 0x00ffU;
        return (int)(val & pad_mask);
    }
    return -1;
}

static bool g_pads_cur_touched = false;

int inni_wheel_pads_read_mask(void)
{
    pthread_mutex_lock(&g_pads_lock);
    if (!g_pads_enabled) {
        pthread_mutex_unlock(&g_pads_lock);
        return -1;
    }
    if (g_pads_thread_running && g_tpd_state != 0) {
        int m = g_pads_cur_mask;
        pthread_mutex_unlock(&g_pads_lock);
        return m;
    }
    int m = pads_read_fd(&g_pads_fd);
    if (m >= 0) {
        g_pads_cur_mask = m;
        g_pads_cur_touched = (m > 0);
    }
    pthread_mutex_unlock(&g_pads_lock);
    return m;
}

bool inni_wheel_pads_is_touched(void)
{
    return g_pads_cur_touched;
}

static int pads_mask_to_angle256(int mask);

/* Compute angle (0..4095) from the 16-position (Y1) / 24-position (Y2) pad bitmask.
 * Matches the proven y1-3.4.5 smooth clickwheel behavior without analog centroid jitter. */
static int pads_sample_to_angle4096(int mask, const uint8_t analog[8], bool has_analog,
                                    bool *out_used_analog)
{
    (void)analog;
    (void)has_analog;
    if (out_used_analog) *out_used_analog = false;
    int base256 = pads_mask_to_angle256(mask);
    if (base256 < 0)
        return -1;
    return base256 << 4;
}

/* Find the circular center (0..255 on a 256-unit ring) of a single contiguous arc
 * of touched pads on the 8-pad (Y1) or 12-pad (Y2) capacitive ring.
 * Returns -1 if untouched or multi-touch. */
static int pads_mask_to_angle256(int mask)
{
    int npads = wheel_num_pads();
    int full_mask = (1 << npads) - 1;
    int max_arc = (npads == 12) ? 7 : 5;
    mask &= full_mask;
    if (mask == 0)
        return -1;

    int best_start = -1;
    int best_len = 0;
    int cur_start = -1;
    int cur_len = 0;
    int arcs = 0;

    for (int i = 0; i < npads; i++) {
        if (mask & (1 << i)) {
            if (cur_len == 0) {
                cur_start = i;
                arcs++;
            }
            cur_len++;
        } else if (cur_len > 0) {
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
            cur_len = 0;
        }
    }
    if (cur_len > 0) {
        if (cur_len > best_len) {
            best_start = cur_start;
            best_len = cur_len;
        }
    }

    /* Merge wrap-around arc across bit (npads - 1) -> bit 0 */
    if ((mask & 1) && (mask & (1 << (npads - 1))) && arcs >= 2) {
        int tail = 0;
        while (tail < npads && (mask & (1 << (npads - 1 - tail)))) tail++;
        int head = 0;
        while (head < npads && (mask & (1 << head))) head++;
        if (arcs == 2) {
            best_start = (npads - tail) % npads;
            best_len = tail + head;
            arcs = 1;
        }
    }

    if (arcs != 1 || best_len < 1 || best_len > max_arc)
        return -1;

    /* Half-pad center in [0, 2*npads) mapped to [0, 256) */
    int half_pos = best_start * 2 + (best_len - 1);
    return ((half_pos * 128) / npads) & 255;
}

static int pads_process_mask_locked(int mask, uint64_t now)
{
    static const int speed_table[5] = { 8, 12, 16, 24, 32 };
    int sys_steps_per_rev = speed_table[clamp_int_range(g_wheel_cfg.speed, 1, 5) - 1];

    if (mask >= 0) {
        g_pads_cur_mask = mask;
        g_pads_cur_touched = (mask > 0);
    }
    if (mask > 0) {
        g_pads_last_mask = mask;
        g_pads_last_touch_ms = now;
        if (g_pads_coasting) {
            g_pads_coast_vel_fp = 0;
            g_pads_coast_accum_fp = 0;
            g_pads_coasting = false;
        }
    }
    bool used_analog = false;
    int raw4096 = (mask >= 0) ? pads_sample_to_angle4096(mask, NULL, false, &used_analog) : -1;

    if (raw4096 < 0) {
        /* Tolerate brief (<50ms) 0x0000 dropouts between pads (measured 20-40ms
         * at pad 7 -> pad 0 during fast spins) without wiping velocity/angle. */
        if (g_pads_raw_angle4096 >= 0 && (now - g_pads_last_touch_ms) >= 50ULL) {
            if (!g_pads_coasting) {
                g_pads_pending_steps = 0;
                g_pads_accum_fp = 0;
            }
            g_pads_raw_angle4096 = -1;
            g_pads_smooth_fp = 0;
            g_pads_deadband_rem = 140;
            g_pads_last_dir = 0;
            g_pads_fast_streak = 0;
            g_pads_flick_streak = 0;
            g_pads_raw_vel_u256_s = 0;
            g_pads_raw_vel_streak = 0;
            g_pads_fast_travel4096 = 0;
            g_pads_last_mult = 1;
        }
        /* Emit decaying inertia steps only after a confirmed finger lift (mask == 0) */
        if (mask == 0 && g_wheel_cfg.inertia > 0 && g_pads_coast_vel_fp != 0) {
            if (!g_pads_coasting) {
                if ((now - g_pads_last_touch_ms) >= 50ULL) {
                    if ((now - g_pads_last_step_ms) > 120ULL) {
                        g_pads_coast_vel_fp = 0;
                        g_pads_coast_accum_fp = 0;
                    } else {
                        g_pads_coasting = true;
                        g_pads_coast_last_ms = now;
                    }
                }
            }
            if (g_pads_coasting && (now - g_pads_coast_last_ms) >= 25ULL) {
                g_pads_coast_last_ms = now;
                g_pads_coast_accum_fp += g_pads_coast_vel_fp;
                int csteps = g_pads_coast_accum_fp / 256;
                g_pads_coast_accum_fp -= csteps * 256;

                static const int decay_q8[4] = { 0, 154, 194, 222 };
                g_pads_coast_vel_fp = (g_pads_coast_vel_fp * decay_q8[clamp_int_range(g_wheel_cfg.inertia, 0, 3)]) >> 8;
                if (g_pads_coast_vel_fp > -40 && g_pads_coast_vel_fp < 40) {
                    g_pads_coast_vel_fp = 0;
                    g_pads_coast_accum_fp = 0;
                    g_pads_coasting = false;
                }
                if (csteps != 0)
                    return csteps;
            }
        }
        return 0;
    }

    g_pads_last_touch_ms = now;
    if (g_pads_raw_angle4096 < 0) {
        if (++g_pads_touch_gen == 0)
            g_pads_touch_gen = 1;
        g_pads_raw_angle4096 = raw4096;
        g_pads_smooth_fp = raw4096;
        g_pads_accum_fp = 0;
        g_pads_pending_steps = 0;
        g_pads_deadband_rem = 140; /* ~12 deg crisp iPod Classic initial deadband */
        g_pads_flick_streak = 0;
        g_pads_fast_travel4096 = 0;
        g_pads_coast_vel_fp = 0;
        g_pads_coast_accum_fp = 0;
        g_pads_coasting = false;
        return 0;
    }

    /* Shortest signed modular difference on 4096-unit ring (-2048..+2047) */
    int raw_delta = ((raw4096 - g_pads_raw_angle4096 + 6144) & 4095) - 2048;
    if (raw_delta > 1536 || raw_delta < -1536) {
        /* Reject only true opposite-side jumps (> 135 deg in one poll) */
        g_pads_raw_angle4096 = raw4096;
        g_pads_smooth_fp = raw4096;
        g_pads_accum_fp = 0;
        g_pads_pending_steps = 0;
        return 0;
    }
    int abs_d = (raw_delta > 0) ? raw_delta : -raw_delta;
    int cand_dir = (raw_delta > 0) ? 1 : ((raw_delta < 0) ? -1 : 0);
    bool is_reversing = (g_pads_last_dir != 0 && cand_dir != 0 && cand_dir != g_pads_last_dir);
    /* Pad-edge flicker between 1 pad and 2 pads is 256 ring units (1 half-pad = 22.5 deg).
     * Require > 1 half-pad (320 units) ONLY when reversing direction so a held finger on
     * a pad edge never bounces up/down, while every forward/same-direction half-pad
     * registers cleanly (full 16 positions per rotation at any speed). */
    int jitter_thresh = is_reversing ? 320 : 16;
    if (abs_d < jitter_thresh) {
        raw_delta = 0;
    } else {
        g_pads_raw_angle4096 = raw4096;
        /* Consume the 1-half-pad (256-unit) reversal hysteresis deadband so reversing
         * direction moves cleanly by 1 step (e.g. Item 4 -> Item 3) instead of
         * jumping 2 steps and skipping the adjacent item. */
        if (is_reversing && abs_d > 256) {
            raw_delta += (raw_delta > 0) ? -256 : 256;
            abs_d -= 256;
        }
    }

    if (raw_delta != 0) {
        if (g_pads_deadband_rem > 0) {
            g_pads_deadband_rem -= abs_d;
            if (g_pads_deadband_rem > 0) {
                g_pads_smooth_fp = raw4096;
                return 0;
            }
            g_pads_deadband_rem = 0;
        }
        int dir = (raw_delta > 0) ? 1 : -1;
        uint64_t dt = now - g_pads_last_step_ms;

        /* Crisp direction reversal: drop residual accumulator & queued steps immediately */
        if (g_pads_last_dir != 0 && dir != g_pads_last_dir) {
            g_pads_accum_fp = 0;
            g_pads_pending_steps = 0;
            g_pads_smooth_fp = raw4096;
        }

        /* Track raw physical angular velocity (256 units/sec = 1 rev/sec),
         * completely independent of wheel_speed, wheel_accel, or total rotations. */
        if (dir == g_pads_last_dir && g_pads_last_step_ms != 0 && dt <= 140ULL) {
            int dt_eff = (dt < 8ULL) ? 8 : (int)dt;
            int inst_vel = (abs_d * 1000) / (dt_eff * 16);
            g_pads_raw_vel_u256_s = (g_pads_raw_vel_u256_s * 4 + inst_vel * 4) / 8;
            g_pads_raw_vel_streak++;
            if (g_pads_raw_vel_u256_s >= 720)
                g_pads_fast_travel4096 += abs_d;
            else
                g_pads_fast_travel4096 = 0;
        } else {
            g_pads_raw_vel_u256_s = 0;
            g_pads_raw_vel_streak = 1;
            g_pads_fast_travel4096 = 0;
        }

        if (dir == g_pads_last_dir && g_pads_last_step_ms != 0 && dt <= 90ULL)
            g_pads_fast_streak++;
        else
            g_pads_fast_streak = 1;

        if (dir == g_pads_last_dir && g_pads_last_step_ms != 0 && dt <= 48ULL) {
            g_pads_flick_streak++;
        } else {
            g_pads_flick_streak = 1;
            g_pads_coast_vel_fp = 0;
            g_pads_coast_accum_fp = 0;
        }
        g_pads_last_dir = dir;
        g_pads_last_step_ms = now;
    } else {
        /* Finger paused on wheel: stop queued/inertia motion immediately,
         * but preserve fractional g_pads_accum_fp so slow scrolling keeps full 16 steps/rev. */
        if (g_pads_last_step_ms != 0 && (now - g_pads_last_step_ms) >= 25ULL) {
            g_pads_smooth_fp = g_pads_raw_angle4096;
            g_pads_pending_steps = 0;
            g_pads_coast_vel_fp = 0;
            g_pads_coast_accum_fp = 0;
            g_pads_flick_streak = 0;
            g_pads_coasting = false;
        }
        if (g_pads_last_step_ms != 0 && (now - g_pads_last_step_ms) >= 120ULL) {
            g_pads_raw_vel_u256_s = 0;
            g_pads_raw_vel_streak = 0;
            g_pads_fast_travel4096 = 0;
        }
        return 0;
    }

    /* Direct 1:1 step emission: every half-pad (256 ring units) emits immediately
     * with zero EMA lag and zero trailing steps when stopping. */
    (void)used_analog;
    int step_fp = raw_delta;
    g_pads_smooth_fp = g_pads_raw_angle4096;
    if (step_fp == 0)
        return 0;

    /* Velocity-based iPod Classic acceleration: strictly 1:1 at slow/normal speed,
     * ramping up only on genuine brisk spins. */
    int mult = 1;
    if (g_wheel_cfg.accel >= 1 && g_pads_raw_vel_streak >= 4) {
        int vel = g_pads_raw_vel_u256_s;
        if (g_wheel_cfg.accel == 1)
            mult = (vel >= 420) ? 2 : 1;
        else if (g_wheel_cfg.accel == 2)
            mult = (vel >= 680) ? 4 : ((vel >= 380) ? 2 : 1);
        else
            mult = (vel >= 720) ? 6 : ((vel >= 500) ? 4 : ((vel >= 320) ? 2 : 1));
    }

    g_pads_last_mult = mult;
    g_pads_accum_fp += step_fp * sys_steps_per_rev * mult;
    int emit = g_pads_accum_fp / 4096;
    g_pads_accum_fp -= emit * 4096;

    if (emit != 0 && g_wheel_cfg.inertia > 0 && g_pads_flick_streak >= 6) {
        static const int scale_q8[4] = { 0, 166, 218, 256 }; /* 65%, 85%, 100% */
        int instant_fp = emit * scale_q8[clamp_int_range(g_wheel_cfg.inertia, 0, 3)];
        if (instant_fp > 768) instant_fp = 768;
        if (instant_fp < -768) instant_fp = -768;
        g_pads_coast_vel_fp = (g_pads_coast_vel_fp + instant_fp) >> 1;
        g_pads_coast_last_ms = now;
    }

    return emit;
}

static void *pads_sampler_thread(void *arg)
{
    (void)arg;
    int local_fd = -1;

    for (;;) {
        pthread_mutex_lock(&g_pads_lock);
        while (!g_pads_thread_stop && (!g_pads_enabled || g_tpd_state == 0)) {
            if (local_fd >= 0) {
                close(local_fd);
                local_fd = -1;
            }
            pthread_cond_wait(&g_pads_cond, &g_pads_lock);
        }
        if (g_pads_thread_stop) {
            pthread_mutex_unlock(&g_pads_lock);
            break;
        }
        pthread_mutex_unlock(&g_pads_lock);

        int mask = pads_read_fd(&local_fd);
        uint64_t now = wheel_now_ms();

        pthread_mutex_lock(&g_pads_lock);
        bool active = (g_pads_enabled && g_tpd_state != 0 && !g_pads_thread_stop);
        int sleep_us = 35000;
        if (active) {
            int emit = pads_process_mask_locked(mask, now);
            if (emit != 0) {
                int next_pending = g_pads_pending_steps + emit;
                if (next_pending > 12) next_pending = 12;
                if (next_pending < -12) next_pending = -12;
                g_pads_pending_steps = next_pending;
            }
            if (g_pads_raw_angle4096 >= 0 || g_pads_coasting || g_pads_coast_vel_fp != 0 ||
                (now - g_pads_last_touch_ms) <= 150ULL)
                sleep_us = 10000;
        }
        pthread_mutex_unlock(&g_pads_lock);

        if (active)
            usleep((useconds_t)sleep_us);
    }

    if (local_fd >= 0)
        close(local_fd);
    return NULL;
}

static void pads_sampler_ensure_started(void)
{
    pthread_mutex_lock(&g_pads_lock);
    if (!g_pads_thread_running) {
        g_pads_thread_stop = false;
        if (pthread_create(&g_pads_thread, NULL, pads_sampler_thread, NULL) == 0)
            g_pads_thread_running = true;
    } else {
        pthread_cond_broadcast(&g_pads_cond);
    }
    pthread_mutex_unlock(&g_pads_lock);
}

static void pads_sampler_stop(void)
{
    pthread_mutex_lock(&g_pads_lock);
    if (!g_pads_thread_running) {
        pthread_mutex_unlock(&g_pads_lock);
        return;
    }
    g_pads_thread_stop = true;
    pthread_cond_broadcast(&g_pads_cond);
    pthread_mutex_unlock(&g_pads_lock);

    pthread_join(g_pads_thread, NULL);

    pthread_mutex_lock(&g_pads_lock);
    g_pads_thread_running = false;
    g_pads_thread_stop = false;
    pthread_mutex_unlock(&g_pads_lock);
}

int inni_wheel_pads_poll_delta(int *out_steps, int steps_per_rev)
{
    (void)steps_per_rev; /* Enforced system-wide via g_wheel_cfg */
    if (out_steps) *out_steps = 0;
    if (!g_pads_enabled)
        return 0;
    if (!g_wheel_cfg_loaded)
        inni_wheel_reload_config();

    pthread_mutex_lock(&g_pads_lock);
    if (g_pads_thread_running) {
        int steps = g_pads_pending_steps;
        g_pads_pending_steps = 0;
        pthread_mutex_unlock(&g_pads_lock);
        if (out_steps) *out_steps = steps;
        return steps != 0 ? 1 : 0;
    }
    int mask = pads_read_fd(&g_pads_fd);
    int emit = pads_process_mask_locked(mask, wheel_now_ms());
    pthread_mutex_unlock(&g_pads_lock);

    if (out_steps) *out_steps = emit;
    return emit != 0 ? 1 : 0;
}

int inni_wheel_pads_get_angle_q4(void)
{
    if (!g_pads_enabled || g_tpd_state == 0 || g_pads_raw_angle4096 < 0)
        return -1;
    return g_pads_smooth_fp & 4095;
}

int inni_wheel_pads_get_angle_deg(void)
{
    int q4 = inni_wheel_pads_get_angle_q4();
    if (q4 < 0)
        return -1;
    return (q4 * 360) / 4096;
}

int inni_wheel_pads_get_raw_velocity(void)
{
    if (!g_pads_enabled || g_tpd_state == 0 || g_pads_last_step_ms == 0)
        return 0;
    if ((wheel_now_ms() - g_pads_last_step_ms) > 140ULL)
        return 0;
    return g_pads_raw_vel_u256_s;
}

bool inni_wheel_pads_is_fast_scroll(void)
{
    if (!g_pads_enabled || g_tpd_state == 0)
        return false;
    if (g_pads_raw_vel_streak < 5 || g_pads_last_step_ms == 0)
        return false;
    if ((wheel_now_ms() - g_pads_last_step_ms) > 120ULL)
        return false;
    /* Require high physical angular velocity (>= 820 units/sec ~= 3.2 rev/sec)
     * sustained over >= 1280 ring units (~112 deg) in the same direction. */
    return g_pads_raw_vel_u256_s >= 820 && g_pads_fast_travel4096 >= 1280;
}

uint32_t inni_wheel_pads_get_touch_gen(void)
{
    return g_pads_touch_gen;
}

void inni_wheel_pads_flush_pending(void)
{
    pthread_mutex_lock(&g_pads_lock);
    g_pads_pending_steps = 0;
    g_pads_accum_fp = 0;
    g_pads_coast_vel_fp = 0;
    g_pads_coast_accum_fp = 0;
    g_pads_coasting = false;
    pthread_mutex_unlock(&g_pads_lock);
}

int inni_wheel_pads_abc_step_divider(void)
{
    /* Cancel acceleration bursts while keeping 16 letters/rev at default wheel_speed = 3. */
    int mult = g_pads_coasting ? 1 : clamp_int_range(g_pads_last_mult, 1, 6);
    return mult;
}

static int pads_try_emit_event(struct inni_input_event *out_ev, bool nonblock_drain)
{
    if (!g_pads_enabled || g_tpd_state == 0)
        return 0;

    uint64_t now = wheel_now_ms();
    pthread_mutex_lock(&g_pads_lock);
    if (g_pads_thread_running) {
        if (g_pads_pending_steps != 0 &&
            (!nonblock_drain || g_pads_last_emit_ms == 0 || (now - g_pads_last_emit_ms) >= 12ULL)) {
            int step = (g_pads_pending_steps > 0) ? 1 : -1;
            g_pads_pending_steps -= step;
            g_pads_last_emit_ms = now;
            pthread_mutex_unlock(&g_pads_lock);
            if (out_ev) {
                out_ev->keycode = (step > 0) ? KEY_DOWN : KEY_UP;
                out_ev->value = 1;
                out_ev->is_accdet = false;
                out_ev->button = (step > 0) ? INNI_BTN_SCROLL_FWD : INNI_BTN_SCROLL_BACK;
            }
            return 1;
        }
        pthread_mutex_unlock(&g_pads_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_pads_lock);

    if (nonblock_drain) {
        if (g_pads_last_poll_ms != 0 && (now - g_pads_last_poll_ms) < 8ULL)
            return 0;
    }

    g_pads_last_poll_ms = now;
    int psteps = 0;
    if (inni_wheel_pads_poll_delta(&psteps, 16) && psteps != 0) {
        int step = (psteps > 0) ? 1 : -1;
        g_pads_pending_steps += (psteps - step);
        g_pads_last_emit_ms = now;
        if (out_ev) {
            out_ev->keycode = (step > 0) ? KEY_DOWN : KEY_UP;
            out_ev->value = 1;
            out_ev->is_accdet = false;
            out_ev->button = (step > 0) ? INNI_BTN_SCROLL_FWD : INNI_BTN_SCROLL_BACK;
        }
        return 1;
    }
    return 0;
}

static void inni_input_enable_wakeup_source(int event_num)
{
    char wpath[96];
    snprintf(wpath, sizeof(wpath),
             "/sys/class/input/event%d/device/power/wakeup", event_num);
    int wfd = open(wpath, O_WRONLY | O_CLOEXEC);
    if (wfd >= 0) {
        (void)!write(wfd, "enabled\n", 8);
        close(wfd);
    }
}

unsigned long inni_input_read_wake_irq_count(void)
{
    FILE *f = fopen("/proc/interrupts", "r");
    if (!f)
        return 0;
    unsigned long total = 0;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "mtk-kpd") || strstr(line, "kpd") ||
            strstr(line, "y1-pmic-keys") || strstr(line, "pmic-keys") ||
            strstr(line, "mt6323") || strstr(line, "gpio-keys") ||
            strstr(line, "EINT") || strstr(line, "eint")) {
            char *colon = strchr(line, ':');
            if (colon)
                total += strtoul(colon + 1, NULL, 10);
        }
    }
    fclose(f);
    return total;
}

int inni_input_init(void)
{
    if (g_input_inited)
        return 0;

    int pfd = open("/sys/devices/platform/mtk-kpd/power/wakeup", O_WRONLY | O_CLOEXEC);
    if (pfd >= 0) {
        (void)!write(pfd, "enabled\n", 8);
        close(pfd);
    }

    int count = 0;
    for (int i = 0; i < INNI_MAX_EVENT_DEVS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        g_event_fds[i] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        g_event_is_accdet[i] = false;
        if (g_event_fds[i] >= 0) {
            char name[64] = {0};
            if (ioctl(g_event_fds[i], EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
                if (strstr(name, "ACCDET") != NULL || strstr(name, "accdet") != NULL)
                    g_event_is_accdet[i] = true;
                else
                    inni_input_enable_wakeup_source(i);
            }
            count++;
        }
    }
    g_input_inited = true;
    inni_wheel_reload_config();
    inni_wheel_pads_set_enabled(g_wheel_cfg.smooth_enabled != 0);
    return count > 0 ? 0 : -1;
}

void inni_input_close(void)
{
    pads_sampler_stop();
    for (int i = 0; i < INNI_MAX_EVENT_DEVS; i++) {
        if (g_event_fds[i] >= 0) {
            close(g_event_fds[i]);
            g_event_fds[i] = -1;
        }
    }
    if (g_h2w_fd >= 0) {
        close(g_h2w_fd);
        g_h2w_fd = -1;
    }
    if (g_pads_fd >= 0) {
        close(g_pads_fd);
        g_pads_fd = -1;
    }
    g_pads_raw_angle4096 = -1;
    g_pads_smooth_fp = 0;
    g_pads_accum_fp = 0;
    g_pads_deadband_rem = 256;
    g_pads_pending_steps = 0;
    g_pads_fast_streak = 0;
    g_pads_coast_vel_fp = 0;
    g_pads_coast_accum_fp = 0;
    g_pads_last_mask = 0;
    g_pads_last_touch_ms = 0;
    g_pads_last_emit_ms = 0;
    g_pads_flick_streak = 0;
    g_pads_coasting = false;
    g_pads_raw_vel_u256_s = 0;
    g_pads_raw_vel_streak = 0;
    g_pads_fast_travel4096 = 0;
    g_pads_last_mult = 1;
    g_suppressed_btn_mask = 0;
    g_input_inited = false;
}

uint32_t inni_input_map_keycode(int keycode)
{
    switch (keycode) {
    case KEY_UP:            /* 103: Click wheel counter-clockwise */
        return INNI_BTN_SCROLL_BACK;

    case KEY_DOWN:          /* 108: Click wheel clockwise */
        return INNI_BTN_SCROLL_FWD;

    case 232:               /* MT6572 hardware matrix keypad center switch */
    case KEY_ENTER:         /* 28 */
    case KEY_KPENTER:       /* 96 */
    case 352:               /* KEY_OK */
    case 353:               /* KEY_SELECT */
    case 314:               /* BTN_SELECT */
    case 315:               /* BTN_START */
    case 304:               /* BTN_A */
        return INNI_BTN_SELECT;

    case KEY_BACK:          /* 158: Top Menu / Back button */
    case KEY_MENU:          /* 139 */
        return INNI_BTN_MENU;

    case KEY_PLAYPAUSE:     /* 164: Bottom Play / Pause button */
    case KEY_PLAY:          /* 207 */
    case 119:               /* KEY_PAUSE */
        return INNI_BTN_PLAY;

    case KEY_LEFT:          /* 105: Left / Previous */
    case 165:               /* KEY_PREVIOUSSONG */
        return INNI_BTN_LEFT;

    case KEY_RIGHT:         /* 106: Right / Next */
    case 163:               /* KEY_NEXTSONG */
        return INNI_BTN_RIGHT;

    case KEY_HEADSETHOOK:   /* 226 */
    case KEY_SEND:          /* 231 */
    case 169:               /* KEY_PHONE */
        return INNI_BTN_HEADSET_MFB;

    case KEY_STOPCD:        /* 166: ACCDET long-press MFB */
    case KEY_HANGUEL:       /* 122 */
        return INNI_BTN_HEADSET_LONG;

    case KEY_POWER:         /* 116: Y2 dedicated Power button (Y1 has no Power button) */
        return INNI_BTN_POWER;

    default:
        return INNI_BTN_NONE;
    }
}

int inni_input_poll(struct inni_input_event *out_ev, int timeout_ms)
{
    if (!g_input_inited)
        inni_input_init();

    if (g_pads_enabled && g_tpd_state != 0) {
        uint64_t now = wheel_now_ms();
        pthread_mutex_lock(&g_pads_lock);
        if (g_pads_pending_steps != 0 &&
            (timeout_ms != 0 || g_pads_last_emit_ms == 0 || (now - g_pads_last_emit_ms) >= 12ULL)) {
            int step = (g_pads_pending_steps > 0) ? 1 : -1;
            g_pads_pending_steps -= step;
            g_pads_last_emit_ms = now;
            pthread_mutex_unlock(&g_pads_lock);
            if (out_ev) {
                out_ev->keycode = (step > 0) ? KEY_DOWN : KEY_UP;
                out_ev->value = 1;
                out_ev->is_accdet = false;
                out_ev->button = (step > 0) ? INNI_BTN_SCROLL_FWD : INNI_BTN_SCROLL_BACK;
            }
            inni_display_notify_activity();
            return 1;
        }
        pthread_mutex_unlock(&g_pads_lock);
    }

    struct pollfd pfds[INNI_MAX_EVENT_DEVS];
    int idx_map[INNI_MAX_EVENT_DEVS];
    nfds_t nfds = 0;

    for (int i = 0; i < INNI_MAX_EVENT_DEVS; i++) {
        if (g_event_fds[i] >= 0) {
            pfds[nfds].fd = g_event_fds[i];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            idx_map[nfds] = i;
            nfds++;
        }
    }

    if (nfds == 0)
        return -1;

    int eff_tmo = timeout_ms;
    if (g_pads_enabled && g_tpd_state != 0) {
        int pad_cap = (g_pads_pending_steps != 0)
                          ? 6
                          : ((g_pads_raw_angle4096 >= 0 || g_pads_coasting) ? 10 : 25);
        if (eff_tmo < 0 || eff_tmo > pad_cap)
            eff_tmo = pad_cap;
    }

    int rc = poll(pfds, nfds, eff_tmo);
    if (rc <= 0)
        return pads_try_emit_event(out_ev, timeout_ms == 0);

    for (nfds_t k = 0; k < nfds; k++) {
        int dev_idx = idx_map[k];
        if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            /* Close disconnected/broken input fd to prevent 100% CPU poll() busy-spin */
            close(g_event_fds[dev_idx]);
            g_event_fds[dev_idx] = -1;
            continue;
        }
        if (pfds[k].revents & POLLIN) {
            struct input_event ev;
            for (;;) {
                ssize_t r = read(g_event_fds[dev_idx], &ev, sizeof(ev));
                if (r == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_KEY) {
                        uint32_t mapped = inni_input_map_keycode(ev.code);
                        if (g_pads_enabled && !g_event_is_accdet[dev_idx]) {
                            if (mapped == INNI_BTN_SCROLL_FWD || mapped == INNI_BTN_SCROLL_BACK)
                                continue;
                            if (ev.value == 0) {
                                if (mapped && (g_suppressed_btn_mask & mapped)) {
                                    g_suppressed_btn_mask &= ~mapped;
                                    continue;
                                }
                            } else if (ev.value == 1) {
                                if (mapped && !inni_wheel_button_allowed(mapped)) {
                                    g_suppressed_btn_mask |= mapped;
                                    continue;
                                }
                                g_suppressed_btn_mask &= ~mapped;
                                g_pads_coast_vel_fp = 0;
                                g_pads_coast_accum_fp = 0;
                            } else {
                                if (mapped && (g_suppressed_btn_mask & mapped))
                                    continue;
                                g_pads_coast_vel_fp = 0;
                                g_pads_coast_accum_fp = 0;
                            }
                        }
                        if (out_ev) {
                            out_ev->keycode = ev.code;
                            out_ev->value = ev.value;
                            out_ev->is_accdet = g_event_is_accdet[dev_idx];
                            out_ev->button = mapped;
                            if (out_ev->is_accdet && out_ev->button == INNI_BTN_PLAY)
                                out_ev->button = INNI_BTN_HEADSET_MFB;
                        }
                        inni_display_notify_activity();
                        return 1;
                    }
                    continue;
                }
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    close(g_event_fds[dev_idx]);
                    g_event_fds[dev_idx] = -1;
                }
                break;
            }
        }
    }
    int rc_pad = pads_try_emit_event(out_ev, true);
    if (rc_pad > 0)
        inni_display_notify_activity();
    return rc_pad;
}

void inni_input_set_touch_scanning(bool enabled)
{
    int target = enabled ? 1 : 0;
    if (!enabled && g_tpd_state == target)
        return;

    pthread_mutex_lock(&g_pads_lock);
    g_tpd_state = target;
    if (!enabled) {
        g_pads_raw_angle4096 = -1;
        g_pads_smooth_fp = 0;
        g_pads_accum_fp = 0;
        g_pads_deadband_rem = 16;
        g_pads_pending_steps = 0;
        g_pads_fast_streak = 0;
        g_pads_coast_vel_fp = 0;
        g_pads_coast_accum_fp = 0;
        g_pads_last_mask = 0;
        g_pads_cur_mask = 0;
        g_pads_cur_touched = false;
        g_pads_last_touch_ms = 0;
        g_pads_last_emit_ms = 0;
        g_pads_flick_streak = 0;
        g_pads_coasting = false;
        g_pads_raw_vel_u256_s = 0;
        g_pads_raw_vel_streak = 0;
        g_pads_fast_travel4096 = 0;
        g_pads_last_mult = 1;
        pthread_cond_broadcast(&g_pads_cond);
    }
    pthread_mutex_unlock(&g_pads_lock);

    if (!enabled && g_pads_enabled && inni_wheel_pads_available()) {
        int pfd = open(wheel_pads_proc_path(), O_WRONLY | O_CLOEXEC);
        if (pfd >= 0) {
            (void)!write(pfd, "0\n", 2);
            close(pfd);
        }
    }

    int fd = open("/proc/tpd_keys_enable", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char val = enabled ? '1' : '0';
        (void)!write(fd, &val, 1);
        (void)!write(fd, "\n", 1);
        close(fd);
        inni_logf("[liby1-input] tpd_keys_enable=%d\n", target);
    }

    if (enabled && g_pads_enabled && inni_wheel_pads_available()) {
        int pfd = open(wheel_pads_proc_path(), O_WRONLY | O_CLOEXEC);
        if (pfd >= 0) {
            (void)!write(pfd, "1\n", 2);
            close(pfd);
        }
        pthread_mutex_lock(&g_pads_lock);
        g_pads_raw_angle4096 = -1;
        g_pads_smooth_fp = 0;
        g_pads_accum_fp = 0;
        g_pads_deadband_rem = 16;
        pthread_cond_broadcast(&g_pads_cond);
        pthread_mutex_unlock(&g_pads_lock);
        pads_sampler_ensure_started();
    }
}

static uint64_t g_jack_insert_ms = 0;

static uint64_t jack_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

int inni_jack_get_raw_state(void)
{
    static bool g_h2w_probed_missing = false;
    if (g_h2w_fd < 0 && !g_h2w_probed_missing) {
        g_h2w_fd = open("/sys/class/switch/h2w/state", O_RDONLY | O_CLOEXEC);
        if (g_h2w_fd < 0)
            g_h2w_fd = open("/proc/y1_jack", O_RDONLY | O_CLOEXEC);
        if (g_h2w_fd < 0)
            g_h2w_probed_missing = true;
    }
    if (g_h2w_fd < 0) {
        /* Linux 6.18 extcon fallback (e.g. /sys/class/extcon/extcon0/state) */
        char ebuf[128];
        if (inni_sysfs_read("/sys/class/extcon/extcon0/state", ebuf, sizeof(ebuf))) {
            int state = 0;
            if (strstr(ebuf, "MICROPHONE=1"))
                state = 1;
            else if (strstr(ebuf, "HEADPHONE=1"))
                state = 2;
            if (state != g_h2w_raw_state) {
                int prev = g_h2w_raw_state;
                g_h2w_raw_state = state;
                if (state > 0 && prev <= 0) {
                    uint64_t now = jack_now_ms();
                    g_jack_insert_ms = (prev < 0 && now >= 2000ULL) ? (now - 2000ULL) : now;
                } else if (state == 0) {
                    g_jack_insert_ms = 0;
                    inni_audio_on_jack_unplug();
                }
            }
        }
    }
    if (g_h2w_fd >= 0) {
        char buf[16];
        lseek(g_h2w_fd, 0, SEEK_SET);
        ssize_t len = read(g_h2w_fd, buf, sizeof(buf) - 1);
        if (len > 0) {
            buf[len] = '\0';
            int state = 0;
            if (sscanf(buf, "%d", &state) == 1) {
                if (state != g_h2w_raw_state) {
                    int prev = g_h2w_raw_state;
                    g_h2w_raw_state = state;
                    if (state > 0 && prev <= 0) {
                        uint64_t now = jack_now_ms();
                        /* If already plugged in at first probe (prev < 0), mark settled;
                         * if newly inserted (prev == 0), start 1s settle timer. */
                        g_jack_insert_ms = (prev < 0 && now >= 2000ULL) ? (now - 2000ULL) : now;
                    } else if (state == 0) {
                        g_jack_insert_ms = 0;
                        inni_audio_on_jack_unplug();
                    }
                    if (state == 1) {
                        /* 4-pole headset inserted: configure 11.7ms press/release debounce */
                        inni_pmic_tune_accdet_debounce();
                    }
                    inni_logf("[liby1-input] h2w state=%d\n", state);
                }
            }
        } else {
            close(g_h2w_fd);
            g_h2w_fd = -1;
        }
    }
    if (g_h2w_raw_state > 0 && g_jack_insert_ms != 0 &&
        (jack_now_ms() - g_jack_insert_ms) >= 1000ULL) {
        inni_audio_on_jack_settled();
    }
    return g_h2w_raw_state;
}

bool inni_jack_is_inserted(void)
{
    int st = inni_jack_get_raw_state();
    if (st < 0)
        return true; /* Default to inserted if switch driver not yet read or sysfs node unavailable */
    return st > 0;
}

bool inni_jack_has_mic(void)
{
    int st = inni_jack_get_raw_state();
    return st == 1;
}

bool inni_jack_is_settled(uint32_t settle_ms)
{
    int st = inni_jack_get_raw_state();
    if (st < 0)
        return true; /* If no jack switch/proc node exists, don't permanently block */
    if (st == 0 || g_jack_insert_ms == 0)
        return false;
    uint64_t now = jack_now_ms();
    return (now >= g_jack_insert_ms) && ((now - g_jack_insert_ms) >= (uint64_t)settle_ms);
}

