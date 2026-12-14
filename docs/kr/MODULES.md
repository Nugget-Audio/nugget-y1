🌐 **한국어** | [English](../MODULES.md)

# Nugget 모듈 (Modules) 개발자 가이드

**모듈(Modules)** 은 MicroSD 카드의 `/mnt/sdcard/.modules/<module_id>/` 경로에 설치되는 **컴파일이 필요 없는** 독립형 백그라운드 플러그인입니다. 경량 백그라운드 데몬 `nugget-modd`(내장 **Lua 5.4** + 정적 링크 OpenSSL 3.2 HTTPS + JSON + 해시 + IPC) 위에서 실행되며, 기기를 사용하는 동안 **Rockbox**, **MeUI**, **YTm**, **Browser**의 상태를 감지하고 제어할 수 있습니다.

**ConfigApp → 모듈(Modules)** 에서 모든 모듈의 활성화/비활성화, 설정 변경, 자동화 트리거 구성, 액션 실행 및 로그 확인을 직접 수행할 수 있습니다.

---

## 1. 디렉터리 구조

모든 모듈은 MicroSD 카드 내 하나의 독립 폴더로 구성됩니다:

```text
/mnt/sdcard/.modules/
  my_module/
    MODULE_MANIFEST.NUG   # 필수: 메타데이터, 대상 앱, 설정 및 액션 스키마
    main.lua              # 필수: Lua 5.4 진입 스크립트
    config.ini            # ConfigApp에서 설정 편집 시 자동 생성
    status.txt            # nugget.set_status() 호출 시 자동 갱신
    module.log            # nugget.log() 호출 시 자동 기록
```

별도의 컴파일러나 네이티브 바이너리가 필요하지 않습니다. 폴더를 `/.modules/`에 복사한 뒤 **ConfigApp → 모듈 → 모듈 다시 스캔**을 실행하면 바로 인식됩니다.

---

## 2. `MODULE_MANIFEST.NUG` 형식

`MODULE_MANIFEST.NUG`는 단순한 `key=value` 형식을 사용합니다:

```ini
name=ListenBrainz Scrobbler
name_ko=ListenBrainz 스크로블러
description=Auto-scrobble Rockbox, MeUI & YTm over Wi-Fi
description_ko=Rockbox, MeUI, YTm 재생 기록 자동 전송
version=1.0.0
author=Nugget
entry=main.lua
targets=rockbox,meui,ytm
tick_sec=60
enabled=0

# 선언적 설정 (ConfigApp에서 자동으로 UI 렌더링)
# 형식: setting.<key>=<type>|<label>|<label_ko>|<default>|<extra>
# 타입: bool, text, password, select (extra=opt1,opt2,...), int (extra=min|max|step)
setting.user_token=password|User Token|사용자 토큰||
setting.api_url=text|Server URL|서버 URL|https://api.listenbrainz.org|
setting.now_playing=bool|Send Now Playing|현재 재생 중 전송|1|

# 선언적 액션 (ConfigApp에서 버튼으로 자동 표시, 자동화 연결 가능)
# 형식: action.<key>=<label>|<label_ko>
action.verify_token=Verify Token|토큰 확인
action.sync_now=Sync Now|지금 동기화
```

### 대상 필터링 (`targets=`)
이벤트를 수신할 소프트웨어 ID를 쉼표로 구분하여 지정하거나, 모든 소프트웨어를 대상으로 하려면 `*`를 지정합니다:
- `rockbox` — Rockbox (네이티브 IPC 이벤트 및 `/.scrobbler.log` 자동 감시)
- `meui` — MeUI 단독 음악 플레이어
- `ytm` — YouTube Music 클라이언트
- `browser` — WPE WebKit 브라우저 애플릿
- `system` — 시스템 이벤트(`wifi.connected`, `wifi.disconnected`, `battery.change`, `charging.change`)는 활성화된 모든 모듈에 항상 전달됩니다.

---

## 3. Lua 수명 주기 콜백

`main.lua`에 아래 전역 함수를 정의할 수 있습니다:

```lua
function on_start()
    -- 모듈이 로드/활성화될 때 호출됩니다.
    nugget.set_status("Ready")
end

function on_stop()
    -- 모듈이 비활성화되거나 데몬이 종료될 때 호출됩니다.
end

function on_event(ev)
    -- 대상 소프트웨어 또는 시스템 이벤트 수신 시 호출됩니다.
    -- ev 테이블: ev.event, ev.app, ev.ts 및 이벤트별 필드
end

function on_tick()
    -- 매니페스트의 tick_sec > 0일 때 주기적으로 호출됩니다.
end

function on_action(action_key)
    -- ConfigApp에서 사용자가 action.<key> 버튼을 누르거나 자동화 트리거가 발동할 때 호출됩니다.
end
```

