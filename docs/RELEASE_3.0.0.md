# Nugget OS 3.0.0 Release Notes

**Release Version:** `3.0.0`  
**Kernel Baseline:** Nugget Kernels — Linux `6.18.56` (`-nugget-y1` & `-nugget-y2`)  
**HAL / SDK:** InniLib `2.0` (`libinni.a` / `libinni.so`, with full `liby1.h` compatibility shim)  
**Supported Devices:** Innioasis Y1 (MT6572) & Innioasis Y2 (MT6582)

---

## Highlights of Nugget OS 3.0.0

Nugget OS 3.0.0 is the first unified multi-device release moving from legacy Android 3.4.67 to dedicated, mainline-derived **Nugget Kernels (Linux 6.18.56)** and the unified **InniLib 2.0** pure-C HAL.

### 1. New Dedicated Nugget Kernels (Linux 6.18.56)
- **Unified Upstream Base**: Both Y1 (`kernels/y1/`) and Y2 (`kernels/y2/`) run Linux 6.18.56 with shared stability and battery-life tuning (`NO_HZ_IDLE`, `HZ=100`, hardware watchdog, `PANIC_TIMEOUT=5`, `ramoops` `/sys/fs/pstore`).
- **Native Y1 Platform Drivers (`kernels/y1/platform/`)**:
  - `y1_audio.c`: Native ALSA PCM playback (`/dev/snd/pcmC0D0p`) **and** microphone capture (`/dev/snd/pcmC0D0c`), exact lockstep MT6572 AFE + MT6323 DAC/UL-ADC init, pop-free 1-step `"Headphone PGA Index"` (L/R 0..7), `"Capture Source"` (Internal / Headset Mic), `"Capture PGA"`, and hardware `"Transparency Switch"` / `"Transparency Volume"`.
  - `y1_pmic_keys.c`: MT6323 PWRKEY Center Select with EINT16 hardware wakeup IRQ, full MT6323 ACCDET clock/FSM initialization for wired headset Multi-Function Button (MFB), and `/proc/y1_jack` jack/headset state reporting.
  - `y1_backlight.c`: Full 0–255 extended-range 4-ISINK PWM backlight (`1..15` ultra-dim, `16..220` standard curve, `221..255` high-brightness boost).
  - `y1_cpufreq.c`: MT6572 cpufreq driver (`299`–`1300 MHz` OPP table) with glitch-free `TOP_CKDIV1` scaling.
  - `y1_battery.c`: MT6323 AUXADC fuel gauge with 4× oversampling, IR-drop compensation, monotonic rate-limited SOC, and active charger sequencer (`fast_charge` / `charge_enable`).
  - `y1_usb.c` + `y1_ipod_vpd.c`: MT6572 MUSB peripheral glue with Inventra HSDMA, ConfigFS Mass Storage / CDC-ACM / FunctionFS ADB, and built-in Apple iPod 5.5G SCSI EVPD responder (`/proc/y1_ipod_vpd`, pages `0x00`, `0x80`, `0xC0`, `0xC2..0xFF`).
  - `connectivity/`: MT6572/MT6627 CONSYS driver exposing standard Linux Bluetooth (`hci0`) and `cfg80211` Wi-Fi (`wlan0`), with resilient runtime PM teardown.
  - `apt32f-wheel.c`: Capacitive clickwheel input + 8-pad smooth scrolling (`/proc/y1_wheel_pads`).
- **Y2 Platform Support (`kernels/y2/`)**: MT6582 quad-core, CS43131 hi-fi DAC, AW87559 speaker amp, GC9503V/ST7701S DRM/fbdev display, internal storage + microSD.

### 2. InniLib 2.0 Pure-C HAL (`innilib/`)
- **Runtime Device & Kernel Auto-Detection**: Probes `/proc/device-tree/compatible`, sysfs, and `uname()` to select `y1-nugget`, `y1-legacy`, `y2-nugget`, or `generic-linux` automatically (`inni_get_caps()`, `inni_kernel_is_nugget()`).
- **Pure-C ALSA Audio (`inni_audio.c`)**: Zero `libasound` dependency; direct `SNDRV_PCM_IOCTL_*` playback and capture, L/R `"Headphone PGA Index"`, hardware Transparency Mode, and system-wide Accessibility DSP (`inni_a11y.c`).
- **Standard Linux HCI Bluetooth (`inni_bt.c`)**: Uses `AF_BLUETOOTH` `HCI_CHANNEL_USER` on `hci0` (zero BlueZ dependency) with NEON-optimized `libfdk-aac` CBR 256 kbps A2DP, AVRCP 1.4+ Absolute Volume, Receiver mode, HFP/SCO, HID remotes, and BLE GATT.
- **USB ConfigFS & FunctionFS (`inni_usb.c`, `configapp`)**: Native ConfigFS Mass Storage, Apple iPod 5.5G spoofing (`05ac:1209`, VPD `0x00`/`0x80`/`0xC0`/`0xC2..`), CDC-ACM serial console, and FunctionFS ADB via `nugget-adbd` (`/mnt/sdcard/.system/bin/adbd`).
- **Strict CPU Frequency Enforcement (`inni_cpu.c`, `meui`)**: Screen-off clamp, conversion boost, and MeUI UI bursts preserve user-selected fixed frequencies (such as 299 MHz Powersave) without silently reverting to `ondemand`.
- **Direct 0–255 Backlight Mapping (`inni_display.c`, Rockbox `backlight-unix.c`)**: Eliminates legacy double-mapping on Nugget 6.18 and fixes upward brightness slider updates in Rockbox.
- **Safe USB Detach**: Excludes runtime logs/state files from `.system` modification hashes and avoids unsafe `BLKFLSBUF` on mounted 6.18 partitions so unplugging USB never triggers false reboots or crashes.

### 3. Userspace & Ecosystem
- **PID 1 Init (`initramfs/init.c`)**: Mounts `/mnt/sdcard` (and `/mnt/internal` on Y2), brings up `lo` loopback, activates MT6627 CONSYS after firmware mount, starts `nugget-modd`, and launches the configured default player.
- **Multi-Device Rockbox**: Target `310` (Y1) and Target `311` (Y2) both link directly against `innilib/`.
- **Native Apps**: MeUI, ConfigApp, WPE Browser, SimpleApplet plugins, and `nugget-modd` Lua modules all migrated to `innilib.h`.
