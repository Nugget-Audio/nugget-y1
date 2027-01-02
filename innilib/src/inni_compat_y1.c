/***************************************************************************
 * inni_compat_y1.c - Linker-Level ABI Compatibility Wrappers (y1_* -> inni_*)
 *
 * Ensures cached objects, external apps, and Rockbox files declaring
 * extern y1_*() without liby1.h link cleanly against libinni / InniLib.
 ****************************************************************************/
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "innilib.h"

void y1_logf(const char *fmt, ...)
{
    if (!inni_log_is_enabled() || !fmt)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len > 0) {
        if ((size_t)len >= sizeof(buf))
            len = (int)(sizeof(buf) - 1);
        inni_log_raw(buf, (size_t)len);
    }
}

int y1_init(void)
{
    return inni_init();
}

void y1_shutdown(void)
{
    inni_shutdown();
}

const char * y1_device_id(void)
{
    return inni_device_id();
}

const char * y1_device_name(void)
{
    return inni_device_name();
}

const struct inni_device_caps * y1_get_caps(void)
{
    return inni_get_caps();
}

enum inni_device_model y1_device_model(void)
{
    return inni_device_model();
}

enum inni_kernel_kind y1_kernel_kind(void)
{
    return inni_kernel_kind();
}

bool y1_kernel_is_nugget(void)
{
    return inni_kernel_is_nugget();
}

const char * y1_backend_name(void)
{
    return inni_backend_name();
}

const char * y1_sdcard_root(void)
{
    return inni_sdcard_root();
}

const char * y1_internal_root(void)
{
    return inni_internal_root();
}

const char * y1_system_dir(void)
{
    return inni_system_dir();
}

bool y1_sysfs_write(const char *path, const char *val)
{
    return inni_sysfs_write(path, val);
}

bool y1_sysfs_write_int(const char *path, int val)
{
    return inni_sysfs_write_int(path, val);
}

bool y1_sysfs_read(const char *path, char *buf, size_t size)
{
    return inni_sysfs_read(path, buf, size);
}

bool y1_sysfs_read_int(const char *path, int *out_val)
{
    return inni_sysfs_read_int(path, out_val);
}

void y1_log_set_enabled(bool enabled)
{
    inni_log_set_enabled(enabled);
}

bool y1_log_is_enabled(void)
{
    return inni_log_is_enabled();
}

void y1_log_raw(const char *msg, size_t len)
{
    inni_log_raw(msg, len);
}

void y1_log(const char *msg)
{
    inni_log(msg);
}

int y1_battery_percent(void)
{
    return inni_battery_percent();
}

int y1_battery_voltage_mv(void)
{
    return inni_battery_voltage_mv();
}

int y1_battery_current_ma(void)
{
    return inni_battery_current_ma();
}

bool y1_battery_is_charging(void)
{
    return inni_battery_is_charging();
}

bool y1_power_usb_online(void)
{
    return inni_power_usb_online();
}

bool y1_power_usb_data_online(void)
{
    return inni_power_usb_data_online();
}

bool y1_vibrate_available(void)
{
    return inni_vibrate_available();
}

void y1_vibrate(int ms)
{
    inni_vibrate(ms);
}

__attribute__((noreturn)) void y1_sys_poweroff(void)
{
    inni_sys_poweroff();
}

__attribute__((noreturn)) void y1_sys_reboot(void)
{
    inni_sys_reboot();
}

int y1_fb_init(void)
{
    return inni_fb_init();
}

void y1_fb_close(void)
{
    inni_fb_close();
}

bool y1_fb_is_ready(void)
{
    return inni_fb_is_ready();
}

int y1_fb_width(void)
{
    return inni_fb_width();
}

int y1_fb_height(void)
{
    return inni_fb_height();
}

int y1_fb_bpp(void)
{
    return inni_fb_bpp();
}

int y1_fb_stride(void)
{
    return inni_fb_stride();
}

uint8_t * y1_fb_mmap_ptr(void)
{
    return inni_fb_mmap_ptr();
}

void y1_fb_flip(void)
{
    inni_fb_flip();
}

void y1_fb_set_eco_mode(bool eco_on)
{
    inni_fb_set_eco_mode(eco_on);
}

void y1_fb_set_fps_cap(int fps)
{
    inni_fb_set_fps_cap(fps);
}

int y1_fb_get_fps_cap(void)
{
    return inni_fb_get_fps_cap();
}

void y1_display_set_night_shift(int mode, int intensity_pct, int start_hour, int end_hour)
{
    inni_display_set_night_shift(mode, intensity_pct, start_hour, end_hour);
}

void y1_display_get_night_shift(int *mode, int *intensity_pct, int *start_hour, int *end_hour)
{
    inni_display_get_night_shift(mode, intensity_pct, start_hour, end_hour);
}

