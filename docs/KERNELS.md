# Nugget Kernels (Linux 6.18.56 — Nugget OS 3.0.0)

🌐 [한국어](kr/KERNELS.md) | **English**

Nugget OS **3.0.0** ships dedicated **Nugget Kernels** for each supported Innioasis player, built from the same upstream **Linux 6.18.56** base and tuned specifically for **long-term stability**, **clean standard Linux interfaces**, and **maximum battery life** during continuous audio playback and deep standby.

> **Licensing Boundary:** Nugget userspace and InniLib are MIT-licensed (`LICENSE`). All Linux kernel patches, drivers, configs, and Device Tree sources under `kernels/` are licensed under **GPL-2.0-only** (`kernels/LICENSE`).

---

## 1. Device Matrix

| Property | Nugget Y1 Kernel | Nugget Y2 Kernel |
| :--- | :--- | :--- |
| **Directory** | `kernels/y1/` | `kernels/y2/` |
| **Upstream Base** | Linux 6.18.56 (`Y1Linux` heritage) | Linux 6.18.56 (`Y2Linux` heritage) |
| **Target SoC** | MediaTek MT6572 (2× Cortex-A7) | MediaTek MT6582 (4× Cortex-A7) |
| **PMIC / Combo** | MT6323 PMIC + MT6627 Wi-Fi/BT/FM | MT6323 PMIC + MT6627 Wi-Fi/BT/FM |
| **Audio Hardware** | MT6572 AFE + MT6323 Codec (ALSA Playback + Capture + HW Transparency) | MT6582 AFE + CS43131 DAC + AW87559 Speaker (ALSA PCM) |
| **Display** | SimpleFB/Y1 FB + Mali-400 Lima (480×360, RGB565) | MTK DRM/DSI + fbdev emulation (GC9503V & ST7701S, 480×360) |
| **Backlight** | `y1-backlight` (MT6323 4-ISINK, 0–255 extended step+duty) | `y2-backlight` (PWM / PMIC) |
| **Input** | `apt32f-wheel` + keypad + `y1-pmic-keys` (Center + ACCDET MFB) | `apt32f-wheel` + keypad + PMIC keys + regulator haptics |
| **USB Gadget** | MT6572 MUSB + Inventra HSDMA + ConfigFS (MSC, iPod VPD, ACM, FunctionFS ADB) | MT6582 MUSB + ConfigFS + `raw-gadget` |
| **Connectivity** | MT6572/MT6627 CONSYS (`hci0` Bluetooth + `wlan0` cfg80211) | MT6582/MT6627 CONSYS (`hci0` Bluetooth + `wlan0` cfg80211) |
| **Kernel Config** | `kernels/y1/config/nugget-y1.config` | `kernels/y2/config/nugget-y2.config` |
| **Device Tree** | `kernels/y1/dts/innioasis-y1.dts` | `kernels/y2/dts/innioasis-y2-production.dts` |
| **Local Version** | `-nugget-y1` | `-nugget-y2` |

---

## 2. Nugget Y1 Platform Drivers (`kernels/y1/platform/`)

| Driver | Hardware Block | Exposed Interfaces & Behavior |
| :--- | :--- | :--- |
| `y1_audio.c` | MT6572 AFE (`0x11140000`) + MT6323 PMIC DAC/ADC | ALSA card `y1audio`: `/dev/snd/pcmC0D0p` (44.1/48 kHz S16LE playback), `/dev/snd/pcmC0D0c` (8/16/32/48 kHz S16LE mic capture), `/dev/snd/controlC0` (`Master Playback Volume`, `Headphone PGA Index` L/R 0..7 with 1-step depop ramp, `Speaker Playback Switch`, `Transparency Switch`, `Transparency Volume`, `Capture Source`, `Capture PGA`), `/proc/y1_audio` debug dump. |
| `y1_pmic_keys.c` | MT6323 PWRKEY + ACCDET + MT6572 EINT16 | `y1-pmic-keys` (`KEY_ENTER` Center Select with EINT16 hardware wakeup IRQ for real Linux suspend), `ACCDET` (`KEY_PLAYPAUSE` wired headset MFB with 32 kHz clock ungate & ~12 ms debounce), `/proc/y1_jack` (`0`=unplugged, `1`=headset w/ mic, `2`=headphones). |
| `y1_backlight.c` | MT6323 4-ISINK (`0x330..0x356`) | `/sys/class/backlight/y1-backlight` (`0..255`): `0`=off, `1..15`=ultra-dim (4 mA), `16..220`=linear standard (8–16 mA), `221..255`=high-brightness boost (20–24 mA). |
| `y1_cpufreq.c` | MT6572 INFRACFG `TOP_CKDIV1` + APMIXEDSYS | `/sys/devices/system/cpu/cpu0/cpufreq/` (`y1-cpufreq`): OPP table `299000 494000 598000 747500 1001000 1196000 1300000` kHz, governors `userspace`, `powersave`, `ondemand`, `performance`, `conservative`, `schedutil`. |
| `y1_battery.c` | MT6323 AUXADC ch7 + Linear Charger | `/sys/class/power_supply/battery` & `usb`, 4× oversampled VBAT, IR-drop compensation, monotonic rate-limited SOC, `fast_charge` (450/800 mA) and `charge_enable` sysfs attributes, 16 s hardware charger WDT petted every 2 s. |
| `y1_usb.c` | MT6572 MUSB (`0x11100000`) + PHY (`0x11110800`) | Peripheral-mode `musb-hdrc.1.auto` with Inventra TX HSDMA + double-FIFO RX PIO, disconnect-safe DMA IRQ gating, ConfigFS (`mass_storage`, `acm`, `ffs.adb`). |
| `y1_ipod_vpd.c` | Built-in `f_mass_storage` EVPD hook (`05-ipod-vpd-inquiry.patch`) | `/proc/y1_ipod_vpd`: write `"on <serial> <guid>"` or `"off"`. Serves standard Apple INQUIRY (`"Apple   iPod            1.62"`) and EVPD pages `0x00`, `0x80` (Unit Serial Number), `0xC0`, and `0xC2..0xFF` (`SysInfoExtended` XML). |
| `connectivity/` | MT6572 SPM/INFRACFG/BTIF + MT6627 CONSYS (`18070000.consys`) | Deferred activation via `/sys/devices/platform/soc/18070000.consys/activate` (`echo 1`), exposing standard Linux Bluetooth `hci0` (`/sys/class/bluetooth/hci0`) and `cfg80211` Wi-Fi `wlan0`. Includes resilient `runtime_suspend` teardown so PM runtime never locks out Bluetooth. |
| `apt32f-wheel.c` | APT32F Capacitive Wheel (`i2c-1 @ 0x51`) | Standard `evdev` clickwheel events + 8-pad smooth scrolling interface at `/proc/y1_wheel_pads`. |
| `y1_fb.c` | MT6572 Display OVL/RDMA0 | 480×360 RGB565 `/dev/fb0`, dynamic refresh control (`/proc/y1_refresh`), and eco mode (`/proc/dispsys/eco_mode`). |

