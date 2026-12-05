// lua_ui.cpp: Lua UI proof-of-concept (Ed, Dec 4) + Phase 2 Lua API for
// the retained-mode UI framework — embeds LuaJIT in the client for the
// first time and lets Lua scripts drive the existing CubeScript GUI
// through engine.execute() (PoC) and build retained frame trees through
// CreateFrame (Phase 2). Additive only: the existing CubeScript menus
// are untouched; the Lua panels are separate (lua_settings via
// data/lua/ui/settings.lua, LuaSettingsPanel via
// data/lua/ui/settings_frame.lua).
//
// Design (option (a) from the Dec 4 investigation, extended by the
// retained-mode plan §4 Phase 2):
//   * ONE LuaJIT state, created lazily on first use. Phase 2 reuses and
//     extends the PoC state — there is no second state.
//   * An `engine` table in Lua with execute/getvar/setvar (PoC, kept
//     working), plus `C_Engine` (Execute/GetCVar/SetCVar), `C_Player`
//     and `C_Inventory` (thin wrappers over the existing client
//     ICOMMANDs via execute()/executestr() — no new data accessors).
//   * CreateFrame + a frame userdata API on the RAW LuaJIT C API
//     (lua_CFunction). Not sol2, not plain Lua 5.4 (we are on LuaJIT;
//     lua51.dll ships alongside the exe, as the PoC already does).
//   * Sandbox: os/io/debug/jit/loadfile/dofile/loadstring are stripped
//     after openlibs; require() can only load pure-Lua modules under
//     data/lua/ (no C modules, no ffi); every Lua call runs under a
//     5 ms instruction budget via lua_sethook.
//   * Menu buttons that need Lua logic call the lua_ui_call ICOMMAND,
//     which dispatches to a Lua global function by name. Callbacks run
//     inside a ScopedHardwareEvent, like menuprocess() does, so
//     gameplay-gated commands are not silently blocked by the add-on
//     sandbox (src/engine/command.cpp:2201). Frame-widget callbacks
//     (button OnClick, slider/checkbox OnValueChanged) are queued by
//     the ui_frame emitter during the render pass and drained by
//     process_frame_events() from menuprocess(), in the same scope.
//
// This is plain LuaJIT 2.1, not Luvit — Luvit is the dedicated server's
// async runtime; a client UI layer needs a plain Lua state driven
// on demand, not an event loop.

#include "engine.h"
#include "ui_frame.h"

#include <cstdio>
#include <cstring>

extern "C"
{
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
#include "luajit.h"
}

namespace lua_ui
{
    static lua_State *L = NULL;
    static bool script_loaded = false;        // data/lua/ui/settings.lua (PoC)
    static bool frame_script_loaded = false;  // data/lua/ui/settings_frame.lua (Phase 2)
    static bool input_test_script_loaded = false; // data/lua/ui/input_test.lua (Phase 3)

    // ------------------------------------------------------------------
    // Instruction budget: the plan's 5 ms budget, as an instruction
    // count (totalmillis only advances once per frame, so a wall-clock
    // check inside one frame could never trip). The count hook fires
    // every 1,000 VM instructions; 200,000 instructions is ~5 ms at
    // LuaJIT interpreter speed. pcall_budgeted() arms the hook for one
    // protected call and clears it after, so each call gets its own
    // budget instead of sharing a cumulative one.
    //
    // The JIT engine is OFF for this state (see init()): count hooks
    // do not fire from JIT-compiled code, so a hot loop would spin
    // forever past the budget instead of being interrupted — verified
    // the hard way (the sandbox test's infinite loop pinned a core at
    // 98% until killed). UI scripts are small; the interpreter is
    // fast enough, and the budget only works with the JIT off.
    // ------------------------------------------------------------------
    static int s_budgetCount = 0;
    static void budget_hook(lua_State *L, lua_Debug *ar)
    {
        (void)ar;
        if(++s_budgetCount * 1000 > 200000)
            luaL_error(L, "lua_ui: instruction budget exceeded (5 ms)");
    }

    static int pcall_budgeted(lua_State *L, int nargs, int nresults)
    {
        s_budgetCount = 0;
        lua_sethook(L, budget_hook, LUA_MASKCOUNT, 1000);
        int err = lua_pcall(L, nargs, nresults, 0);
        lua_sethook(L, NULL, 0, 0);
        return err;
    }

