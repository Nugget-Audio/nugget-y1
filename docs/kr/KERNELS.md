# Nugget 커널 (Linux 6.18.56 — Innioasis Y1 & Y2)

🌐 **한국어** | [English](../KERNELS.md)

Nugget OS는 지원되는 각 Innioasis 기기를 위해 동일한 업스트림 **Linux 6.18.56** 기반의 전용 **Nugget 커널**을 제공합니다. Nugget 커널은 장시간 음악 재생과 대기 상태에서의 **안정성**과 **배터리 수명 극대화**를 최우선으로 설계되었습니다.

> **라이선스 구분:** Nugget 유저스페이스와 InniLib은 MIT 라이선스(`LICENSE`)를 따르며, `kernels/` 하위 리눅스 커널 패치·드라이버·설정·Device Tree 소스는 **GPL-2.0-only**(`kernels/LICENSE`)를 따릅니다.

---

## 1. 기기별 커널 구성

| 항목 | Nugget Y1 커널 | Nugget Y2 커널 |
| :--- | :--- | :--- |
| **디렉터리** | `kernels/y1/` | `kernels/y2/` |
| **업스트림 기반** | Linux 6.18.56 (`Y1Linux` 기반) | Linux 6.18.56 (`Y2Linux` 기반) |
| **타깃 SoC** | MediaTek MT6572 (2× Cortex-A7) | MediaTek MT6582 (4× Cortex-A7) |
| **PMIC / 무선 콤보** | MT6323 PMIC + MT6627 Wi-Fi/BT/FM | MT6323 PMIC + MT6627 Wi-Fi/BT/FM |
| **오디오 하드웨어** | MT6572 AFE + MT6323 코덱 (ALSA PCM) | MT6582 AFE + CS43131 DAC + AW87559 스피커 (ALSA PCM) |
| **디스플레이** | SimpleFB/Y1 FB + Mali-400 Lima (480×360) | MTK DRM/DSI + fbdev 에뮬레이션 (GC9503V & ST7701S, 480×360) |
| **입력 장치** | `apt32f-wheel` + 키패드 + PMIC 키 | `apt32f-wheel` + 키패드 + PMIC 키 + 레귤레이터 햅틱 |
| **커널 설정** | `kernels/y1/config/nugget-y1.config` | `kernels/y2/config/nugget-y2.config` |
| **Device Tree** | `kernels/y1/dts/innioasis-y1.dts` | `kernels/y2/dts/innioasis-y2-production.dts` |
| **로컬 버전** | `-nugget-y1` | `-nugget-y2` |

---

## 2. 안정성 및 배터리 수명 설계

두 Nugget 커널은 `kernels/common/nugget-common.config`의 공통 최적화 기준을 공유합니다:

1. **틱리스 유휴 및 저오버헤드 타이머 (`CONFIG_NO_HZ_IDLE=y`, `CONFIG_HZ_100=y`)**
   - 화면 꺼짐 음악 재생 및 유휴 상태에서 불필요한 타이머 인터럽트를 줄여 소비 전력을 낮춥니다.
2. **CPU 주파수 스케일링·유휴·코어 핫플러그 (`CONFIG_CPU_FREQ`, `CONFIG_CPU_IDLE`, `CONFIG_HOTPLUG_CPU`)**
   - 싱글 코어 저클럭 재생(`powersave` / `schedutil` / `ondemand` / `userspace`) 및 SPM/WFI 전력 차단을 지원합니다.
   - 열 제어(`CONFIG_THERMAL`, `CONFIG_CPU_THERMAL`)로 충전 및 디코딩 중 과열을 방지합니다.
3. **표준 리눅스 절전 (`CONFIG_PM`, `CONFIG_SUSPEND`)**
   - 안드로이드 레거시 커널 의존성을 제거하고 검증된 suspend-to-idle / mem 절전 경로를 사용합니다.
4. **하드웨어 워치독 및 크래시 기록 (`CONFIG_MEDIATEK_WATCHDOG`, `CONFIG_PANIC_TIMEOUT=5`, `CONFIG_PSTORE_RAM`)**
   - 시스템 멈춤을 방지하고 패닉 발생 시 5초 후 자동 재부팅하며, `ramoops`(`/sys/fs/pstore`)에 직전 부팅 로그를 보존합니다.
5. **경량 바이너리 및 메모리 최적화 (`CONFIG_CC_OPTIMIZE_FOR_SIZE`, `CONFIG_DEBUG_INFO_NONE`)**
   - 빠른 부팅 속도와 충분한 오디오 버퍼·앨범아트 메모리를 확보합니다.
6. **InniLib을 위한 표준 리눅스 인터페이스**
   - 두 커널 모두 `/dev/fb0`, `/dev/snd/pcmC0D0p`, `/dev/input/event*`, `/sys/class/backlight/*`, `/sys/class/power_supply/*`, `cfg80211`, HCI Bluetooth, USB ConfigFS + `raw-gadget`을 표준 방식으로 제공합니다.

---

## 3. Nugget 커널 빌드 방법

`kernels/build_kernel.sh`는 `linux-6.18.56.tar.xz`를 자동으로 다운로드·검증(또는 `--git`으로 클론)하고, 기기별 패치 및 드라이버를 적용한 뒤 `zImage-dtb`와 플래시 가능한 MTK 부트 이미지를 생성합니다:

```bash
# Nugget Y1 커널 빌드 -> kernels/out/y1/boot_nugget_y1.img
./kernels/build_kernel.sh --device y1

# Nugget Y2 커널 빌드 -> kernels/out/y2/boot_nugget_y2.img
./kernels/build_kernel.sh --device y2

# Nugget initramfs 내장 빌드
./kernels/build_kernel.sh --device y1 --initramfs ramdisk_nugget.img

# tarball 대신 git clone 사용
./kernels/build_kernel.sh --device y2 --git

# Y1과 Y2 커널 모두 빌드
./kernels/build_kernel.sh --device all
```

---

## 4. 레거시 Y1 3.4 커널 전환 호환성

순정 안드로이드 3.4.67 커널에서 Nugget Y1 6.18.56 커널로 전환하는 기간 동안, **InniLib**은 런타임에 커널을 자동 감지(`inni_kernel_is_nugget()`)하여 레거시 3.4 커널에서는 `/dev/graphics/fb0`, `/dev/eac`, `/sys/class/leds/lcd-backlight`, `/sys/class/android_usb/android0` 경로로 자동 폴백합니다.