void y1_display_set_extra_dim(int pct)
{
    inni_display_set_extra_dim(pct);
}

int y1_display_get_extra_dim(void)
{
    return inni_display_get_extra_dim();
}

void y1_display_set_color_fx(int invert, int color_filter, int overlay_mode, int overlay_opacity, int sw_contrast, int sw_brightness)
{
    inni_display_set_color_fx(invert, color_filter, overlay_mode, overlay_opacity, sw_contrast, sw_brightness);
}

void y1_display_get_color_fx(int *invert, int *color_filter, int *overlay_mode, int *overlay_opacity, int *sw_contrast, int *sw_brightness)
{
    inni_display_get_color_fx(invert, color_filter, overlay_mode, overlay_opacity, sw_contrast, sw_brightness);
}

uint32_t y1_fb_rgb565_to_xrgb8888(uint16_t px)
{
    return inni_fb_rgb565_to_xrgb8888(px);
}

void y1_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px, int x, int y, int width, int height, inni_pixel_blend_fn blend_cb, void *blend_user)
{
    inni_fb_blit_rgb565_rect(src_base, src_stride_px, x, y, width, height, blend_cb, blend_user);
}

void y1_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px, int x, int y, int width, int height, inni_pixel_blend_fn blend_cb, void *blend_user)
{
    inni_fb_blit_rgb565_classic_scaled(src_base, src_stride_px, x, y, width, height, blend_cb, blend_user);
}

void y1_fb_present_rgb565(const uint16_t *pixels_480x360)
{
    inni_fb_present_rgb565(pixels_480x360);
}

void y1_fb_present_xrgb8888(const uint32_t *pixels_480x360)
{
    inni_fb_present_xrgb8888(pixels_480x360);
}

bool y1_fb_display_raw_screen(const char *name, uint16_t *out_fb16, int fb16_stride_px, bool classic_320x240)
{
    return inni_fb_display_raw_screen(name, out_fb16, fb16_stride_px, classic_320x240);
}

void y1_backlight_set_raw(int val_0_to_255)
{
    inni_backlight_set_raw(val_0_to_255);
}

void y1_backlight_set_percent(int pct_0_to_100)
{
    inni_backlight_set_percent(pct_0_to_100);
}

int y1_backlight_get_raw(void)
{
    return inni_backlight_get_raw();
}

void y1_display_enter_early_suspend(void)
{
    inni_display_enter_early_suspend();
}

void y1_display_exit_early_suspend(void)
{
    inni_display_exit_early_suspend();
}

bool y1_display_is_early_suspended(void)
{
    return inni_display_is_early_suspended();
}

void y1_display_set_dynamic_refresh(bool enabled)
{
    inni_display_set_dynamic_refresh(enabled);
}

bool y1_display_get_dynamic_refresh(void)
{
    return inni_display_get_dynamic_refresh();
}

void y1_display_set_refresh_hz(int hz)
{
    inni_display_set_refresh_hz(hz);
}

void y1_display_notify_activity(void)
{
    inni_display_notify_activity();
}

void y1_power_set_idle_sleep(bool allow_suspend)
{
    inni_power_set_idle_sleep(allow_suspend);
}

bool y1_power_is_mem_suspended(void)
{
    return inni_power_is_mem_suspended();
}

unsigned long y1_input_read_wake_irq_count(void)
{
    return inni_input_read_wake_irq_count();
}

void y1_cpu_set_mode(int mode)
{
    inni_cpu_set_mode(mode);
}

int y1_cpu_get_mode(void)
{
    return inni_cpu_get_mode();
}

void y1_cpu_set_dual_core(bool dual_core)
{
    inni_cpu_set_dual_core(dual_core);
}

bool y1_cpu_is_dual_core(void)
{
    return inni_cpu_is_dual_core();
}

int y1_cpu_get_freq_mhz(void)
{
    return inni_cpu_get_freq_mhz();
}

void y1_cpu_set_screen_off_clamp(bool screen_off)
{
    inni_cpu_set_screen_off_clamp(screen_off);
}

void y1_cpu_boost_for_conversion(bool enable)
{
    inni_cpu_boost_for_conversion(enable);
}

int y1_input_init(void)
{
    return inni_input_init();
}

void y1_input_close(void)
{
    inni_input_close();
}

int y1_input_poll(struct inni_input_event *out_ev, int timeout_ms)
{
    return inni_input_poll(out_ev, timeout_ms);
}

uint32_t y1_input_map_keycode(int keycode)
{
    return inni_input_map_keycode(keycode);
}

void y1_input_set_touch_scanning(bool enabled)
{
    inni_input_set_touch_scanning(enabled);
}

bool y1_wheel_pads_available(void)
{
    return inni_wheel_pads_available();
}

void y1_wheel_pads_set_enabled(bool enable)
{
    inni_wheel_pads_set_enabled(enable);
}

