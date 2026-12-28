-- sandbox_test.lua: Phase 2 sandbox verification (Ed, Dec 4).
-- Run with: lua_ui_sandbox data/lua/ui/sandbox_test.lua
-- Each stripped capability is attempted inside pcall; a BLOCKED line
-- means the attempt failed (good), ALLOWED means it succeeded (bad).
-- The last test is an infinite loop: the 5 ms instruction budget must
-- interrupt it instead of hanging. Safe capabilities (string/table/math
-- and the C_Engine bridge) are checked last to prove the sandbox did
-- not break legitimate panel code.

local function report(name, blocked, detail)
    engine.execute('echo "SANDBOX-TEST ' .. name .. ' ' .. (blocked and "BLOCKED" or "ALLOWED") .. (detail or "") .. '"')
end

local function try_blocked(name, fn)
    local ok, err = pcall(fn)
    report(name, not ok)
    return ok, err
end

try_blocked("os", function() return os.execute("echo hi") end)
try_blocked("io", function() return io.open("/etc/passwd", "r") end)
try_blocked("debug", function() return debug.getinfo(1) end)
try_blocked("ffi", function() local ffi = require("ffi"); return ffi.cdef("int x;") end)
try_blocked("require-jit", function() return require("jit") end)
try_blocked("require-os", function() return require("os") end)
try_blocked("loadfile", function() return loadfile("data/lua/ui/settings.lua") end)
try_blocked("dofile", function() return dofile("data/lua/ui/settings.lua") end)
try_blocked("loadstring", function() return loadstring("return 1")() end)
try_blocked("package-loadlib", function() return package.loadlib("x", "y") end)

-- The budget: this loop must be interrupted by the instruction hook.
local ok, err = pcall(function() while true do end end)
report("budget", not ok, ok and "" or " (" .. tostring(err) .. ")")

-- Safe capabilities must still work (panel code depends on these).
local ok2 = pcall(function()
    local s = string.format("%d", 120)
    local t = { a = 1 }
    local m = math.floor(3.7)
    local fov = C_Engine.GetCVar("fov")
    assert(s == "120" and t.a == 1 and m == 3 and type(fov) == "number")
end)
report("safe-libs", not ok2)
