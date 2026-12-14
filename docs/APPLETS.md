🌐 [한국어](kr/APPLETS.md) | **English**

# Nugget Y1 Applets & SimpleApplet API Guide

Applets are lightweight utilities and tools that are tightly integrated with **ConfigApp** and live on the MicroSD card under `/mnt/sdcard/.applet/<name>/`. Unlike full **Software** (such as MeUI or Rockbox), Applets run alongside ConfigApp without terminating any background Software that is currently running.

---

## Software vs. Applets

| Feature | Software (`/mnt/sdcard/.<name>/`) | Applets (`/mnt/sdcard/.applet/<name>/`) |
| :--- | :--- | :--- |
| Manifest File | `APP_MANIFEST.NUG` | `APPLET_MANIFEST.NUG` |
| Icon File | `APP_ICN.PNG` (`152×152`, rounded-square) | `APPLET_ICN.PNG` (`152×152`, circular) |
| Lifecycle | Exclusive foreground app (switching closes running Software) | Runs inside or on top of ConfigApp while Software stays running in background |
| Execution Modes | Standalone ARM executable (`exec=`) | **In-process plugin** (`plugin=*.so`) or **out-of-process executable** (`exec=`) |
| Discovery | Listed in ConfigApp → **Software** (sorted A–Z) | Listed in ConfigApp → **Applets** (sorted A–Z) |

---

## Directory Layout & Manifest Specification

Every Applet lives in its own folder under `/mnt/sdcard/.applet/<name>/`:

```text
/mnt/sdcard/.applet/
|-- browser/
|   |-- APPLET_MANIFEST.NUG    # Uses exec=launch (out-of-process WPE WebKit)
|   |-- APPLET_ICN.PNG         # 152x152 circular PNG icon
|   |-- launch
|   |-- browser
|   `-- lib/, libexec/, certs/, fonts/, icons/
|-- file_browser/
|   |-- APPLET_MANIFEST.NUG    # Uses plugin=file_browser.so (in-process SimpleApplet)
|   |-- APPLET_ICN.PNG         # 152x152 circular PNG icon
|   `-- file_browser.so
`-- wifi_transfer/
    |-- APPLET_MANIFEST.NUG    # Uses plugin=wifi_transfer.so (in-process SimpleApplet)
    |-- APPLET_ICN.PNG         # 152x152 circular PNG icon
    `-- wifi_transfer.so
```

### `APPLET_MANIFEST.NUG` Format

A plain UTF-8 `key=value` file (`#` starts a comment line). An Applet is **only** detected by ConfigApp if `APPLET_MANIFEST.NUG` is present and valid.

| Key | Required | Description |
| :--- | :---: | :--- |
| `name` | Yes | English display name (used for alphabetical sorting) |
| `name_ko` | No | Korean display name (defaults to `name` if omitted) |
| `id` | No | Unique lowercase identifier (e.g. `file_browser`) |
| `version` | No | Semantic version string (e.g. `1.0.0`) |
| `plugin` | One of `plugin` / `exec` | Relative (or absolute) path to an in-process `.so` SimpleApplet plugin |
| `exec` | One of `plugin` / `exec` | Relative (or absolute) path to an executable binary for out-of-process Applets |
| `icon` | No | Icon filename (defaults to `APPLET_ICN.PNG`, `152×152` circular PNG) |
| `description` | No | Short one-line English subtitle shown in the Applets list |
| `description_ko` | No | Short one-line Korean subtitle (defaults to `description`) |

> **Note:** If `plugin=` is set, ConfigApp loads the Applet in-process via `dlopen()`. If `exec=` is set (and `plugin=` is omitted), ConfigApp launches the Applet out-of-process via `fork()` / `execv()` / `waitpid()` with `Y1_APPLET_HOST=configapp` set in the environment.

---

## Execution Modes

