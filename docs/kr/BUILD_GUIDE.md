# Nugget OS 빌드 가이드

🌐 **한국어** | [English](../BUILD_GUIDE.md)

---

## 1. 사전 준비 사항 (Linux / WSL)

- 크로스 컴파일러: `arm-linux-gnueabihf-gcc` (NEON 최적화 `libfdk-aac` 빌드 시 `arm-linux-gnueabihf-g++` 포함)
- 빌드 도구: `make`, `python3`, `bc`, `bison`, `flex`, `patch`, `curl`, `tar`, `xz-utils`, `zip`, `cpio`, `git`

```bash
sudo apt install gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf \
    make python3 bc bison flex patch curl xz-utils zip cpio git
```

---

## 2. Nugget 커널 빌드 (Linux 6.18.56)

```bash
# Nugget Y1 커널 (MT6572) -> kernels/out/y1/boot_nugget_y1.img
./kernels/build_kernel.sh --device y1

# Nugget Y2 커널 (MT6582) -> kernels/out/y2/boot_nugget_y2.img
./kernels/build_kernel.sh --device y2

# Y1 및 Y2 커널 모두 빌드
./kernels/build_kernel.sh --device all

# 최상위 Makefile 사용
make kernel-y1
make kernel-y2
```

Nugget initramfs를 커널 이미지에 내장하려면:
```bash
./kernels/build_kernel.sh --device y1 --initramfs ramdisk_nugget.img
./kernels/build_kernel.sh --device y2 --initramfs ramdisk_nugget.img
```

---

## 3. InniLib 및 유저스페이스 앱 빌드

```bash
# InniLib + ConfigApp + MeUI + Browser + Modules + Applets 전체 빌드
make

# InniLib만 단독 빌드 (liby1/ 호환 미러 포함)
make innilib
make liby1

# 특정 기본 기기 타깃 지정 빌드
make DEVICE=y2 innilib
```

---

## 4. 전체 패키징 및 멀티 기기 배포 (`build.sh`)

```bash
# 기본 빌드 (InniLib + rootfs + 앱 + 부트 이미지 + SD 아카이브)
./build.sh

# InniLib만 빌드
./build.sh --only-innilib

# dist/y1/ 및 dist/y2/ 멀티 기기 배포 빌드
./build.sh --dist --devices "y1 y2"

# 멀티 기기 배포 + Innioasis Updater CE용 rom.zip 생성
./build.sh --dist-iuce --devices "y1 y2"

# 대화형 TUI 설정 도구
./build.sh --gui
```

---

## 5. Rockbox 빌드 (Y1 타깃 `310` & Y2 타깃 `311`)

두 Rockbox 타깃 모두 `!nugget/main/innilib`을 직접 사용합니다:

```bash
# Innioasis Y1 (타깃 310)
./tools/configure --target=310 --type=N
make -j$(nproc)

# Innioasis Y2 (타깃 311)
./tools/configure --target=311 --type=N
make -j$(nproc)
```

---

## 6. 저장소 문법 검증

```bash
make check
```
`build.sh`, `kernels/build_kernel.sh`, `tools/qemu_emu/run_emu.sh`의 셸 문법 및 내장 Lua 모듈 매니페스트를 검사합니다.
