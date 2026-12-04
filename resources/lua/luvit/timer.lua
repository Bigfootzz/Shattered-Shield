-- luvit.timer -> luvit 2.18.1 deps/timer.lua
-- NOTE the 2.x argument order: setInterval(delay, callback) /
-- setTimeout(delay, callback), same as 0.6.
require "luvit"
return require("luvit._compat").loadKeepingPrint("timer")
