-- luvit.http -> luvit 2.18.1 deps/http.lua + ClientRequest:setHeader.
--
-- 2.18.1's ClientRequest has no setHeader. Per the spike, request headers are
-- array entries { name, value } on the request object itself (options.headers
-- land there). masterclient calls req:setHeader(...) before req:done(body), so
-- inserting into that array before done()/flushHeaders() is enough.
require "luvit"
local http = require("luvit._compat").loadKeepingPrint("http")

local ClientRequest = http.ClientRequest
if ClientRequest and ClientRequest.setHeader == nil then
    function ClientRequest:setHeader(name, value)
        name, value = tostring(name), tostring(value)
        local lowered = name:lower()
        for i = 1, #self do
            local entry = self[i]
            if type(entry) == "table" and type(entry[1]) == "string" and entry[1]:lower() == lowered then
                entry[2] = value        -- replace, like node's setHeader
                return self
            end
        end
        self[#self + 1] = { name, value }
        return self
    end
end

return http
