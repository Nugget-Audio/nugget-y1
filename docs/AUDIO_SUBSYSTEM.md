🌐 [한국어](kr/AUDIO_SUBSYSTEM.md) | **English**

# Audio Subsystem (Nugget OS 3.0.0 — Linux 6.18.56 & InniLib 2.0)

This document details the audio hardware architecture, pure-C ALSA PCM playback & capture drivers, hardware Transparency Mode, headphone jack/MFB sensing, and gain staging in **Nugget OS 3.0.0** across **Innioasis Y1** and **Innioasis Y2**.

---

## 1. Hardware Signal Path (Nugget 6.18.56)

```mermaid
flowchart LR
    APP["Rockbox / MeUI / Apps\n(16-bit Stereo PCM)"]
    HAL["InniLib 2.0 (inni_audio.c)\nPure-C ALSA ioctls + A11y DSP"]
    ALSA["ALSA Card 0 (y1audio / y2)\n/dev/snd/pcmC0D0p & pcmC0D0c\n/dev/snd/controlC0"]
    AFE["MT6572 / MT6582 AFE\nDL1 Playback + VUL Capture\n+ HW Hear-Through (I03->O03/O04)"]
    DAC["Y1: MT6323 PMIC DAC/ADC\nY2: CS43131 DAC + AW87559"]
    HP["3.5mm Jack & Mic\n(/proc/y1_jack + ACCDET MFB)"]

    APP -->|PCM / Mixer| HAL
    HAL -->|SNDRV_PCM / CTL IOCTL| ALSA
    ALSA -->|Coherent DMA| AFE
    AFE -->|NewIF / I2S| DAC
    DAC -->|Analog Out / Mic In| HP
```

---

## 2. Nugget 6.18 Pure-C ALSA Interface (`y1_audio.c` & `inni_audio.c`)

Nugget OS 3.0.0 talks directly to Linux ALSA character devices via `SNDRV_PCM_IOCTL_*` and `SNDRV_CTL_IOCTL_*` with **zero `libasound` dependency**:

### 2.1 Playback Stream (`/dev/snd/pcmC0D0p`)
- **Format**: 16-bit signed little-endian (`S16_LE`), stereo interleaved, `44,100 Hz` and `48,000 Hz`.
- **DMA**: 64 KB coherent ring buffer (`AFE_DL1_BASE..END`), IRQ1-driven with `hrtimer` fallback, zeroed cleanly on `prepare()`.
- **Y1 Audio Quality Sequence (`y1_audio.c`)**:
  - Soft-mutes PMIC digital downlink (`AFE_DL_SDM_CON0/1 = 0xffff`) and gates PMIC NewIF + `top_ctl_trigger()` before analog setup.
  - Powers up MT6323 analog VREF/DAC + headphone amp **without** energizing microphone preamps (`PREAMPL/R`), `ADCL/R`, or `MICBIAS` during pure playback, eliminating analog hiss injection on the headphone rail.
  - Defaults `Speaker Playback Switch` to `OFF` so speaker output does not bleed while headphones are connected.
  - Programs `AFE_ADDA_DL_SRC2_CON0` to `0x73001803` (44.1 kHz) / `0x83001803` (48 kHz) with bit 1 (`DL_2_GAIN_ON_CTL`) enabled and brings up AFE `I2S_CON1` + PMIC `NEWIF_CFG1` + `UL_DL_CON0` in exact lockstep.

### 2.2 Microphone Capture Stream (`/dev/snd/pcmC0D0c`)
- **Format**: `S16_LE` stereo, `8 / 16 / 32 / 48 kHz`, 32 KB coherent MT6572 VUL DMA ring (`AFE_VUL_BASE..END`, IRQ2 + `hrtimer` fallback).
- **Analog Uplink**: Enables MT6323 `MICBIAS`, `PREAMPL/R`, `ADCL/R`, and selects `MUX_IN_MIC1` (`AIN0`, built-in mic) or `MUX_IN_MIC2` (`AIN1`, headset TRRS mic with clean DC `ACCDET_SWCTRL = 0x0070` bias).
- **Userspace Filtering (`inni_audio_rec_read`)**: Applies a 1st-order ~60 Hz DC-blocking high-pass filter and a gentle ~9 kHz low-pass filter.

