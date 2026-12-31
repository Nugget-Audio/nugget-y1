/***************************************************************************
 * liby1 - CPU Frequency Scaling & Dual-Core Hotplug Control (MT6572)
 ****************************************************************************/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/stat.h>

#include "innilib.h"
#include "inni_backend.h"

static pthread_mutex_t cpu_mtx = PTHREAD_MUTEX_INITIALIZER;
static int current_cpu_mode = -1;
static int saved_cpu_mode = -1;
static int saved_cpu1_online = -1;
static bool screen_off_clamped = false;
static int conv_saved_mode = -1;
static int conv_saved_dual = -1;
static int conv_boost_ref = 0;
static int dynamic_max_khz = 1001000;
static int g_fast_charge = 0;
static int g_charge_limit = 0;
static bool g_charge_limit_tripped = false;

static void cpu_load_dynamic_max_from_conf(void)
{
    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (!f)
        return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char k[64];
        int v = 0;
        if (sscanf(line, "%63[^=]=%d", k, &v) == 2 && strcmp(k, "dynamic_max_mhz") == 0) {
            if (v >= 299 && v <= 1300)
                dynamic_max_khz = v * 1000;
        }
    }
    fclose(f);
}

void inni_cpu_set_dynamic_max_mhz(int mhz)
{
    if (mhz < 299) mhz = 299;
    if (mhz > 1300) mhz = 1300;
    pthread_mutex_lock(&cpu_mtx);
    dynamic_max_khz = mhz * 1000;
    if (!screen_off_clamped && current_cpu_mode == INNI_CPU_MODE_DYNAMIC) {
        current_cpu_mode = -1;
        /* Re-apply dynamic bounds immediately */
        char max_str[24];
        snprintf(max_str, sizeof(max_str), "%d\n", dynamic_max_khz);
        int ncores = inni_get_caps()->cpu_cores;
        if (ncores < 1) ncores = 1;
        for (int cpu = 0; cpu < ncores; cpu++) {
            if (cpu > 0 && !inni_cpu_is_dual_core())
                continue;
            char p[128];
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
            inni_sysfs_write(p, max_str);
        }
        current_cpu_mode = INNI_CPU_MODE_DYNAMIC;
    }
    pthread_mutex_unlock(&cpu_mtx);
}

int inni_cpu_get_dynamic_max_mhz(void)
{
    return dynamic_max_khz / 1000;
}

void inni_power_set_fast_charge(bool enable)
{
    g_fast_charge = enable ? 1 : 0;
    /* Nugget 6.18 Y1/Y2 power_supply sysfs */
    if (inni_sysfs_write("/sys/class/power_supply/battery/fast_charge", enable ? "1\n" : "0\n"))
        return;
    /* Legacy 3.4 MT6323 CHR_CON4 (0x0008) RG_CS_VTH[3:0]: 0x07 = 800 mA (fast), 0x0C = 450 mA (std) */
    inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access",
                   enable ? "0008 7\n" : "0008 c\n");
}

void inni_power_set_charge_limit(int pct)
{
    if (pct != 0 && pct < 50) pct = 50;
    if (pct > 100) pct = 100;
    g_charge_limit = pct;
    if (pct == 0)
        g_charge_limit_tripped = false;
    inni_power_apply_charge_policy();
}

void inni_power_apply_charge_policy(void)
{
    /* Sync from settings.conf if present */
    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char k[64];
            int v = 0;
            if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
                if (strcmp(k, "fast_charge") == 0) g_fast_charge = v ? 1 : 0;
                else if (strcmp(k, "charge_limit") == 0) g_charge_limit = v;
            }
        }
        fclose(f);
    }

    int cap = inni_battery_percent();

    bool disable_chg = false;
    if (g_charge_limit > 0 && cap >= 0) {
        if (cap >= g_charge_limit)
            g_charge_limit_tripped = true;
        else if (cap <= g_charge_limit - 5)
            g_charge_limit_tripped = false;
        disable_chg = g_charge_limit_tripped;
    } else {
        g_charge_limit_tripped = false;
    }

    /* Nugget 6.18 power_supply sysfs (y1_battery.c) */
    if (inni_sysfs_write("/sys/class/power_supply/battery/charge_enable", disable_chg ? "0\n" : "1\n")) {
        if (!disable_chg)
            inni_sysfs_write("/sys/class/power_supply/battery/fast_charge", g_fast_charge ? "1\n" : "0\n");
        return;
    }

    /* Legacy 3.4: Read MT6323 CHR_CON0 (0x0000) and toggle RG_CHR_EN (bit 4 = 0x10) */
    inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", "0000\n");
    int con0 = 0;
    if (inni_sysfs_read_int("/sys/devices/platform/mt-pmic/pmic_access", &con0)) {
        int new_con0 = disable_chg ? (con0 & ~0x10) : (con0 | 0x10);
        if (new_con0 != con0) {
            char cmd[32];
            snprintf(cmd, sizeof(cmd), "0000 %x\n", (unsigned int)new_con0);
            inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        }
    }

    if (!disable_chg) {
        inni_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access",
                       g_fast_charge ? "0008 7\n" : "0008 c\n");
    }
}

