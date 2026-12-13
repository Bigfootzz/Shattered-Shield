-- module.rr.bginstances (Step D, Dec 8, 2026): battleground instance
-- assignment + redirect. One module, two roles, decided by the
-- instanceId config key (0 or absent = the RPG world server):
--
-- WORLD (instanceId 0): load balancing (Ed, Dec 13, 2026). Polls the
-- C++ channels every 1s. When a queue forms, C++ raises
-- bg_reserve_state = mode; the module GETs the master list and picks
-- an idle pool instance whose parent_uuid is this server's uuid --
-- preferring one already on that bg_type (map already loaded), else
-- ANY idle instance, retyping it in the master with one POST
-- (status=queueing + bg_type/map/mode; the register token comes from
-- MASTERSERVER_REGISTER_TOKEN) -- and hands the address to C++ via
-- set_bg_reserve_ip/port/id + set_bg_reserve_go(1). The instance
-- loads the assigned mode/map during the queue countdown. No idle
-- instance: set_bg_reserve_failed(1) and C++ retries every 10s (the
-- queue waits instead of dissolving). bg_release_id hands a reserved
-- instance back when its queue dissolves (POST status=idle, clear the
-- var). The original queue-end channel (bg_redirect_state) is still
-- answered the same way so an older C++ binary keeps working. C++
-- clears each state once answered; the _reserving/_assigning/
-- _releasing guards cover the window between answer and clear, and a
-- request the module never answers auto-fails in C++ after 15s.
--
-- INSTANCE (instanceId > 0): polls the master list every 5s for its own
-- entry (by instance_id). On status queueing it copies the assigned
-- mode/map from its master entry into set_bg_assign_mode/map (C++
-- preloads that battleground, so a retyped pool instance is never
-- stuck on its startup type), arms the match start
-- (set_bg_redirect_armed(1)), and records the world's address
-- (parent_uuid lookup) in set_bg_world_ip/port. If the world releases
-- it (status back to idle with no match), it disarms. It polls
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
local BG_TYPE_MODE = { ctf = 7, koth = 17, tff = 18 }
-- One map per mode today; the assignment carries the map through the
-- master entry, so a second map per mode only needs the queue to name
-- it -- the pool/instance side already loads whatever it is assigned.
local MODE_BG_MAP = { [7] = "ctf_twinkeeps_b1", [17] = "koth_riverbend_b1", [18] = "tff_craterbattlefield_b1" }

-- Pick an idle pool instance for bgtype from a master list: oldest
-- idle instance already on that type first (its map is loaded), else
-- the oldest idle instance of any type (it gets retyped by the
-- assignment POST and preloads the assigned map). Only instances
-- parented to this world count. Pure function of the list so the
-- load-balancing test harness can drive it directly.
local function pickInstance(list, ownUuid, bgtype)
    local fallback = nil
    for _, e in ipairs(list) do
        if e.instance_id and e.status == "idle" and e.parent_uuid == ownUuid then
            if e.bg_type == bgtype then return e end
            if not fallback then fallback = e end
        end
    end
    return fallback
end

function Module:load(config)
    config = config or {}
    self.masterHost = config.masterHost or "localhost"
    self.masterPort = config.masterPort or 16963
    self._instanceId = tonumber(config.instanceId) or 0
    self._token = os.getenv("MASTERSERVER_REGISTER_TOKEN") or ""
    self._port = tonumber(self.serverHandle:getPort()) or 0
    self._assigning = false -- world: a legacy redirect answer is out, waiting for C++ to clear the state
    self._reserving = false -- world: a reservation answer is out
    self._releasing = false -- world: a release POST is in flight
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
function Module:setStatus(entry, status, cb, fields)
    local payload = { ip = tostring(entry.ip), port = tonumber(entry.port), status = status }
    if fields then for k, v in pairs(fields) do payload[k] = v end end
    local body = json.stringify(payload)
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

-- WORLD: assign a pool instance to a mode. cb(pick) with the master
-- entry on success (already POSTed queueing + bg_type/map/mode, so the
-- instance sees its assignment on its next poll), cb(nil) when no
-- instance is idle or the master cannot be reached/reserved.
function Module:assignInstance(mode, cb)
    local bgtype = MODE_BG_TYPE[mode]
    if not bgtype then
        self.serverHandle:printError(("[bginstances] unknown queue mode %d"):format(mode))
        cb(nil)
        return
    end
    self:getList(function(list, err)
        if not list then
            self.serverHandle:printError(("[bginstances] master list failed: %s"):format(tostring(err)))
            cb(nil)
            return
        end
        local own = nil
        for _, e in ipairs(list) do
            if tonumber(e.port) == self._port then own = e break end
        end
        if not own then
            self.serverHandle:printError("[bginstances] own server not in master list, cannot pick an instance")
            cb(nil)
            return
        end
        local pick = pickInstance(list, own.uuid, bgtype)
        if not pick then
            self.serverHandle:print(("[bginstances] no idle instance for mode %d (%s); queue keeps waiting"):format(mode, bgtype))
            cb(nil)
            return
        end
        -- One POST reserves AND retypes: status queueing plus the
        -- assigned bg_type/map/mode. The instance reads the assignment
        -- off its own master entry and preloads that battleground.
        self:setStatus(pick, "queueing", function(ok, err2)
            if not ok then
                self.serverHandle:printError(("[bginstances] could not reserve instance %d: %s"):format(tonumber(pick.instance_id), tostring(err2)))
                cb(nil)
                return
            end
            self.serverHandle:print(("[bginstances] mode %d (%s) -> instance %d (%s:%d)%s"):format(
                mode, bgtype, tonumber(pick.instance_id), tostring(pick.ip), tonumber(pick.port),
                pick.bg_type == bgtype and "" or (" (retyped from " .. tostring(pick.bg_type) .. ")")))
            cb(pick)
        end, { bg_type = bgtype, map = MODE_BG_MAP[mode], mode = bgtype })
    end)
