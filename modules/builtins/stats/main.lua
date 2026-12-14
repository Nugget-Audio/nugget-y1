-- Listening Stats & History Logger Module for Nugget
-- Logs every completed track across Rockbox, MeUI, and YTm.

local STATS_FILE = "stats.json"
local CSV_FILE   = "history.csv"

local stats = {
    total_tracks = 0,
    total_sec    = 0,
    artists      = {},
}

local function load_stats()
    local raw = nugget.read_file(STATS_FILE)
    if raw and #raw > 0 then
        local d = nugget.json_decode(raw)
        if type(d) == "table" then
            stats.total_tracks = tonumber(d.total_tracks) or 0
            stats.total_sec    = tonumber(d.total_sec) or 0
            stats.artists      = type(d.artists) == "table" and d.artists or {}
        end
    end
end

local function save_stats()
    local enc = nugget.json_encode(stats)
    if enc then nugget.write_file(STATS_FILE, enc) end
end

local function update_status()
    local mins = math.floor((stats.total_sec or 0) / 60)
    nugget.set_status(tostring(stats.total_tracks) .. " tracks • " .. tostring(mins) .. " min played")
end

local function csv_escape(s)
    s = tostring(s or "")
    s = s:gsub('"', '""')
    return '"' .. s .. '"'
end

function on_start()
    load_stats()
    nugget.log("Listening Stats started (" .. stats.total_tracks .. " tracks recorded)")
    update_status()
end

function on_event(ev)
    if not ev or ev.event ~= "track.complete" then return end
    local title  = ev.title or "Unknown"
    local artist = ev.artist or "Unknown"
    local album  = ev.album or ""
    local app    = ev.app or "unknown"
    local dur_s  = math.floor((ev.duration_ms or 0) / 1000)
    local ts     = ev.ts or nugget.time()

    stats.total_tracks = stats.total_tracks + 1
    stats.total_sec    = stats.total_sec + dur_s
    stats.artists[artist] = (tonumber(stats.artists[artist]) or 0) + 1
    save_stats()

    if nugget.get_config("log_csv", "1") == "1" then
        local line = tostring(ts) .. "," .. csv_escape(app) .. "," ..
                     csv_escape(artist) .. "," .. csv_escape(title) .. "," ..
                     csv_escape(album) .. "," .. tostring(dur_s) .. "\n"
        nugget.append_file(CSV_FILE, line)
    end

    nugget.log("[" .. app .. "] " .. artist .. " - " .. title .. " (" .. dur_s .. "s)")
    update_status()

    if nugget.get_config("toast_milestone", "1") == "1" and stats.total_tracks % 10 == 0 then
        nugget.toast("Milestone: " .. stats.total_tracks .. " tracks played!")
    end
end

function on_action(action)
    if action == "show_top" then
        local best_a, best_n = "None yet", 0
        for a, n in pairs(stats.artists) do
            if tonumber(n) and tonumber(n) > best_n then
                best_n = tonumber(n)
                best_a = a
            end
        end
        local msg = "Top: " .. best_a .. " (" .. tostring(best_n) .. ")"
        nugget.log(msg)
        nugget.set_status(msg)
        nugget.toast(msg)
    elseif action == "clear_history" then
        stats = { total_tracks = 0, total_sec = 0, artists = {} }
        save_stats()
        nugget.write_file(CSV_FILE, "")
        nugget.log("History and stats cleared")
        update_status()
    end
end