static void write_cpu_node(int cpu, const char *node, const char *val)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/%s", cpu, node);
    inni_sysfs_write(path, val);
}

static const char *cpu_min_freq_str(void)
{
    static char min_str[24] = {0};
    if (!min_str[0]) {
        int khz = 0;
        if (inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", &khz) &&
            khz >= 100000 && khz <= 1000000) {
            snprintf(min_str, sizeof(min_str), "%d\n", khz);
        } else {
            snprintf(min_str, sizeof(min_str), "299000\n");
        }
    }
    return min_str;
}

static const char *cpu_max_freq_str(void)
{
    static char max_str[24] = {0};
    if (!max_str[0]) {
        int khz = 0;
        if (inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", &khz) &&
            khz >= 500000 && khz <= 2500000) {
            snprintf(max_str, sizeof(max_str), "%d\n", khz);
        } else {
            snprintf(max_str, sizeof(max_str), "1300000\n");
        }
    }
    return max_str;
}

static int cpu_detect_current_mode_locked(void)
{
    if (current_cpu_mode >= 0)
        return current_cpu_mode;

    /* Check live sysfs governor/bounds first so we never clobber a fixed 299MHz
     * mode set by another process (e.g. configapp or Rockbox). */
    char gov[32] = {0};
    int cur_max = 0, cur_min = 0, hw_min = 299000;
    (void)inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", &hw_min);
    if (inni_sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", gov, sizeof(gov)) &&
        inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", &cur_max) &&
        inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", &cur_min)) {
        if ((strncmp(gov, "userspace", 9) == 0 || strncmp(gov, "powersave", 9) == 0) &&
            cur_max <= (hw_min > 300000 ? hw_min : 300000)) {
            return INNI_CPU_MODE_POWERSAVE;
        }
        if (strncmp(gov, "performance", 11) == 0 && cur_min == cur_max) {
            if (cur_max >= 1290000) return INNI_CPU_MODE_TURBO;
            if (cur_max >= 1180000) return INNI_CPU_MODE_PERFORMANCE;
            if (cur_max >= 990000)  return INNI_CPU_MODE_BALANCED;
            return INNI_CPU_MODE_POWERSAVE;
        }
    }

    /* Fall back to configapp settings.conf if present */
    FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
    if (f) {
        char line[128];
        int conf_mode = -1;
        while (fgets(line, sizeof(line), f)) {
            char k[64];
            int v = 0;
            if (sscanf(line, "%63[^=]=%d", k, &v) == 2 && strcmp(k, "cpu_mode") == 0) {
                conf_mode = v;
                break;
            }
        }
        fclose(f);
        if (conf_mode >= INNI_CPU_MODE_DYNAMIC && conf_mode <= INNI_CPU_MODE_TURBO)
            return conf_mode;
    }

    return INNI_CPU_MODE_DYNAMIC;
}

static void write_cpu_freq_bounds(int cpu, const char *min_f, const char *max_f)
{
    int req_min = atoi(min_f);
    int cur_max = 0;
    if (inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", &cur_max) &&
        req_min <= cur_max) {
        /* Safe order that never momentarily spikes scaling_max_freq to 1.3 GHz */
        write_cpu_node(cpu, "scaling_min_freq", min_f);
        write_cpu_node(cpu, "scaling_max_freq", max_f);
        return;
    }
    write_cpu_node(cpu, "scaling_max_freq", max_f);
    write_cpu_node(cpu, "scaling_min_freq", min_f);
}