bool y1_wheel_pads_is_enabled(void)
{
    return inni_wheel_pads_is_enabled();
}

int y1_wheel_pads_read_mask(void)
{
    return inni_wheel_pads_read_mask();
}

bool y1_wheel_pads_is_touched(void)
{
    return inni_wheel_pads_is_touched();
}

int y1_wheel_pads_poll_delta(int *out_steps, int steps_per_rev)
{
    return inni_wheel_pads_poll_delta(out_steps, steps_per_rev);
}

int y1_wheel_pads_get_angle_q4(void)
{
    return inni_wheel_pads_get_angle_q4();
}

int y1_wheel_pads_get_angle_deg(void)
{
    return inni_wheel_pads_get_angle_deg();
}

int y1_wheel_pads_get_raw_velocity(void)
{
    return inni_wheel_pads_get_raw_velocity();
}

bool y1_wheel_pads_is_fast_scroll(void)
{
    return inni_wheel_pads_is_fast_scroll();
}

int y1_wheel_pads_abc_step_divider(void)
{
    return inni_wheel_pads_abc_step_divider();
}

uint32_t y1_wheel_pads_get_touch_gen(void)
{
    return inni_wheel_pads_get_touch_gen();
}

void y1_wheel_pads_flush_pending(void)
{
    inni_wheel_pads_flush_pending();
}

void y1_wheel_reload_config(void)
{
    inni_wheel_reload_config();
}

void y1_wheel_get_config(struct inni_wheel_config *out)
{
    inni_wheel_get_config(out);
}

bool y1_wheel_button_allowed(uint32_t btn)
{
    return inni_wheel_button_allowed(btn);
}

int y1_jack_get_raw_state(void)
{
    return inni_jack_get_raw_state();
}

bool y1_jack_is_inserted(void)
{
    return inni_jack_is_inserted();
}

bool y1_jack_has_mic(void)
{
    return inni_jack_has_mic();
}

bool y1_jack_is_settled(uint32_t settle_ms)
{
    return inni_jack_is_settled(settle_ms);
}

int y1_audio_open(unsigned long sample_rate)
{
    return inni_audio_open(sample_rate);
}

void y1_audio_close(void)
{
    inni_audio_close();
}

void y1_audio_reinit_if_open(void)
{
    inni_audio_reinit_if_open();
}

void y1_audio_mark_suspended(bool full_mem_suspend)
{
    inni_audio_mark_suspended(full_mem_suspend);
}

bool y1_audio_is_open(void)
{
    return inni_audio_is_open();
}

int y1_audio_get_fd(void)
{
    return inni_audio_get_fd();
}

bool y1_audio_set_sample_rate(unsigned long sample_rate)
{
    return inni_audio_set_sample_rate(sample_rate);
}

unsigned long y1_audio_get_sample_rate(void)
{
    return inni_audio_get_sample_rate();
}

void y1_audio_set_hp_analog_gain(int idx_l, int idx_r)
{
    inni_audio_set_hp_analog_gain(idx_l, idx_r);
}

void y1_audio_set_dma_running(bool running)
{
    inni_audio_set_dma_running(running);
}

ssize_t y1_audio_write_pcm(const void *pcm_stereo_s16, size_t bytes)
{
    return inni_audio_write_pcm(pcm_stereo_s16, bytes);
}

bool y1_audio_set_deep_idle(bool allow_cpu_powerdown)
{
    return inni_audio_set_deep_idle(allow_cpu_powerdown);
}

void y1_audio_wake_lock(bool hold)
{
    inni_audio_wake_lock(hold);
}

void y1_audio_enable_recording_path(enum inni_audio_rec_source source)
{
    inni_audio_enable_recording_path(source);
}

void y1_audio_disable_recording_path(void)
{
    inni_audio_disable_recording_path();
}

void y1_audio_set_recording_pga_db(int gain_db)
{
    inni_audio_set_recording_pga_db(gain_db);
}

bool y1_audio_rec_start(enum inni_audio_rec_source source, unsigned long sample_rate)
{
    return inni_audio_rec_start(source, sample_rate);
}

ssize_t y1_audio_rec_read(void *pcm_stereo_s16, size_t bytes)
{
    return inni_audio_rec_read(pcm_stereo_s16, bytes);
}

void y1_audio_rec_stop(void)
{
    inni_audio_rec_stop();
}

bool y1_audio_rec_is_active(void)
{
    return inni_audio_rec_is_active();
}

void y1_audio_set_fm_route(bool enable)
{
    inni_audio_set_fm_route(enable);
}

void y1_audio_set_fm_volume_cb(int vol_cb)
{
    inni_audio_set_fm_volume_cb(vol_cb);
}

bool y1_audio_set_transparency(bool enable, int level_pct)
{
    return inni_audio_set_transparency(enable, level_pct);
}

