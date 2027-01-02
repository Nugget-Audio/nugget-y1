# Nugget OS Full-System QEMU Emulator (Innioasis Y1 & Y2)

Emulates the **entire Nugget OS system** under `qemu-system-arm` (`-M virt`) using the **Nugget 6.18.56 Linux kernel**, real PID 1 `initramfs` (`init`), virtual SDHCI MicroSD/eMMC storage (`/dev/mmcblk0` + `/dev/mmcblk1`), `virtio-gpu-pci` (`/dev/fb0` at 480×360), `virtio-keyboard-pci` (`/dev/input/event0`), and `virtio-sound-pci` (`/dev/snd/pcmC0D0p`), with a live **Y1 / Y2 switcher** in the browser UI.

## Prerequisites (WSL / Linux)
```bash
sudo apt update && sudo apt install -y qemu-system-arm python3 e2fsprogs unzip
```

## Build the Nugget 6.18.56 QEMU Kernels
The QEMU kernels are built from the exact same Nugget 6.18.56 Y1/Y2 kernel trees with `kernels/common/nugget-qemu.config` overlaid:
```bash
./kernels/build_kernel.sh --device y1 --qemu   # -> kernels/out/y1-qemu/zImage
./kernels/build_kernel.sh --device y2 --qemu   # -> kernels/out/y2-qemu/zImage
# or both at once:
./kernels/build_kernel.sh --device all --qemu
```
(`run_emu.sh` will also auto-build the active device's QEMU kernel on first launch if missing.)

## Usage
```bash
# Boot full Nugget OS on Innioasis Y1 (default)
./tools/qemu_emu/run_emu.sh

# Boot full Nugget OS on Innioasis Y2
./tools/qemu_emu/run_emu.sh y2

# Boot with a specific default player on the staged SD card
./tools/qemu_emu/run_emu.sh y1 --player meui
./tools/qemu_emu/run_emu.sh y2 --player configapp

# Boot with a custom SD card directory or raw .img
./tools/qemu_emu/run_emu.sh y1 --sd /path/to/sdcard_dir_or_img

# Rebuild the staged SD card image from dist/allsdcard.zip
./tools/qemu_emu/run_emu.sh --rebuild-sd

# Test First-Time Setup (FTU) / recovery with a blank SD card
./tools/qemu_emu/run_emu.sh --empty-sd
```
Then open **`http://127.0.0.1:8765`** in your browser.

## Live Y1 / Y2 Switcher
Use the **Innioasis Y1 / Innioasis Y2** switcher at the top of the web UI to swap hardware profiles on the fly:
- **Innioasis Y1**: `kernels/out/y1-qemu/zImage` (`6.18.56-nugget-y1`), 2× Cortex-A7, 512 MiB RAM, patched DTB (`innioasis,y1`), MicroSD on `mmcblk1`.
- **Innioasis Y2**: `kernels/out/y2-qemu/zImage` (`6.18.56-nugget-y2`), 4× Cortex-A7, 1024 MiB RAM, patched DTB (`innioasis,y2`), internal storage on `mmcblk0` + MicroSD on `mmcblk1`, plus Y2 dedicated Power button.

## Controls
- **Arrow Up / Down** or **Mouse Wheel**: Clickwheel Scroll
- **Enter**: Select
- **Esc / Backspace**: Menu / Back
- **Space**: Play / Pause
- **Arrow Left / Right**: Previous / Next
- **P**: Power button (Y2)