static const char *cpu_powersave_freq_str(void)
{
    /* Interactive Powersave stays at 299 MHz (/4 @ 1.05V) so Rockbox, MeUI,
     * and the clickwheel remain smooth; 166 MHz (/6) is reserved for screen-off
     * idle/sleep and the bottom floor of Dynamic mode. */
    return "299000\n";
}

static void cpu_set_mode_locked(int mode)
{
    if (current_cpu_mode == mode)
        return;

    current_cpu_mode = mode;

    const char *ps_f  = cpu_powersave_freq_str();

    int max_cpu = inni_kernel_is_nugget() ? 1 : 2;
    for (int cpu = 0; cpu < max_cpu; cpu++) {
        if (cpu == 1 && !inni_cpu_is_dual_core())
            continue;

        switch (mode) {
        case INNI_CPU_MODE_POWERSAVE:
            /* Lock strictly to 299 MHz (/4 @ 1.05V) using kernel 'powersave'
             * governor so UI & clickwheel stay responsive without jumping. */
            inni_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            write_cpu_node(cpu, "scaling_governor", "powersave\n");
            write_cpu_freq_bounds(cpu, ps_f, ps_f);
            inni_sysfs_write("/proc/cpufreq/cpufreq_cur_freq", ps_f);
            break;

        case INNI_CPU_MODE_BALANCED:
            /* Fixed 1.0 GHz */
            write_cpu_freq_bounds(cpu, "1001000\n", "1001000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case INNI_CPU_MODE_PERFORMANCE:
            /* Fixed 1.196 GHz (MT6572 1.2GHz OPP) */
            write_cpu_freq_bounds(cpu, "1196000\n", "1196000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case INNI_CPU_MODE_TURBO:
            /* Fixed 1.3 GHz */
            write_cpu_freq_bounds(cpu, "1300000\n", "1300000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case INNI_CPU_MODE_DYNAMIC:
        default:
        {
            /* Smooth battery-friendly dynamic scaling (299 MHz .. dynamic_max_khz).
             * Floor is strictly 299 MHz (166 MHz stops the clickwheel and is reserved
             * exclusively for screen-off / sleep). */
            cpu_load_dynamic_max_from_conf();
            char max_str[24];
            snprintf(max_str, sizeof(max_str), "%d\n", dynamic_max_khz);
            inni_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            write_cpu_freq_bounds(cpu, ps_f, max_str);
            char gov_path[96];
            snprintf(gov_path, sizeof(gov_path),
                     "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_governor", cpu);
            if (!inni_sysfs_write(gov_path, "conservative\n")) {
                write_cpu_node(cpu, "scaling_governor", "ondemand\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/sampling_rate", "150000\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/up_threshold", "95\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/sampling_down_factor", "1\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/io_is_busy", "0\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/powersave_bias", "300\n");
            } else {
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/conservative/sampling_rate", "100000\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/conservative/up_threshold", "85\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/conservative/down_threshold", "40\n");
                inni_sysfs_write("/sys/devices/system/cpu/cpufreq/conservative/freq_step", "25\n");
            }
            break;
        }
        }
    }
}

void inni_cpu_set_mode(int mode)
{
    pthread_mutex_lock(&cpu_mtx);
    if (screen_off_clamped) {
        /* Remember requested mode for screen wake without breaking screen-off clamp */
        saved_cpu_mode = mode;
        pthread_mutex_unlock(&cpu_mtx);
        return;
    }
    cpu_set_mode_locked(mode);
    pthread_mutex_unlock(&cpu_mtx);
}

int inni_cpu_get_mode(void)
{
    pthread_mutex_lock(&cpu_mtx);
    int mode = cpu_detect_current_mode_locked();
    pthread_mutex_unlock(&cpu_mtx);
    return mode;
}

/* HAL workload hint for UI apps (MeUI, Pear, MyLunch, etc.):
 * Respects any explicit fixed CPU mode set by the user in settings.conf
 * (e.g. 299MHz Powersave, Balanced, Perf, Turbo). Only dynamically scales
 * between Dynamic and Powersave when the user chose Dynamic/Auto. */
static void cpu_set_dual_core_locked(bool dual_core);

void inni_cpu_set_workload_hint(bool ui_burst, bool bt_stream)
{
    static time_t last_conf_mtime = 0;
    static int cached_conf_mode = -2;
    static int cached_conf_dual = -1;
    static uint64_t last_stat_ms = 0;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);

    if (cached_conf_mode == -2 || (now_ms - last_stat_ms) >= 1000ULL) {
        last_stat_ms = now_ms;
        struct stat st;
        if (stat("/mnt/sdcard/.system/configapp/settings.conf", &st) == 0) {
            if (st.st_mtime != last_conf_mtime || cached_conf_mode == -2) {
                last_conf_mtime = st.st_mtime;
                cached_conf_mode = -1;
                cached_conf_dual = -1;
                FILE *f = fopen("/mnt/sdcard/.system/configapp/settings.conf", "r");
                if (f) {
                    char line[128];
                    while (fgets(line, sizeof(line), f)) {
                        char k[64];
                        int v = 0;
                        if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
                            if (strcmp(k, "cpu_mode") == 0) cached_conf_mode = v;
                            else if (strcmp(k, "dual_core") == 0) cached_conf_dual = v;
                        }
                    }
                    fclose(f);
                }
            }
        } else if (cached_conf_mode == -2) {
            cached_conf_mode = -1;
            cached_conf_dual = -1;
        }
    }

    pthread_mutex_lock(&cpu_mtx);
    if (screen_off_clamped) {
        pthread_mutex_unlock(&cpu_mtx);
        return;
    }
    int target_mode;
    if (cached_conf_mode >= INNI_CPU_MODE_POWERSAVE && cached_conf_mode <= INNI_CPU_MODE_TURBO) {
        /* User explicitly locked a fixed frequency (e.g. 299 MHz Powersave): NEVER override */
        target_mode = cached_conf_mode;
    } else {
        target_mode = (ui_burst || bt_stream) ? INNI_CPU_MODE_DYNAMIC : INNI_CPU_MODE_POWERSAVE;
    }
    bool want_dual = (cached_conf_dual == 0) ? false :
                     (cached_conf_dual == 2) ? true : ui_burst;
    if (want_dual != inni_cpu_is_dual_core())
        cpu_set_dual_core_locked(want_dual);
    cpu_set_mode_locked(target_mode);
    pthread_mutex_unlock(&cpu_mtx);
}

static void cpu_set_dual_core_locked(bool dual_core)
{
    int ncores = inni_get_caps()->cpu_cores;
    if (ncores < 2) ncores = 2;
    bool hw_hotplug_ok = false;

    if (!dual_core) {
        /* Disarm legacy MediaTek hotplug driver if present, then offline secondary CPUs */
        inni_sysfs_write("/sys/module/mt_hotplug_mechanism/parameters/g_enable", "0\n");
        for (int cpu = 1; cpu < ncores; cpu++) {
            char p[64];
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", cpu);
            if (inni_sysfs_write(p, "0\n"))
                hw_hotplug_ok = true;
        }
        if (!hw_hotplug_ok) {
            /* Nugget Y1 6.18 (CONFIG_HOTPLUG_CPU=n): pin workload to CPU0 so CPU1 stays in WFI */
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(0, &set);
            (void)sched_setaffinity(0, sizeof(set), &set);
            int fd = open("/tmp/y1_single_core", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
            if (fd >= 0) {
                (void)!write(fd, "1\n", 2);
                close(fd);
            }
        }
    } else {
        inni_sysfs_write("/sys/module/mt_hotplug_mechanism/parameters/g_enable", "1\n");
        for (int cpu = 1; cpu < ncores; cpu++) {
            char p[64];
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", cpu);
            if (inni_sysfs_write(p, "1\n"))
                hw_hotplug_ok = true;
        }
        unlink("/tmp/y1_single_core");
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int cpu = 0; cpu < ncores; cpu++)
            CPU_SET(cpu, &set);
        (void)sched_setaffinity(0, sizeof(set), &set);
    }
}

void inni_cpu_set_dual_core(bool dual_core)
{
    pthread_mutex_lock(&cpu_mtx);
    if (screen_off_clamped) {
        saved_cpu1_online = dual_core ? 1 : 0;
        pthread_mutex_unlock(&cpu_mtx);
        return;
    }
    cpu_set_dual_core_locked(dual_core);
    pthread_mutex_unlock(&cpu_mtx);
}

bool inni_cpu_is_dual_core(void)
{
    int online = 1;
    if (inni_sysfs_read_int("/sys/devices/system/cpu/cpu1/online", &online))
        return online != 0;
    if (access("/tmp/y1_single_core", F_OK) == 0)
        return false;
    return true;
}

int inni_cpu_get_freq_mhz(void)
{
    int freq = 0;
    if (inni_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &freq)) {
        return freq / 1000;
    }
    return 1001;
}

