-- luvit-compat: shared helpers. Not part of the old luvit 0.6 API surface;
-- only the other files in this directory use it.
--
-- 1. Relative requires ("./x", "../x") for the luvit 2.18.1 module tree.
--    DESIGN CHOICE: wrap the global `require` instead of (only) adding a
--    package searcher, because a searcher cannot control the cache key:
--    plain `require "./base"` caches under package.loaded["./base"], so two
--    different directories that both say `require "./base"` would silently
--    get the SAME module. The wrapper resolves "./x" to an absolute-ish
--    path-derived name first, so the cache key is unique per file.
--    Everything that is not a relative name is passed through UNCHANGED, so
--    this does not replace the semantics of `require` (stdlib modules such as
--    "os"/"math"/"table"/"debug" still resolve from package.loaded).
--
-- 2. `print` guard: luvit 2.x `pretty-print` swaps _G.print for a libuv-based
--    print at load time. `loadKeepingPrint` restores the original print.

local M = {}

local origRequire = require
local loadStack = {}
local loadedFlag = "__luvit_compat_relative_require"

local function dirOf(source)
  -- source is a chunk name like "@resources/lua/luvit-deps/stream/init.lua"
  if source:sub(1, 1) ~= "@" then return nil end
  local path = source:sub(2):gsub("\\", "/")
  return path:match("^(.*)/[^/]*$") or "."
end

local function normalize(path)
  local parts = {}
  for seg in path:gmatch("[^/]+") do
    if seg == ".." then
      if #parts > 0 and parts[#parts] ~= ".." then
        parts[#parts] = nil
      else
        parts[#parts + 1] = seg
      end
    elseif seg ~= "." then
      parts[#parts + 1] = seg
    end
  end
  local lead = path:sub(1, 1) == "/" and "/" or ""
  -- keep a Windows drive prefix ("C:/...") intact
  return lead .. table.concat(parts, "/")
end

local function fileExists(p)
  local fh = io.open(p, "rb")
  if fh then fh:close() return true end
  return false
end

local function resolveRelative(name, callerDir)
  local base = normalize(callerDir .. "/" .. name)
  local candidates = { base .. ".lua", base .. "/init.lua" }
  for _, c in ipairs(candidates) do
    if fileExists(c) then return c end
  end
  return nil, candidates
end

-- Install the wrapper once.
function M.installRelativeRequire()
  if rawget(_G, loadedFlag) then return end
  rawset(_G, loadedFlag, true)

  _G.require = function(name)
    if type(name) == "string" and (name:sub(1, 2) == "./" or name:sub(1, 3) == "../") then
      -- Find the first Lua frame that has a real file source: that is the
      -- module that asked for the relative name.
      local level, dir = 2, nil
      while true do
        local info = debug.getinfo(level, "S")
        if not info then break end
        dir = dirOf(info.source)
        if dir then break end
        level = level + 1
      end
      if not dir then
        error("luvit-compat: cannot resolve relative require '" .. name ..
              "' (no file-backed caller)", 2)
      end
      -- Tail calls (`return require "./x"`) erase the requirer's frame, so
      -- fall back to the dirs of modules currently being loaded (innermost first).
      local file, tried = resolveRelative(name, dir)
      if not file then
        for i = #loadStack, 1, -1 do
          local f2 = resolveRelative(name, loadStack[i])
          if f2 then file = f2 break end
        end
      end
      if not file then
        error("module '" .. name .. "' not found relative to '" .. dir .. "':\n\tno file '" ..
              table.concat(tried, "'\n\tno file '") .. "'", 2)
      end
      -- Unique cache key per file. Registered through package.preload so the
      -- stock `require` does the loaded-table bookkeeping and cycle handling.
      local key = "@rel:" .. file
      if package.loaded[key] == nil and package.preload[key] == nil then
        package.preload[key] = function()
          local chunk, err = loadfile(file)
          if not chunk then error(err, 0) end
          loadStack[#loadStack + 1] = dirOf("@" .. file)
          local ok, res = pcall(chunk, key, file)
          loadStack[#loadStack] = nil
          if not ok then error(res, 0) end
          return res
        end
      end
      return origRequire(key)
    end
    return origRequire(name)
  end
end

-- Run require(name) but undo any _G.print replacement done as a side effect.
function M.loadKeepingPrint(name)
  local savedPrint = _G.print
  local mod = require(name)
  if M.keepPlainPrint and _G.print ~= savedPrint then
    _G.print = savedPrint
  end
  return mod
end

-- Set to false to let luvit's pretty-print own `print`.
M.keepPlainPrint = true

return M
