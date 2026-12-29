🌐 [한국어](kr/POWER_MANAGEMENT.md) | **English**

# Power Management (Nugget OS 3.0.0 — Linux 6.18.56 & InniLib 2.0)

This document describes CPU frequency scaling, sleep/suspend states, battery fuel gauging, and charging control in **Nugget OS 3.0.0**.

---

## 1. Nugget 6.18 Sleep & Suspend Architecture

Unlike legacy Android 3.4.67 (`earlysuspend` / `/sys/power/wake_lock`), Nugget Kernels (Linux 6.18.56) use clean standard Linux power management:

```mermaid
stateDiagram-v2
    [*] --> Active: Display ON, user CPU mode active
    Active --> ScreenOffPlayback: inni_display_enter_early_suspend()\n(BL=0, FBIOBLANK, wheel sleep, 299MHz clamp)
    ScreenOffPlayback --> RealSleep: inni_power_set_idle_sleep(true)\n("mem" / "freeze" -> /sys/power/state)
    RealSleep --> Active: MT6323 PWRKEY EINT16 Wake IRQ\n+ inni_display_exit_early_suspend()
    ScreenOffPlayback --> Active: User input / USB plug\n+ inni_display_exit_early_suspend()
```

- **Screen-Off Audio Playback (`inni_display_enter_early_suspend()`):**
  - Sets backlight to `0`, blanks display via `FBIOBLANK` (`FB_BLANK_POWERDOWN`), disables 8-pad wheel polling and touch scanning, and applies screen-off CPU clamp (`299 MHz`) while keeping audio playback running smoothly.
- **Real Linux Sleep (`inni_power_set_idle_sleep(true)`):**
  - Triggered only when playback, FM, Transparency Mode, Recording, BT Receiver, and USB Mass Storage are all idle.
  - Writes `"mem"` (fallback `"freeze"`) to `/sys/power/state` synchronously; the device wakes cleanly via the **MT6323 PWRKEY EINT16 hardware wakeup IRQ** (`y1_pmic_keys.c`, Center Select button).
- **Tickless Idle (`CONFIG_NO_HZ_IDLE=y`, `CONFIG_HZ_100=y`):**
  - Reduces timer wakeups during screen-off playback for ~26h battery life on Y1 at 299 MHz.

---

## 2. CPU Frequency Scaling & Strict Mode Enforcement

### 2.1 Kernel Driver (`y1-cpufreq`)
- Sysfs path: `/sys/devices/system/cpu/cpu0/cpufreq/`
- MT6572 OPP table: `299000 494000 598000 747500 1001000 1196000 1300000` kHz
- Governors: `userspace`, `powersave`, `ondemand`, `performance`, `conservative`, `schedutil`

### 2.2 InniLib CPU Modes (`enum inni_cpu_mode_id`)

| Mode | Constant | Behavior |
| :--- | :--- | :--- |
| Dynamic | `INNI_CPU_MODE_DYNAMIC` (`0`) | `ondemand` governor (`299 MHz` – `dynamic_max_mhz`, default `1001 MHz`) |
| Powersave | `INNI_CPU_MODE_POWERSAVE` (`1`) | Strict `299 MHz` (`userspace` governor set before tightening `scaling_min_freq` / `scaling_max_freq` / `scaling_setspeed`) |
| Balanced | `INNI_CPU_MODE_BALANCED` (`2`) | Fixed `1001 MHz` (`performance`) |
| Performance | `INNI_CPU_MODE_PERFORMANCE` (`3`) | Fixed `1196 MHz` (`performance`) |
| Turbo | `INNI_CPU_MODE_TURBO` (`4`) | Fixed `1300 MHz` (`performance`) |

### 2.3 Fixed-Frequency Guarantee (Nugget OS 3.0.0)
- `inni_cpu.c` probes live sysfs (`scaling_governor` / `scaling_max_freq`) and `/mnt/sdcard/.system/configapp/settings.conf` whenever saving mode prior to `inni_cpu_set_screen_off_clamp()` or `inni_cpu_boost_for_conversion()`, ensuring a user-selected **299 MHz Powersave** mode is never overwritten with `ondemand` on screen wake or USB detach.
- `meui` checks the user's `cpu_mode` preference before applying UI burst scaling; explicit fixed modes (`1..4`) are strictly preserved.
- On kernels with `CONFIG_HOTPLUG_CPU=n`, `inni_cpu_set_dual_core(false)` pins workloads to CPU0 via `sched_setaffinity()` so CPU1 remains in WFI.

---

## 3. Battery Fuel Gauge & Charger (`y1_battery.c`)

- Exposes `/sys/class/power_supply/battery` (`capacity`, `voltage_now`, `status`, `fast_charge`, `charge_enable`) and `/sys/class/power_supply/usb` (`online`).
- Uses 4× oversampled MT6323 AUXADC ch7 (`BATSNS`), IR-drop compensation (`180 mV` @ 450 mA, `280 mV` @ 800 mA), EMA smoothing, and monotonic rate-limited SOC so battery percentage never jumps on plug/unplug.
- `inni_power_set_fast_charge(bool)` toggles 450 mA vs 800 mA charging; `inni_power_set_charge_limit(pct)` halts charging at the configured threshold with 5% hysteresis.

---

## 4. Watchdog & Crash Telemetry

- Hardware watchdog (`mtk-wdt`, 15 s timeout) prevents silent lockups.
- `CONFIG_PANIC_TIMEOUT=5` + `CONFIG_PSTORE_RAM` (`ramoops@9de00000`, 1 MB) automatically reboots on kernel panic and preserves logs in `/sys/fs/pstore/`.

---

## 5. Legacy Linux 3.4.67 Fallback

On legacy 3.4 kernels (`!inni_kernel_is_nugget()`), InniLib automatically falls back to Android `/sys/power/wake_lock`, `/sys/power/autosleep`, `/sys/power/dpidle_state`, and `/sys/devices/platform/mt-pmic/pmic_access`.
