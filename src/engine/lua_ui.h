// lua_ui.h: Lua UI proof-of-concept (Ed, Dec 4) — embeds LuaJIT in the
// client so Lua scripts can drive the existing CubeScript GUI. See
// src/engine/lua_ui.cpp and data/lua/ui/settings.lua.

#ifndef __LUA_UI_H__
#define __LUA_UI_H__

namespace lua_ui
{
    // Create the Lua state on first use (lazy — no engine init changes).
    // Returns false if the state could not be created.
    bool init();

    // Open the Lua Settings panel (data/lua/ui/settings.lua).
    bool open_settings();

    // Call a Lua global function by name (used by menu buttons via the
    // lua_ui_call ICOMMAND). Runs inside a hardware-event scope, like
    // menuprocess() does, so gameplay-gated commands are not silently
    // blocked by the add-on sandbox.
    bool call(const char *func);

    // True once the Lua state exists.
    bool is_initialized();
}

#endif
