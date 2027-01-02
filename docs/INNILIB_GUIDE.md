# InniLib 2.1 Developer Guide (`innilib/` — Nugget OS 3.0.0)

🌐 [한국어](kr/INNILIB_GUIDE.md) | **English**

**InniLib 2.1** is Nugget OS 3.0.0's pure-C Hardware Abstraction Layer (HAL) — the unified successor to `liby1`. It provides a single portable C API (`innilib.h`, `libinni.a` / `libinni.so`) across **Innioasis Y1**, **Innioasis Y2**, and **future Innioasis models** so application developers write code once without device-specific `#ifdef`s.

---

## 1. Design Principles

1. **Pure C, Zero Heavy Dependencies**: No Rust, no C++ STL, no `libasound`, no BlueZ daemon — talks directly to Linux kernel interfaces (`fbdev`, `SNDRV_PCM_IOCTL_*`, `SNDRV_CTL_IOCTL_*`, `evdev`, `AF_BLUETOOTH` `HCI_CHANNEL_USER`, `cfg80211`, USB ConfigFS, `sysfs`/`procfs`).
2. **Write Once, Run Everywhere**: On first use, `inni_backend_get()` probes `/proc/device-tree/compatible`, sysfs, and `uname()` once (`pthread_once`) to select:
   - `y1-nugget` — Innioasis Y1 on Nugget Kernel 6.18.56
   - `y1-legacy` — Innioasis Y1 on legacy Android 3.4.67 kernel
   - `y2-nugget` — Innioasis Y2 on Nugget Kernel 6.18.56
   - `generic-linux` — Fallback for future/custom Linux targets
3. **100% `liby1` Backwards Compatibility**: `innilib/include/liby1.h` (and forwarding header `liby1/include/liby1.h`) maps every `y1_*` / `Y1_*` symbol to `inni_*` / `INNI_*`, and `liby1.a` / `liby1.so` are mirrored automatically.

---

## 2. Runtime Device & Capability Discovery

Query `inni_get_caps()` instead of hardcoding resolutions, CPU counts, or paths:

```c
#include <stdio.h>
#include "innilib.h"

int main(void)
{
    inni_init();

    const struct inni_device_caps *caps = inni_get_caps();
    printf("Model:   %s (%s, SoC=%s)\n", caps->name, caps->id, caps->soc);
    printf("Backend: %s | Nugget 6.18: %s\n",
           inni_backend_name(),
           inni_kernel_is_nugget() ? "yes" : "no");
    printf("Display: %dx%d @ %d DPI | CPUs: %d\n",
           inni_fb_width(), inni_fb_height(), caps->fb_dpi, caps->cpu_cores);

    if (caps->has_haptics) {
        inni_vibrate(25);
    }

    inni_shutdown();
    return 0;
}
```

### Capability Matrix (`struct inni_device_caps`)

| Field | Y1 (Nugget 6.18) | Y2 (Nugget 6.18) | Generic Future |
| :--- | :--- | :--- | :--- |
| `model` | `INNI_MODEL_Y1` | `INNI_MODEL_Y2` | `INNI_MODEL_GENERIC` |
| `kernel_kind` | `INNI_KERNEL_NUGGET_618` (or `LEGACY_34`) | `INNI_KERNEL_NUGGET_618` | Auto-detected |
| `soc` | `"MT6572"` | `"MT6582"` | `"ARM"` |
| `cpu_cores` | `2` | `4` | Live `_SC_NPROCESSORS_CONF` |
| `fb_width` × `fb_height` | `480 × 360` | `480 × 360` | Live `vinfo.xres × yres` |
| `has_speaker` | `true` | `true` | `false` |
| `has_haptics` | `true` | `true` | Probed |
| `has_clickwheel` | `true` | `true` | Probed |
| `has_internal_storage` | `false` | `true` | Probed |
| `has_hw_video` | `true` | `true` | `false` |
| `video_codec_mask` | H.264 | H.264 + MPEG-4 Part 2 | `0` |
| `video_backend` | `INNI_VIDEO_BACKEND_Y1_MTK` | `INNI_VIDEO_BACKEND_Y2_VDEC` | `INNI_VIDEO_BACKEND_NONE` |
| `video_max_width` × `video_max_height` | `1280 × 720` | `1920 × 1088` | `0 × 0` |
| `video_max_refs` / `video_max_frames` | `16` / `16` | `16` / `24` | `0` / `0` |

