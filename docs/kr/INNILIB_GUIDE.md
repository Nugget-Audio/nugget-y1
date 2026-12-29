# InniLib 2.0 개발자 가이드 (`innilib/`)

🌐 **한국어** | [English](../INNILIB_GUIDE.md)

**InniLib**은 `liby1`을 계승하는 Nugget OS의 순수 C 하드웨어 추상화 계층(HAL)입니다. **Innioasis Y1**, **Innioasis Y2** 및 **향후 모델**을 하나의 이식성 높은 C API(`innilib.h`, `libinni.a` / `libinni.so`)로 통합하여, 개발자가 기기별 `#ifdef` 분기 없이 단일 코드로 앱을 작성할 수 있도록 합니다.

---

## 1. 설계 목표

1. **순수 C, 무거운 런타임 없음**: C++ STL, Rust 런타임, 외부 `libasound` 의존성 없이 리눅스 커널 인터페이스(`fbdev`, `SNDRV_PCM_IOCTL_*`, `evdev`, `sysfs`, `cfg80211`, HCI, USB ConfigFS)와 직접 통신합니다.
2. **한 번 작성으로 Y1·Y2·차기 기기 지원**: 런타임에 Device Tree(`/proc/device-tree/compatible`)와 sysfs로 기기를 감지하고, 커널 종류(`Nugget 6.18.56` vs 레거시 Y1 `3.4.67`)를 판별해 적절한 백엔드(`y1-nugget`, `y1-legacy`, `y2-nugget`, `generic-linux`)를 자동 선택합니다.
3. **100% `liby1` 하위 호환성**: `innilib/include/liby1.h`(및 포워딩 헤더 `liby1/include/liby1.h`)가 모든 기존 `y1_*` / `Y1_*` 심볼을 `inni_*` / `INNI_*`로 매핑하며, `liby1.a` / `liby1.so`도 자동으로 미러링됩니다.

---

## 2. 런타임 기기 및 기능 조회

해상도, CPU 코어 수, 스토리지 경로를 하드코딩하는 대신 `inni_get_caps()`를 사용하세요:

```c
#include <stdio.h>
#include "innilib.h"

int main(void)
{
    inni_init();

    const struct inni_device_caps *caps = inni_get_caps();
    printf("Model:   %s (%s, SoC=%s)\n", caps->name, caps->id, caps->soc);
    printf("Backend: %s | Nugget Kernel: %s\n",
           inni_backend_name(),
           inni_kernel_is_nugget() ? "yes" : "no");
    printf("Display: %dx%d @ %d DPI | CPUs: %d\n",
           inni_fb_width(), inni_fb_height(), caps->fb_dpi, caps->cpu_cores);

    if (caps->has_haptics) {
        inni_vibrate(25);
    }

    inni_shutdown();
    return 0;
}
```

### 주요 기능 필드 (`struct inni_device_caps`)

| 필드 | Y1 (Nugget 6.18) | Y2 (Nugget 6.18) | 향후 기기 (Generic) |
| :--- | :--- | :--- | :--- |
| `model` | `INNI_MODEL_Y1` | `INNI_MODEL_Y2` | `INNI_MODEL_GENERIC` |
| `kernel_kind` | `INNI_KERNEL_NUGGET_618` (또는 `LEGACY_34`) | `INNI_KERNEL_NUGGET_618` | 자동 감지 |
| `soc` | `"MT6572"` | `"MT6582"` | `"ARM"` |
| `cpu_cores` | `2` | `4` | 실시간 `_SC_NPROCESSORS_CONF` |
| `fb_width` × `fb_height` | `480 × 360` | `480 × 360` | 실시간 `vinfo.xres × yres` |
| `has_speaker` | `false` | `true` | `false` |
| `has_haptics` | `true` | `true` | 자동 탐지 |
| `has_internal_storage` | `false` | `true` | 자동 탐지 |

---

## 3. 서브시스템 구성 (`innilib/src/`)

| 모듈 | 역할 |
| :--- | :--- |
| `backends/inni_backend.c` | 스레드 안전 런타임 하드웨어·커널 감지 (`y1-nugget`, `y1-legacy`, `y2-nugget`, `generic-linux`). |
| `inni_core.c` | 초기화/종료, 로깅, sysfs 유틸리티, 배터리/USB 전원 정보, 진동 햅틱, 전원 제어. |
| `inni_display.c` | `/dev/fb0` 및 `/dev/graphics/fb0`, RGB565/XRGB8888, 백라이트 자동 스케일링, Night Shift, 추가 밝기 낮추기, 색 필터, 동적 주사율. |
| `inni_audio.c` | Nugget 6.18 Y1·Y2용 순수 C ALSA PCM(`/dev/snd/pcmC0D0p`) + 레거시 `/dev/eac` 폴백 + 접근성 DSP 훅. |
| `inni_input.c` | 정전식 클릭휠, 버튼, 홀드 스위치, 3.5mm 이어폰 잭 및 리모컨 입력. |
| `inni_cpu.c` | 멀티코어 주파수 스케일링(`0 .. cpu_cores - 1`), 핫플러그, 화면 꺼짐 클램프, 충전 정책. |
| `inni_bt.c` | 블루투스 클래식(A2DP SBC/SBC-XQ/AAC NEON `libfdk-aac`, AVRCP 1.4+ 절대 볼륨, 수신기 모드, HFP/SCO) 및 BLE GATT. |
| `inni_wifi.c` | Wi-Fi 스캔·연결·상태 관리. |
| `inni_tuner.c` | FM 라디오 튜너 제어. |
| `inni_usb.c` | USB 대용량 저장소(ConfigFS + 레거시 `android_usb`), iPod 5.5G 모드, Y2038 대응 64비트 RTC. |
| `inni_ipod_sync.c` | 네이티브 `iTunesDB`, `ArtworkDB`, `.ithmb`, `Play Counts`, `OTGPlaylistInfo` 지원. |
| `inni_modules.c` | `nugget-modd` Lua 백그라운드 모듈 IPC 버스 및 화면 인계. |
| `inni_a11y.c` | 시스템 전역 접근성 설정 및 모노/밸런스/출력 제한 PCM DSP. |
| `inni_kbd.c` | 다국어/다중 배열 온스크린 키보드 엔진(영문/한글/중문). |

---

## 4. 빌드 및 링크

```bash
# 정적/공유 라이브러리 빌드 (liby1.a / liby1.so 호환 미러링 포함)
make -C innilib DEVICE=y1
make -C innilib DEVICE=y2

# 예제 바이너리 빌드
make -C innilib examples
```

애플리케이션 `Makefile`:
```makefile
CFLAGS  += -I../innilib/include
LDFLAGS += ../innilib/build/libinni.a ../innilib/third_party/fdk-aac/lib/libfdk-aac.a -lpthread -lm
```

---

## 5. `liby1`에서 `InniLib`으로 마이그레이션

1. `#include "liby1.h"`를 `#include "innilib.h"`로 변경합니다.
2. `y1_*` / `Y1_*` 접두어를 `inni_*` / `INNI_*`로 변경합니다.
3. `Makefile`의 `../liby1` / `liby1.a` 경로를 `../innilib` / `libinni.a`로 수정합니다.
4. 기존 `#include "liby1.h"` 코드를 그대로 두어도 호환 심(shim)을 통해 문제없이 컴파일됩니다.