bool y1_audio_get_transparency(void)
{
    return inni_audio_get_transparency();
}

void y1_audio_set_transparency_volume(int level_pct)
{
    inni_audio_set_transparency_volume(level_pct);
}

void y1_audio_on_jack_unplug(void)
{
    inni_audio_on_jack_unplug();
}

void y1_audio_on_jack_settled(void)
{
    inni_audio_on_jack_settled();
}

bool y1_audio_speaker_is_supported(void)
{
    return inni_audio_speaker_is_supported();
}

void y1_audio_set_speaker_support_enabled(bool enabled)
{
    inni_audio_set_speaker_support_enabled(enabled);
}

bool y1_audio_set_speaker_active(bool active)
{
    return inni_audio_set_speaker_active(active);
}

bool y1_audio_is_speaker_active(void)
{
    return inni_audio_is_speaker_active();
}

void y1_audio_set_speaker_volume_pct(int pct)
{
    inni_audio_set_speaker_volume_pct(pct);
}

int y1_audio_get_speaker_volume_pct(void)
{
    return inni_audio_get_speaker_volume_pct();
}

enum inni_audio_route y1_audio_get_active_route(void)
{
    return inni_audio_get_active_route();
}

int y1_audio_get_route_volume_pct(enum inni_audio_route route)
{
    return inni_audio_get_route_volume_pct(route);
}

void y1_audio_set_route_volume_pct(enum inni_audio_route route, int pct)
{
    inni_audio_set_route_volume_pct(route, pct);
}

int y1_audio_get_active_volume_pct(void)
{
    return inni_audio_get_active_volume_pct();
}

void y1_audio_set_active_volume_pct(int pct)
{
    inni_audio_set_active_volume_pct(pct);
}

bool y1_audio_poll_route_change(enum inni_audio_route *new_route_out, int *new_vol_pct_out)
{
    return inni_audio_poll_route_change(new_route_out, new_vol_pct_out);
}

void y1_cpu_set_workload_hint(bool ui_burst, bool bt_stream)
{
    inni_cpu_set_workload_hint(ui_burst, bt_stream);
}

int y1_pmic_read_reg(uint32_t offset)
{
    return inni_pmic_read_reg(offset);
}

int y1_pmic_write_reg(uint32_t offset, uint32_t val, uint32_t mask)
{
    return inni_pmic_write_reg(offset, val, mask);
}

int y1_afe_write_reg(uint32_t offset, uint32_t val, uint32_t mask)
{
    return inni_afe_write_reg(offset, val, mask);
}

void y1_pmic_tune_accdet_debounce(void)
{
    inni_pmic_tune_accdet_debounce();
}

int y1_fm_power(bool on)
{
    return inni_fm_power(on);
}

bool y1_fm_is_powered(void)
{
    return inni_fm_is_powered();
}

int y1_fm_tune(int freq_hz)
{
    return inni_fm_tune(freq_hz);
}

int y1_fm_seek(int freq_hz, bool up)
{
    return inni_fm_seek(freq_hz, up);
}

int y1_fm_get_freq(void)
{
    return inni_fm_get_freq();
}

int y1_fm_set_volume(int vol_0_15)
{
    return inni_fm_set_volume(vol_0_15);
}

int y1_fm_set_mute(bool mute)
{
    return inni_fm_set_mute(mute);
}

bool y1_fm_is_muted(void)
{
    return inni_fm_is_muted();
}

int y1_fm_get_rssi(void)
{
    return inni_fm_get_rssi();
}

bool y1_fm_is_tuned(void)
{
    return inni_fm_is_tuned();
}

int y1_fm_set_mono(bool mono)
{
    return inni_fm_set_mono(mono);
}

bool y1_fm_is_stereo(void)
{
    return inni_fm_is_stereo();
}

bool y1_usb_attach_mass_storage(void)
{
    return inni_usb_attach_mass_storage();
}

void y1_usb_detach_mass_storage(void)
{
    inni_usb_detach_mass_storage();
}

bool y1_usb_is_storage_attached(void)
{
    return inni_usb_is_storage_attached();
}

bool y1_usb_check_host_ejected(void)
{
    return inni_usb_check_host_ejected();
}

bool y1_usb_reattach_if_ejected(void)
{
    return inni_usb_reattach_if_ejected();
}

bool y1_usb_is_serial_active(void)
{
    return inni_usb_is_serial_active();
}

void y1_usb_tune_performance(bool enable)
{
    inni_usb_tune_performance(enable);
}

bool y1_rtc_set_time(int64_t t)
{
    return inni_rtc_set_time(t);
}

int64_t y1_rtc_get_time(void)
{
    return inni_rtc_get_time();
}

bool y1_usb_sync_clock_from_sdcard(void)
{
    return inni_usb_sync_clock_from_sdcard();
}

void y1_usb_set_ipod_mode(bool enabled)
{
    inni_usb_set_ipod_mode(enabled);
}