end

-- WORLD: hand a reserved instance back to the pool (its queue
-- dissolved). Only a queueing entry is idled -- never an in_progress
-- match. Clears bg_release_id when done; on a failed POST it leaves
-- the var set and retries next tick (C++ drops it after 15s, and the
-- instance arm expiry is the final backstop).
function Module:releaseInstance(id)
    self:getList(function(list, err)
        if not list then
            self.serverHandle:printError(("[bginstances] release %d: master list failed: %s"):format(id, tostring(err)))
            self._releasing = false
            return
        end
        local entry = nil
        for _, e in ipairs(list) do
            if tonumber(e.instance_id) == id then entry = e break end
        end
        if not entry or entry.status ~= "queueing" then
            native.set_bg_release_id(0)
            self._releasing = false
            return
        end
        self:setStatus(entry, "idle", function(ok, err2)
            if ok then
                self.serverHandle:print(("[bginstances] released instance %d back to the pool"):format(id))
                native.set_bg_release_id(0)
            else
                self.serverHandle:printError(("[bginstances] release instance %d failed: %s"):format(id, tostring(err2)))
            end
            self._releasing = false
        end)
    end)
end

-- WORLD: answer the C++ channels (release, reserve, legacy redirect).
function Module:worldTick()
    -- Step E: claim pending match results every 15s (independent of
    -- the queue state, so banking is not gated on a queue forming).
    self._resultTicks = (self._resultTicks or 0) + 1
    if self._resultTicks >= 15 then
        self._resultTicks = 0
        self:claimResults()
    end
    local releaseId = native.get_bg_release_id()
    if releaseId ~= 0 and not self._releasing then
        self._releasing = true
        self:releaseInstance(releaseId)
    end
    local reserveState = native.get_bg_reserve_state()
    if reserveState == 0 then
        self._reserving = false
    elseif not self._reserving then
        self._reserving = true
        self:assignInstance(reserveState, function(pick)
            if pick then
                native.set_bg_reserve_ip(tostring(pick.ip))
                native.set_bg_reserve_port(tonumber(pick.port))
                native.set_bg_reserve_id(tonumber(pick.instance_id))
                native.set_bg_reserve_go(1)
            else
                native.set_bg_reserve_failed(1)
            end
        end)
    end
    -- Legacy queue-end channel (pre-load-balancing C++): same pick.
    local state = native.get_bg_redirect_state()
    if state == 0 then self._assigning = false; return end
    if self._assigning then return end
    self._assigning = true
    self:assignInstance(state, function(pick)
        if pick then
            native.set_bg_redirect_ip(tostring(pick.ip))
            native.set_bg_redirect_port(tonumber(pick.port))
            native.set_bg_redirect_id(tonumber(pick.instance_id))
            native.set_bg_redirect_go(1)
        else
            native.set_bg_redirect_failed(1)
        end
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
            -- Copy the assignment off our master entry: C++ preloads
            -- this mode/map during the queue countdown.
            local assignMode = BG_TYPE_MODE[me.bg_type] or 0
            native.set_bg_assign_mode(assignMode)
            native.set_bg_assign_map(tostring(me.map or MODE_BG_MAP[assignMode] or ""))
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
            self.serverHandle:print(("[bginstances] armed for queueing assignment (%s on %s)"):format(
                tostring(me.bg_type), tostring(me.map or MODE_BG_MAP[assignMode] or "?")))
        elseif me.status == "queueing" and self._armed and armed and not active and not starting then
            -- Still reserved: keep the assignment vars current (the
            -- world may have retyped us after we armed).
            local assignMode = BG_TYPE_MODE[me.bg_type] or 0
            native.set_bg_assign_mode(assignMode)
            native.set_bg_assign_map(tostring(me.map or MODE_BG_MAP[assignMode] or ""))
        elseif me.status == "idle" and self._armed and not active and not starting then
            -- The world released us (queue dissolved): disarm so no
            -- stray connect can start a match nobody queued for.
            self._armed = false
            native.set_bg_redirect_armed(0)
            native.set_bg_assign_mode(0)
            native.set_bg_assign_map("")
            self.serverHandle:print("[bginstances] released by the world, disarmed")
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

Module._pickInstance = pickInstance -- load-balancing test hook (pure pick)

return Module
