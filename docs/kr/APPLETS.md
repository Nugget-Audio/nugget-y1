🌐 **한국어** | [English](../APPLETS.md)

# Nugget Y1 애플릿 및 SimpleApplet API 가이드

애플릿(Applet)은 **ConfigApp**과 긴밀하게 통합되어 MicroSD 카드의 `/mnt/sdcard/.applet/<이름>/` 경로에 설치되는 경량 유틸리티입니다. MeUI나 Rockbox 같은 일반 **소프트웨어(Software)**와 달리, 애플릿은 현재 백그라운드에서 실행 중인 소프트웨어를 종료하지 않고 ConfigApp과 함께 실행됩니다.

---

## 소프트웨어(Software) vs 애플릿(Applet)

| 항목 | 소프트웨어 (`/mnt/sdcard/.<이름>/`) | 애플릿 (`/mnt/sdcard/.applet/<이름>/`) |
| :--- | :--- | :--- |
| 매니페스트 파일 | `APP_MANIFEST.NUG` | `APPLET_MANIFEST.NUG` |
| 아이콘 파일 | `APP_ICN.PNG` (`152×152`, 둥근 사각형) | `APPLET_ICN.PNG` (`152×152`, 원형) |
| 실행 생명주기 | 단독 포그라운드 앱 (전환 시 기존 소프트웨어 종료) | 백그라운드 소프트웨어를 유지한 채 ConfigApp 위/내부에서 실행 |
| 실행 방식 | 독립 ARM 실행 파일 (`exec=`) | **인프로세스 플러그인** (`plugin=*.so`) 또는 **독립 실행 파일** (`exec=`) |
| 표시 위치 | ConfigApp → **소프트웨어** (가나다/A–Z 정렬) | ConfigApp → **애플릿** (가나다/A–Z 정렬) |

---

## 디렉터리 구조 및 매니페스트 사양

모든 애플릿은 `/mnt/sdcard/.applet/<이름>/` 아래에 개별 폴더로 위치합니다:

```text
/mnt/sdcard/.applet/
|-- browser/
|   |-- APPLET_MANIFEST.NUG    # exec=launch 사용 (독립 프로세스 WPE WebKit)
|   |-- APPLET_ICN.PNG         # 152x152 원형 PNG 아이콘
|   |-- launch
|   |-- browser
|   `-- lib/, libexec/, certs/, fonts/, icons/
|-- file_browser/
|   |-- APPLET_MANIFEST.NUG    # plugin=file_browser.so 사용 (인프로세스 SimpleApplet)
|   |-- APPLET_ICN.PNG         # 152x152 원형 PNG 아이콘
|   `-- file_browser.so
`-- wifi_transfer/
    |-- APPLET_MANIFEST.NUG    # plugin=wifi_transfer.so 사용 (인프로세스 SimpleApplet)
    |-- APPLET_ICN.PNG         # 152x152 원형 PNG 아이콘
    `-- wifi_transfer.so
```

### `APPLET_MANIFEST.NUG` 형식

일반 UTF-8 `key=value` 텍스트 파일입니다(`#`으로 시작하는 줄은 주석). 유효한 `APPLET_MANIFEST.NUG` 파일이 있어야만 ConfigApp에서 감지됩니다.

| 키 | 필수 여부 | 설명 |
| :--- | :---: | :--- |
| `name` | 필수 | 영문 표시 이름 (알파벳 정렬 기준) |
| `name_ko` | 선택 | 한국어 표시 이름 (생략 시 `name` 사용) |
| `id` | 선택 | 소문자 고유 식별자 (예: `file_browser`) |
| `version` | 선택 | 버전 문자열 (예: `1.0.0`) |
| `plugin` | `plugin` 또는 `exec` 중 필수 | 인프로세스 `.so` SimpleApplet 플러그인 경로 (상대/절대 경로) |
| `exec` | `plugin` 또는 `exec` 중 필수 | 독립 프로세스 애플릿 실행 바이너리 경로 (상대/절대 경로) |
| `icon` | 선택 | 아이콘 파일명 (기본값: `APPLET_ICN.PNG`, `152×152` 원형 PNG) |
| `description` | 선택 | 애플릿 목록에 표시될 한 줄 영문 설명 |
| `description_ko` | 선택 | 한 줄 한국어 설명 (생략 시 `description` 사용) |