---

## 3. Subsystem API Reference

### 3.1 Display & Backlight (`inni_display.c`)
- **Framebuffer**: `inni_fb_init()`, `inni_fb_close()`, `inni_fb_width()`, `inni_fb_height()`, `inni_fb_present_rgb565()`, `inni_fb_present_xrgb8888()`, `inni_fb_set_eco_mode()`.
- **Backlight**: `inni_backlight_set_raw(0..255)`, `inni_backlight_set_percent(0..100)`, `inni_backlight_get_raw()`.
  - On Nugget 6.18, raw `0..255` is written directly to `/sys/class/backlight/y1-backlight/brightness` (no double-mapping; the kernel driver handles the full ultra-dim/linear/boost ISINK curve).
  - On legacy 3.4, InniLib remaps `1..15` and `221..255` via MT6323 ISINK `pmic_access`.
- **Visual FX & Power**: Night Shift, Extra Dim, Color Filters, Invert Colors, Dynamic Refresh Rate (`/proc/y1_refresh`), `inni_display_enter_early_suspend()` (uses `FBIOBLANK` + wheel sleep + CPU clamp on 6.18), `inni_power_set_idle_sleep()` (enters real Linux `mem`/`freeze` sleep woken by PMIC PWRKEY EINT16 IRQ).

### 3.2 Audio Playback, Capture & Transparency (`inni_audio.c`)
- **Playback**: `inni_audio_open(sample_rate)`, `inni_audio_set_sample_rate()`, `inni_audio_write_pcm()`, `inni_audio_close()`.
  - On Nugget 6.18, uses pure-C ALSA ioctls on `/dev/snd/pcmC0D0p` (44.1 / 48 kHz S16LE stereo) with automatic Accessibility DSP processing (`inni_a11y_process_pcm()`).
- **Hardware Analog Volume**: `inni_audio_set_hp_analog_gain(idx_l, idx_r)` (`0..7` per channel) writes `"Headphone PGA Index"` on Y1 6.18 (pop-free 1-step ramp in `y1_audio.c`), falling back to `"Master Playback Volume"` on Y2 CS43131.
- **Microphone Capture**: `inni_audio_rec_start(source, sample_rate)`, `inni_audio_rec_read(buf, bytes)`, `inni_audio_rec_stop()`, `inni_audio_set_recording_pga_db(gain_db)`.
  - On Nugget 6.18, opens `/dev/snd/pcmC0D0c`, sets `"Capture Source"` (`0`=Internal Mic, `1`=Headset Mic) and `"Capture PGA"` (`0..5` = 0..+30 dB), reads via `SNDRV_PCM_IOCTL_READI_FRAMES`, and applies a DC-blocking HPF + gentle LPF.
- **Hardware Transparency Mode**: `inni_audio_set_transparency(enable, level_pct)`, `inni_audio_set_transparency_volume(level_pct)`, `inni_audio_get_transparency()`.
  - On Nugget 6.18, controls `"Transparency Switch"` and `"Transparency Volume"` on `/dev/snd/controlC0`, routing the MT6323 mic directly through the MT6572 AFE interconnect (`I03 -> O03/O04`) for sub-millisecond hear-through.

