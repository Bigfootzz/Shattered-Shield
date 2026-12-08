-- module.rr.bginstances (Step D, Dec 8, 2026): battleground instance
-- assignment + redirect. One module, two roles, decided by the
-- instanceId config key (0 or absent = the RPG world server):
--
-- WORLD (instanceId 0): polls get_bg_redirect_state() every 1s. When a
-- queue has ended (state != 0, the value is the queued mode), GETs the
-- master list, picks the oldest idle instance of that bg_type whose
-- parent_uuid is this server's uuid, POSTs status=queueing for it (the
-- register token comes from MASTERSERVER_REGISTER_TOKEN), and hands the
-- address to C++ via set_bg_redirect_ip/port/id + set_bg_redirect_go(1).
-- If no instance is idle, set_bg_redirect_failed(1). C++ clears the
-- state once it has answered, so the module never re-picks an answered
-- queue (self._assigning guards the window between the answer and the
-- clear). A queue the module never answers auto-fails in C++ after 15s.
--
-- INSTANCE (instanceId > 0): polls the master list every 5s for its own
-- entry (by instance_id). On status queueing it arms the match start
-- (set_bg_redirect_armed(1)) and records the world's address
-- (parent_uuid lookup) in set_bg_world_ip/port. It polls
-- get_bg_match_active()/get_bg_match_starting() to flip the master
-- status: queueing -> in_progress when the match starts, in_progress ->
-- idle when it ends, queueing -> idle when the assignment expires with
-- no match (armed cleared, not starting, not active). Only the world
-- sets queueing and only the instance flips its own status away from
-- queueing, so the two writers cannot fight.
--
-- Config (server.lua module block): instanceId (0 = world), masterHost
-- (default localhost), masterPort (default 16963).

local ffi = require "ffi"
local http = require "luvit.http"
local timer = require "luvit.timer"
local json = require "luvit.json"
local native = require "server.native"

local BaseModule = require "server.module".BaseModule
local Module = BaseModule:extend()

-- Battleground mode ids (game.h): CTF 7, KOTH 17, TFF 18.
local MODE_BG_TYPE = { [7] = "ctf", [17] = "koth", [18] = "tff" }

function Module:load(config)
    config = config or {}
    self.masterHost = config.masterHost or "localhost"
    self.masterPort = config.masterPort or 16963
    self._instanceId = tonumber(config.instanceId) or 0
    self._token = os.getenv("MASTERSERVER_REGISTER_TOKEN") or ""
    self._port = tonumber(self.serverHandle:getPort()) or 0
    self._assigning = false -- world: an answer is out, waiting for C++ to clear the state
    self._armed = false    -- instance: this module armed the match start
    self._inMatch = false  -- instance: a match is active on this instance
    if self._token == "" then
        self.serverHandle:printError("[bginstances] MASTERSERVER_REGISTER_TOKEN is not set; master status posts will be refused (403)")
    end
    if self._instanceId > 0 then
        self.serverHandle:print(("[bginstances] instance %d: polling master %s:%d every 5s"):format(self._instanceId, self.masterHost, self.masterPort))
        self._timer = timer.setInterval(5 * 1000, function() self:instanceTick() end)
    else
        self.serverHandle:print(("[bginstances] world: polling redirect state every 1s (master %s:%d)"):format(self.masterHost, self.masterPort))
        self._timer = timer.setInterval(1 * 1000, function() self:worldTick() end)
    end
    BaseModule.load(self, config)
end

function Module:unload()
    if self._timer then
        self._timer:stop()
        self._timer = nil
    end
    BaseModule.unload(self)
end