    // ------------------------------------------------------------------
    // Sandbox: strip the dangerous libraries after openlibs. The PoC's
    // settings.lua uses only engine.execute/getvar/setvar plus string
    // and table functions, so stripping changes nothing for it — and
    // the Phase 2 script uses only CreateFrame/C_Engine plus the same
    // safe base functions.
    // ------------------------------------------------------------------
    static void strip_sandbox(lua_State *L)
    {
        static const char *strip[] = { "os", "io", "debug", "jit", "loadfile", "dofile", "loadstring", NULL };
        for(int i = 0; strip[i]; i++) { lua_pushnil(L); lua_setglobal(L, strip[i]); }
        lua_getglobal(L, "package");
        if(lua_istable(L, -1))
        {
            lua_pushnil(L); lua_setfield(L, -2, "loadlib"); // no C module loading
            lua_pushstring(L, ""); lua_setfield(L, -2, "cpath"); // no C search path
            // require() can only load pure-Lua modules from the game's data dir.
            lua_pushstring(L, "data/lua/?.lua;data/lua/?/init.lua"); lua_setfield(L, -2, "path");
            lua_getfield(L, -1, "loaded");
            if(lua_istable(L, -1))
            {
                // A later require("os") must fail (nothing on the path
                // provides it); require("ffi") returns `true`, which
                // fails on any use (true has no cdef) without loading FFI.
                // require("jit") must fail too, or a script could
                // re-enable the JIT engine the budget depends on being off.
                lua_pushnil(L); lua_setfield(L, -2, "os");
                lua_pushnil(L); lua_setfield(L, -2, "io");
                lua_pushnil(L); lua_setfield(L, -2, "debug");
                lua_pushnil(L); lua_setfield(L, -2, "jit");
                lua_pushboolean(L, 1); lua_setfield(L, -2, "ffi");
            }
            lua_pop(L, 1); // loaded
        }
        lua_pop(L, 1); // package
    }

    // ------------------------------------------------------------------
    // PoC bridge (unchanged): engine.execute/getvar/setvar.
    // ------------------------------------------------------------------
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

    // ------------------------------------------------------------------
    // Phase 2 — frame userdata + CreateFrame API (raw LuaJIT C API).
    // Frames are owned by the C++ registry (ui_frame::create reuses by
    // name); Lua only holds a pointer, so __gc does nothing.
    // ------------------------------------------------------------------
    static const char *FRAME_MT = "SSFrame";

    struct LuaFrame { ui_frame::UIFrame *f; };

    static ui_frame::UIFrame *check_frame(lua_State *L, int idx)
    {
        LuaFrame *u = (LuaFrame*)luaL_checkudata(L, idx, FRAME_MT);
        if(!u->f) luaL_error(L, "frame is dead");
        return u->f;
    }

    static int push_frame(lua_State *L, ui_frame::UIFrame *f)
    {
        LuaFrame *u = (LuaFrame*)lua_newuserdata(L, sizeof(LuaFrame));
        u->f = f;
        luaL_getmetatable(L, FRAME_MT);
        lua_setmetatable(L, -2);
        return 1;
    }

    static bool parse_anchor(const char *s, ui_frame::UIAnchorPoint &out)
    {
        static const struct { const char *name; ui_frame::UIAnchorPoint p; } points[] =
        {
            { "TOPLEFT", ui_frame::ANCHOR_TOPLEFT }, { "TOPRIGHT", ui_frame::ANCHOR_TOPRIGHT },
            { "BOTTOMLEFT", ui_frame::ANCHOR_BOTTOMLEFT }, { "BOTTOMRIGHT", ui_frame::ANCHOR_BOTTOMRIGHT },
            { "TOP", ui_frame::ANCHOR_TOP }, { "BOTTOM", ui_frame::ANCHOR_BOTTOM },
            { "LEFT", ui_frame::ANCHOR_LEFT }, { "RIGHT", ui_frame::ANCHOR_RIGHT },
            { "CENTER", ui_frame::ANCHOR_CENTER }, { NULL, ui_frame::ANCHOR_CENTER }
        };
        for(int i = 0; points[i].name; i++) if(!strcmp(s, points[i].name)) { out = points[i].p; return true; }
        return false;
    }