### 1. In-Process SimpleApplet Plugin (`plugin=<name>.so`) — Recommended
- Loaded directly inside ConfigApp via `dlopen(path, RTLD_NOW | RTLD_LOCAL)`.
- **Zero duplicate code**: Does not link `liby1`, `ui_gfx`, `stb_truetype`, `stb_image`, or `nanosvg` (~20–70 KB per `.so`).
- **0 ms launch & native transitions**: Inherits ConfigApp's live header (title pill, CPU clock, battery, 12-hour clock), wallpaper, light/dark theme, Korean/English language, Wanted Sans fonts, official Lucide SVG icons, smooth wheel scrolling, pill animations, and modals.
- Ideal for utilities such as **File Browser**, **Wi-Fi Transfer**, system tools, calculators, note viewers, etc.

### 2. Out-of-Process Applet (`exec=<binary>`)
- ConfigApp releases input devices (`y1_input_close()`), forks/execs the binary with `Y1_APPLET_HOST=configapp`, waits via `waitpid()`, and then re-acquires input and redraws.
- Ideal for complex Applets that require an isolated runtime, custom glibc/dynamic linker, or their own renderer (such as the WPE WebKit **Browser**).
- When `getenv("Y1_APPLET_HOST")` is set, the Applet should simply exit with code `0` to return cleanly to ConfigApp.

---

## SimpleApplet API Reference (`applets/sdk/simple_applet.h`)

Include [`applets/sdk/simple_applet.h`](../applets/sdk/simple_applet.h) and export a single C symbol:

```c
const struct sa_applet_desc *y1_applet_register(const struct sa_host_api *host);
```

### Applet Descriptor (`struct sa_applet_desc`)

```c
struct sa_applet_desc {
    uint32_t api_version;              /* Always SA_API_VERSION (1) */
    bool (*on_open)(void);             /* Called once on launch; return false to abort */
    void (*on_close)(void);            /* Called before dlclose(); stop threads/free resources */
    void (*on_render)(int ox);         /* Draw frame content with horizontal slide offset ox */
    void (*on_button)(uint32_t btn);   /* Handle SA_BTN_* events */
};
```

### Host API (`struct sa_host_api`)

| Function | Description |
| :--- | :--- |
| `host->is_ko()` | Returns `true` when ConfigApp language is Korean (`SA_TR(host, en, ko)` helper macro) |
| `host->is_dark()` | Returns `true` when ConfigApp Dark Mode is enabled |
| `host->sdcard_root()` | Returns `/mnt/sdcard` on Y1 (or `Y1_EMU_SDCARD` in QEMU) |
| `host->now_ms()` | Monotonic millisecond clock |
| `host->set_header(title, title_ko, icon)` | Updates ConfigApp's top header pill text and official Lucide SVG icon |
| `host->toast(msg, duration_ms)` | Displays a ConfigApp toast pill at the bottom of the screen |
| `host->request_close()` | Closes the Applet (`on_close()` → `dlclose()`) and slides back to the Applets list |
| `host->list_clamp(list, total)` | Clamps `list->sel` and `list->scroll` to `[0, total - 1]` |
| `host->list_scroll(list, btn, total)` | Handles `SA_BTN_SCROLL_FWD` / `SA_BTN_SCROLL_BACK` with ConfigApp wheel wrap rules |
| `host->list_draw(list, rows, count, ox)` | Renders a scrollable MeUI/ConfigApp list (`SA_ROW_ACTION`, `SA_ROW_TOGGLE`, `SA_ROW_INFO`, `SA_ROW_BADGE`) |
| `host->modal_menu(title, items, count)` | Blocking centered choice menu; returns selected index or `-1` on Menu |
| `host->modal_confirm(title, body, yes, no)` | Blocking Yes/No confirmation modal; returns `true` if confirmed |
| `host->view_text(title, text)` | Full-screen scrollable text viewer (Wheel scrolls, Menu returns) |
| `host->view_image(title, image_path)` | Full-screen aspect-fitted PNG/JPG image viewer (Menu/Select returns) |

### Button Codes & Controls Convention

| Constant | Hardware Control | Standard Applet Behavior |
| :--- | :--- | :--- |
| `SA_BTN_SCROLL_FWD` / `SA_BTN_SCROLL_BACK` | Click Wheel | Scroll lists / menus |
| `SA_BTN_SELECT` | Center Button | Activate item / toggle / open |
| `SA_BTN_MENU` | Menu Button | Go back / call `host->request_close()` at top level |
| `SA_BTN_LEFT` / `SA_BTN_RIGHT` | Prev / Skip | Unused in standard ConfigApp Applets |
| `SA_BTN_PLAY` | Play / Pause | Unused in standard ConfigApp Applets |

