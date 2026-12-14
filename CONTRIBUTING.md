# Contributing to Nugget Y1

## Repository Layout
- `liby1/` — Shared hardware abstraction, IPC, audio/BT, and accessibility library (`liby1.a` / `liby1.so`)
- `configapp/` — System settings, Software/Applets/Modules launcher (`/.system/configapp/`)
- `meui/` — Standalone media player (`/.meui/`)
- `browser/` — WPE WebKit browser applet (`/.applet/browser/`)
- `modules/` — `nugget-modd` (Lua 5.4 background daemon) & built-in self-contained modules (`/.modules/`)
- `applets/` — SimpleApplet plugins (`/.applet/<name>/`)
- `initramfs/` — PID 1 init & boot image packaging
- `tools/qemu_emu/` — Local ARM QEMU emulator + web framebuffer viewer (`http://127.0.0.1:8765`)
- `docs/` — Developer guides (`MODULES.md`, `APPLET.md`, etc.)

## Building
Use either the top-level `Makefile` (fast incremental builds) or `./build.sh` (full firmware + SD card packaging):

```bash
# Fast incremental userspace build & stage
make stage

# Build a single component
make configapp
./build.sh --only-configapp
./build.sh --only-modules

# Full clean rebuild
./build.sh --clean

# Run syntax & manifest checks
make check
```

## Testing in QEMU
```bash
bash tools/qemu_emu/run_emu.sh configapp
bash tools/qemu_emu/run_emu.sh meui
bash tools/qemu_emu/run_emu.sh browser
```
Then open `http://127.0.0.1:8765` in your browser.

## Pull Request & Repo Hygiene
1. Never commit `dist/`, `build/`, `*.img`, `*.zip`, `*.o`, `*.so`, `build.conf`, `dist.conf`, or module runtime files (`config.ini`, `module.log`, `queue.json`, `history.csv`).
2. Use **official Lucide SVG icons** in ConfigApp/MeUI/Browser — never hand-author SVGs.
3. Run `make check` and verify UI changes in QEMU before opening a PR.