    static bool parse_kind(const char *s, ui_frame::UIFrameKind &out)
    {
        if(!strcmp(s, "Frame") || !strcmp(s, "Panel")) out = ui_frame::FRAME_PANEL;
        else if(!strcmp(s, "Text")) out = ui_frame::FRAME_TEXT;
        else if(!strcmp(s, "Title")) out = ui_frame::FRAME_TITLE;
        else if(!strcmp(s, "Button")) out = ui_frame::FRAME_BUTTON;
        else if(!strcmp(s, "Rect")) out = ui_frame::FRAME_RECT;
        else if(!strcmp(s, "Slider")) out = ui_frame::FRAME_SLIDER;
        else if(!strcmp(s, "CheckBox")) out = ui_frame::FRAME_CHECKBOX;
        else if(!strcmp(s, "ScrollList")) out = ui_frame::FRAME_SCROLLLIST;
        else return false;
        return true;
    }

    static bool parse_strata(const char *s, ui_frame::UIStrata &out)
    {
        if(!strcmp(s, "background")) out = ui_frame::STRATA_BACKGROUND;
        else if(!strcmp(s, "low")) out = ui_frame::STRATA_LOW;
        else if(!strcmp(s, "medium")) out = ui_frame::STRATA_MEDIUM;
        else if(!strcmp(s, "high")) out = ui_frame::STRATA_HIGH;
        else if(!strcmp(s, "dialog")) out = ui_frame::STRATA_DIALOG;
        else if(!strcmp(s, "tooltip")) out = ui_frame::STRATA_TOOLTIP;
        else return false;
        return true;
    }

    static ui_frame::UIFrame *check_frame_arg(lua_State *L, int idx, ui_frame::UIFrame *def)
    {
        if(lua_isnil(L, idx)) return def;
        if(lua_isuserdata(L, idx)) return check_frame(L, idx);
        if(lua_isstring(L, idx))
        {
            const char *n = lua_tostring(L, idx);
            ui_frame::UIFrame *f = NULL;
            if(!strcmp(n, "UIParent")) f = ui_frame::UIFrame::ui_parent();
            else if(!strcmp(n, "UIScreen")) f = ui_frame::UIFrame::ui_screen();
            else f = ui_frame::UIFrame::find(n);
            if(!f) luaL_argerror(L, idx, "unknown frame");
            return f;
        }
        luaL_argerror(L, idx, "frame, name or nil expected");
        return NULL;
    }

    static int l_createframe(lua_State *L)
    {
        const char *kindname = luaL_checkstring(L, 1);
        const char *name = luaL_checkstring(L, 2);
        ui_frame::UIFrameKind kind;
        if(!parse_kind(kindname, kind)) return luaL_argerror(L, 1, "unknown frame kind");
        if(!name[0]) return luaL_argerror(L, 2, "frame name must not be empty");
        ui_frame::UIFrame *parent = check_frame_arg(L, 3, ui_frame::UIFrame::ui_parent());
        // create() reuses the existing frame when the name is taken, so
        // rebuilding a panel on reopen keeps its frames and state; the
        // parent argument is ignored for a reused frame.
        ui_frame::UIFrame *f = ui_frame::UIFrame::create(name, parent);
        if(!f) { lua_pushnil(L); return 1; }
        f->setKind(kind);
        return push_frame(L, f);
    }

    static int l_openframepanel(lua_State *L)
    {
        const char *name = luaL_checkstring(L, 1);
        if(!ui_frame::open_panel(name)) { lua_pushboolean(L, 0); return 1; }
        ui_frame::UIFrame *f = ui_frame::UIFrame::find(name);
        lua_pushinteger(L, f ? f->getStateInt("openCount", 0) : 0);
        return 1;
    }

    static int l_closeframepanel(lua_State *L)
    {
        (void)L;
        ui_frame::close_panel();
        lua_pushboolean(L, 1);
        return 1;
    }

    static int l_frame_setsize(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        f->setSize((float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3));
        return 0;
    }