### 3.3 Input, Smooth Wheel, Jack & MFB (`inni_input.c`)
- **Events**: `inni_input_init()`, `inni_input_poll(&ev, timeout_ms)`, `inni_input_set_touch_scanning()`.
- **8-Pad / 12-Pad Capacitive Wheel**: `inni_wheel_pads_available()`, `inni_wheel_pads_set_enabled()`, `inni_wheel_pads_poll_delta()`, configurable speed/accel/inertia via `settings.conf`.
- **Headphone Jack & Wired Headset MFB**: `inni_jack_get_raw_state()`, `inni_jack_is_inserted()`, `inni_jack_has_mic()`, `inni_jack_is_settled(ms)`.
  - Reads `/sys/class/switch/h2w/state` (legacy 3.4), `/proc/y1_jack` (Nugget 6.18 Y1), or `/sys/class/extcon/extcon0/state` (Y2).
  - Maps `ACCDET` `KEY_PLAYPAUSE` events to `INNI_BTN_HEADSET_MFB`.

### 3.4 CPU & Power Policy (`inni_cpu.c`)
- **Modes (`enum inni_cpu_mode_id`)**:
  - `INNI_CPU_MODE_DYNAMIC` (`0`): `ondemand` (`299 MHz` – `dynamic_max_mhz`, default `1001 MHz`)
  - `INNI_CPU_MODE_POWERSAVE` (`1`): Strict `299 MHz` (`userspace` governor set before tightening `scaling_min_freq`/`scaling_max_freq`/`scaling_setspeed`)
  - `INNI_CPU_MODE_BALANCED` (`2`): Fixed `1001 MHz`
  - `INNI_CPU_MODE_PERFORMANCE` (`3`): Fixed `1196 MHz`
  - `INNI_CPU_MODE_TURBO` (`4`): Fixed `1300 MHz`
- **Strict Persistence**: `inni_cpu_set_screen_off_clamp()` and `inni_cpu_boost_for_conversion()` probe live sysfs + `settings.conf` when saving the active mode so fixed modes (e.g. 299 MHz) are never silently reverted to `ondemand`.
- **Charging Policy**: `inni_power_set_fast_charge(bool)` (450/800 mA via `battery/fast_charge`), `inni_power_set_charge_limit(pct)` (via `battery/charge_enable`).

### 3.5 Bluetooth Stack (`inni_bt.c`)
- Custom pure-C Bluetooth Classic + BLE stack (HCI, L2CAP, SDP, AVDTP, A2DP SBC/SBC-XQ/AAC via NEON `libfdk-aac.a`, AVRCP 1.4+ metadata & Absolute Volume, BT Receiver mode, HFP/SCO, HID remotes, BLE GATT).
- On Nugget 6.18 (`bt_hci_index == 0`), opens an exclusive `AF_BLUETOOTH` `HCI_CHANNEL_USER` socket on `hci0` (automatically activating CONSYS and unblocking rfkill if needed), with retry handling and zero BlueZ dependency.

### 3.6 USB Gadget & 64-Bit RTC (`inni_usb.c`, `inni_ipod_sync.c`)
- **Mass Storage & iPod 5.5G Mode**: `inni_usb_attach_mass_storage()`, `inni_usb_detach_mass_storage()`, `inni_usb_set_ipod_mode()`, `inni_usb_is_serial_active()`.
  - Uses ConfigFS (`/sys/kernel/config/usb_gadget/nugget`) on Nugget 6.18 and `/proc/y1_ipod_vpd` for Apple EVPD (`0x00`/`0x80`/`0xC0`/`0xC2..`).
  - Safe detach on 6.18: excludes runtime log/state files from `.system` change detection and avoids unsafe `BLKFLSBUF` on mounted SD partitions.
- **Y2038-Safe 64-Bit RTC**: `inni_rtc_get_time()`, `inni_rtc_set_time()`, `inni_usb_sync_clock_from_sdcard()`.

