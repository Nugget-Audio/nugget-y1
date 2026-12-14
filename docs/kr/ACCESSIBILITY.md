🌐 **한국어** | [English](../ACCESSIBILITY.md)

# 시스템 전역 접근성 (Accessibility) 서브시스템

`liby1`에 내장되어 있습니다. **ConfigApp**, **MeUI**, **Browser**, **YTm**, **Rockbox**에서 공유합니다. **ConfigApp → 설정 → 접근성**에서 설정합니다.

---

## 1. 설정 저장 위치

`key=value` 형식으로 저장:

```text
/mnt/sdcard/.system/accessibility.conf
```

- `y1_a11y_set()`: 저장
- `y1_a11y_reload()`: 실행 중 변경 사항 다시 읽기

---

## 2. 지원 접근성 옵션

| 옵션 | 설정 키 | 범위 / 값 | 기본값 | 설명 |
| :--- | :--- | :--- | :--- | :--- |
| **고대비 모드** | `high_contrast_mode` | `0` 끄기, `1` 라이트, `2` 다크, `3` 앰버, `4` 모노크롬 | `0` | 고대비 색상 |
| **동작 줄이기** | `reduce_motion` | `0` / `1` | `0` | 슬라이드 전환을 크로스페이드로 대체 |
| **버튼 모양 강조** | `button_shapes` | `0` / `1` | `0` | 버튼 테두리/밑줄 표시 |
| **글꼴 크기** | `font_scale_pct` | `85` – `130` (%) | `100` | 전역 글꼴 크기 |
| **스크롤 텍스트 속도** | `marquee_speed_px` | `45` – `180` (px/s) | `90` | 긴 텍스트 스크롤 속도 |
| **오디오 출력 제한** | `audio_limit_pct` | `30` – `100` (%) | `100` | 최대 출력 볼륨 |
| **모노 오디오** | `mono_audio` | `0` / `1` | `0` | 좌/우를 모노로 합산 |
| **좌/우 밸런스** | `audio_balance` | `-100` (좌) … `+100` (우) | `0` | 스테레오 밸런스 |
| **길게 누르기 시간** | `long_press_ms` | `300` – `2000` (ms) | `600` | 길게 누르기 인식 시간 |

---

## 3. `liby1` C API 레퍼런스

헤더: [`liby1/include/liby1.h`](../../liby1/include/liby1.h)

```c
enum y1_hc_mode {
    Y1_HC_OFF   = 0,
    Y1_HC_LIGHT = 1,
    Y1_HC_DARK  = 2,
    Y1_HC_AMBER = 3,
    Y1_HC_MONO  = 4
};

struct y1_a11y_config {
    int  high_contrast_mode; /* 0..4 (enum y1_hc_mode) */
    bool reduce_motion;
    bool button_shapes;
    int  font_scale_pct;     /* 85..130 (기본 100) */
    int  marquee_speed_px;   /* 45..180 (기본 90) */
    int  audio_limit_pct;    /* 30..100 (기본 100) */
    bool mono_audio;
    int  audio_balance;      /* -100..+100 (기본 0) */
    int  long_press_ms;      /* 300..2000 (기본 600) */
};

void  y1_a11y_get(struct y1_a11y_config *out);
void  y1_a11y_set(const struct y1_a11y_config *cfg);
void  y1_a11y_reload(void);

bool  y1_a11y_high_contrast(void);
int   y1_a11y_high_contrast_mode(void);
bool  y1_a11y_reduce_motion(void);
bool  y1_a11y_button_shapes(void);
int   y1_a11y_font_scale_pct(void);
float y1_a11y_font_scale(void);
int   y1_a11y_marquee_speed_px(void);
int   y1_a11y_long_press_ms(void);

bool  y1_a11y_audio_dsp_active(void);
void  y1_a11y_process_pcm(int16_t *stereo_s16, size_t frames);
```

### 오디오
- `liby1`이 오디오 출력 제한, 모노 오디오, 좌/우 밸런스를 자동 적용
- 커스텀 오디오 경로: `y1_a11y_process_pcm(buf, frames)` 호출 (16비트 스테레오 인터리브)

### 마키
- 긴 텍스트를 사용 가능한 전체 너비로 스크롤
- 속도는 `y1_a11y_marquee_speed_px()` 기준
