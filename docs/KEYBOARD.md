🌐 [한국어](kr/KEYBOARD.md) | **English**

# System-Wide On-Screen Keyboard

Shared by **ConfigApp**, **MeUI**, **Browser**, **YTm**, and optionally **Rockbox**. Configured in **ConfigApp → Settings → Keyboard**.

---

## 1. Features

- Uniform `39×42` typing keys
- Top-right status pill (battery + clock), same as ConfigApp
- Text input wraps up to 3 lines, no ellipses
- Layouts: `QWERTY`, `AZERTY`, `QWERTZ`, `DVORAK`
- Languages: English, Korean (2-Beolsik)
- **Globe** key hidden when only one language is enabled
- `123` / `ABC` (`한글`) toggles typing and symbols
- `<` / `>` move the text cursor

### Shift

- Press once: next key only
- Press twice: Shift Lock
- Symbols page: reveals more symbols

---

## 2. Controls

| Input | Action |
| :--- | :--- |
| **Clickwheel** | Up / Down |
| **Skip / Prev** | Right / Left |
| **Center** | Press key |
| **Play / Pause** | Enter |
| **MENU** | Exit |

---

## 3. Rockbox

Off by default. Enable in:

```text
Settings → General Settings → Nugget → Keyboard
```

---

## 4. Configuration

```text
/mnt/sdcard/.system/keyboard.conf
```

### `liby1` API

Header: [`liby1.h`](../liby1/include/liby1.h)

```c
enum y1_kbd_layout { Y1_KBD_QWERTY, Y1_KBD_AZERTY, Y1_KBD_QWERTZ, Y1_KBD_DVORAK };
enum y1_kbd_lang_id { Y1_KBD_LANG_ID_EN, Y1_KBD_LANG_ID_KO, Y1_KBD_LANG_ID_COUNT };

struct y1_kbd_config {
    int      layout;             /* enum y1_kbd_layout */
    uint32_t enabled_langs_mask; /* 1u << enum y1_kbd_lang_id */
};

void        y1_kbd_get(struct y1_kbd_config *out);
void        y1_kbd_set(const struct y1_kbd_config *cfg);
int         y1_kbd_lang_count(void);
const char *y1_kbd_lang_name(int lang_id);
const char *y1_kbd_lang_short(int lang_id);
int         y1_kbd_enabled_count(uint32_t mask);
int         y1_kbd_first_enabled_lang(uint32_t mask);
int         y1_kbd_next_enabled_lang(uint32_t mask, int cur_lang);
const char *const *y1_kbd_row_keys_lang(int layout, int lang_id, int page,
                                        int shift_state, int row, int *out_count);
```

### Adding a Language

- Add an entry to `enum y1_kbd_lang_id`
- Add its rows in `liby1/src/y1_kbd.c`
- ConfigApp and all apps pick it up automatically