---

## 4. 소프트웨어 이벤트 목록

| 이벤트 | 대상 앱 | `ev` 필드 |
| :--- | :--- | :--- |
| `app.start` / `app.stop` | 전체 | `app`, `ts` |
| `track.start` | `rockbox`, `meui`, `ytm` | `title`, `artist`, `album`, `path`, `duration_ms`, `position_ms`, `playing` |
| `track.pause` / `track.resume` | `rockbox`, `meui`, `ytm` | `title`, `artist`, `album`, `path`, `duration_ms`, `position_ms`, `playing` |
| `track.complete` | `rockbox`, `meui`, `ytm` | `title`, `artist`, `album`, `path`, `duration_ms`, `position_ms` |
| `volume.change` | `rockbox`, `meui`, `ytm` | `value` |
| `brightness.change` | `meui`, `ytm` | `value` (5–100) |
| `theme.change` | `rockbox`, `meui`, `browser` | `theme` |
| `sleep.enter` / `sleep.exit` | `meui` | `sleeping` (1/0) |
| `page.load` | `browser` | `url` |
| `wifi.connected` / `wifi.disconnected` | `system` | `ssid` |
| `battery.change` | `system` | `battery` (0–100) |
| `charging.change` | `system` | `charging` (`true`/`false`) |

---

## 5. `nugget.*` 호스트 API

### 로깅, 상태 및 설정
- `nugget.log(msg)` — `module.log`에 타임스탬프와 함께 로그를 기록합니다(ConfigApp → 로그 보기).
- `nugget.set_status(text)` — ConfigApp에 표시되는 실시간 상태 부제목을 설정합니다.
- `nugget.get_config(key [, default])` → `string` — `config.ini`에서 설정값을 읽습니다.
- `nugget.set_config(key, value)` — `config.ini`에 설정값을 저장합니다.

### 샌드박스 파일 저장소 (모듈 자체 디렉터리 내부)
- `nugget.read_file(rel_path)` → `string | nil`
- `nugget.write_file(rel_path, data)` → `boolean`
- `nugget.append_file(rel_path, data)` → `boolean`

### 네트워크 (OpenSSL 3.2 기반 HTTPS/HTTP)
- `nugget.http_get(url [, headers_table])` → `status_code, body`
- `nugget.http_post(url, body [, content_type [, headers_table]])` → `status_code, body`

### JSON, 해시 및 URL 인코딩
- `nugget.json_encode(table_or_val)` → `string`
- `nugget.json_decode(json_str)` → `table | val | nil`
- `nugget.md5(str)` / `nugget.sha1(str)` / `nugget.sha256(str)` → 소문자 16진수 `string`
- `nugget.url_encode(str)` → 퍼센트 인코딩된 `string`

### 소프트웨어 및 하드웨어 제어
- `nugget.send_cmd(app, cmd [, arg [, ival]])` — 특정 앱(`"rockbox"`, `"meui"`, `"ytm"`, `"browser"`)에 명령을 전송합니다.
- `nugget.broadcast_cmd(cmd [, arg [, ival]])` — 실행 중인 모든 앱에 명령을 브로드캐스트합니다.
- `nugget.toast(msg)` — 현재 활성 소프트웨어에 토스트 알림을 표시합니다.
- `nugget.set_brightness(pct)` — LCD 백라이트 밝기(1–100%)를 즉시 변경합니다.
- `nugget.vibrate(ms)` — 진동 모터 펄스(10–500 ms)를 발생시킵니다.
- `nugget.list_dir(rel_sd_path)` → `table` — `/mnt/sdcard/<rel_sd_path>` 하위 파일/폴더 목록을 반환합니다.

#### 소프트웨어별 지원 명령 (`cmd`)

