// lua_ui.cpp: Lua UI proof-of-concept (Ed, Dec 4) — embeds LuaJIT in the
// client for the first time and lets Lua scripts drive the existing
// CubeScript GUI through engine.execute(). Additive only: the existing
// CubeScript menus are untouched; the Lua panel is a separate menu
// (lua_settings) opened from a new main-menu button.
//
// Design (option (a) from the Dec 4 investigation):
//   * One LuaJIT state, created lazily on first use.
//   * An `engine` table in Lua with execute/getvar/setvar.
//   * data/lua/ui/settings.lua owns the panel: a Lua table of rows, turned
//     into a CubeScript newgui definition by open_settings().
//   * Menu buttons that need Lua logic call the lua_ui_call ICOMMAND,
//     which dispatches to a Lua global function by name. Callbacks run
//     inside a ScopedHardwareEvent, like menuprocess() does, so
//     gameplay-gated commands are not silently blocked by the add-on
//     sandbox (src/engine/command.cpp:2201).
//
// This is plain LuaJIT 2.1, not Luvit — Luvit is the dedicated server's
// async runtime; a client UI layer needs a plain Lua state driven
// on demand, not an event loop.

#include "engine.h"

extern "C"
{
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

namespace lua_ui
{
    static lua_State *L = NULL;
    static bool script_loaded = false;

    static int l_execute(lua_State *L)
    {
        const char *s = luaL_checkstring(L, 1);
        lua_pushinteger(L, execute(s));
        return 1;
    }

    static int l_getvar(lua_State *L)
    {
        const char *name = luaL_checkstring(L, 1);
        ident *id = getident(name);
        if(!id) { lua_pushnil(L); return 1; }
        switch(id->type)
        {
            case ID_VAR: lua_pushinteger(L, *id->storage.i); break;
            case ID_FVAR: lua_pushnumber(L, *id->storage.f); break;
            case ID_SVAR: lua_pushstring(L, *id->storage.s ? *id->storage.s : ""); break;
            default: lua_pushnil(L); break;
        }
        return 1;
    }

    static int l_setvar(lua_State *L)
    {
        const char *name = luaL_checkstring(L, 1);
        ident *id = getident(name);
        if(!id) { lua_pushboolean(L, 0); return 1; }
        switch(id->type)
        {
            case ID_VAR: setvar(name, (int)luaL_checkinteger(L, 2)); break;
            case ID_FVAR: setfvar(name, (float)luaL_checknumber(L, 2)); break;
            case ID_SVAR: setsvar(name, luaL_checkstring(L, 2)); break;
            default: lua_pushboolean(L, 0); return 1;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    bool init()
    {
        if(L) return true;
        L = luaL_newstate();
        if(!L) return false;
        luaL_openlibs(L);
        lua_newtable(L);
        lua_pushcfunction(L, l_execute); lua_setfield(L, -2, "execute");
        lua_pushcfunction(L, l_getvar); lua_setfield(L, -2, "getvar");
        lua_pushcfunction(L, l_setvar); lua_setfield(L, -2, "setvar");
        lua_setglobal(L, "engine");
        conoutf("lua_ui: LuaJIT state created");
        return true;
    }

    bool is_initialized() { return L != NULL; }

    static bool load_script(const char *file)
    {
        size_t len = 0;
        char *buf = loadfile(path(file, false), &len);
        if(!buf)
        {
            conoutf(CON_ERROR, "lua_ui: could not read %s", file);
            return false;
        }
        int err = luaL_loadbuffer(L, buf, len, file);
        if(err == LUA_OK) err = lua_pcall(L, 0, 0, 0);
        if(err != LUA_OK)
        {
            conoutf(CON_ERROR, "lua_ui: %s: %s", file, lua_tostring(L, -1));
            lua_pop(L, 1);
            delete[] buf;
            return false;
        }
        delete[] buf;
        return true;
    }

    bool open_settings()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!script_loaded)
        {
            if(!load_script("data/lua/ui/settings.lua")) return false;
            script_loaded = true;
        }
        lua_getglobal(L, "open_settings");
        if(!lua_isfunction(L, -1))
        {
            conoutf(CON_ERROR, "lua_ui: open_settings not defined in settings.lua");
            lua_pop(L, 1);
            return false;
        }
        if(lua_pcall(L, 0, 0, 0) != LUA_OK)
        {
            conoutf(CON_ERROR, "lua_ui: %s", lua_tostring(L, -1));
            lua_pop(L, 1);
            return false;
        }
        return true;
    }

    bool call(const char *func)
    {
        ScopedHardwareEvent hwe;
        if(!init()) return false;
        if(!script_loaded)
        {
            if(!load_script("data/lua/ui/settings.lua")) return false;
            script_loaded = true;
        }
        lua_getglobal(L, func);
        if(!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
        if(lua_pcall(L, 0, 0, 0) != LUA_OK)
        {
            conoutf(CON_ERROR, "lua_ui: %s", lua_tostring(L, -1));
            lua_pop(L, 1);
            return false;
        }
        return true;
    }
}

ICOMMAND(lua_ui_settings, "", (), lua_ui::open_settings());
ICOMMAND(lua_ui_call, "s", (char *name), lua_ui::call(name));