---

## Minimal Example: "Hello Applet"

### `src/main.c`
```c
#include "simple_applet.h"
#include <string.h>

static const struct sa_host_api *g_host;
static struct sa_list g_list;
static bool g_enabled = true;

static bool hello_open(void) {
    g_host->set_header("Hello", "안녕", "info");
    memset(&g_list, 0, sizeof(g_list));
    return true;
}

static void hello_render(int ox) {
    struct sa_row rows[2] = {
        { .title = SA_TR(g_host, "Toggle Option", "옵션 전환"),
          .icon = "sliders", .type = SA_ROW_TOGGLE, .toggle_on = g_enabled },
        { .title = SA_TR(g_host, "Close", "닫기"),
          .icon = "arrow-left", .type = SA_ROW_ACTION }
    };
    g_host->list_draw(&g_list, rows, 2, ox);
}

static void hello_button(uint32_t btn) {
    if (g_host->list_scroll(&g_list, btn, 2)) return;
    if (btn == SA_BTN_MENU) {
        g_host->request_close();
    } else if (btn == SA_BTN_SELECT) {
        if (g_list.sel == 0) {
            g_enabled = !g_enabled;
            g_host->toast(g_enabled ? "ON" : "OFF", 1000);
        } else {
            g_host->request_close();
        }
    }
}

static const struct sa_applet_desc g_desc = {
    .api_version = SA_API_VERSION,
    .on_open     = hello_open,
    .on_render   = hello_render,
    .on_button   = hello_button,
};

const struct sa_applet_desc *y1_applet_register(const struct sa_host_api *host) {
    g_host = host;
    return &g_desc;
}
```

### `Makefile`
```makefile
CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip
SDK_DIR       := ../sdk
STAGE_DIR     ?= ../../dist/rockbox_sdcard

CFLAGS  := -O2 -Wall -Wextra -fPIC -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(SDK_DIR)
LDFLAGS := -shared

all: build/hello.so

build/hello.so: src/main.c $(SDK_DIR)/simple_applet.h
	mkdir -p build
	$(CC) $(CFLAGS) src/main.c -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: build/hello.so
	mkdir -p $(STAGE_DIR)/.applet/hello
	cp build/hello.so assets/APPLET_MANIFEST.NUG assets/APPLET_ICN.PNG $(STAGE_DIR)/.applet/hello/
```

Any folder added under `applets/<name>/` with a `Makefile` supporting the `stage` target is automatically compiled and packaged by `./build.sh`.

---

## Built-in Applets

| Applet | Mode | Location | Features |
| :--- | :--- | :--- | :--- |
| **Browser** | Out-of-process (`exec=launch`) | `/mnt/sdcard/.applet/browser/` | Full WPE WebKit 2.44.4 HTML/CSS/JS engine, spatial focus navigation, HTTPS/TLS, Korean fonts, persistent cookies/cache, Bluetooth HID mouse & keyboard |
| **File Browser** | In-process (`plugin=file_browser.so`) | `/mnt/sdcard/.applet/file_browser/` | Browse `/mnt/sdcard` (folders first, A–Z), file-type Lucide icons, human-readable sizes, built-in Text & Image viewers, Copy / Move / Paste, Delete with confirmation, Show Hidden Files toggle |
| **Wi-Fi Transfer** | In-process (`plugin=wifi_transfer.so`) | `/mnt/sdcard/.applet/wifi_transfer/` | Built-in HTTP server on port `8080` with responsive web UI for drag-and-drop multi-file uploads, downloads, folder creation, and deletion over Wi-Fi |

---

## Testing Applets in QEMU

Build and stage ConfigApp + Applets, then launch ConfigApp in the QEMU emulator:

```bash
make -C configapp stage
make -C applets/file_browser stage
make -C applets/wifi_transfer stage
bash tools/qemu_emu/run_emu.sh configapp
```

Open `http://127.0.0.1:8765`, navigate to **Applets**, and open any installed Applet directly inside ConfigApp.