bool y1_usb_get_ipod_mode(void)
{
    return inni_usb_get_ipod_mode();
}

bool y1_ipod_ensure_device_files(void)
{
    return inni_ipod_ensure_device_files();
}

bool y1_ipod_native_is_active(void)
{
    return inni_ipod_native_is_active();
}

void y1_ipod_native_invalidate(void)
{
    inni_ipod_native_invalidate();
}

bool y1_ipod_native_load_ramcache(struct inni_ipod_ramcache_data *out)
{
    return inni_ipod_native_load_ramcache(out);
}

void y1_ipod_native_free_ramcache(struct inni_ipod_ramcache_data *data)
{
    inni_ipod_native_free_ramcache(data);
}

bool y1_ipod_native_record_play(const char *rb_path, uint32_t play_delta, uint32_t unix_time, uint32_t bookmark_ms)
{
    return inni_ipod_native_record_play(rb_path, play_delta, unix_time, bookmark_ms);
}

bool y1_ipod_native_record_rating(const char *rb_path, int rating_rb)
{
    return inni_ipod_native_record_rating(rb_path, rating_rb);
}

bool y1_ipod_native_record_favorite(const char *rb_path, bool is_favorite)
{
    return inni_ipod_native_record_favorite(rb_path, is_favorite);
}

bool y1_ipod_native_has_albumart(const char *rb_path)
{
    return inni_ipod_native_has_albumart(rb_path);
}

bool y1_ipod_native_load_albumart_rgb565(const char *rb_path, uint16_t **out_rgb565, int *out_w, int *out_h)
{
    return inni_ipod_native_load_albumart_rgb565(rb_path, out_rgb565, out_w, out_h);
}

int y1_ipod_native_playlist_count(void)
{
    return inni_ipod_native_playlist_count();
}

const char * y1_ipod_native_playlist_name(int pl_idx)
{
    return inni_ipod_native_playlist_name(pl_idx);
}

int y1_ipod_native_playlist_track_count(int pl_idx)
{
    return inni_ipod_native_playlist_track_count(pl_idx);
}

const char * y1_ipod_native_playlist_track_path(int pl_idx, int tr_idx)
{
    return inni_ipod_native_playlist_track_path(pl_idx, tr_idx);
}

bool y1_ipod_native_save_playlist(int pl_idx, const char **track_paths, int track_count)
{
    return inni_ipod_native_save_playlist(pl_idx, track_paths, track_count);
}

int y1_ipod_native_video_count(void)
{
    return inni_ipod_native_video_count();
}

bool y1_ipod_native_video_get(int idx, struct inni_ipod_video_info *out)
{
    return inni_ipod_native_video_get(idx, out);
}

int y1_ipod_photo_count(void)
{
    return inni_ipod_photo_count();
}

bool y1_ipod_photo_get_info(int idx, struct inni_ipod_photo_info *out)
{
    return inni_ipod_photo_get_info(idx, out);
}

bool y1_ipod_photo_load_rgb565(int idx, uint16_t **out_rgb565, int *out_w, int *out_h)
{
    return inni_ipod_photo_load_rgb565(idx, out_rgb565, out_w, out_h);
}

int y1_ipod_photo_album_count(void)
{
    return inni_ipod_photo_album_count();
}

bool y1_ipod_photo_album_get_info(int album_idx, struct inni_ipod_photo_album_info *out)
{
    return inni_ipod_photo_album_get_info(album_idx, out);
}

int y1_ipod_photo_album_get_photo_index(int album_idx, int item_idx)
{
    return inni_ipod_photo_album_get_photo_index(album_idx, item_idx);
}

void y1_bt_set_callbacks(const struct inni_bt_callbacks *cbs)
{
    inni_bt_set_callbacks(cbs);
}

void y1_bt_set_receiver_auto_connect(bool enable)
{
    inni_bt_set_receiver_auto_connect(enable);
}

void y1_bt_init(void)
{
    inni_bt_init();
}

void y1_bt_set_enabled(bool enable)
{
    inni_bt_set_enabled(enable);
}

bool y1_bt_is_enabled(void)
{
    return inni_bt_is_enabled();
}

void y1_bt_set_receiver_mode(bool enable)
{
    inni_bt_set_receiver_mode(enable);
}

bool y1_bt_is_receiver_mode(void)
{
    return inni_bt_is_receiver_mode();
}

bool y1_bt_receiver_send_control(enum inni_bt_receiver_command command)
{
    return inni_bt_receiver_send_control(command);
}

enum inni_bt_state y1_bt_get_state(void)
{
    return inni_bt_get_state();
}

const char * y1_bt_get_status_str(void)
{
    return inni_bt_get_status_str();
}

const char * y1_bt_get_connected_name(void)
{
    return inni_bt_get_connected_name();
}