> **참고:** `plugin=`이 지정되면 ConfigApp이 `dlopen()`으로 내부에서 즉시 로드합니다. `exec=`만 지정되면 `Y1_APPLET_HOST=configapp` 환경 변수와 함께 `fork()` / `execv()` / `waitpid()`로 독립 프로세스로 실행합니다.

---

## 두 가지 실행 방식

### 1. 인프로세스 SimpleApplet 플러그인 (`plugin=<이름>.so`) — 권장
- ConfigApp 내부에서 `dlopen(path, RTLD_NOW | RTLD_LOCAL)`으로 직접 로드됩니다.
- **중복 코드 제거**: `liby1`, `ui_gfx`, `stb_truetype`, `stb_image`, `nanosvg`를 각 애플릿에 중복 링크하지 않아 `.so` 크기가 약 **20~70 KB**에 불과합니다.
- **0 ms 실행 및 네이티브 전환**: ConfigApp의 상단 헤더(제목, CPU 클럭, 배터리, 12시간제 시계), 배경화면, 라이트/다크 테마, 한/영 언어 설정, Wanted Sans 글꼴, 공식 Lucide SVG 아이콘, 부드러운 클릭휠 스크롤, 애니메이션 및 모달을 그대로 공유합니다.
- **파일 탐색기**, **Wi-Fi 파일 전송**, 각종 시스템 유틸리티에 적합합니다.

### 2. 독립 프로세스 애플릿 (`exec=<바이너리>`)
- ConfigApp이 입력 장치를 잠시 해제(`y1_input_close()`)한 뒤 `Y1_APPLET_HOST=configapp` 환경으로 실행하고 `waitpid()`로 대기합니다. 애플릿 종료 시 입력을 복구하고 화면을 즉시 다시 그립니다.
- 자체 glibc/동적 링커나 전용 렌더러가 필요한 복잡한 애플릿(예: WPE WebKit **브라우저**)에 적합합니다.
- `getenv("Y1_APPLET_HOST")`가 설정되어 있을 때는 종료 코드 `0`으로 종료하면 ConfigApp으로 깔끔하게 복귀합니다.

---

## SimpleApplet API 레퍼런스 (`applets/sdk/simple_applet.h`)

[`applets/sdk/simple_applet.h`](../../applets/sdk/simple_applet.h) 헤더만 포함하고 C 진입점 심볼 하나를 내보냅니다:

```c
const struct sa_applet_desc *y1_applet_register(const struct sa_host_api *host);
```

### 애플릿 디스크립터 (`struct sa_applet_desc`)

```c
struct sa_applet_desc {
    uint32_t api_version;              /* 항상 SA_API_VERSION (1) */
    bool (*on_open)(void);             /* 실행 시 1회 호출 (false 반환 시 실행 취소) */
    void (*on_close)(void);            /* dlclose() 직전 호출 (스레드/리소스 정리) */
    void (*on_render)(int ox);         /* 슬라이드 오프셋 ox를 적용해 화면 그리기 */
    void (*on_button)(uint32_t btn);   /* SA_BTN_* 입력 처리 */
};
```

### 호스트 API (`struct sa_host_api`)