### 2.3 ALSA Mixer Controls (`/dev/snd/controlC0`)

| Control Name | Type / Range | Purpose |
| :--- | :--- | :--- |
| `Master Playback Volume` | Integer `0..100` | Coarse playback volume mapped with rounded PGA index. |
| `Headphone PGA Index` | 2× Integer `0..7` (L/R) | Exact MT6323 `AUDTOP_CON5` analog PGA (`0` = loudest, `7` = quietest, 2 dB/step) with 1-step depop ramping (500 µs/step). |
| `Speaker Playback Switch` | Boolean `0..1` | Enables/disables speaker amplifier GPIO (defaults OFF). |
| `Transparency Switch` | Boolean `0..1` | Enables/disables hardware UL ADC → DL DAC hear-through (`AFE_CONN1` bit 19, `AFE_CONN2` bit 3). |
| `Transparency Volume` | Integer `0..100` | `0` mutes hear-through interconnect; `1..100` maps to MT6323 Mic PGA steps `1..5` (`+6..+30 dB`). |
| `Capture Source` | Integer `0..1` | `0` = Built-in Internal Mic (`AIN0`), `1` = Wired Headset TRRS Mic (`AIN1`). |
| `Capture PGA` | Integer `0..5` | MT6323 uplink mic preamp gain (`0..+30 dB`, 6 dB/step). |

---

## 3. Gain Staging & Bluetooth AVRCP Absolute Volume

- **Wired Output**: Rockbox (`pcm-eac.c`) combines software PCM attenuation (<= 0 dBFS) with exact L/R hardware analog PGA (`inni_audio_set_hp_analog_gain(idx_l, idx_r)` -> `"Headphone PGA Index"`).
- **Bluetooth Output**: When `inni_bt_has_absolute_volume()` is true, PCM stays at unity `0 dBFS` (mute only at min/0%) to avoid double attenuation; non-Absolute-Volume sinks map smoothly across `-48 dB..0 dB`.
- **Accessibility DSP (`inni_a11y.c`)**: Hooked in both `inni_audio_write_pcm()` and `inni_bt_a2dp_write_pcm()` for system-wide mono downmix, L/R balance, and volume limiting.

---

## 4. Headphone Jack Detection & MFB (`y1_pmic_keys.c` + `inni_input.c`)

- **MT6323 ACCDET Hardware**: `y1_pmic_keys.c` ungates the 32 kHz ACCDET clock (`TOP_CKPDN_CON1_CLR = 0x0200`), enables `ACCDET_CTRL (0x077c)` + `ACCDET_SWCTRL (0x077e)`, and sets ~12 ms hook-key debounce (`0x0786/0x0788`).
- **Jack State (`/proc/y1_jack`)**:
  - `0`: Unplugged
  - `1`: 4-pole TRRS headset (with microphone)
  - `2`: 3-pole TRS headphones
- **Inline Remote (MFB)**: Reported via the `ACCDET` evdev device (`KEY_PLAYPAUSE`) and mapped by `inni_input_poll()` to `INNI_BTN_HEADSET_MFB`.
- **Transparency Safety**: `inni_jack_is_settled(1000)` waits 1 second after plug-in before enabling hardware hear-through to prevent jack-insertion pops.

---

## 5. Legacy Linux 3.4.67 Fallback (`/dev/eac`)

When `inni_kernel_is_nugget()` is `false`, `inni_audio.c` falls back to `/dev/eac` ioctls (`AUDDRV_ALLOCATE_DL1_BUF`, `AUDDRV_SET_AFEREG`, `AUDDRV_SET_ANAREG`) and `/sys/class/switch/h2w/state`, retaining 4-byte zero-padded frame alignment and PMIC NewIF gating on sample rate transitions.