int y1_bt_start_scan(void)
{
    return inni_bt_start_scan();
}

bool y1_bt_is_scanning(void)
{
    return inni_bt_is_scanning();
}

int y1_bt_get_devices(struct inni_bt_device *out_devs, int max_devs)
{
    return inni_bt_get_devices(out_devs, max_devs);
}

int y1_bt_get_paired_devices(struct inni_bt_device *out_devs, int max_devs)
{
    return inni_bt_get_paired_devices(out_devs, max_devs);
}

int y1_bt_get_new_devices(struct inni_bt_device *out_devs, int max_devs)
{
    return inni_bt_get_new_devices(out_devs, max_devs);
}

int y1_bt_connect_device(const uint8_t bdaddr[6])
{
    return inni_bt_connect_device(bdaddr);
}

int y1_bt_connect_device_with_pin(const uint8_t bdaddr[6], const char *pin)
{
    return inni_bt_connect_device_with_pin(bdaddr, pin);
}

void y1_bt_disconnect(void)
{
    inni_bt_disconnect();
}

void y1_bt_forget_device(const uint8_t bdaddr[6])
{
    inni_bt_forget_device(bdaddr);
}

bool y1_bt_a2dp_is_streaming(void)
{
    return inni_bt_a2dp_is_streaming();
}

uint8_t y1_bt_receiver_get_play_status(void)
{
    return inni_bt_receiver_get_play_status();
}

uint32_t y1_bt_receiver_art_generation(void)
{
    return inni_bt_receiver_art_generation();
}

void y1_bt_a2dp_write_pcm(const void *buf, size_t bytes, unsigned long sampr)
{
    inni_bt_a2dp_write_pcm(buf, bytes, sampr);
}

size_t y1_bt_a2dp_get_ring_free(void)
{
    return inni_bt_a2dp_get_ring_free();
}

void y1_bt_store_active_volume(int vol)
{
    inni_bt_store_active_volume(vol);
}

int y1_bt_get_active_device_volume(void)
{
    return inni_bt_get_active_device_volume();
}

int y1_bt_get_device_codec(const uint8_t bdaddr[6])
{
    return inni_bt_get_device_codec(bdaddr);
}

void y1_bt_set_device_codec(const uint8_t bdaddr[6], int codec)
{
    inni_bt_set_device_codec(bdaddr, codec);
}

int y1_bt_get_active_device_codec(void)
{
    return inni_bt_get_active_device_codec();
}

void y1_bt_set_active_device_codec(int codec)
{
    inni_bt_set_active_device_codec(codec);
}

void y1_bt_update_metadata(const char *title, const char *artist, const char *album, uint32_t duration_ms, uint32_t position_ms, uint8_t play_status)
{
    inni_bt_update_metadata(title, artist, album, duration_ms, position_ms, play_status);
}

void y1_bt_get_receiver_metadata(char *title, size_t title_size, char *artist, size_t artist_size, char *album, size_t album_size)
{
    inni_bt_get_receiver_metadata(title, title_size, artist, artist_size, album, album_size);
}

void y1_bt_get_receiver_play_info(uint8_t *play_status, uint32_t *position_ms, uint32_t *duration_ms)
{
    inni_bt_get_receiver_play_info(play_status, position_ms, duration_ms);
}

bool y1_bt_poll_connection_notify(bool *connected, char *name_buf, size_t name_sz)
{
    return inni_bt_poll_connection_notify(connected, name_buf, name_sz);
}

bool y1_bt_get_active_bdaddr(uint8_t out_bd[6])
{
    return inni_bt_get_active_bdaddr(out_bd);
}

bool y1_bt_is_connected(void)
{
    return inni_bt_is_connected();
}

void y1_bt_start_mic(void)
{
    inni_bt_start_mic();
}

void y1_bt_stop_mic(void)
{
    inni_bt_stop_mic();
}

ssize_t y1_bt_read_mic_pcm(void *out_buf, size_t max_bytes)
{
    return inni_bt_read_mic_pcm(out_buf, max_bytes);
}

void y1_bt_set_volume_callback(void (*cb)(uint8_t abs_vol))
{
    inni_bt_set_volume_callback(cb);
}

bool y1_bt_set_absolute_volume(uint8_t abs_vol)
{
    return inni_bt_set_absolute_volume(abs_vol);
}

uint8_t y1_bt_get_absolute_volume(void)
{
    return inni_bt_get_absolute_volume();
}

bool y1_bt_has_absolute_volume(void)
{
    return inni_bt_has_absolute_volume();
}

int y1_bt_get_battery_percent(void)
{
    return inni_bt_get_battery_percent();
}

bool y1_bt_get_airpods_battery(int *left_pct, int *right_pct, int *case_pct)
{
    return inni_bt_get_airpods_battery(left_pct, right_pct, case_pct);
}

