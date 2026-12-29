# Nugget OS 시스템 아키텍처

🌐 **한국어** | [English](../ARCHITECTURE.md)

Nugget OS는 **기기별 전용 Linux 6.18.56 Nugget 커널**과 **단일 순수 C 유저스페이스**를 **InniLib 2.0** 하드웨어 추상화 계층으로 깔끔하게 분리합니다.

---

## 1. 계층 구조

```
+-------------------------------------------------------------------------+
|                    유저스페이스 소프트웨어 및 생태계 (MIT)                 |
|  MeUI  |  Rockbox (Y1:310, Y2:311)  |  ConfigApp  |  Browser  | Applets |
|                    백그라운드 Lua 모듈 데몬 (nugget-modd)                 |
+-------------------------------------------------------------------------+
|                     InniLib 2.0 순수 C HAL (MIT)                         |
|   innilib.h (inni_*)  +  inni_get_caps()  +  liby1.h 호환 심(Shim)       |
|   백엔드: y1-nugget | y1-legacy | y2-nugget | generic-linux              |
+-------------------------------------------------------------------------+
|                      PID 1 Initramfs (/init, MIT)                       |
|   /mnt/sdcard (Y2는 /mnt/internal 포함) 마운트, USB 가젯, FTU, 앱 실행    |
+-------------------------------------------------------------------------+
|                  Nugget 커널 — Linux 6.18.56 (GPLv2)                    |
|   Y1: kernels/y1/ (MT6572 + MT6323 + MT6627)                            |
|   Y2: kernels/y2/ (MT6582 + MT6323 + MT6627 + CS43131 + AW87559)        |
|   안정성(워치독, pstore) 및 배터리 수명(NO_HZ, SPM, DVFS) 특화 튜닝       |
+-------------------------------------------------------------------------+
```

---

## 2. 부팅 시퀀스

1. **MediaTek 부트로더(LK)**가 `boot_nugget_<dev>.img`(`zImage-dtb` + initramfs)를 로드합니다.
2. **Nugget 커널(Linux 6.18.56)**이 클록, PMIC(MT6323), 디스플레이, 입력(`apt32f-wheel`, 키패드), 스토리지(`mmc0`/`mmc1`), 오디오(ALSA PCM), 워치독을 초기화합니다.
3. **PID 1 (`/init`)**이 스토리지(`/mnt/sdcard`, Y2의 경우 `/mnt/internal` 포함)를 마운트하고 `.system/VERSION` 검증 후 `/.rockbox -> /mnt/sdcard/.rockbox` 심볼릭 링크를 생성하며 `nugget-modd`와 기본 플레이어(`meui`, `rockbox`, `configapp`)를 실행합니다.
4. **InniLib**이 런타임에 기기 모델과 커널 종류를 자동 감지하여 모든 앱에 동일한 디스플레이·오디오·입력·전원·무선·모듈 API를 제공합니다.

---

## 3. 저장소 구조

| 경로 | 라이선스 | 설명 |
| :--- | :--- | :--- |
| `kernels/y1/`, `kernels/y2/` | GPL-2.0-only | Nugget Linux 6.18.56 커널 설정, DTS, 패치, 드라이버, `build_kernel.sh`. |
| `innilib/` | MIT | InniLib 2.0 통합 HAL (`innilib.h`, `liby1.h` 심, `backends/`, `inni_*.c`). |
| `liby1/` | MIT | `innilib/`로 전달하는 얇은 하위 호환 래퍼. |
| `devices/y1/`, `devices/y2/` | MIT | 기기별 패키징 설정 (`device.conf`). |
| `initramfs/` | MIT | PID 1 init 바이너리 (`init.c`). |
| `meui/`, `configapp/`, `browser/`, `applets/`, `modules/` | MIT | 네이티브 Nugget 앱, WPE 브라우저, 애플릿, Lua 모듈 데몬. |
| `docs/`, `docs/kr/` | MIT | 표준화된 영문 및 한국어 문서. |
