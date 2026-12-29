# Nugget OS Build Guide

🌐 [한국어](kr/BUILD_GUIDE.md) | **English**

---

## 1. Prerequisites (Linux / WSL)

- Cross-compiler: `arm-linux-gnueabihf-gcc` (and `arm-linux-gnueabihf-g++` for NEON-tuned `libfdk-aac`)
- Build tools: `make`, `python3`, `bc`, `bison`, `flex`, `patch`, `curl`, `tar`, `xz-utils`, `zip`, `cpio`, `git`

```bash
sudo apt install gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf \
    make python3 bc bison flex patch curl xz-utils zip cpio git
```

---

## 2. Building Nugget Kernels (Linux 6.18.56)

```bash
# Nugget Y1 Kernel (MT6572) -> kernels/out/y1/boot_nugget_y1.img
./kernels/build_kernel.sh --device y1

# Nugget Y2 Kernel (MT6582) -> kernels/out/y2/boot_nugget_y2.img
./kernels/build_kernel.sh --device y2

# Both Y1 and Y2 kernels
./kernels/build_kernel.sh --device all

# Or via top-level Makefile
make kernel-y1
make kernel-y2
```

To embed a Nugget initramfs directly into the kernel image:
```bash
./kernels/build_kernel.sh --device y1 --initramfs ramdisk_nugget.img
./kernels/build_kernel.sh --device y2 --initramfs ramdisk_nugget.img
```

---

## 3. Building InniLib & Userspace Apps

```bash
# Build InniLib + ConfigApp + MeUI + Browser + Modules + Applets
make

# Build only InniLib (also updates liby1/ compat mirror)
make innilib
make liby1

# Build for a specific default device target
make DEVICE=y2 innilib
```

---

## 4. Full Packaging & Multi-Device Distribution (`build.sh`)

```bash
# Standard build (InniLib + rootfs + apps + boot image + SD archive)
./build.sh

# Build only InniLib
./build.sh --only-innilib

# Multi-device distribution into dist/y1/ and dist/y2/
./build.sh --dist --devices "y1 y2"

# Multi-device distribution + Innioasis Updater CE rom.zip
./build.sh --dist-iuce --devices "y1 y2"

# Interactive TUI configurator
./build.sh --gui
```

---

## 5. Building Rockbox (Y1 Target `310` & Y2 Target `311`)

Both Rockbox targets compile directly against `innilib/` from `!nugget/main/innilib`:

```bash
# Innioasis Y1 (target 310)
./tools/configure --target=310 --type=N
make -j$(nproc)

# Innioasis Y2 (target 311)
./tools/configure --target=311 --type=N
make -j$(nproc)
```

---

## 6. Repository Verification

```bash
make check
```
Verifies shell script syntax (`build.sh`, `kernels/build_kernel.sh`, `tools/qemu_emu/run_emu.sh`) and built-in Lua module manifests.
