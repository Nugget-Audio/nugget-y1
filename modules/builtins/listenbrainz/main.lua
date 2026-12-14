-- ListenBrainz Scrobbler Module for Nugget (Rockbox, MeUI, YTm)
-- Uses ListenBrainz API v1 (also compatible with self-hosted Maloja / Koito servers).

local QUEUE_FILE = "queue.json"
local queue = {}
local total_submitted = 0

local function get_base_url()
    local u = nugget.get_config("api_url", "https://api.listenbrainz.org")
    if u == "" then u = "https://api.listenbrainz.org" end
    return u:gsub("/+$", "")
end

local function load_queue()
    local raw = nugget.read_file(QUEUE_FILE)
    if raw and #raw > 0 then
        local decoded = nugget.json_decode(raw)
        if type(decoded) == "table" then
            queue = decoded
            return
        end
    end
    queue = {}
end

local function save_queue()
    local enc = nugget.json_encode(queue)
    if enc then nugget.write_file(QUEUE_FILE, enc) end
end

local function update_status()
    local tok = nugget.get_config("user_token", "")
    if tok == "" then
        nugget.set_status("Set User Token (" .. #queue .. " queued)")
    elseif #queue > 0 then
        nugget.set_status(#queue .. " queued • " .. total_submitted .. " sent")
    else
        nugget.set_status("Ready • " .. total_submitted .. " listens sent")
    end
end

local function send_playing_now(ev)
    if nugget.get_config("playing_now", "1") ~= "1" then return end
    if not nugget.wifi_connected() then return end
    local tok = nugget.get_config("user_token", "")
    if tok == "" then return end
    if not ev.artist or ev.artist == "" or not ev.title or ev.title == "" then return end

    local meta = {
        artist_name = ev.artist,
        track_name  = ev.title,
        additional_info = {
            media_player = "Nugget Y1 (" .. tostring(ev.app or "y1") .. ")",
            duration_ms  = ev.duration_ms or 0,
        }
    }
    if ev.album and ev.album ~= "" then meta.release_name = ev.album end

    local body = nugget.json_encode({
        listen_type = "playing_now",
        payload = { { track_metadata = meta } }
    })
    local code, _ = nugget.http_post(
        get_base_url() .. "/1/submit-listens",
        body or "{}",
        "application/json",
        { Authorization = "Token " .. tok }
    )
    if code and code >= 200 and code < 300 then
        nugget.log("PlayingNow: " .. ev.artist .. " - " .. ev.title)
    else
        nugget.log("PlayingNow err: HTTP " .. tostring(code))
    end
end

local function flush_queue()
    if #queue == 0 then update_status(); return end
    if not nugget.wifi_connected() then update_status(); return end
    local tok = nugget.get_config("user_token", "")
    if tok == "" then update_status(); return end

    local batch_n = math.min(#queue, 100)
    local payload = {}
    for i = 1, batch_n do
        local item = queue[i]
        local meta = {
            artist_name = item.artist,
            track_name  = item.track,
            additional_info = {
                media_player = "Nugget Y1 (" .. tostring(item.app or "y1") .. ")",
                duration_ms  = item.duration_ms or 0,
            }
        }
        if item.album and item.album ~= "" then meta.release_name = item.album end
        payload[#payload + 1] = {
            listened_at = item.timestamp,
            track_metadata = meta,
        }
    end

    local body = nugget.json_encode({
        listen_type = (batch_n == 1) and "single" or "import",
        payload = payload,
    })
    local code, resp = nugget.http_post(
        get_base_url() .. "/1/submit-listens",
        body or "{}",
        "application/json",
        { Authorization = "Token " .. tok }
    )
    if code and code >= 200 and code < 300 then
        local rem = {}
        for i = batch_n + 1, #queue do rem[#rem + 1] = queue[i] end
        queue = rem
        total_submitted = total_submitted + batch_n
        save_queue()
        nugget.log("Submitted " .. tostring(batch_n) .. " listen(s) to ListenBrainz")
    else
        nugget.log("Submit failed: HTTP " .. tostring(code) .. " " .. tostring(resp or ""))
    end
    update_status()
end

local function validate_token()
    if not nugget.wifi_connected() then
        nugget.log("Validate failed: No Wi-Fi")
        nugget.toast("No Wi-Fi connection")
        return
    end
    local tok = nugget.get_config("user_token", "")
    if tok == "" then
        nugget.log("Validate failed: User Token is empty")
        nugget.toast("Enter User Token first")
        return
    end
    local code, resp = nugget.http_get(
        get_base_url() .. "/1/validate-token",
        { Authorization = "Token " .. tok }
    )
    local parsed = nugget.json_decode(resp or "")
    if code == 200 and type(parsed) == "table" and parsed.valid then
        local uname = tostring(parsed.user_name or "Valid")
        nugget.log("Token valid for user: " .. uname)
        nugget.set_status("Signed in: " .. uname)
        nugget.toast("ListenBrainz: " .. uname)
    else
        nugget.log("Token invalid (HTTP " .. tostring(code) .. ")")
        nugget.set_status("Invalid token")
        nugget.toast("Invalid ListenBrainz token")
    end
end

function on_start()
    load_queue()
    nugget.log("ListenBrainz Scrobbler started (" .. #queue .. " queued)")
    update_status()
end

function on_event(ev)
    if not ev or not ev.event then return end
    if ev.event == "track.start" then
        send_playing_now(ev)
    elseif ev.event == "track.complete" then
        local artist = ev.artist or ""
        local title  = ev.title or ""
        if artist ~= "" and title ~= "" then
            queue[#queue + 1] = {
                artist      = artist,
                track       = title,
                album       = ev.album or "",
                duration_ms = ev.duration_ms or 0,
                timestamp   = ev.ts or nugget.time(),
                app         = ev.app or "unknown",
            }
            save_queue()
            nugget.log("Queued: " .. artist .. " - " .. title .. " (" .. tostring(ev.app) .. ")")
            if nugget.get_config("auto_sync", "1") == "1" and nugget.wifi_connected() then
                flush_queue()
            else
                update_status()
            end
        end
    elseif ev.event == "wifi.connected" then
        if nugget.get_config("auto_sync", "1") == "1" and #queue > 0 then
            nugget.log("Wi-Fi connected — syncing " .. #queue .. " listen(s)")
            flush_queue()
        end
    end
end

function on_tick()
    if nugget.get_config("auto_sync", "1") == "1" and #queue > 0 and nugget.wifi_connected() then
        flush_queue()
    end
end

function on_action(action)
    if action == "validate_token" then
        validate_token()
    elseif action == "sync_now" then
        flush_queue()
    elseif action == "clear_queue" then
        queue = {}
        save_queue()
        nugget.log("Offline queue cleared")
        update_status()
    end
end
