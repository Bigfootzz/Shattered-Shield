-- luvit.json -> luvit 2.18.1 deps/json.lua + a `streamingParser` compat.
--
-- 0.6's json.streamingParser(callback) returned a yajl-style parser:
--     parser:parse(chunk)   -- feed data, callback fires per complete value
--     parser:complete()     -- end of input
-- 2.18.1 removed it. DESIGN CHOICE (task section 3.7, option a): keep game code
-- untouched; buffer chunks, decode the whole body on complete(), call the
-- callback once with the decoded value. Responses are tiny.
--
-- Behaviour notes (see NOTES.md):
--  * parse() never fails on bad JSON (it cannot know yet); complete() raises
--    the decode error, which is what masterclient's pcall(complete) expects.
--  * the buffer is capped (MAX_BYTES) so a hostile/broken master cannot make
--    the server buffer without bound; parse() raises past the cap.
require "luvit"
local base = require("luvit._compat").loadKeepingPrint("json")

local MAX_BYTES = 1024 * 1024

local json = setmetatable({}, { __index = base })

local StreamingParser = {}
StreamingParser.__index = StreamingParser

function StreamingParser:parse(chunk)
    if chunk == nil then return end
    chunk = tostring(chunk)
    self._size = self._size + #chunk
    if self._size > MAX_BYTES then
        self._buf = {}
        error("json.streamingParser: document exceeds " .. MAX_BYTES .. " bytes", 0)
    end
    self._buf[#self._buf + 1] = chunk
end

function StreamingParser:complete()
    if self._done then return end
    self._done = true
    local text = table.concat(self._buf)
    self._buf = {}
    if not text:find("%S") then
        -- Empty document: yajl's complete() did not throw on empty input,
        -- and masterclient's unload() path calls complete() unprotected.
        -- Returning silently keeps that behaviour (luv's default callback
        -- handler exit(-1)s on an uncaught error, which would kill the
        -- server on a non-JSON/empty reply to /delete while registered).
        return
    end

    -- 2.18.1's decoder (dkjson-style) returns obj, nextpos on success and
    -- nil, pos, errmsg on failure. Accept both that and a plain `nil, errmsg`.
    local ok, value, second, third = pcall(base.decode, text)
    if not ok then
        error("json.streamingParser: " .. tostring(value), 0)
    end
    if value == nil then
        local trimmed = text:match("^%s*(.-)%s*$")
        if trimmed == "null" then
            return -- JSON null: nothing to hand to the callback
        end
        local msg = (type(third) == "string" and third)
                 or (type(second) == "string" and second)
                 or "invalid JSON"
        error("json.streamingParser: " .. msg, 0)
    end
    self._callback(value)
end

function json.streamingParser(callback)
    assert(type(callback) == "function", "json.streamingParser: callback required")
    return setmetatable({ _callback = callback, _buf = {}, _size = 0, _done = false }, StreamingParser)
end

return json