| 함수 | 설명 |
| :--- | :--- |
| `host->is_ko()` | ConfigApp 언어가 한국어이면 `true` 반환 (`SA_TR(host, en, ko)` 매크로 제공) |
| `host->is_dark()` | ConfigApp 다크 모드 활성화 여부 |
| `host->sdcard_root()` | Y1에서는 `/mnt/sdcard`, QEMU에서는 `Y1_EMU_SDCARD` 반환 |
| `host->now_ms()` | 단조 증가 밀리초 타이머 |
| `host->set_header(title, title_ko, icon)` | ConfigApp 상단 헤더 제목과 공식 Lucide SVG 아이콘 변경 |
| `host->toast(msg, duration_ms)` | 화면 하단에 ConfigApp 토스트 메시지 표시 |
| `host->request_close()` | 애플릿 종료(`on_close()` → `dlclose()`) 후 애플릿 목록으로 슬라이드 복귀 |
| `host->list_clamp(list, total)` | `list->sel`과 `list->scroll`을 `[0, total - 1]` 범위로 보정 |
| `host->list_scroll(list, btn, total)` | ConfigApp 휠 래핑 규칙으로 `SA_BTN_SCROLL_FWD` / `SA_BTN_SCROLL_BACK` 처리 |
| `host->list_draw(list, rows, count, ox)` | 스크롤 목록 렌더링 (`SA_ROW_ACTION`, `SA_ROW_TOGGLE`, `SA_ROW_INFO`, `SA_ROW_BADGE`) |
| `host->modal_menu(title, items, count)` | 선택 메뉴 모달 표시 (선택 인덱스 반환, Menu 취소 시 `-1`) |
| `host->modal_confirm(title, body, yes, no)` | 예/아니오 확인 모달 표시 (확인 시 `true`) |
| `host->view_text(title, text)` | 전체 화면 스크롤 텍스트 뷰어 (휠 스크롤, Menu 닫기) |
| `host->view_image(title, image_path)` | 전체 화면 PNG/JPG 이미지 뷰어 (비율 유지, Menu/Select 닫기) |

### 기본 조작 규칙

| 상수 | 하드웨어 조작 | 표준 애플릿 동작 |
| :--- | :--- | :--- |
| `SA_BTN_SCROLL_FWD` / `SA_BTN_SCROLL_BACK` | 클릭 휠 | 목록 / 메뉴 스크롤 |
| `SA_BTN_SELECT` | 센터 버튼 | 항목 선택 / 토글 / 열기 |
| `SA_BTN_MENU` | 메뉴 버튼 | 뒤로 가기 / 최상위에서 `host->request_close()` |
| `SA_BTN_LEFT` / `SA_BTN_RIGHT` | 이전 / 다음 | 표준 ConfigApp 애플릿에서 미사용 |
| `SA_BTN_PLAY` | 재생 / 일시정지 | 표준 ConfigApp 애플릿에서 미사용 |

---

## 기본 내장 애플릿

| 애플릿 | 방식 | 경로 | 주요 기능 |
| :--- | :--- | :--- | :--- |
| **Browser** | 독립 프로세스 (`exec=launch`) | `/mnt/sdcard/.applet/browser/` | WPE WebKit 2.44.4 기반 풀 HTML/CSS/JS 브라우저, 공간 포커스 탐색, HTTPS/TLS, 한글 글꼴, 쿠키/캐시 유지, 블루투스 HID 키보드/마우스 |
| **File Browser** | 인프로세스 (`plugin=file_browser.so`) | `/mnt/sdcard/.applet/file_browser/` | `/mnt/sdcard` 탐색(폴더 우선, A–Z 정렬), 파일 형식별 Lucide 아이콘, 크기 표시, 내장 텍스트/이미지 뷰어, 복사/이동/붙여넣기, 삭제 확인, 숨김 파일 토글 |
| **Wi-Fi Transfer** | 인프로세스 (`plugin=wifi_transfer.so`) | `/mnt/sdcard/.applet/wifi_transfer/` | 8080 포트 내장 HTTP 서버, 스마트폰/PC 브라우저에서 드래그 앤 드롭 다중 업로드, 다운로드, 폴더 생성 및 삭제 지원 |

---

## 빌드 및 QEMU 테스트

`applets/<이름>/` 폴더에 `stage` 타깃이 있는 `Makefile`을 추가하면 `./build.sh`가 자동으로 빌드 및 패키징합니다.

```bash
make -C configapp stage
make -C applets/file_browser stage
make -C applets/wifi_transfer stage
bash tools/qemu_emu/run_emu.sh configapp
```

브라우저에서 `http://127.0.0.1:8765`를 열고 **Applets** 메뉴로 이동하면 ConfigApp 내부에서 바로 테스트할 수 있습니다.
