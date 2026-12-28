-- luvit-compat bootstrap: what `require "luvit"` used to do in luvit 0.6,
-- rebuilt on top of luvit 2.18.1's module tree (resources/lua/luvit/deps/)
-- running inside plain LuaJIT 2.1 + the luv binding registered by the C host.
--
-- What it DOES (and only this):
--   * adds the luvit 2.18.1 deps tree to package.path (AFTER the game tree)
--   * lets "./x" / "../x" requires inside that tree resolve (see _compat.lua)
--   * builds the global `process` table (2.18.1 process.globalProcess())
--   * defines the global `eventSource(name, fn, ...)`
--   * defines a minimal global `p` (luvit's debug printer; used by ibmt.lua
--     on an error path only)
--
-- What it deliberately does NOT do (unlike luvit 0.6):
--   * it does not replace the global `require`'s behaviour for normal names
--   * it does not clear the stdlib globals (os, io, math, string, table,
--     debug, coroutine, jit, bit): the game does `require "os"` etc.
--   * it never calls uv.run(): the C++ main loop owns the default loop.

local unpack = table.unpack or unpack

-- Set false to let luvit's own (libuv based) stdout/stderr streams be used.
-- true  = process.stdout/stderr write synchronously through the C stdio
--         streams (io.stdout / io.stderr), flushed on every write. This keeps
--         server logs ordered with the C++ side's printf output and works
--         when stdout is a file / NUL / nothing (scheduled task on Windows),
--         where luvit's pipe/tty path can silently swallow output.
local SYNC_STDIO = true

local sourceInfo = debug.getinfo(1, "S").source
local here = (sourceInfo:sub(1, 1) == "@")
    and (sourceInfo:sub(2):gsub("\\", "/"):match("^(.*)/[^/]*$") or ".")
    or "resources/lua/luvit"

-- Idempotent: a second `require "luvit"` returns package.loaded["luvit"].
-- 1. package.path ------------------------------------------------------------
local depsDir = here .. "/deps"
package.path = package.path ..
    ";" .. depsDir .. "/?.lua" ..
    ";" .. depsDir .. "/?/init.lua"

-- 2. relative requires for the luvit tree --------------------------------------
local compat = require "luvit._compat"
compat.installRelativeRequire()

-- 3. native pieces the C host must have registered ------------------------------
for _, name in ipairs { "uv", "env", "luvi" } do
    local ok, err = pcall(require, name)
    if not ok then
        error(("luvit-compat: native module '%s' is not available (the C host " ..
               "must register it before `require \"server\"`): %s"):format(name, tostring(err)), 0)
    end
end

-- 4. global `process` -------------------------------------------------------------
local processModule = require("luvit._compat").loadKeepingPrint("process")  -- luvit 2.18.1 deps/process.lua (loadKeepingPrint: process.lua pulls in pretty-print, which swaps _G.print)
local process = processModule.globalProcess()    -- the module returns a factory
_G.process = process                              -- stream/timer code uses the global

-- 4a. synchronous stdio (see SYNC_STDIO above)
if SYNC_STDIO then
    local core = require "core"
    local SyncStream = core.Emitter:extend()

    function SyncStream:initialize(file, fd)
        self._file = file
        self.fd = fd
        self.isTTY = false
        self.writable = true
    end

    -- Writable-compatible surface used by the game and by luvit modules:
    -- write(data [, callback]) -> true ; end([data]) ; destroy() ; cork/uncork
    function SyncStream:write(data, callback)
        if data ~= nil then
            self._file:write(tostring(data))
            self._file:flush()
        end
        if type(callback) == "function" then
            -- Never call a callback synchronously from the call that registered
            -- it (luvit 2.x modules assume async callbacks).
            process.nextTick(callback)
        end
        return true
    end
    SyncStream["end"] = function(self, data, callback)
        if data ~= nil and type(data) ~= "function" then self:write(data) end
        local cb = type(data) == "function" and data or callback
        if type(cb) == "function" then process.nextTick(cb) end
    end
    function SyncStream:destroy() end
    function SyncStream:cork() end
    function SyncStream:uncork() end
    function SyncStream:setEncoding() end

    process.stdout = SyncStream:new(io.stdout, 1)
    process.stderr = SyncStream:new(io.stderr, 2)
end

-- 4b. process.exit: callable both as process.exit(code) (what the game does,
-- server/handle.lua:56) and process:exit(code) (how luvit modules call it).
-- The spike only proved that process.exit EXISTS, not its calling convention.
do
    local exiting = false
    function process.exit(a, b)
        local code = (a == process) and b or a
        code = tonumber(code) or tonumber(process.exitCode) or 0
        if not exiting then
            exiting = true
            if type(process.emit) == "function" then
                pcall(process.emit, process, "exit", code)
            end
        end
        pcall(io.stdout.flush, io.stdout)
        pcall(io.stderr.flush, io.stderr)
        os.exit(code)
    end
end

-- 5. global `eventSource(name, fn, ...)` -----------------------------------------------
-- xpcall wrapper with traceback, as in luvit 0.6. It RE-RAISES the error
-- (with the traceback appended) so callers that wrap it in pcall
-- (server/module.lua:95) still see the failure; callers that do not
-- (server/handle.lua:215, called from C++ via an unprotected lua_call)
-- behave exactly as they did under 0.6.
function _G.eventSource(name, fn, ...)
    local args = { n = select("#", ...), ... }
    local results
    local ok, err = xpcall(function()
        results = { n = 0 }
        local r = { fn(unpack(args, 1, args.n)) }
        results = r
    end, function(e)
        return ("%s\n[event source: %s]"):format(debug.traceback(tostring(e), 2), tostring(name))
    end)
    if not ok then
        error(err, 0)
    end
    return unpack(results)
end

-- 6. global `p` ------------------------------------------------------------------------------
-- luvit's `p` (pretty-printer). Only ibmt.lua's "Unkown argument" error path
-- uses it. Minimal replacement; does not load pretty-print.
if rawget(_G, "p") == nil then
    _G.p = function(...)
        local parts = {}
        for i = 1, select("#", ...) do parts[i] = tostring((select(i, ...))) end
        io.stdout:write(table.concat(parts, "\t"), "\n")
        io.stdout:flush()
    end
end

return {
    name = "luvit-compat",
    version = "0.1.0",
    luvitVersion = "2.18.1",
    process = process,
    depsDir = depsDir,
}
