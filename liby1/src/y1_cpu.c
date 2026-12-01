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
            /* Ondemand min_opp (299 MHz) - 1001 MHz */
            y1_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
            write_cpu_freq_bounds(cpu, min_f, "1001000\n");
            write_cpu_node(cpu, "scaling_governor", "ondemand\n");
            break;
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
        if (saved_cpu1_online == -1) {
            saved_cpu1_online = y1_cpu_is_dual_core() ? 1 : 0;
        }
        y1_log("[liby1-cpu] screen-off: clamping strictly to 390 MHz single-core (lowest VCORE)\n");
        screen_off_clamped = true;
        y1_sysfs_write("/proc/cpufreq/usb_raise_freq", "0\n");
        current_cpu_mode = -1;
        cpu_set_dual_core_locked(false);
        cpu_set_mode_locked(Y1_CPU_MODE_POWERSAVE);
        y1_sysfs_write("/proc/cpufreq/cpufreq_cur_freq", cpu_min_freq_str());
    } else {
        screen_off_clamped = false;
        if (saved_cpu1_online != -1) {
            cpu_set_dual_core_locked(saved_cpu1_online != 0);
            saved_cpu1_online = -1;
        }
        if (saved_cpu_mode != -1) {
            int restore = saved_cpu_mode;
            saved_cpu_mode = -1;
            current_cpu_mode = -1;
            y1_logf("[liby1-cpu] screen awake: restoring CPU mode %d\n", restore);
            cpu_set_mode_locked(restore);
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

