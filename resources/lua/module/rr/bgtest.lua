-- module.rr.bgtest (Step D test-only, Dec 8, 2026): joins named test
-- clients to the BG queue from the server side. The live test cannot
-- drive Lady Abbott's dialogue from a scripted client (rpgrespond
-- requires a hardware event, and addmsg is not scriptable), so this
-- module calls the test-only FFI bg_test_queue_join() for each
-- configured name until all are queued. Wired into the world's
-- server.lua ONLY for the live test; remove the module block (or the
-- testQueue config) when the test is done. It is inert on an instance
-- (instanceId > 0) and inert with no testQueue.
-- Config: testQueue = "MonkCheck,Bob" (comma-separated character names),
-- testMode = "ctf" (default), instanceId (0 = world; ignored otherwise).

local timer = require "luvit.timer"
local native = require "server.native"

local BaseModule = require "server.module".BaseModule
local Module = BaseModule:extend()

function Module:load(config)
    config = config or {}
    self._instanceId = tonumber(config.instanceId) or 0
    self._mode = config.testMode or "ctf"
    self._names = {}
    if self._instanceId == 0 and config.testQueue and config.testQueue ~= "" then
        for name in string.gmatch(config.testQueue, "[^,%s]+") do
            self._names[#self._names + 1] = name
        end
    end
    self._done = {}
    self._attempts = 0
    if #self._names > 0 then
        self.serverHandle:print(("[bgtest] test queue: %s (mode %s)"):format(table.concat(self._names, ","), self._mode))
        self._timer = timer.setInterval(2 * 1000, function() self:tick() end)
    else
        self.serverHandle:print("[bgtest] inert (no testQueue configured, or not the world server)")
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

function Module:tick()
    self._attempts = self._attempts + 1
    local all = true
    for _, name in ipairs(self._names) do
        if not self._done[name] then
            local ok = native.bg_test_queue_join(name, self._mode)
            if ok == 1 then
                self._done[name] = true
                self.serverHandle:print(("[bgtest] queued '%s' (%s)"):format(name, self._mode))
            else
                all = false
            end
        end
    end
    if all then
        self.serverHandle:print("[bgtest] all test clients queued, stopping")
        if self._timer then self._timer:stop() self._timer = nil end
    elseif self._attempts >= 150 then
        self.serverHandle:printError("[bgtest] giving up after 150 attempts (5 min); some test clients never queued")
        if self._timer then self._timer:stop() self._timer = nil end
    end
end

return Module
