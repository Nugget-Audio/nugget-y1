-- Webhook Now Playing Module for Nugget (Discord / Generic JSON)

local sent_count = 0

local function post_webhook(title, artist, album, app, event_label)
    local url = nugget.get_config("url", "")
    if url == "" then
        nugget.set_status("No Webhook URL set")
        return false
    end
    if not nugget.wifi_connected() then
        nugget.log("Skipped webhook: Wi-Fi not connected")
        return false
    end

    local fmt = nugget.get_config("format", "discord")
    local payload
    if fmt == "discord" then
        payload = nugget.json_encode({
            username = "Innioasis Y1 (" .. tostring(app) .. ")",
            content  = "**" .. event_label .. "**: " .. artist .. " — *" .. title .. "*" ..
                       (album ~= "" and (" (" .. album .. ")") or "")
        })
    else
        payload = nugget.json_encode({
            event  = event_label,
            app    = app,
            title  = title,
            artist = artist,
            album  = album,
            ts     = nugget.time()
        })
    end

    local code, _ = nugget.http_post(url, payload or "{}", "application/json")
    if code and code >= 200 and code < 300 then
        sent_count = sent_count + 1
        nugget.set_status("Sent " .. tostring(sent_count) .. " webhook(s)")
        nugget.log("POST ok (" .. tostring(code) .. "): " .. artist .. " - " .. title)
        return true
    else
        nugget.set_status("Last POST failed (" .. tostring(code) .. ")")
        nugget.log("POST failed: HTTP " .. tostring(code))
        return false
    end
end

function on_start()
    local url = nugget.get_config("url", "")
    nugget.set_status(url == "" and "Configure Webhook URL" or "Ready")
    nugget.log("Webhook module started")
end

function on_event(ev)
    if not ev or not ev.event then return end
    if ev.event == "track.start" and nugget.get_config("on_start", "1") == "1" then
        post_webhook(ev.title or "", ev.artist or "", ev.album or "", ev.app or "y1", "Now Playing")
    elseif ev.event == "track.complete" and nugget.get_config("on_complete", "0") == "1" then
        post_webhook(ev.title or "", ev.artist or "", ev.album or "", ev.app or "y1", "Finished")
    end
end

function on_action(action)
    if action == "test" then
        local ok = post_webhook("Test Track", "Nugget Y1", "Modules", "configapp", "Test")
        nugget.toast(ok and "Webhook sent!" or "Webhook failed (check log)")
    end
end
