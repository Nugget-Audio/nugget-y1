<img width="1440" height="1080" alt="herokr" src="https://github.com/user-attachments/assets/e2ccc92e-e80b-4137-9537-2affff1bcf59" />

🌐 **한국어** | [English](README.md)

# Nugget OS 3.0.0 for Innioasis (Y1, Y2 및 향후 모델)

[![Release: 3.0.0](https://img.shields.io/badge/Release-3.0.0-purple.svg)](docs/RELEASE_3.0.0.md)
[![License: MIT](https://img.shields.io/badge/Userspace%20%26%20InniLib-MIT-blue.svg)](LICENSE)
[![Kernel: GPL-2.0](https://img.shields.io/badge/Nugget%20Kernels-GPL--2.0--only-orange.svg)](kernels/LICENSE)
[![Devices](https://img.shields.io/badge/Devices-Innioasis%20Y1%20%7C%20Y2-brightgreen.svg)](devices/README.md)

**Nugget OS 3.0.0**은 **Innioasis** 디지털 오디오 플레이어(**Y1**, **Y2** 및 향후 모델)를 위한 오픈 소스 순수 C 기반 커스텀 리눅스 펌웨어 및 개발 플랫폼입니다. 순정 안드로이드를 **안정성과 배터리 수명**에 최적화된 전용 **Nugget 커널(Linux 6.18.56)**로 대체하며, 단일 C 하드웨어 추상화 계층인 **InniLib 2.0**을 제공하여 개발자가 최소한의 코드 변경만으로 Y1, Y2 및 차기 기기에서 동작하는 앱을 제작할 수 있습니다.

❤️ 개발자 후원하기 🌼
저는 여가 시간에 모든 소프트웨어를 개발하는 1인 개발자입니다.
후원은 많이 하지 않으셔도 됩니다. 5달러만으로도 큰 도움이 됩니다!
https://ko-fi.com/cyw12

---

## 플랫폼 개요

| 구성 요소 | Innioasis Y1 | Innioasis Y2 | 향후 모델 |
| :--- | :--- | :--- | :--- |
| **SoC / PMIC** | MediaTek MT6572 (듀얼코어 A7) + MT6323 + MT6627 | MediaTek MT6582 (쿼드코어 A7) + MT6323 + MT6627 | Device Tree 자동 감지 |
| **Nugget 커널** | **Nugget Y1 커널** (`linux-6.18.56`, `kernels/y1/`) | **Nugget Y2 커널** (`linux-6.18.56`, `kernels/y2/`) | `kernels/<device>/` |
| **HAL / SDK** | **InniLib 2.0** (`innilib/`, `libinni.a` / `.so`) | **InniLib 2.0** (`innilib/`, `libinni.a` / `.so`) | **InniLib 2.0** (`generic-linux` 폴백) |
| **디스플레이** | 480×360 @ 165 DPI (`/dev/fb0`, 320×240 클래식 모드) | 480×360 @ 165 DPI (DRM/fbdev GC9503V & ST7701S) | 런타임 `inni_fb_width()` / `height()` |
| **오디오 출력** | ALSA PCM (`/dev/snd/pcmC0D0p`) + 레거시 `/dev/eac` 폴백 | ALSA PCM + CS43131 DAC + AW87559 스피커 앰프 | 표준 ALSA PCM |
| **입력 장치** | 정전식 클릭휠 (`apt32f-wheel`) + 버튼 | 정전식 클릭휠 (`apt32f-wheel`) + 버튼 + 햅틱 | 표준 리눅스 `evdev` |
| **무선 연결** | Wi-Fi + 블루투스 클래식(SBC/SBC-XQ/AAC) & BLE + FM | Wi-Fi + 블루투스 클래식 & BLE + FM | 표준 `cfg80211` / HCI |
| **소프트웨어** | MeUI, Rockbox (타깃 `310`), ConfigApp, Browser, 애플릿, Lua 모듈 | MeUI, Rockbox (타깃 `311`), ConfigApp, 애플릿, Lua 모듈 | `inni_get_caps()` 기반 단일 바이너리 |

---

## 기술 문서 목록

한국어 기술 문서는 [`docs/kr/`](docs/kr/)에 있으며, 영문 원본은 [`docs/`](docs/)에 있습니다:

- **[릴리즈 노트 (v3.0.0)](docs/RELEASE_3.0.0.md)** — Nugget OS 3.0.0, Linux 6.18.56 커널 및 InniLib 2.0 주요 변경 사항.
- **[Nugget 커널 (Y1 & Y2)](docs/kr/KERNELS.md)** — Linux 6.18.56 커널 구조, 안정성 및 배터리 수명 튜닝, GPL-2.0 라이선스, `kernels/build_kernel.sh` 사용법.
- **[InniLib 개발자 가이드](docs/kr/INNILIB_GUIDE.md)** — 통합 C HAL API (`innilib.h`), 런타임 `inni_get_caps()`, Y1/Y2 백엔드 구조, `liby1.h` 호환 심(shim), 신규 기기 포팅 가이드.
- **[시스템 아키텍처](docs/kr/ARCHITECTURE.md)** — Nugget 커널 → InniLib → 소프트웨어/애플릿/Lua 모듈 전체 계층 구조.
- **[빌드 가이드](docs/kr/BUILD_GUIDE.md)** — Nugget 커널, InniLib, MeUI, ConfigApp, Rockbox 및 멀티 기기 배포(`--devices "y1 y2"`) 빌드 방법.
- **[오디오 서브시스템](docs/kr/AUDIO_SUBSYSTEM.md)** — 순수 C ALSA PCM(Nugget 6.18), 레거시 `/dev/eac` 폴백, CS43131 DAC, 블루투스 A2DP/AVRCP 절대 볼륨, 접근성 DSP.
- **[전원 관리](docs/kr/POWER_MANAGEMENT.md)** — 틱리스 유휴(`NO_HZ_IDLE`), CPU 주파수 스케일링, 코어 핫플러그, 딥 슬립, 워치독 및 `ramoops` 크래시 로그.
- **[iPod 5.5G USB 모드 및 iTunes 연동](docs/kr/IPOD_SYNC.md)** — 네이티브 `iTunesDB` / `ArtworkDB` / `.ithmb` 지원 및 USB ConfigFS / `raw-gadget`.
- **[애플릿 및 SimpleApplet API](docs/kr/APPLETS.md)** — 독립형 애플릿 및 인프로세스 `.so` 플러그인 ABI.
- **[Nugget 모듈](docs/kr/MODULES.md)** — 백그라운드 Lua 자동화 데몬(`nugget-modd`) 및 Takeover API.
- **[접근성](docs/kr/ACCESSIBILITY.md)** — 고대비, 동작 줄이기, 글꼴 크기 조절, 모노/밸런스 오디오 DSP, 볼륨 제한.
- **[온스크린 키보드](docs/kr/KEYBOARD.md)** — 다국어/다중 배열 키보드(영문 / 한글 / 중문).
- **[기술 분석 결과](docs/kr/TECHNICAL_FINDINGS.md)** — 하드웨어 리버스 엔지니어링 분석 및 저수준 레지스터 문서.

---

## 빠른 시작 (개발자용)

```bash
# 1. InniLib 및 모든 Nugget 유저스페이스 앱 빌드
make

# 2. Nugget Y1 커널 빌드 (Linux 6.18.56)
./kernels/build_kernel.sh --device y1

# 3. Nugget Y2 커널 빌드 (Linux 6.18.56)
./kernels/build_kernel.sh --device y2

# 4. 멀티 기기 배포 패키지 생성
./build.sh --dist --devices "y1 y2"
```

---

## 라이선스

- **Nugget 유저스페이스, InniLib, MeUI, ConfigApp, 애플릿, 모듈, 도구 및 문서**: [MIT 라이선스](LICENSE).
- **Nugget 커널 (`kernels/`)**: [GNU General Public License v2.0 only](kernels/LICENSE) (Linux 6.18.56, Y1Linux 및 Y2Linux 기반).
