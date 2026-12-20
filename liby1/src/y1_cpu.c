/***************************************************************************
 * liby1 - CPU Frequency Scaling & Dual-Core Hotplug Control (MT6572)
 ****************************************************************************/

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#include "liby1.h"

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

void y1_cpu_set_dynamic_max_mhz(int mhz)
{
    if (mhz < 299) mhz = 299;
    if (mhz > 1300) mhz = 1300;
    pthread_mutex_lock(&cpu_mtx);
    dynamic_max_khz = mhz * 1000;
    if (!screen_off_clamped && current_cpu_mode == Y1_CPU_MODE_DYNAMIC) {
        current_cpu_mode = -1;
        /* Re-apply dynamic bounds immediately */
        char max_str[24];
        snprintf(max_str, sizeof(max_str), "%d\n", dynamic_max_khz);
        for (int cpu = 0; cpu < 2; cpu++) {
            if (cpu == 1 && !y1_cpu_is_dual_core())
                continue;
            char p[128];
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
            y1_sysfs_write(p, max_str);
        }
        current_cpu_mode = Y1_CPU_MODE_DYNAMIC;
    }
    pthread_mutex_unlock(&cpu_mtx);
}

int y1_cpu_get_dynamic_max_mhz(void)
{
    return dynamic_max_khz / 1000;
}

void y1_power_set_fast_charge(bool enable)
{
    g_fast_charge = enable ? 1 : 0;
    /* MT6323 CHR_CON4 (0x0008) RG_CS_VTH[3:0]: 0x07 = 800 mA (fast), 0x0C = 450 mA (std) */
    y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access",
                   enable ? "0008 7\n" : "0008 c\n");
}

void y1_power_set_charge_limit(int pct)
{
    if (pct != 0 && pct < 50) pct = 50;
    if (pct > 100) pct = 100;
    g_charge_limit = pct;
    if (pct == 0)
        g_charge_limit_tripped = false;
    y1_power_apply_charge_policy();
}

void y1_power_apply_charge_policy(void)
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

    int cap = -1;
    y1_sysfs_read_int("/sys/class/power_supply/battery/capacity", &cap);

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

    /* Read MT6323 CHR_CON0 (0x0000) and toggle RG_CHR_EN (bit 4 = 0x10) */
    y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", "0000\n");
    int con0 = 0;
    if (y1_sysfs_read_int("/sys/devices/platform/mt-pmic/pmic_access", &con0)) {
        int new_con0 = disable_chg ? (con0 & ~0x10) : (con0 | 0x10);
        if (new_con0 != con0) {
            char cmd[32];
            snprintf(cmd, sizeof(cmd), "0000 %x\n", (unsigned int)new_con0);
            y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access", cmd);
        }
    }

    if (!disable_chg) {
        y1_sysfs_write("/sys/devices/platform/mt-pmic/pmic_access",
                       g_fast_charge ? "0008 7\n" : "0008 c\n");
    }
}

static void write_cpu_node(int cpu, const char *node, const char *val)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/%s", cpu, node);
    y1_sysfs_write(path, val);
}

static const char *cpu_min_freq_str(void)
{
    static char min_str[24] = {0};
    if (!min_str[0]) {
        int khz = 0;
        if (y1_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", &khz) &&
            khz >= 100000 && khz <= 1000000) {
            snprintf(min_str, sizeof(min_str), "%d\n", khz);
        } else {
            snprintf(min_str, sizeof(min_str), "299000\n");
        }
    }
    return min_str;
}

static void write_cpu_freq_bounds(int cpu, const char *min_f, const char *max_f)
{
    write_cpu_node(cpu, "scaling_min_freq", cpu_min_freq_str());
    write_cpu_node(cpu, "scaling_max_freq", "1300000\n");
    write_cpu_node(cpu, "scaling_max_freq", max_f);
    write_cpu_node(cpu, "scaling_min_freq", min_f);
}