void y1_cpu_set_dynamic_max_mhz(int mhz)
{
    inni_cpu_set_dynamic_max_mhz(mhz);
}

int y1_cpu_get_dynamic_max_mhz(void)
{
    return inni_cpu_get_dynamic_max_mhz();
}

void y1_power_set_fast_charge(bool enable)
{
    inni_power_set_fast_charge(enable);
}

void y1_power_set_charge_limit(int pct)
{
    inni_power_set_charge_limit(pct);
}

void y1_power_apply_charge_policy(void)
{
    inni_power_apply_charge_policy();
}

void y1_audio_set_dma_buffer_kb(int kb)
{
    inni_audio_set_dma_buffer_kb(kb);
}

int y1_audio_get_dma_buffer_kb(void)
{
    return inni_audio_get_dma_buffer_kb();
}

void y1_sfx_set_config(bool enabled, int volume_pct)
{
    inni_sfx_set_config(enabled, volume_pct);
}

void y1_sfx_get_config(bool *enabled_out, int *volume_pct_out)
{
    inni_sfx_get_config(enabled_out, volume_pct_out);
}

void y1_sfx_reload_config(void)
{
    inni_sfx_reload_config();
}

void y1_sfx_play(enum inni_sfx_id id)
{
    inni_sfx_play(id);
}

void y1_sfx_release_audio(void)
{
    inni_sfx_release_audio();
}

int y1_bt_get_connected_devices(struct inni_bt_conn_info *out_conns, int max_conns)
{
    return inni_bt_get_connected_devices(out_conns, max_conns);
}

int y1_bt_get_connected_count(void)
{
    return inni_bt_get_connected_count();
}

int y1_bt_connect_aux_device(const uint8_t bdaddr[6])
{
    return inni_bt_connect_aux_device(bdaddr);
}

void y1_bt_disconnect_device(const uint8_t bdaddr[6])
{
    inni_bt_disconnect_device(bdaddr);
}

int y1_bt_ble_start_scan(void)
{
    return inni_bt_ble_start_scan();
}

void y1_bt_ble_stop_scan(void)
{
    inni_bt_ble_stop_scan();
}

bool y1_bt_ble_is_scanning(void)
{
    return inni_bt_ble_is_scanning();
}

int y1_bt_ble_get_devices(struct inni_bt_ble_device *out_devs, int max_devs)
{
    return inni_bt_ble_get_devices(out_devs, max_devs);
}

int y1_bt_ble_connect(const uint8_t bdaddr[6], uint8_t addr_type)
{
    return inni_bt_ble_connect(bdaddr, addr_type);
}

void y1_bt_ble_disconnect(const uint8_t bdaddr[6])
{
    inni_bt_ble_disconnect(bdaddr);
}

bool y1_bt_ble_gatt_write(const uint8_t bdaddr[6], uint16_t handle, const uint8_t *data, size_t len, bool without_response)
{
    return inni_bt_ble_gatt_write(bdaddr, handle, data, len, without_response);
}

bool y1_bt_ble_gatt_read(const uint8_t bdaddr[6], uint16_t handle)
{
    return inni_bt_ble_gatt_read(bdaddr, handle);
}

void y1_bt_set_ble_notify_callback(void (*cb)(const uint8_t bdaddr[6], uint16_t handle, const uint8_t *data, size_t len))
{
    inni_bt_set_ble_notify_callback(cb);
}

void y1_wifi_init(void)
{
    inni_wifi_init();
}

void y1_wifi_set_enabled(bool enable)
{
    inni_wifi_set_enabled(enable);
}

bool y1_wifi_is_enabled(void)
{
    return inni_wifi_is_enabled();
}

enum inni_wifi_state y1_wifi_get_state(void)
{
    return inni_wifi_get_state();
}

const char * y1_wifi_get_status_str(void)
{
    return inni_wifi_get_status_str();
}

void y1_wifi_get_connected_ssid(char *buf, size_t size)
{
    inni_wifi_get_connected_ssid(buf, size);
}

void y1_wifi_get_ip(char *buf, size_t size)
{
    inni_wifi_get_ip(buf, size);
}

int y1_wifi_get_rssi(void)
{
    return inni_wifi_get_rssi();
}

int y1_wifi_start_scan(void)
{
    return inni_wifi_start_scan();
}

bool y1_wifi_is_scanning(void)
{
    return inni_wifi_is_scanning();
}

int y1_wifi_get_networks(struct inni_wifi_network *out_nets, int max_nets)
{
    return inni_wifi_get_networks(out_nets, max_nets);
}

int y1_wifi_connect(const char *ssid, const char *psk)
{
    return inni_wifi_connect(ssid, psk);
}

void y1_wifi_disconnect(void)
{
    inni_wifi_disconnect();
}

void y1_wifi_forget(const char *ssid)
{
    inni_wifi_forget(ssid);
}