### 3.7 Hardware Video Decoder (Y1, Y2 & Future Backends)
- **Runtime API**: `inni_video_available()`, `inni_video_codec_supported()`, `inni_video_backend()`, `inni_video_backend_name()`, `inni_video_open()`, `inni_video_decode()`, `inni_video_flush()`, `inni_video_close()`, `inni_video_strerror()`.
- **Y1 backend (`y1-mtk`)**: H.264 only, up to 1280×720, through `/dev/Vcodec` and the stock Bionic helper `/mnt/sdcard/.system/mtk_bionic/bin/y1_vdec_hw`. Pass Annex B SPS/PPS or an `avcC` box as `extradata`, or put SPS/PPS in the first access unit. Output is planar YUV420P in display order.
- **Y2 backend (`y2-vdec`)**: H.264 and MPEG-4 Part 2 through `/dev/y2-vdec`, up to 1920×1088, direct planar YUV420P. InniLib parses SPS/PPS, picture order, reference marking and DPB state for H.264, and VOL/VOP headers and reference anchors for MPEG-4 Part 2. Unsupported stream features return `-ENOTSUP` so applications can fall back to software decoding.
  - H.264 scope: progressive frame-only 4:2:0 8-bit, POC types 0 and 2. Field/MBAFF, scaling matrices, SP/SI and POC type 1 are rejected.
  - MPEG-4 Part 2 scope: progressive rectangular 4:2:0 8-bit Simple/Advanced Simple, H.263/MPEG quantizers, B pictures. Interlaced, sprites/GMC, data partitioning and short headers are rejected.
  - Y2 returns pictures in decode order (reorder B pictures in the application if needed); cropping is applied.
- **Frame pointers** stay valid until the next decode, flush or close on the same decoder. Decode returns `1` with `out_frame` filled, `0` when more input is needed, and a negative errno on error.

```c
struct inni_video_config cfg = {
    .codec = INNI_VIDEO_CODEC_H264,
    .extradata = avcc, .extradata_size = avcc_size, /* or Annex B SPS/PPS */
};
inni_video_decoder *dec = inni_video_open(&cfg);
struct inni_video_frame frame;
int rc = inni_video_decode(dec, au, au_size, pts_ms, &frame);
if (rc == 1) render_yuv420p(frame.y, frame.u, frame.v,
                           frame.y_stride, frame.u_stride, frame.v_stride,
                           frame.width, frame.height);
inni_video_close(dec);
```

---

## 4. Porting InniLib 2.1 to a New Device

1. Create `innilib/src/backends/backend_<model>.c` implementing `inni_backend_fill_<model>(struct inni_hal_backend *b, enum inni_kernel_kind kkind)` with device paths, `struct inni_device_caps`, clickwheel pad masks and the `has_hw_video` / `video_codec_mask` / `video_backend` / `video_max_*` capability fields.
2. Register Device Tree / sysfs detection and the video device node in `innilib/src/backends/inni_backend.c`.
3. For a new hardware video decoder, add an `INNI_VIDEO_BACKEND_*` value in `innilib/include/innilib.h`, a `inni_video_<name>.c` backend, and dispatch in `innilib/src/inni_video.c` and `innilib/Makefile` (`VIDEO_SRCS`).
4. Add `devices/<model>/device.conf` and `kernels/<model>/` for `kernels/build_kernel.sh`.

---

## 5. Building & Linking

```bash
# Build static & shared libraries (also mirrors liby1.a / liby1.so)
make -C innilib DEVICE=y1
make -C innilib DEVICE=y2
```

In your application `Makefile`:
```makefile
CFLAGS  += -I../innilib/include
LDFLAGS += ../innilib/build/libinni.a ../innilib/third_party/fdk-aac/lib/libfdk-aac.a -lpthread -lm
```

---

## 6. Migrating from `liby1` to `InniLib 2.0`

1. Replace `#include "liby1.h"` with `#include "innilib.h"`.
2. Replace `y1_*` / `Y1_*` prefixes with `inni_*` / `INNI_*`.
3. Update `Makefile` paths from `../liby1` / `liby1.a` to `../innilib` / `libinni.a`.
4. Existing code keeping `#include "liby1.h"` continues to compile unchanged through the compatibility shim.
