<img width="1440" height="1080" alt="hero1" src="https://github.com/user-attachments/assets/10e1d348-e75f-4271-a893-6ff63120375e" />

🌐 [한국어](krREADME.md) | **English**

# Nugget OS 3.0.0 for Innioasis (Y1, Y2 & Future Models)

[![Release: 3.0.0](https://img.shields.io/badge/Release-3.0.0-purple.svg)](docs/RELEASE_3.0.0.md)
[![License: MIT](https://img.shields.io/badge/Userspace%20%26%20InniLib-MIT-blue.svg)](LICENSE)
[![Kernel: GPL-2.0](https://img.shields.io/badge/Nugget%20Kernels-GPL--2.0--only-orange.svg)](kernels/LICENSE)
[![Devices](https://img.shields.io/badge/Devices-Innioasis%20Y1%20%7C%20Y2-brightgreen.svg)](devices/README.md)

**Nugget OS 3.0.0** is an open-source, pure-C custom Linux firmware and developer platform for **Innioasis** digital audio players (**Y1**, **Y2**, and future models). It replaces stock Android with dedicated **Nugget Kernels (Linux 6.18.56)** tuned for **stability and battery life**, unified behind **InniLib 2.0** — a single C hardware abstraction layer so apps run across Y1, Y2, and future hardware with minimal developer changes.

❤️ Support Developer 🌼
I am a solo developer which works on all software in the free time.
Don't donate much; $5 is lots!
https://ko-fi.com/cyw12

---

## Platform Overview

| Component | Innioasis Y1 | Innioasis Y2 | Future Models |
| :--- | :--- | :--- | :--- |
| **SoC / PMIC** | MediaTek MT6572 (Dual-core A7) + MT6323 + MT6627 | MediaTek MT6582 (Quad-core A7) + MT6323 + MT6627 | Auto-detected via Device Tree |
| **Nugget Kernel** | **Nugget Y1 Kernel** (`linux-6.18.56`, `kernels/y1/`) | **Nugget Y2 Kernel** (`linux-6.18.56`, `kernels/y2/`) | `kernels/<device>/` |
| **HAL / SDK** | **InniLib 2.0** (`innilib/`, `libinni.a` / `.so`) | **InniLib 2.0** (`innilib/`, `libinni.a` / `.so`) | **InniLib 2.0** (`generic-linux` fallback) |
| **Display** | 480×360 @ 165 DPI (`/dev/fb0`, 320×240 classic mode) | 480×360 @ 165 DPI (DRM/fbdev GC9503V & ST7701S) | Runtime `inni_fb_width()` / `height()` |
| **Audio I/O** | ALSA PCM Playback (`/dev/snd/pcmC0D0p`) & Capture (`/dev/snd/pcmC0D0c`), HW Transparency, legacy `/dev/eac` fallback | ALSA PCM + CS43131 DAC + AW87559 Speaker Amp | Standard ALSA PCM |
| **Input** | Capacitive Clickwheel (`apt32f-wheel`) + Buttons + ACCDET MFB (`/proc/y1_jack`) | Capacitive Clickwheel (`apt32f-wheel`) + Buttons + Haptics | Standard Linux `evdev` |
| **Connectivity** | Wi-Fi (`wlan0`) + Bluetooth Classic (`hci0` `HCI_CHANNEL_USER`, SBC/AAC) & BLE + FM | Wi-Fi + Bluetooth Classic & BLE + FM | Standard `cfg80211` / HCI |
| **USB Modes** | ConfigFS MSC, Apple iPod 5.5G EVPD (`/proc/y1_ipod_vpd`), CDC-ACM Serial, FunctionFS ADB (`nugget-adbd`) | ConfigFS MSC, iPod 5.5G, CDC-ACM, ADB | Standard USB ConfigFS |
| **Software** | MeUI, Rockbox (target `310`), ConfigApp, Browser, Applets, Lua Modules | MeUI, Rockbox (target `311`), ConfigApp, Applets, Lua Modules | Single binary via `inni_get_caps()` |

---

## Documentation Index

All English technical documentation lives in [`docs/`](docs/) (Korean translations in [`docs/kr/`](docs/kr/)):

- **[Release Notes (v3.0.0)](docs/RELEASE_3.0.0.md)** — Complete summary of Nugget OS 3.0.0, Linux 6.18.56 kernels, and InniLib 2.0 changes.
- **[Nugget Kernels (Y1 & Y2)](docs/KERNELS.md)** — Linux 6.18.56 architecture, platform drivers, sysfs/procfs interfaces, stability & battery-life tuning, and `kernels/build_kernel.sh`.
- **[InniLib Developer Guide](docs/INNILIB_GUIDE.md)** — Unified C HAL API (`innilib.h`), runtime `inni_get_caps()`, Y1/Y2 backend design, `liby1.h` compatibility shim, and porting new devices.
- **[System Architecture](docs/ARCHITECTURE.md)** — Full stack diagram from Nugget Kernels through InniLib to Software, Applets, and Lua Modules.
- **[Build Guide](docs/BUILD_GUIDE.md)** — Building Nugget Kernels, InniLib, MeUI, ConfigApp, Rockbox, and multi-device distributions (`--devices "y1 y2"`).
- **[Audio Subsystem](docs/AUDIO_SUBSYSTEM.md)** — Pure-C ALSA PCM (Nugget 6.18), legacy `/dev/eac` fallback, CS43131 DAC, Bluetooth A2DP/AVRCP Absolute Volume, and A11y DSP.
- **[Power Management](docs/POWER_MANAGEMENT.md)** — Tickless idle (`NO_HZ_IDLE`), CPU frequency scaling, core hotplug, deep sleep, watchdog, and `ramoops` telemetry.
- **[iPod 5.5G USB Mode & iTunes Sync](docs/IPOD_SYNC.md)** — Native `iTunesDB` / `ArtworkDB` / `.ithmb` support and USB ConfigFS / `raw-gadget`.
- **[Applets & SimpleApplet API](docs/APPLETS.md)** — Standalone applets and in-process `.so` plugins.
- **[Nugget Modules](docs/MODULES.md)** — Background Lua automation daemon (`nugget-modd`) and Takeover API.
- **[Accessibility](docs/ACCESSIBILITY.md)** — High contrast, reduce motion, font scaling, mono/balance audio DSP, and volume limits.
- **[On-Screen Keyboard](docs/KEYBOARD.md)** — Multi-layout / multi-language keyboard (EN / KO / ZH).
- **[Technical Findings](docs/TECHNICAL_FINDINGS.md)** — Hardware reverse-engineering notes and low-level register references.

---

## Quick Start (Developers)

```bash
# 1. Build InniLib + all Nugget userspace apps (MeUI, ConfigApp, Browser, Modules, Applets)
make

# 2. Build Nugget Y1 Kernel (Linux 6.18.56)
./kernels/build_kernel.sh --device y1

# 3. Build Nugget Y2 Kernel (Linux 6.18.56)
./kernels/build_kernel.sh --device y2

# 4. Build & package multi-device release archives
./build.sh --dist --devices "y1 y2"
```

---

## Licensing

- **Nugget Userspace, InniLib, MeUI, ConfigApp, Applets, Modules, Tools & Docs**: [MIT License](LICENSE).
- **Nugget Kernels (`kernels/`)**: [GNU General Public License v2.0 only](kernels/LICENSE) (derived from Linux 6.18.56, Y1Linux, and Y2Linux).
