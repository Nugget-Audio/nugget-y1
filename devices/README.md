# Nugget Multi-Device Support (`devices/`)

Nugget OS supports multiple Innioasis players (**Y1**, **Y2**, and future models) in a single repository using **Nugget Kernels (`kernels/<device>/`)** and one unified pure-C HAL (**InniLib**, `innilib/`).

## Adding a New Innioasis Device

1. **Kernel Recipe (`kernels/<device>/`):**
   - Add `config/nugget-<device>.config`, `dts/innioasis-<device>.dts`, `patches/`, and platform drivers, then register a `build_<device>_kernel()` target in `kernels/build_kernel.sh`.
2. **InniLib Backend (`innilib/src/backends/backend_<device>.c`):**
   - Implement `inni_backend_fill_<device>()` with the device's default sysfs paths, SoC name, CPU core count, and capability flags (`struct inni_device_caps`), and register its Device Tree `compatible` string in `innilib/src/backends/inni_backend.c`.
   - Apps linked against `libinni` require **zero source changes** — they query `inni_get_caps()`, `inni_fb_width()`, `inni_fb_height()`, and `inni_device_id()` at runtime.
3. **Device Config (`devices/<device>/device.conf`):**
   - Define `DEVICE_ID`, `DEVICE_NAME`, `SOC`, `DISPLAY_WIDTH/HEIGHT/DPI`, `KERNEL_NAME`, `BOOT_IMG`, and archive names.
4. **Release Packaging (`build.sh --dist --devices "y1 y2 ..."`):**
   - Add a `<device>)` branch in `build.sh`'s `DIST_DEVICES` loop.