    static int l_frame_setpoint(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        ui_frame::UIAnchorPoint point, relPoint;
        if(!parse_anchor(luaL_checkstring(L, 2), point)) return luaL_argerror(L, 2, "unknown anchor point");
        ui_frame::UIFrame *rel = check_frame_arg(L, 3, f->getParent());
        if(!parse_anchor(luaL_checkstring(L, 4), relPoint)) return luaL_argerror(L, 4, "unknown anchor point");
        float x = (float)luaL_optnumber(L, 5, 0), y = (float)luaL_optnumber(L, 6, 0);
        f->setPoint(point, rel, relPoint, x, y);
        return 0;
    }

    static int l_frame_clearpoints(lua_State *L)
    {
        check_frame(L, 1)->clearPoints();
        return 0;
    }

    static int l_frame_settext(lua_State *L)
    {
        check_frame(L, 1)->setText(luaL_checkstring(L, 2));
        return 0;
    }

    static int l_frame_gettext(lua_State *L)
    {
        lua_pushstring(L, check_frame(L, 1)->getText());
        return 1;
    }

    static int l_frame_setcolor(lua_State *L)
    {
        check_frame(L, 1)->setColor((int)luaL_checkinteger(L, 2));
        return 0;
    }

    static int l_frame_setfillcolor(lua_State *L)
    {
        check_frame(L, 1)->setFillColor((int)luaL_checkinteger(L, 2));
        return 0;
    }

    static int l_frame_setstrata(lua_State *L)
    {
        ui_frame::UIStrata s;
        if(!parse_strata(luaL_checkstring(L, 2), s)) return luaL_argerror(L, 2, "unknown strata");
        check_frame(L, 1)->setStrata(s);
        return 0;
    }

    static int l_frame_setminmax(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        f->setMinMax((int)luaL_checkinteger(L, 2), (int)luaL_checkinteger(L, 3));
        return 0;
    }

    static int l_frame_setscale(lua_State *L)
    {
        check_frame(L, 1)->setScale((float)luaL_checknumber(L, 2));
        return 0;
    }

    static int l_frame_setcvar(lua_State *L)
    {
        check_frame(L, 1)->setBoundVar(luaL_checkstring(L, 2));
        return 0;
    }

    static int l_frame_getvalue(lua_State *L)
    {
        lua_pushinteger(L, check_frame(L, 1)->getValue());
        return 1;
    }

    static int l_frame_setvalue(lua_State *L)
    {
        check_frame(L, 1)->setValue((int)luaL_checkinteger(L, 2));
        return 0;
    }

    static int l_frame_getchecked(lua_State *L)
    {
        lua_pushboolean(L, check_frame(L, 1)->getChecked());
        return 1;
    }

    static int l_frame_setchecked(lua_State *L)
    {
        check_frame(L, 1)->setChecked(lua_toboolean(L, 2) != 0);
        return 0;
    }