| 소프트웨어 | 지원 `cmd` 목록 |
| :--- | :--- |
| **`rockbox`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), **`set_theme`** (`arg` = `.cfg` 경로 또는 테마 이름, 즉시 리로드), **`set_setting`** (`arg` = Rockbox `config.cfg` 키:값), `set_brightness` (`ival` 0–100), `backlight` (`ival` 1/0), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–4), `set_sleep` (`ival` 분), `toast` (`arg`) |
| **`meui`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), **`set_theme`** (`"light"`/`"dark"`), **`set_wallpaper`** (이미지 경로 또는 `"clear"`), **`set_font`** (`.ttf` 경로 또는 `"default"`), `set_brightness` (`ival` 5–100), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–2), `play_playlist` (`arg` = 재생목록 이름), `sleep`, `wake`, `toast` (`arg`) |
| **`ytm`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), `set_brightness` (`ival` 10–100), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–2), `set_autoplay` (`ival` 1/0), `set_quality` (`"high"`/`"normal"`), `sleep`, `wake`, `toast` (`arg`) |
| **`browser`** | `open_url` (`arg`), **`set_theme`** (`"light"`/`"dark"`), `set_zoom` (`ival` 50–200), `set_brightness` (`ival`), `volume` (`ival` 0–100), `reload`, `back`, `forward`, `home`, `clear_cache`, `toast` (`arg`) |

### 화면 및 오디오 점유 (ConfigApp 디자인 Takeover API)
모듈은 실행 중인 소프트웨어로부터 프레임버퍼(`/dev/fb0`), 버튼 입력 및 오디오(`/dev/eac`) 제어권을 안전하게 넘겨받아 ConfigApp 스타일의 UI를 그린 뒤, 종료 시 원래 앱으로 즉시 반환할 수 있습니다:

- `nugget.acquire_screen()` / `nugget.release_screen()`
- `nugget.ui_begin(title)` — ConfigApp 스타일 상단 헤더, 배터리 배지 및 시계 렌더링
- `nugget.ui_card(x, y, w, h [, selected])`, `nugget.ui_list_item(row, title, sub, badge, selected)`, `nugget.ui_button(x, y, w, h, label, selected)`, `nugget.ui_dialog(title, body, btn [, timeout_s])`
- `nugget.ui_text(x, y, str, size_px [, color])`, `nugget.ui_clear([color])`, `nugget.ui_rect(...)`, `nugget.ui_round_rect(...)`, `nugget.ui_present()`, `nugget.ui_poll_button(timeout_ms)`
- `nugget.acquire_audio()` / `nugget.release_audio()` / `nugget.play_tone(freq_hz, dur_ms [, vol_pct])`

### 네이티브 모듈 자동화 (Automations)
모든 모듈의 `action.<key>`는 **ConfigApp → 모듈 → `<모듈>` → 자동화: `<액션>`** 에서 자동 실행 트리거에 연결할 수 있습니다(`config.ini`에 `auto.<action>=<trigger>`로 저장):
- `event:app.start`, `event:wifi.connected`, `event:bt.connected`, `event:charging.change`
- `battery_low` (배터리 15% 이하 및 미충전 시)
- `time:HH:MM` (예: `time:07:00`, `time:19:00`, `time:22:00`)

### 시스템 텔레메트리 및 실시간 상태
- `nugget.get_state()` → `table` (`app`, `playing`, `title`, `artist`, `album`, `path`, `volume`, `brightness`, `sleeping`, `bt_connected`, `jack_inserted`, `url`, `wifi_connected`, `wifi_ssid`, `battery`, `charging`)
- `nugget.get_time_parts()` → `table` (`year`, `month`, `day`, `hour`, `min`, `sec`, `wday`)
- `nugget.wifi_connected()`, `nugget.wifi_ssid()`, `nugget.battery_pct()`, `nugget.is_charging()`, `nugget.active_app()`, `nugget.time()`, `nugget.sdcard_dir()`

---

## 6. 내장 모듈

1. **`day_night_theme`** — 주간/야간 자동 테마: Rockbox `.cfg` 테마, MeUI/Browser 라이트·다크 모드 및 밝기를 자동 전환합니다(네이티브 모듈 자동화 지원).
2. **`listenbrainz`** — ListenBrainz 스크로블러: Rockbox, MeUI, YTm의 `playing_now` 및 오프라인 배치 `import` 재생 기록을 ListenBrainz API v1(및 자체 호스팅 Maloja/Koito 서버)로 전송합니다.
3. **`stats`** — 청취 통계: 모든 플레이어의 완곡 기록을 `history.csv` 및 `stats.json`에 저장하고 총 재생 수, 청취 시간 및 최다 재생 아티스트를 집계합니다.
4. **`webhook`** — Webhook 현재 재생 전송: Wi-Fi를 통해 Discord 또는 일반 JSON Webhook URL로 현재 재생 곡 정보를 POST 전송합니다.