void inni_cpu_set_screen_off_clamp(bool screen_off)
{
    pthread_mutex_lock(&cpu_mtx);
    if (screen_off) {
        if (screen_off_clamped) {
            pthread_mutex_unlock(&cpu_mtx);
            return;
        }
        if (inni_usb_is_storage_attached()) {
            inni_log("[liby1-cpu] screen-off clamp skipped: USB mass storage is active\n");
            pthread_mutex_unlock(&cpu_mtx);
            return;
        }
        if (saved_cpu_mode == -1) {
            saved_cpu_mode = cpu_detect_current_mode_locked();
        }
        bool skip_hotplug = !inni_kernel_is_nugget() &&
                            (inni_audio_is_open() || inni_bt_a2dp_is_streaming());
        if (!skip_hotplug && saved_cpu1_online == -1) {
            saved_cpu1_online = inni_cpu_is_dual_core() ? 1 : 0;
        }
        screen_off_clamped = true;
        inni_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
        current_cpu_mode = -1;
        if (!skip_hotplug) {
            inni_log("[liby1-cpu] screen-off: clamping to lowest OPP + single-core (CPU1 offline)\n");
            cpu_set_dual_core_locked(false);
        } else {
            inni_log("[liby1-cpu] screen-off: audio active on legacy 3.4, skipping CPU1 hotplug\n");
        }
        cpu_set_mode_locked(INNI_CPU_MODE_POWERSAVE);
        /* Screen-off idle/sleep drops all the way to the hardware floor (166 MHz /6 @ 1.05V) */
        {
            const char *idle_f = cpu_min_freq_str();
            write_cpu_node(0, "scaling_governor", "powersave\n");
            write_cpu_freq_bounds(0, idle_f, idle_f);
            inni_sysfs_write("/proc/cpufreq/cpufreq_cur_freq", idle_f);
        }
    } else {
        screen_off_clamped = false;
        if (saved_cpu_mode != -1) {
            int restore = saved_cpu_mode;
            saved_cpu_mode = -1;
            current_cpu_mode = -1;
            inni_logf("[liby1-cpu] screen awake: restoring CPU mode %d\n", restore);
            cpu_set_mode_locked(restore);
        }
        if (saved_cpu1_online != -1) {
            bool want_dual = (saved_cpu1_online != 0);
            saved_cpu1_online = -1;
            if (want_dual != inni_cpu_is_dual_core())
                cpu_set_dual_core_locked(want_dual);
        }
    }
    pthread_mutex_unlock(&cpu_mtx);
}

