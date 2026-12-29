# Nugget OS 3.0.0 System Architecture

🌐 [한국어](kr/ARCHITECTURE.md) | **English**

Nugget OS **3.0.0** separates **device-specific Linux 6.18.56 kernels** from a **single, portable pure-C userspace** using **InniLib 2.0** as the hardware abstraction boundary.

---

## 1. Layered Architecture

```
+-----------------------------------------------------------------------------+
|                    Userspace Software & Ecosystem (MIT)                     |
|  MeUI  |  Rockbox (Y1:310, Y2:311)  |  ConfigApp  |  Browser  |  Applets    |
|                    Background Lua Modules (nugget-modd)                     |
+-----------------------------------------------------------------------------+
|                       InniLib 2.0 Pure-C HAL (MIT)                          |
|   innilib.h (inni_*)  +  inni_get_caps()  +  liby1.h Compat Shim            |
|   Backends: y1-nugget | y1-legacy | y2-nugget | generic-linux               |
+-----------------------------------------------------------------------------+
|                        PID 1 Initramfs (/init, MIT)                         |
|   Mounts /mnt/sdcard (& /mnt/internal on Y2), lo up, activates CONSYS,      |
|   USB gadget (MSC/iPod/ACM/ADB), FTU/update gate, launches default player   |
+-----------------------------------------------------------------------------+
|                   Nugget Kernels — Linux 6.18.56 (GPLv2)                    |
|   Y1: kernels/y1/ (MT6572 + MT6323 + MT6627: ALSA DL1/VUL, ACCDET, VPD)     |
|   Y2: kernels/y2/ (MT6582 + MT6323 + MT6627 + CS43131 + AW87559)            |
|   Tuned for stability (watchdog, pstore) & battery (NO_HZ, SPM, DVFS)       |
+-----------------------------------------------------------------------------+
```

---

## 2. Boot & Runtime Lifecycle (Nugget OS 3.0.0)

1. **MediaTek Bootloader (LK)** loads `boot_nugget_<dev>.img` (`zImage-dtb` + initramfs).
2. **Nugget Kernel (Linux 6.18.56)** initializes clocks, PWRAP/MT6323 PMIC, framebuffer (`/dev/fb0`), extended backlight (`y1-backlight`/`y2-backlight`), input (`apt32f-wheel`, keypad, `y1-pmic-keys` + ACCDET), storage (`mmc0`/`mmc1`), ALSA audio (`pcmC0D0p`/`pcmC0D0c`), MUSB peripheral (`musb-hdrc.1.auto`), `y1-cpufreq`, `y1-battery`, and watchdog.
3. **PID 1 (`/init`)**:
   - Mounts `/mnt/sdcard` (vfat with `utf8,shortname=mixed,umask=0000`) and `/mnt/internal` on Y2.
   - Verifies `/mnt/sdcard/.system` + `VERSION` (`is_system_ready_to_boot()`) and links `/.rockbox -> /mnt/sdcard/.rockbox`.
   - Brings up loopback `lo` (required for ADB/local IPC) and activates MT6627 CONSYS (`/sys/devices/platform/soc/18070000.consys/activate`) now that `/mnt/sdcard/.system/firmware` is available, bringing up `hci0` and `wlan0`.
   - Starts `nugget-modd` (background Lua module daemon) and launches the configured default player (`rockbox`, `meui`, or `configapp`).
4. **InniLib 2.0** runs `init_backend_once()` on first call, probing `/proc/device-tree/compatible`, sysfs, and `uname()` to select the exact runtime backend (`y1-nugget`, `y1-legacy`, `y2-nugget`, or `generic-linux`).

---

## 3. USB Gadget Modes (ConfigFS + FunctionFS)

Nugget OS 3.0.0 uses Linux 6.18 ConfigFS (`/sys/kernel/config/usb_gadget/nugget`, bound to `musb-hdrc.1.auto`) with four mutually-aware modes:

| Mode | VID:PID | Functions | Notes |
| :--- | :--- | :--- | :--- |
| **Standard Mass Storage** | `0e8d:0001` | `mass_storage.usb0` | Exposes MicroSD (`lun.0`) + optional secondary partition (`lun.1`). |
| **Apple iPod 5.5G Mode** | `05ac:1209` | `mass_storage.usb0` (1 LUN) | `bmAttributes=0xc0`, `bMaxPacketSize0=0x40`, `/proc/y1_ipod_vpd` EVPD (`0x00`, `0x80`, `0xC0`, `0xC2..`). |
| **USB Serial Console** | `0e8d:2007` | `acm.usb0` | Exposes `/dev/ttyGS0` interactive root shell; blocks mass storage while active. |
| **ADB Debugging** | `18d1:4e11` (or `0e8d:201c` w/ ACM) | `ffs.adb` (+ optional `acm.usb0`) | Mounts `functionfs` at `/dev/usb-ffs/adb` and runs `/mnt/sdcard/.system/bin/adbd` (`nugget-adbd`). |

---

## 4. Repository Layout

| Path | License | Purpose |
| :--- | :--- | :--- |
| `kernels/y1/`, `kernels/y2/` | GPL-2.0-only | Nugget Linux 6.18.56 kernel configs, DTS, patches, platform drivers, `build_kernel.sh`. |
| `innilib/` | MIT | InniLib 2.0 unified HAL (`innilib.h`, `liby1.h` shim, `backends/`, `inni_*.c`). |
| `liby1/` | MIT | Thin compatibility wrapper forwarding to `innilib/`. |
| `devices/y1/`, `devices/y2/` | MIT | Per-device metadata (`device.conf`) for packaging. |
| `initramfs/` | MIT | PID 1 init binary (`init.c`). |
| `meui/`, `configapp/`, `browser/`, `applets/`, `modules/` | MIT | Native pure-C Nugget apps, WPE browser, applets, and Lua module daemon. |
| `docs/`, `docs/kr/` | MIT | Standardized English & Korean documentation. |
