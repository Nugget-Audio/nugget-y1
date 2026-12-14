🌐 [한국어](kr/MODULES.md) | **English**

# Nugget Modules Developer Guide

**Modules** are self-contained, **no-compile** background plugins that live on the MicroSD card under `/mnt/sdcard/.modules/<module_id>/`. They run inside the lightweight background daemon `nugget-modd` (embedded **Lua 5.4** + static OpenSSL 3.2 HTTPS + JSON + crypto + IPC) and can observe and control **Rockbox**, **MeUI**, **YTm**, and **Browser** while you use your device.

You can enable, disable, configure, trigger actions, and inspect logs for every module directly inside **ConfigApp → Modules**.

---

## 1. Directory Layout

Every module is a single self-contained folder on the MicroSD card:

```text
/mnt/sdcard/.modules/
  my_module/
    MODULE_MANIFEST.NUG   # Required: metadata, target apps, settings & action schema
    main.lua              # Required: Lua 5.4 entry script
    config.ini            # Auto-created by ConfigApp when settings are edited
    status.txt            # Auto-updated via nugget.set_status()
    module.log            # Auto-updated via nugget.log()
```

No compiler, toolchain, or native binary is needed. Drop a folder into `/.modules/` and press **Rescan Modules** in **ConfigApp → Modules**.

---

## 2. `MODULE_MANIFEST.NUG` Format

`MODULE_MANIFEST.NUG` uses simple `key=value` pairs:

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

# Declarative Settings (auto-rendered by ConfigApp!)
# Format: setting.<key>=<type>|<label>|<label_ko>|<default>|<extra>
# Types:  bool, text, password, select (extra=opt1,opt2,...), int (extra=min|max|step)
setting.user_token=password|User Token|사용자 토큰||
setting.api_url=text|Server URL|서버 URL|https://api.listenbrainz.org|
setting.now_playing=bool|Send Now Playing|현재 재생 중 전송|1|

# Declarative Actions (auto-rendered as buttons in ConfigApp!)
# Format: action.<key>=<label>|<label_ko>
action.verify_token=Verify Token|토큰 확인
action.sync_now=Sync Now|지금 동기화
```

### Target Filtering (`targets=`)
Specify a comma-separated list of software IDs whose events your module wants to receive, or `*` for all software:
- `rockbox` — Rockbox (both native IPC events and automatic `/.scrobbler.log` tailing)
- `meui` — MeUI standalone player
- `ytm` — YouTube Music client
- `browser` — WPE WebKit Browser applet
- `system` — System events (`wifi.connected`, `wifi.disconnected`, `battery.change`) — always delivered to active modules

---

## 3. Lua Lifecycle Callbacks

Define any of these global functions in `main.lua`:

```lua
function on_start()
    -- Called when the module is loaded/enabled.
    nugget.set_status("Ready")
end

function on_stop()
    -- Called when the module is disabled or daemon exits.
end

function on_event(ev)
    -- Called whenever a matching software or system event arrives.
    -- ev is a Lua table: ev.event, ev.app, ev.ts, plus event-specific fields.
end

function on_tick()
    -- Called every `tick_sec` seconds (if tick_sec > 0 in manifest).
end

function on_action(action_key)
    -- Called when the user triggers an `action.<key>` button in ConfigApp.
