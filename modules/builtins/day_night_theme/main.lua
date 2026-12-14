-- Day/Night Auto Theme Module for Nugget
-- Automatically switches Rockbox (.cfg theme), MeUI (light/dark), Browser (light/dark),
-- and optional screen brightness based on local time of day.

local last_mode = nil -- "day" or "night"

local function compute_mode()
    local t = nugget.get_time_parts()
    local hour = (t and t.hour) or 12
    local day_h   = tonumber(nugget.get_config("day_hour", "7")) or 7
    local night_h = tonumber(nugget.get_config("night_hour", "19")) or 19
    if day_h < night_h then
        return (hour >= day_h and hour < night_h) and "day" or "night"
    else
        return (hour >= night_h and hour < day_h) and "night" or "day"
    end
end

local function apply_mode(mode, force)
    if not force and mode == last_mode then return end
    last_mode = mode
    local is_night = (mode == "night")

    -- 1. Rockbox: load configured .cfg theme live
    local rb_def = is_night and "/.rockbox/themes/night.cfg" or "/.rockbox/themes/day.cfg"
    local rb_theme = nugget.get_config(is_night and "rb_night_theme" or "rb_day_theme", rb_def)
    if rb_theme ~= "" then
        nugget.send_cmd("rockbox", "set_theme", rb_theme, 0)
    end

    -- 2. MeUI & Browser: switch light/dark theme live
    local ui_mode = is_night and "dark" or "light"
    nugget.send_cmd("meui", "set_theme", ui_mode, is_night and 1 or 0)
    nugget.send_cmd("browser", "set_theme", ui_mode, is_night and 1 or 0)

    -- 3. Optional brightness adjustment
    if nugget.get_config("auto_brightness", "0") == "1" then
        local b = tonumber(nugget.get_config(is_night and "night_brightness" or "day_brightness", is_night and "25" or "80")) or 60
        nugget.set_brightness(b)
    end

    local label = is_night and "Night Mode" or "Day Mode"
    nugget.set_status("Active: " .. label)
    nugget.log("Applied " .. label .. (rb_theme ~= "" and (" (Rockbox: " .. rb_theme .. ")") or ""))
end

function on_start()
    nugget.log("Day/Night Auto Theme started")
    apply_mode(compute_mode(), true)
end

function on_tick()
    apply_mode(compute_mode(), false)
end

function on_event(ev)
    -- Re-apply theme whenever a supported app starts so it immediately matches day/night
    if ev and (ev.event == "app.start" or ev.event == "sleep.exit") then
        apply_mode(compute_mode(), true)
    end
end

function on_action(action)
    if action == "apply_now" then
        apply_mode(compute_mode(), true)
        nugget.toast("Theme applied (" .. tostring(last_mode) .. ")")
    elseif action == "force_day" then
        apply_mode("day", true)
        nugget.toast("Switched to Day Mode")
    elseif action == "force_night" then
        apply_mode("night", true)
        nugget.toast("Switched to Night Mode")
    end
end