static void cpu_set_mode_locked(int mode)
{
    if (current_cpu_mode == mode)
        return;

    current_cpu_mode = mode;

    const char *min_f = cpu_min_freq_str();

    for (int cpu = 0; cpu < 2; cpu++) {
        if (cpu == 1 && !y1_cpu_is_dual_core())
            continue;

        switch (mode) {
        case Y1_CPU_MODE_POWERSAVE:
            /* Clamp strictly to the lowest MT6572 OPP (299 MHz @ 1.00V, or 390 MHz
             * on older boot images) using 'userspace' governor + scaling_setspeed:
             * locks both scaling_cur_freq and /proc/cpufreq/cpufreq_cur_freq with
             * zero periodic ondemand governor timer wakeups. */
            y1_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            write_cpu_freq_bounds(cpu, min_f, min_f);
            write_cpu_node(cpu, "scaling_governor", "userspace\n");
            write_cpu_node(cpu, "scaling_setspeed", min_f);
            y1_sysfs_write("/proc/cpufreq/cpufreq_cur_freq", min_f);
            break;

        case Y1_CPU_MODE_BALANCED:
            /* Fixed 1.0 GHz */
            write_cpu_freq_bounds(cpu, "1001000\n", "1001000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case Y1_CPU_MODE_PERFORMANCE:
            /* Fixed 1.209 GHz (actual MT6572 1.2GHz OPP) */
            write_cpu_freq_bounds(cpu, "1209000\n", "1209000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case Y1_CPU_MODE_TURBO:
            /* Fixed 1.3 GHz */
            write_cpu_freq_bounds(cpu, "1300000\n", "1300000\n");
            write_cpu_node(cpu, "scaling_governor", "performance\n");
            break;

        case Y1_CPU_MODE_DYNAMIC:
        default:
        {
            /* Ondemand min_opp (299 MHz) - customizable dynamic_max_khz (default 1001 MHz) */
            cpu_load_dynamic_max_from_conf();
            char max_str[24];
            snprintf(max_str, sizeof(max_str), "%d\n", dynamic_max_khz);
            y1_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            write_cpu_freq_bounds(cpu, min_f, max_str);
            write_cpu_node(cpu, "scaling_governor", "ondemand\n");
            break;
        }
        }
    }

    if (mode == Y1_CPU_MODE_DYNAMIC) {
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/up_threshold", "98\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/sampling_down_factor", "1\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/sampling_rate", "150000\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/io_is_busy", "0\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/ondemand/powersave_bias", "300\n");
    }
}

void y1_cpu_set_mode(int mode)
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

int y1_cpu_get_mode(void)
{
    pthread_mutex_lock(&cpu_mtx);
    int mode = current_cpu_mode >= 0 ? current_cpu_mode : Y1_CPU_MODE_DYNAMIC;
    pthread_mutex_unlock(&cpu_mtx);
    return mode;
}

static void cpu_set_dual_core_locked(bool dual_core)
{
    if (!dual_core) {
        /* Disarm MediaTek hotplug driver first, then offline CPU 1 */
        y1_sysfs_write("/sys/module/mt_hotplug_mechanism/parameters/g_enable", "0\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpu1/online", "0\n");
    } else {
        y1_sysfs_write("/sys/module/mt_hotplug_mechanism/parameters/g_enable", "1\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpu1/online", "1\n");
    }
}

void y1_cpu_set_dual_core(bool dual_core)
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

bool y1_cpu_is_dual_core(void)
{
    int online = 1;
    if (y1_sysfs_read_int("/sys/devices/system/cpu/cpu1/online", &online))
        return online != 0;
    return true;
}

int y1_cpu_get_freq_mhz(void)
{
    int freq = 0;
    if (y1_sysfs_read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &freq)) {
        return freq / 1000;
    }
    return 1001;
}

void y1_cpu_set_screen_off_clamp(bool screen_off)
{
    pthread_mutex_lock(&cpu_mtx);
    if (screen_off) {
        if (y1_usb_is_storage_attached()) {
            y1_log("[liby1-cpu] screen-off clamp skipped: USB mass storage is active\n");
            pthread_mutex_unlock(&cpu_mtx);
            return;
        }
        if (saved_cpu_mode == -1) {
            saved_cpu_mode = current_cpu_mode >= 0 ? current_cpu_mode : Y1_CPU_MODE_DYNAMIC;
        }
        bool audio_active = y1_audio_is_open() || y1_bt_a2dp_is_streaming();
        if (!audio_active && saved_cpu1_online == -1) {
            saved_cpu1_online = y1_cpu_is_dual_core() ? 1 : 0;
        }
        screen_off_clamped = true;
        y1_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
        current_cpu_mode = -1;
        if (!audio_active) {
            y1_log("[liby1-cpu] screen-off: clamping to powersave single-core\n");
            cpu_set_dual_core_locked(false);
        } else {
            y1_log("[liby1-cpu] screen-off: audio active, skipping CPU1 hotplug to avoid stutter\n");
        }
        cpu_set_mode_locked(Y1_CPU_MODE_POWERSAVE);
        y1_sysfs_write("/proc/cpufreq/cpufreq_cur_freq", cpu_min_freq_str());
    } else {
        screen_off_clamped = false;
        if (saved_cpu_mode != -1) {
            int restore = saved_cpu_mode;
            saved_cpu_mode = -1;
            current_cpu_mode = -1;
            y1_logf("[liby1-cpu] screen awake: restoring CPU mode %d\n", restore);
            cpu_set_mode_locked(restore);
        }
        if (saved_cpu1_online != -1) {
            bool want_dual = (saved_cpu1_online != 0);
            saved_cpu1_online = -1;
            if (want_dual != y1_cpu_is_dual_core())
                cpu_set_dual_core_locked(want_dual);
        }
    }
    pthread_mutex_unlock(&cpu_mtx);
}

void y1_cpu_boost_for_conversion(bool enable)
{
    pthread_mutex_lock(&cpu_mtx);
    if (enable) {
        if (conv_boost_ref == 0) {
            conv_saved_mode = (current_cpu_mode >= 0) ? current_cpu_mode : Y1_CPU_MODE_DYNAMIC;
            conv_saved_dual = y1_cpu_is_dual_core() ? 1 : 0;
            y1_logf("[liby1-cpu] conversion boost ON: max freq 1300MHz + 2 cores (saved mode=%d dual=%d)\n",
                    conv_saved_mode, conv_saved_dual);
        }
        conv_boost_ref++;
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_hotplug_disable", "1\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_base", "2\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_num_limit", "2\n");
        cpu_set_dual_core_locked(true);
        y1_sysfs_write("/sys/devices/system/cpu/cpu1/online", "1\n");
        cpu_set_mode_locked(Y1_CPU_MODE_TURBO);
        y1_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "performance\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", "1300000\n");
        y1_sysfs_write("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", "1300000\n");
    } else {
        if (conv_boost_ref > 0)
            conv_boost_ref--;
        if (conv_boost_ref == 0) {
            int restore_mode = (conv_saved_mode >= 0) ? conv_saved_mode : Y1_CPU_MODE_DYNAMIC;
            int restore_dual = (conv_saved_dual >= 0) ? conv_saved_dual : 1;
            conv_saved_mode = -1;
            conv_saved_dual = -1;
            current_cpu_mode = -1;
            y1_logf("[liby1-cpu] conversion boost OFF: restoring mode=%d dual=%d\n",
                    restore_mode, restore_dual);
            y1_sysfs_write("/sys/devices/system/cpu/cpufreq/hotplug/cpu_hotplug_disable", "0\n");
            cpu_set_mode_locked(restore_mode);
            cpu_set_dual_core_locked(restore_dual != 0);
        }
    }
    pthread_mutex_unlock(&cpu_mtx);
}