end
```

---

## 4. Events Published by Software

| Event | Apps | Fields in `ev` |
|---|---|---|
| `app.start` / `app.stop` | All | `app`, `ts` |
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

## 5. `nugget.*` Host API

### Logging, Status & Config
- `nugget.log(msg)` — Append timestamped line to `module.log` (viewable in ConfigApp → View Log).
- `nugget.set_status(text)` — Set the live status subtitle shown in ConfigApp.
- `nugget.get_config(key [, default])` → `string` — Read a setting from `config.ini`.
- `nugget.set_config(key, value)` — Persist a setting to `config.ini`.

### Sandboxed Storage (inside the module's own directory)
- `nugget.read_file(rel_path)` → `string | nil`
- `nugget.write_file(rel_path, data)` → `boolean`
- `nugget.append_file(rel_path, data)` → `boolean`

### Networking (HTTPS/HTTP via OpenSSL 3.2)
- `nugget.http_get(url [, headers_table])` → `status_code, body`
- `nugget.http_post(url, body [, content_type [, headers_table]])` → `status_code, body`

### JSON, Hashing & URL Encoding
- `nugget.json_encode(table_or_val)` → `string`
- `nugget.json_decode(json_str)` → `table | val | nil`
- `nugget.md5(str)` / `nugget.sha1(str)` / `nugget.sha256(str)` → lowercase hex `string`
- `nugget.url_encode(str)` → percent-encoded `string`

### Controlling Software & Hardware
- `nugget.send_cmd(app, cmd [, arg [, ival]])` — Send a command to a specific app (`"rockbox"`, `"meui"`, `"ytm"`, `"browser"`).
- `nugget.broadcast_cmd(cmd [, arg [, ival]])` — Broadcast a command to all running apps.
- `nugget.toast(msg)` — Show a toast notification in whichever Software app is currently active.
- `nugget.set_brightness(pct)` — Set LCD backlight brightness (1–100%) immediately.
- `nugget.vibrate(ms)` — Trigger haptic motor pulse (10–500 ms).
- `nugget.list_dir(rel_sd_path)` → `table` — List files/folders inside `/mnt/sdcard/<rel_sd_path>` (e.g. `nugget.list_dir("/.rockbox/themes")`).

#### Full Software Command Matrix

| Software | Supported `cmd` Values |
|---|---|
| **`rockbox`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), **`set_theme`** (`arg` = `.cfg` path or theme name, reloads skins live!), **`set_setting`** (`arg` = any Rockbox `config.cfg` key:value line, e.g. `"eq enabled: on"`), `set_brightness` (`ival` 0–100), `backlight` (`ival` 1/0), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–4), `set_sleep` (`ival` minutes), `toast` (`arg`) |
| **`meui`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), **`set_theme`** (`"light"`/`"dark"`), **`set_wallpaper`** (image path or `"clear"`), **`set_font`** (`.ttf` path or `"default"`), `set_brightness` (`ival` 5–100), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–2), `play_playlist` (`arg` = playlist name), `sleep`, `wake`, `toast` (`arg`) |
| **`ytm`** | `play`, `pause`, `toggle`, `next`, `prev`, `seek` (`ival` ms), `volume` (`ival` 0–100), `set_brightness` (`ival` 10–100), `set_shuffle` (`ival` 1/0), `set_repeat` (`ival` 0–2), `set_autoplay` (`ival` 1/0), `set_quality` (`"high"`/`"normal"`), `sleep`, `wake`, `toast` (`arg`) |
| **`browser`** | `open_url` (`arg`), **`set_theme`** (`"light"`/`"dark"`), `set_zoom` (`ival` 50–200), `set_brightness` (`ival`), `volume` (`ival` 0–100), `reload`, `back`, `forward`, `home`, `clear_cache`, `toast` (`arg`) |

### Clean Screen & Audio Takeover (ConfigApp MeUI Design API)
Modules can temporarily take full ownership of the Y1 framebuffer (`/dev/fb0`), buttons, and audio output (`/dev/eac`) cleanly from whichever Software is running, render native ConfigApp-styled UI with anti-aliased TTF fonts, and hand ownership right back when finished:

```lua
if nugget.acquire_screen() then
    -- Option A: One-call ConfigApp-styled modal dialog
    nugget.ui_dialog("Break Time", "Take a 5 minute stretch!", "OK", 10)

    -- Option B: Full custom ConfigApp-styled screen
    nugget.ui_begin("My Module")
    nugget.ui_list_item(0, "First Option", "Subtitle text", "ON", true)
    nugget.ui_list_item(1, "Second Option", "More info", "", false)
    nugget.ui_button(140, 290, 200, 48, "Close", true)
    nugget.ui_present()
    while not nugget.ui_poll_button(100) do end

    nugget.release_screen() -- Active app immediately resumes & redraws!
end
```

- `nugget.acquire_screen()` / `nugget.release_screen()`
- `nugget.ui_begin(title)` — Draws ConfigApp's MeUI header pill, battery badge, and clock.
- `nugget.ui_card(x, y, w, h [, selected])`, `nugget.ui_list_item(row, title, sub, badge, selected)`, `nugget.ui_button(x, y, w, h, label, selected)`, `nugget.ui_dialog(title, body, btn [, timeout_s])`.
- `nugget.ui_text(x, y, str, size_px [, color])`, `nugget.ui_clear([color])`, `nugget.ui_rect(...)`, `nugget.ui_round_rect(...)`, `nugget.ui_present()`, `nugget.ui_poll_button(timeout_ms)`.
- `nugget.acquire_audio()` / `nugget.release_audio()` / `nugget.play_tone(freq_hz, dur_ms [, vol_pct])`.

### Native Module Automations
Every module's `action.<key>` can be automated directly in **ConfigApp → Modules → `<Module>` → Auto: `<Action>`** (persisted as `auto.<action>=<trigger>` in `config.ini`):
- `event:app.start`, `event:wifi.connected`, `event:bt.connected`, `event:charging.change`
- `battery_low` (<= 15% and not charging)
- `time:HH:MM` (e.g. `time:07:00`, `time:19:00`, `time:22:00`)

### System Telemetry & Live State
- `nugget.get_state()` → `table` (`app`, `playing`, `title`, `artist`, `album`, `path`, `volume`, `brightness`, `sleeping`, `bt_connected`, `jack_inserted`, `url`, `wifi_connected`, `wifi_ssid`, `battery`, `charging`)
- `nugget.get_time_parts()` → `table` (`year`, `month`, `day`, `hour`, `min`, `sec`, `wday`)
- `nugget.wifi_connected()` → `boolean`
- `nugget.wifi_ssid()` → `string`
- `nugget.battery_pct()` → `integer`
- `nugget.is_charging()` → `boolean`
- `nugget.active_app()` → `string`
- `nugget.time()` → Unix timestamp (`integer`)
- `nugget.sdcard_dir()` → MicroSD mount path (`string`)

---

## 6. Built-in Modules

1. **`day_night_theme`** — Day/Night Auto Theme: switches Rockbox `.cfg` themes, MeUI light/dark mode, Browser light/dark mode, and optional brightness (supports native Module Automations!).
2. **`listenbrainz`** — ListenBrainz Scrobbler: submits `playing_now` and batched offline `import` listens via ListenBrainz API v1 (also compatible with self-hosted Maloja/Koito servers) across Rockbox, MeUI, and YTm.
3. **`stats`** — Listening Stats: records every completed track across all players to `history.csv` and `stats.json`, updates live play count/minutes, and shows your top artist.
4. **`webhook`** — Webhook Now Playing: POSTs formatted Discord or generic JSON payloads to any webhook URL over Wi-Fi.