    static int l_frame_setscript(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        const char *ev = luaL_checkstring(L, 2);
        // Phase 2 events + Phase 3 events (OnHover/OnDrag/OnScroll).
        // OnHover fires with value 1 on enter, 0 on leave; OnDrag fires
        // once on drop (value 1); OnScroll fires with the new scroll
        // offset (gui px). The ref pattern is the same as Phase 2:
        // the old ref is released, the function is stored in the
        // registry, and the frame layer queues a deferred FrameEvent.
        int old = -1;
        int which = -1; // 0 OnClick, 1 OnValueChanged, 2 OnHover, 3 OnDrag, 4 OnScroll
        if(!strcmp(ev, "OnClick")) { old = f->getOnClickRef(); which = 0; }
        else if(!strcmp(ev, "OnValueChanged")) { old = f->getOnChangeRef(); which = 1; }
        else if(!strcmp(ev, "OnHover")) { old = f->getOnHoverRef(); which = 2; }
        else if(!strcmp(ev, "OnDrag")) { old = f->getOnDragRef(); which = 3; }
        else if(!strcmp(ev, "OnScroll")) { old = f->getOnScrollRef(); which = 4; }
        else return luaL_argerror(L, 2, "unknown event (want OnClick, OnValueChanged, OnHover, OnDrag or OnScroll)");
        if(old >= 0) luaL_unref(L, LUA_REGISTRYINDEX, old);
        int ref = -1;
        if(lua_isfunction(L, 3))
        {
            lua_pushvalue(L, 3);
            ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        switch(which)
        {
            case 0: f->setOnClickRef(ref); break;
            case 1: f->setOnChangeRef(ref); break;
            case 2: f->setOnHoverRef(ref); break;
            case 3: f->setOnDragRef(ref); break;
            case 4: f->setOnScrollRef(ref); break;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    // Phase 3 — visibility / modality / draggability + rect access.
    static int l_frame_setvisible(lua_State *L)
    {
        check_frame(L, 1)->setVisible(lua_toboolean(L, 2) != 0);
        return 0;
    }

    static int l_frame_isvisible(lua_State *L)
    {
        lua_pushboolean(L, check_frame(L, 1)->isVisible());
        return 1;
    }

    static int l_frame_setmodal(lua_State *L)
    {
        check_frame(L, 1)->setModal(lua_toboolean(L, 2) != 0);
        return 0;
    }

    static int l_frame_ismodal(lua_State *L)
    {
        lua_pushboolean(L, check_frame(L, 1)->isModal());
        return 1;
    }

    static int l_frame_setdraggable(lua_State *L)
    {
        check_frame(L, 1)->setDraggable(lua_toboolean(L, 2) != 0);
        return 0;
    }

    static int l_frame_isdraggable(lua_State *L)
    {
        lua_pushboolean(L, check_frame(L, 1)->isDraggable());
        return 1;
    }

    // Solved rect, gui px, relative to the frame's parent (GetRect
    // mirrors the rect dump's x/y/w/h; the headless gate reads it for
    // the drag-persistence check).
    static int l_frame_getrect(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        lua_pushnumber(L, f->rectX());
        lua_pushnumber(L, f->rectY());
        lua_pushnumber(L, f->rectW());
        lua_pushnumber(L, f->rectH());
        return 4;
    }

    static int l_frame_setstate(lua_State *L)
    {
        check_frame(L, 1)->setState(luaL_checkstring(L, 2), luaL_checkstring(L, 3));
        return 0;
    }

    static int l_frame_getstate(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        const char *def = luaL_optstring(L, 3, "");
        lua_pushstring(L, f->getState(luaL_checkstring(L, 2), def));
        return 1;
    }

    static int l_frame_getname(lua_State *L)
    {
        lua_pushstring(L, check_frame(L, 1)->getName());
        return 1;
    }

    static int l_frame_getopencount(lua_State *L)
    {
        lua_pushinteger(L, check_frame(L, 1)->getStateInt("openCount", 0));
        return 1;
    }

    static const luaL_Reg frame_methods[] =
    {
        { "SetSize", l_frame_setsize },
        { "SetPoint", l_frame_setpoint },
        { "ClearPoints", l_frame_clearpoints },
        { "SetText", l_frame_settext },
        { "GetText", l_frame_gettext },
        { "SetColor", l_frame_setcolor },
        { "SetFillColor", l_frame_setfillcolor },
        { "SetStrata", l_frame_setstrata },
        { "SetMinMax", l_frame_setminmax },
        { "SetScale", l_frame_setscale },
        { "SetCVar", l_frame_setcvar },
        { "GetValue", l_frame_getvalue },
        { "SetValue", l_frame_setvalue },
        { "GetChecked", l_frame_getchecked },
        { "SetChecked", l_frame_setchecked },
        { "SetScript", l_frame_setscript },
        { "SetVisible", l_frame_setvisible },
        { "IsVisible", l_frame_isvisible },
        { "SetModal", l_frame_setmodal },
        { "IsModal", l_frame_ismodal },
        { "SetDraggable", l_frame_setdraggable },
        { "IsDraggable", l_frame_isdraggable },
        { "GetRect", l_frame_getrect },
        { "SetState", l_frame_setstate },
        { "GetState", l_frame_getstate },
        { "GetName", l_frame_getname },
        { "GetOpenCount", l_frame_getopencount },
        { NULL, NULL }
    };

    // ------------------------------------------------------------------
    // Phase 2 — C_Player / C_Inventory: thin wrappers over the existing
    // client ICOMMANDs (investigation §2.2). No new data accessors: the
    // rpginv*/rpgclass/rpglevel/rpgmana commands already exist and are
    // called through execute()/executestr(). Actions are deliberately
    // NOT wrapped here — a gameplay action called through
    // C_Engine.Execute from a frame callback runs inside the
    // hardware-event scope process_frame_events() provides; from anywhere
    // else require_hardware_event blocks it, exactly as designed.
    // ------------------------------------------------------------------
    static int l_exec_int(lua_State *L, const char *cmd)
    {
        lua_pushinteger(L, execute(cmd));
        return 1;
    }

    static int l_exec_str(lua_State *L, const char *cmd)
    {
        char *s = executestr(cmd);
        if(s) lua_pushstring(L, s);
        else lua_pushnil(L);
        return 1;
    }

    static int l_player_level(lua_State *L) { return l_exec_int(L, "rpglevel"); }
    static int l_player_mana(lua_State *L) { return l_exec_int(L, "rpgmana"); }
    static int l_player_maxmana(lua_State *L) { return l_exec_int(L, "rpgmaxmana"); }
    static int l_player_maxhp(lua_State *L) { return l_exec_int(L, "rpgmaxhp"); }
    static int l_player_class(lua_State *L) { return l_exec_str(L, "rpgclass"); }

    static int l_inv_count(lua_State *L) { return l_exec_int(L, "rpginvcount"); }

    static int l_inv_id(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvid %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static int l_inv_name(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvname %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_inv_icon(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvicon %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_inv_num(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvnum %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static int l_inv_type(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvtype %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static const luaL_Reg engine_funcs[] =
    {
        { "Execute", l_execute },
        { "GetCVar", l_getvar },
        { "SetCVar", l_setvar },
        { NULL, NULL }
    };

    static const luaL_Reg player_funcs[] =
    {
        { "GetLevel", l_player_level },
        { "GetMana", l_player_mana },
        { "GetMaxMana", l_player_maxmana },
        { "GetMaxHP", l_player_maxhp },
        { "GetClass", l_player_class },
        { NULL, NULL }
    };

    static const luaL_Reg inventory_funcs[] =
    {
        { "GetCount", l_inv_count },
        { "GetId", l_inv_id },
        { "GetName", l_inv_name },
        { "GetIcon", l_inv_icon },
        { "GetNum", l_inv_num },
        { "GetType", l_inv_type },
        { NULL, NULL }
    };

    bool init()
    {
        if(L) return true;
        L = luaL_newstate();
        if(!L) return false;
        luaL_openlibs(L);
        // JIT off for this state: the instruction budget (lua_sethook
        // count hook) only fires from interpreted code. A hot loop would
        // otherwise JIT-compile and spin past the budget forever.
        luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
        strip_sandbox(L);
        // Frame userdata metatable (methods via __index).
        luaL_newmetatable(L, FRAME_MT);
        lua_newtable(L);
        luaL_register(L, NULL, frame_methods);
        lua_setfield(L, -2, "__index");
        lua_pop(L, 1); // metatable
        // PoC table (kept working for the PoC panel).
        lua_newtable(L);
        lua_pushcfunction(L, l_execute); lua_setfield(L, -2, "execute");
        lua_pushcfunction(L, l_getvar); lua_setfield(L, -2, "getvar");
        lua_pushcfunction(L, l_setvar); lua_setfield(L, -2, "setvar");
        lua_setglobal(L, "engine");
        // Phase 2 tables.
        lua_newtable(L);
        luaL_register(L, NULL, engine_funcs);
        lua_setglobal(L, "C_Engine");
        lua_newtable(L);
        luaL_register(L, NULL, player_funcs);
        lua_setglobal(L, "C_Player");
        lua_newtable(L);
        luaL_register(L, NULL, inventory_funcs);
        lua_setglobal(L, "C_Inventory");
        // Phase 2 globals.
        lua_pushcfunction(L, l_createframe); lua_setglobal(L, "CreateFrame");
        lua_pushcfunction(L, l_openframepanel); lua_setglobal(L, "OpenFramePanel");
        lua_pushcfunction(L, l_closeframepanel); lua_setglobal(L, "CloseFramePanel");
        push_frame(L, ui_frame::UIFrame::ui_parent());
        lua_setglobal(L, "UIParent");
        // Phase 3: the screen root for HUD-style frames (full-screen
        // UIParent equivalent — see ui_frame.h).
        push_frame(L, ui_frame::UIFrame::ui_screen());
        lua_setglobal(L, "UIScreen");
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
        if(err == LUA_OK) err = pcall_budgeted(L, 0, 0);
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

    static bool ensure_script(const char *file, bool &loaded)
    {
        if(loaded) return true;
        if(!load_script(file)) return false;
        loaded = true;
        return true;
    }

    // Run one Lua global (no args, no results) under the budget hook and
    // inside a hardware-event scope. Returns false when the global is
    // not a function or the call errors.
    static bool run_global(const char *func)
    {
        ScopedHardwareEvent hwe;
        lua_getglobal(L, func);
        if(!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            return false;
        }
        if(pcall_budgeted(L, 0, 0) != LUA_OK)
        {
            conoutf(CON_ERROR, "lua_ui: %s", lua_tostring(L, -1));
            lua_pop(L, 1);
            return false;
        }
        return true;
    }

    bool open_settings()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/settings.lua", script_loaded)) return false;
        if(!run_global("open_settings"))
        {
            conoutf(CON_ERROR, "lua_ui: open_settings not defined in settings.lua");
            return false;
        }
        return true;
    }

    bool open_frame_settings()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/settings_frame.lua", frame_script_loaded)) return false;
        if(!run_global("open_frame_settings"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_settings not defined in settings_frame.lua");
            return false;
        }
        return true;
    }

    // Phase 3 — the input/event proof panel (data/lua/ui/input_test.lua).
    // Console-only entry (lua_ui_frame_input_test), like
    // lua_ui_frame_settings: no main-menu button is wired in Phase 3 —
    // menu wiring is the Phase 4 migration (carry-over (a)).
    bool open_frame_input_test()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/input_test.lua", input_test_script_loaded)) return false;
        if(!run_global("open_frame_input_test"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_input_test not defined in input_test.lua");
            return false;
        }
        return true;
    }

    bool call(const char *func)
    {
        ScopedHardwareEvent hwe;
        if(!init()) return false;
        // Either panel's globals are reachable: the PoC script and the
        // Phase 2 frame script both load on first use, and the Phase 3
        // input-test script (so input_test_lastevent is reachable even
        // when the panel is closed).
        if(!ensure_script("data/lua/ui/settings.lua", script_loaded)) return false;
        if(!ensure_script("data/lua/ui/settings_frame.lua", frame_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/input_test.lua", input_test_script_loaded)) return false;
        return run_global(func);
    }

    // Drain the deferred frame-event queue. Each callback runs inside
    // its own ScopedHardwareEvent (menuprocess() already holds one, so
    // this nests harmlessly), under the instruction budget, with the
    // frame userdata and the widget's new value as arguments.
    void process_frame_events()
    {
        if(!L) return;
        ui_frame::FrameEvent ev;
        while(ui_frame::poll_frame_event(ev))
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ev.callbackRef);
            if(!lua_isfunction(L, -1)) { lua_pop(L, 1); continue; }
            push_frame(L, ev.frame);
            lua_pushinteger(L, ev.value);
            ScopedHardwareEvent hwe;
            if(pcall_budgeted(L, 2, 0) != LUA_OK)
            {
                conoutf(CON_ERROR, "lua_ui: frame callback '%s': %s", ev.frame ? ev.frame->getName() : "?", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        }
    }

    // TEST-ONLY (harness): load and run a Lua file under the sandbox and
    // the instruction budget, and report the outcome. Used by the
    // sandbox verification script (data/lua/ui/sandbox_test.lua).
    static bool run_test_script(const char *file)
    {
        if(!init()) return false;
        return load_script(file);
    }
}

ICOMMAND(lua_ui_settings, "", (), lua_ui::open_settings());
ICOMMAND(lua_ui_frame_settings, "", (), lua_ui::open_frame_settings());
ICOMMAND(lua_ui_frame_input_test, "", (), lua_ui::open_frame_input_test());
ICOMMAND(lua_ui_call, "s", (char *name), lua_ui::call(name));
ICOMMAND(lua_ui_sandbox, "s", (char *file), lua_ui::run_test_script(file));
