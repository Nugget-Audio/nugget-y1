# Nugget Kernels (Linux 6.18.56)

Custom Linux 6.18.56 kernels for Innioasis digital audio players, engineered for **rock-solid stability** and **maximum battery life**.

> **License Notice:** While Nugget userspace, InniLib, MeUI, ConfigApp, and documentation are licensed under the **MIT License**, all Linux kernel drivers, patches, configurations, and Device Tree sources in `kernels/` are licensed under **GPL-2.0-only** (see [LICENSE](LICENSE)).

## Supported Devices

| Device | SoC | Kernel Config | Device Tree | Upstream Base |
|---|---|---|---|---|
| **Innioasis Y1** | MediaTek MT6572 (Dual-core Cortex-A7) + MT6323 + MT6627 | `kernels/y1/config/nugget-y1.config` | `kernels/y1/dts/innioasis-y1.dts` | Linux 6.18.56 |
| **Innioasis Y2** | MediaTek MT6582 (Quad-core Cortex-A7) + MT6323 + MT6627 + CS43131 | `kernels/y2/config/nugget-y2.config` | `kernels/y2/dts/innioasis-y2-production.dts` | Linux 6.18.56 |

## Nugget Stability & Battery-Life Design

1. **Tickless Idle & Low Timer Overhead (`NO_HZ_IDLE`, `HZ_100`)**: Minimizes timer wakeups during screen-off audio playback and deep idle.
2. **Real Suspend & CPU Power Gating (`PM`, `SUSPEND`, `CPU_IDLE`, `HOTPLUG_CPU`, `CPU_FREQ`)**: Supports single-core low-frequency playback and deep suspend-to-idle / SPM power gating.
3. **Hardware Watchdog & Crash Telemetry (`MEDIATEK_WATCHDOG`, `PANIC_TIMEOUT=5`, `PSTORE_RAM`)**: Prevents silent lockups and preserves last-boot crash logs across reboots via `ramoops`.
4. **Compact, Deterministic Footprint (`CC_OPTIMIZE_FOR_SIZE`, `DEBUG_INFO_NONE`)**: Fast cold boot and low RAM overhead so players have maximum memory for audio buffers and album art.
5. **Standard Linux Interfaces for InniLib**: Exposes standard `fbdev`/DRM, ALSA PCM, `evdev`, `sysfs` backlight/battery/CPUfreq, `rfkill`, `cfg80211`, HCI Bluetooth, and USB ConfigFS + `raw-gadget` so **InniLib** supports Y1, Y2, and future hardware with minimal platform code.

## Building

Upstream Linux 6.18.56 is fetched automatically (tarball with SHA-256 verification, or `--git` for `git clone --depth 1 --branch v6.18.56`):

```bash
# Build Nugget Y1 kernel + boot_nugget_y1.img
./kernels/build_kernel.sh --device y1

# Build Nugget Y2 kernel + boot_nugget_y2.img
./kernels/build_kernel.sh --device y2

# Build with a custom Nugget initramfs embedded
./kernels/build_kernel.sh --device y1 --initramfs ramdisk_nugget.img

# Build both Y1 and Y2 kernels
./kernels/build_kernel.sh --device all
```