-- GET the master list (open GET /). cb(list) on success, cb(nil, err) on failure.
function Module:getList(cb)
    local chunks = {}
    local req = http.request({
        host = self.masterHost,
        port = self.masterPort,
        path = "/",
        method = "GET",
    }, function(res)
        res:on("data", function(chunk) chunks[#chunks + 1] = chunk end)
        res:on("end", function()
            local ok, val = pcall(json.parse, table.concat(chunks))
            if not ok then cb(nil, "bad json: " .. tostring(val)); return end
            if type(val) ~= "table" then cb(nil, "master list is not an array"); return end
            cb(val)
        end)
    end)
    req:on("error", function(err) cb(nil, tostring(err)) end)
    req:setTimeout(5000, function() req:destroy() end)
    req:done()
end

-- POST a status change for one master entry (refresh path: only the
-- provided fields change). cb(true) on HTTP 200/201, cb(false, err) on failure.
-- Logs failures; callers log success in their callback.
function Module:setStatus(entry, status, cb)
    local body = json.stringify({ ip = tostring(entry.ip), port = tonumber(entry.port), status = status })
    local req = http.request({
        host = self.masterHost,
        port = self.masterPort,
        path = "/servers",
        method = "POST",
    }, function(res)
        local chunks = {}
        res:on("data", function(chunk) chunks[#chunks + 1] = chunk end)
        res:on("end", function()
            if res.statusCode == 200 or res.statusCode == 201 then cb(true)
            else cb(false, "HTTP " .. tostring(res.statusCode) .. " " .. table.concat(chunks)) end
        end)
    end)
    req:on("error", function(err) cb(false, tostring(err)) end)
    req:setHeader("Content-Type", "application/json")
    if self._token ~= "" then req:setHeader("X-Register-Token", self._token) end
    req:setHeader("Content-Length", #body)
    req:setTimeout(5000, function() req:destroy() end)
    req:done(body)
end

-- POST a status change and log the outcome (success or failure) once.
-- The plain setStatus leaves logging to the caller; this is the
-- instance side's single place for it, so a refused POST is never silent.
function Module:setStatusLogged(entry, status, msg)
    self:setStatus(entry, status, function(ok, err)
        if ok then self.serverHandle:print(("[bginstances] %s"):format(msg))
        else self.serverHandle:printError(("[bginstances] status %s failed: %s"):format(status, tostring(err))) end
    end)
end

-- INSTANCE: report a finished match result to the master (Step E).
-- C++ finalises the result at intermission (winner, scores, per-player
-- Embers); this posts it to POST /bg_results and clears it on success
-- (native.bg_results_clear). The master is idempotent on the result id,
-- so a retry after a dropped response can never double-bank. Called on
-- every instance tick while a result is ready; _reporting guards the
-- in-flight POST so ticks do not stack duplicate posts.
function Module:reportResults()
    if self._reporting then return end
    -- bg_results_json returns a const char* (cdata); ffi.string()
    -- converts it to a Lua string (the handle.lua pattern). A bare
    -- cdata never equals "" so the empty check must run on the string.
    local raw = ffi.string(native.bg_results_json())
    if raw == "" then return end
    local ok, result = pcall(json.parse, raw)
    if not ok or type(result) ~= "table" then
        self.serverHandle:printError(("[bginstances] bad match result json: %s"):format(tostring(result)))
        return
    end
    result.instance_id = self._instanceId
    local body = json.stringify(result)
    self._reporting = true
    local req = http.request({
        host = self.masterHost,
        port = self.masterPort,
        path = "/bg_results",
        method = "POST",
    }, function(res)
        local chunks = {}
        res:on("data", function(chunk) chunks[#chunks + 1] = chunk end)
        res:on("end", function()
            self._reporting = false
            if res.statusCode == 200 or res.statusCode == 201 then
                native.bg_results_clear()
                self.serverHandle:print(("[bginstances] match result reported to master (id bg-%d-%s)"):format(self._instanceId, tostring(result.ended_at)))
            else
                self.serverHandle:printError(("[bginstances] match result POST failed: HTTP %s %s"):format(tostring(res.statusCode), table.concat(chunks)))
            end
        end)
    end)
    req:on("error", function(err)
        self._reporting = false
        self.serverHandle:printError(("[bginstances] match result POST error: %s"):format(tostring(err)))
    end)
    req:setHeader("Content-Type", "application/json")
    if self._token ~= "" then req:setHeader("X-Register-Token", self._token) end
    req:setHeader("Content-Length", #body)
    req:setTimeout(5000, function() req:destroy() end)
    req:done(body)
end

-- WORLD: claim pending match results and bank their Embers (Step E).
-- GET /bg_results?status=pending, bank every player's Embers into this
-- world's rpg.db via native.bg_bank_embers, then POST the result
-- applied. A bank failure (-1, character row missing) leaves the
-- result pending for the next poll instead of marking it applied.
function Module:claimResults()
    local chunks = {}
    local req = http.request({
        host = self.masterHost,
        port = self.masterPort,
        path = "/bg_results?status=pending",
        method = "GET",
    }, function(res)
        res:on("data", function(chunk) chunks[#chunks + 1] = chunk end)
        res:on("end", function()
            if res.statusCode ~= 200 then
                self.serverHandle:printError(("[bginstances] pending results GET failed: HTTP %s"):format(tostring(res.statusCode)))
                return
            end
            local ok, results = pcall(json.parse, table.concat(chunks))
            if not ok or type(results) ~= "table" then
                self.serverHandle:printError("[bginstances] pending results bad json")
                return
            end
            for _, result in ipairs(results) do
                self:applyResult(result)
            end
        end)
    end)
    req:on("error", function(err)
        self.serverHandle:printError(("[bginstances] pending results GET error: %s"):format(tostring(err)))
    end)
    req:setTimeout(5000, function() req:destroy() end)
    req:done()
end

function Module:applyResult(result)
    local id = tostring(result.id or "")
    if id == "" then return end
    local players = result.players
    if type(players) ~= "table" then return end
    for _, p in ipairs(players) do
        local embers = tonumber(p.embers) or 0
        if embers > 0 then
            local total = native.bg_bank_embers(tostring(p.name), embers)
            if total < 0 then
                self.serverHandle:printError(("[bginstances] bank failed for '%s' (+%d Embers, result %s); leaving pending"):format(tostring(p.name), embers, id))
                return
            end
        end
    end
    -- All players banked: mark the result applied on the master.
    local body = json.stringify({})
    local req = http.request({
        host = self.masterHost,
        port = self.masterPort,
        path = "/bg_results/" .. id .. "/applied",
        method = "POST",
    }, function(res)
        local chunks = {}
        res:on("data", function(chunk) chunks[#chunks + 1] = chunk end)
        res:on("end", function()
            if res.statusCode == 200 then
                self.serverHandle:print(("[bginstances] match result %s banked and applied"):format(id))
            else
                self.serverHandle:printError(("[bginstances] mark applied failed for %s: HTTP %s"):format(id, tostring(res.statusCode)))
            end
        end)
    end)
    req:on("error", function(err)
        self.serverHandle:printError(("[bginstances] mark applied error for %s: %s"):format(id, tostring(err)))
    end)
    req:setHeader("Content-Type", "application/json")
    if self._token ~= "" then req:setHeader("X-Register-Token", self._token) end
    req:setHeader("Content-Length", #body)
    req:setTimeout(5000, function() req:destroy() end)
    req:done(body)
end

-- WORLD: answer a queue end (state = queued mode) with an instance.
function Module:worldTick()
    -- Step E: claim pending match results every 15s (independent of
    -- the queue state, so banking is not gated on a queue forming).
    self._resultTicks = (self._resultTicks or 0) + 1
    if self._resultTicks >= 15 then
        self._resultTicks = 0
        self:claimResults()
    end
    local state = native.get_bg_redirect_state()
    if state == 0 then self._assigning = false; return end
    if self._assigning then return end
    self._assigning = true
    local mode = state
    local bgtype = MODE_BG_TYPE[mode]
    if not bgtype then
        self.serverHandle:printError(("[bginstances] unknown queue mode %d, dissolving queue"):format(mode))
        native.set_bg_redirect_failed(1)
        return
    end
    self:getList(function(list, err)
        if not list then
            self.serverHandle:printError(("[bginstances] master list failed: %s"):format(tostring(err)))
            native.set_bg_redirect_failed(1)
            return
        end
        local own = nil
        for _, e in ipairs(list) do
            if tonumber(e.port) == self._port then own = e break end
        end
        if not own then
            self.serverHandle:printError("[bginstances] own server not in master list, cannot pick an instance")
            native.set_bg_redirect_failed(1)
            return
        end
        -- Oldest first: the master list is in registration order, so the
        -- first idle instance of this type under this world wins.
        local pick = nil
        for _, e in ipairs(list) do
            if e.bg_type == bgtype and e.status == "idle" and e.parent_uuid == own.uuid then
                pick = e break
            end
        end
        if not pick then
            self.serverHandle:print(("[bginstances] no idle %s instance for mode %d"):format(bgtype, mode))
            native.set_bg_redirect_failed(1)
            return
        end
        self:setStatus(pick, "queueing", function(ok, err2)
            if not ok then
                self.serverHandle:printError(("[bginstances] could not reserve instance %d: %s"):format(tonumber(pick.instance_id), tostring(err2)))
                native.set_bg_redirect_failed(1)
                return
            end
            native.set_bg_redirect_ip(tostring(pick.ip))
            native.set_bg_redirect_port(tonumber(pick.port))
            native.set_bg_redirect_id(tonumber(pick.instance_id))
            native.set_bg_redirect_go(1)
            self.serverHandle:print(("[bginstances] queue mode %d -> instance %d (%s:%d)"):format(mode, tonumber(pick.instance_id), tostring(pick.ip), tonumber(pick.port)))
        end)
    end)
end

-- INSTANCE: arm on queueing, flip status on match start/end/expire.
function Module:instanceTick()
    -- Step E: report a finished match result as soon as C++ has one.
    -- This runs on every tick (not just during a match) because the
    -- result is finalised at intermission, during the 30s scoreboard.
    self:reportResults()
    self:getList(function(list, err)
        if not list then return end -- retry on the next poll; the master being down is not fatal here
        local me = nil
        for _, e in ipairs(list) do
            if tonumber(e.instance_id) == self._instanceId then me = e break end
        end
        if not me then return end -- not registered yet; the registrar will add us
        local active = native.get_bg_match_active() == 1
        local starting = native.get_bg_match_starting() == 1
        local armed = native.get_bg_redirect_armed() == 1
        if active then
            -- Match running: the master must say in_progress. This posts
            -- on the start transition AND repairs a clobbered status
            -- (e.g. a registrar heartbeat that reset it to idle), so the
            -- world can never pick a busy instance.
            if not self._inMatch then self._inMatch = true self._armed = false end
            if me.status ~= "in_progress" then
                self:setStatusLogged(me, "in_progress", "match started, status in_progress")
            end
        elseif self._inMatch then
            -- Match just ended: back to idle.
            self._inMatch = false
            self:setStatusLogged(me, "idle", "match ended, status idle")
        elseif me.status == "queueing" and not self._armed and not active and not starting then
            local world = nil
            for _, e in ipairs(list) do
                if e.uuid == me.parent_uuid then world = e break end
            end
            if world then
                native.set_bg_world_ip(tostring(world.ip))
                native.set_bg_world_port(tonumber(world.port))
            else
                self.serverHandle:printError("[bginstances] world server not in master list, return address unknown")
            end
            native.set_bg_redirect_armed(1)
            self._armed = true
            self.serverHandle:print("[bginstances] armed for queueing assignment")
        elseif self._armed and not armed and not active and not starting then
            -- C++ cleared the arm with no match starting: the assignment
            -- expired (no players arrived in 60s). Give the slot back.
            self._armed = false
            self:setStatusLogged(me, "idle", "assignment expired, status idle")
        elseif me.status == "in_progress" and not active and not starting then
            -- Stale in_progress with no match running (e.g. the server
            -- restarted mid-match and the transition was missed). Repair it.
            self:setStatusLogged(me, "idle", "stale in_progress repaired, status idle")
        end
    end)
end

return Module
