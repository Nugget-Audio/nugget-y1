# Nugget Multi-Device Support (`devices/`)

Nugget supports multiple Innioasis players (Y1, Y2, Y3, ...) in a single repository behind one shared C API (`liby1.h`).

## How Cross-Device Compatibility Works

1. **One Shared App API (`liby1/include/liby1.h`):**
   - Apps (MeUI, ConfigApp, PodBox, Rockbox, Applets) link against `liby1` and query runtime hardware properties (`y1_fb_width()`, `y1_fb_height()`, `y1_device_id()`, `y1_device_name()`) instead of hardcoding device-specific paths or resolutions.
2. **Per-Device Hardware Backends (`liby1/src/platform/<device>/`):**
   - Build `liby1` for a target device with `make -C liby1 DEVICE=<dev>`.
   - `liby1/Makefile` automatically uses `liby1/src/platform/<dev>/y1_<subsystem>.c` whenever present (`y1_display.c`, `y1_audio.c`, `y1_input.c`, `y1_bt.c`, `y1_wifi.c`, `y1_cpu.c`, `y1_usb.c`, `y1_tuner.c`) and falls back to `liby1/src/` for shared modules (`y1_core.c`, `y1_ipod_sync.c`, `y1_modules.c`, `y1_a11y.c`, `y1_kbd.c`).
3. **Per-Device Packaging (`devices/<device>/device.conf` & `build.sh --devices`):**
   - Add `devices/<dev>/device.conf` with SoC, toolchain, display dimensions, and archive names.
   - Add a `<dev>)` branch in `build.sh` under the `DIST_DEVICES` loop (`./build.sh --dist --devices "y1 y2"`).
4. **Web Installer & GitHub Pages (`landingsite/setup/shared/catalog.json`):**
   - Add the device under `devices` in `catalog.json` with `"status": "supported"` once release assets are published.