void y1_mod_init(const char *app_id)
{
    inni_mod_init(app_id);
}

void y1_mod_shutdown(void)
{
    inni_mod_shutdown();
}

void y1_mod_ensure_daemon(void)
{
    inni_mod_ensure_daemon();
}

void y1_mod_publish_raw(const char *json_payload)
{
    inni_mod_publish_raw(json_payload);
}

void y1_mod_publish_track(const char *event_name, const struct inni_mod_track *tr)
{
    inni_mod_publish_track(event_name, tr);
}

void y1_mod_publish_kv(const char *event_name, const char *key, const char *val)
{
    inni_mod_publish_kv(event_name, key, val);
}

void y1_mod_publish_int(const char *event_name, const char *key, int val)
{
    inni_mod_publish_int(event_name, key, val);
}

void y1_mod_send_control(const char *event_name, const char *module_id, const char *action_name)
{
    inni_mod_send_control(event_name, module_id, action_name);
}

bool y1_mod_poll_cmd(struct inni_mod_cmd *out_cmd)
{
    return inni_mod_poll_cmd(out_cmd);
}

bool y1_mod_is_screen_taken(void)
{
    return inni_mod_is_screen_taken();
}

void y1_mod_ack_takeover(void)
{
    inni_mod_ack_takeover();
}

void y1_a11y_get(struct inni_a11y_config *out)
{
    inni_a11y_get(out);
}

void y1_a11y_set(const struct inni_a11y_config *cfg)
{
    inni_a11y_set(cfg);
}

void y1_a11y_reload(void)
{
    inni_a11y_reload();
}

bool y1_a11y_high_contrast(void)
{
    return inni_a11y_high_contrast();
}

int y1_a11y_high_contrast_mode(void)
{
    return inni_a11y_high_contrast_mode();
}

bool y1_a11y_reduce_motion(void)
{
    return inni_a11y_reduce_motion();
}

bool y1_a11y_button_shapes(void)
{
    return inni_a11y_button_shapes();
}

int y1_a11y_font_scale_pct(void)
{
    return inni_a11y_font_scale_pct();
}

float y1_a11y_font_scale(void)
{
    return inni_a11y_font_scale();
}

int y1_a11y_marquee_speed_px(void)
{
    return inni_a11y_marquee_speed_px();
}

int y1_a11y_long_press_ms(void)
{
    return inni_a11y_long_press_ms();
}

bool y1_a11y_audio_dsp_active(void)
{
    return inni_a11y_audio_dsp_active();
}

void y1_a11y_process_pcm(int16_t *stereo_s16, size_t frames)
{
    inni_a11y_process_pcm(stereo_s16, frames);
}

void y1_kbd_get(struct inni_kbd_config *out)
{
    inni_kbd_get(out);
}

void y1_kbd_set(const struct inni_kbd_config *cfg)
{
    inni_kbd_set(cfg);
}

int y1_kbd_lang_count(void)
{
    return inni_kbd_lang_count();
}

const char * y1_kbd_lang_name(int lang_id)
{
    return inni_kbd_lang_name(lang_id);
}

const char * y1_kbd_lang_short(int lang_id)
{
    return inni_kbd_lang_short(lang_id);
}

int y1_kbd_enabled_count(uint32_t mask)
{
    return inni_kbd_enabled_count(mask);
}

int y1_kbd_first_enabled_lang(uint32_t mask)
{
    return inni_kbd_first_enabled_lang(mask);
}

int y1_kbd_next_enabled_lang(uint32_t mask, int cur_lang)
{
    return inni_kbd_next_enabled_lang(mask, cur_lang);
}

const char *const * y1_kbd_row_keys_lang(int layout, int lang_id, int page, int shift_state, int row, int *out_count)
{
    return inni_kbd_row_keys_lang(layout, lang_id, page, shift_state, row, out_count);
}

bool y1_video_available(void)
{
    return inni_video_available();
}

bool y1_video_codec_supported(enum inni_video_codec codec)
{
    return inni_video_codec_supported(codec);
}

enum inni_video_backend y1_video_backend(void)
{
    return inni_video_backend();
}

const char * y1_video_backend_name(void)
{
    return inni_video_backend_name();
}

inni_video_decoder * y1_video_open(const struct inni_video_config *cfg)
{
    return inni_video_open(cfg);
}

int y1_video_decode(inni_video_decoder *dec, const uint8_t *au, size_t au_size,
                    int64_t pts_ms, struct inni_video_frame *out_frame)
{
    return inni_video_decode(dec, au, au_size, pts_ms, out_frame);
}

int y1_video_flush(inni_video_decoder *dec)
{
    return inni_video_flush(dec);
}

void y1_video_close(inni_video_decoder *dec)
{
    inni_video_close(dec);
}

const char * y1_video_strerror(int rc)
{
    return inni_video_strerror(rc);
}