void inni_cpu_boost_for_conversion(bool enable)
{
    pthread_mutex_lock(&cpu_mtx);
    if (enable) {
        if (conv_boost_ref == 0) {
            conv_saved_mode = cpu_detect_current_mode_locked();
            conv_saved_dual = inni_cpu_is_dual_core() ? 1 : 0;
            inni_logf("[liby1-cpu] conversion boost ON: max freq 1300MHz + 2 cores (saved mode=%d dual=%d)\n",
                    conv_saved_mode, conv_saved_dual);
        }
        conv_boost_ref++;
        inni_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_hotplug_disable", "1\n");
        inni_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_base", "2\n");
        inni_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_limit", "2\n");
        cpu_set_dual_core_locked(true);
        inni_sysfs_write("/sys/devices/system/cpu/cpu1/online", "1\n");
        cpu_set_mode_locked(INNI_CPU_MODE_TURBO);
        inni_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "performance\n");
        inni_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", "1300000\n");
        inni_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", "1300000\n");
    } else {
        if (conv_boost_ref > 0)
            conv_boost_ref--;
        if (conv_boost_ref == 0) {
            int restore_mode = (conv_saved_mode >= 0) ? conv_saved_mode : INNI_CPU_MODE_DYNAMIC;
            int restore_dual = (conv_saved_dual >= 0) ? conv_saved_dual : 1;
            conv_saved_mode = -1;
            conv_saved_dual = -1;
            current_cpu_mode = -1;
            inni_logf("[liby1-cpu] conversion boost OFF: restoring mode=%d dual=%d\n",
                    restore_mode, restore_dual);
            inni_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_hotplug_disable", "0\n");
            cpu_set_mode_locked(restore_mode);
            cpu_set_dual_core_locked(restore_dual != 0);
        }
    }
    pthread_mutex_unlock(&cpu_mtx);
}

