-- luvit.fs -> luvit 2.18.1 deps/fs.lua (readFile used by server/config.lua)
require "luvit"
return require("luvit._compat").loadKeepingPrint("fs")
