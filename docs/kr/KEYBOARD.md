🌐 **한국어** | [English](../KEYBOARD.md)

# 시스템 전역 온스크린 키보드

**ConfigApp**, **MeUI**, **Browser**, **YTm**, (선택) **Rockbox**에서 공유합니다. **ConfigApp → 설정 → 키보드**에서 설정합니다.

---

## 1. 기능

- 균일한 `39×42` 입력 키
- 우측 상단 상태 배지(배터리 + 시계), ConfigApp과 동일
- 입력 텍스트 최대 3줄 줄바꿈, 말줄임표 없음
- 배열: `QWERTY`, `AZERTY`, `QWERTZ`, `DVORAK`
- 언어: 영어, 한국어(두벌식)
- 언어가 하나만 활성화되면 **지구본** 키 숨김
- `123` / `ABC` (`한글`)로 입력/기호 전환
- `<` / `>`로 텍스트 커서 이동

### Shift

- 한 번: 다음 키 한 번만
- 두 번: Shift Lock
- 기호 페이지: 추가 기호 표시

---

## 2. 조작

| 입력 | 동작 |
| :--- | :--- |
| **클릭휠** | 위 / 아래 |
| **다음 / 이전** | 오른쪽 / 왼쪽 |
| **중앙** | 키 입력 |
| **재생 / 일시정지** | Enter |
| **MENU** | 나가기 |

---

## 3. Rockbox

기본값은 꺼짐입니다. 아래에서 활성화합니다:

```text
설정 → 일반 설정 → Nugget → Keyboard
```

---

## 4. 설정

```text
/mnt/sdcard/.system/keyboard.conf
```

### `liby1` API

헤더: [`liby1.h`](../../liby1/include/liby1.h)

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

### 언어 추가

- `enum y1_kbd_lang_id`에 항목 추가
- `liby1/src/y1_kbd.c`에 행 테이블 추가
- ConfigApp과 모든 앱에 자동 반영