---

## 3. Kernel Patches Queue (`kernels/y1/patches/`)

- `0001-arm-allow-explicit-virt-ext-disable.patch` — Clean ARMv7 boot on MediaTek LK without HYP mode.
- `0002-y1-head-S-wdt-stop.patch` — Disables preloader watchdog during early kernel decompression.
- `0003-y1-inventra-dma.patch` — Enables Mentor Inventra HSDMA for `Y1_PLATFORM`.
- `0004-y1-musb-gadget-fixes.patch` — Zero-length DMA guard, unmap fix, RX FIFO preserve on ep restart, and `MUSB_DMA_STATUS_BUS_ABORT` handling.
- `0005-y1-mt6323-rtc.patch` — MT6323 RTC year/epoch compatibility.
- `05-ipod-vpd-inquiry.patch` — Routes 16-bit SCSI INQUIRY / EVPD requests in `f_mass_storage.c` to `y1_ipod_vpd_inquiry()`.

---

## 4. Stability & Battery-Life Tuning (`kernels/common/nugget-common.config`)

1. **Tickless Idle & Low Timer Overhead (`CONFIG_NO_HZ_IDLE=y`, `CONFIG_HZ_100=y`)** — Minimizes timer wakeups during screen-off audio playback and deep idle.
2. **CPU Frequency Scaling & Thermal Protection (`CONFIG_CPU_FREQ`, `CONFIG_CPU_IDLE`, `CONFIG_THERMAL`)** — Locks cleanly at 299 MHz during single-core playback while protecting against thermal runaway during charging.
3. **Real Suspend & Hardware Wakeup (`CONFIG_PM`, `CONFIG_SUSPEND`)** — True Linux `mem` / `freeze` sleep woken by MT6323 PWRKEY EINT16 IRQ without legacy Android `earlysuspend`.
4. **Watchdog & Crash Telemetry (`CONFIG_MEDIATEK_WATCHDOG`, `CONFIG_PANIC_TIMEOUT=5`, `CONFIG_PSTORE_RAM`)** — Hardware watchdog prevents hangs; panics auto-reboot after 5 s and persist logs across reboots in `ramoops` (`/sys/fs/pstore`, `0x9de00000`).
5. **Minimal Footprint (`CONFIG_CC_OPTIMIZE_FOR_SIZE`, `CONFIG_DEBUG_INFO_NONE`)** — Fast cold boot and maximum free RAM for audio buffers, Rockbox TagCache, and album art.

---

## 5. Building Nugget Kernels

`kernels/build_kernel.sh` downloads and verifies `linux-6.18.56.tar.xz` (or clones via `--git`), applies each device's patch queue, overlays platform/audio drivers and DTS, compiles `zImage` + DTB, and packs a flashable MTK boot image:

```bash
# Build Nugget Y1 kernel -> kernels/out/y1/boot_nugget_y1.img
./kernels/build_kernel.sh --device y1

# Build Nugget Y2 kernel -> kernels/out/y2/boot_nugget_y2.img
./kernels/build_kernel.sh --device y2

# Embed Nugget initramfs into the kernel image
./kernels/build_kernel.sh --device y1 --initramfs ramdisk_nugget.img

# Build both Y1 and Y2 kernels
./kernels/build_kernel.sh --device all
```

---

## 6. Legacy Y1 3.4 Kernel Fallback

When booted on a legacy stock Android 3.4.67 kernel, **InniLib 2.0** detects the kernel flavor at runtime (`inni_kernel_is_nugget() == false`) and transparently falls back to `/dev/graphics/fb0`, `/dev/eac`, `/sys/class/leds/lcd-backlight`, `/dev/stpbt`, and `/sys/class/android_usb/android0`.
