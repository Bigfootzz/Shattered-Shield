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

// Pre-playtest cleanup (Dec 5): the framework's informational chatter
// ("LuaJIT state created", panel opened/closed, add-on load lines,
// rect dumps) used to print with plain conoutf (CON_INFO), which leaks
// onto the top-left console feed and into screenshots while Ed plays.
// It now prints only when lua_uidebug is 1 (console: lua_uidebug 1) —
// the full console and the stdout log still carry every line, and real
// failures still print unconditionally as CON_ERROR/CON_WARN. Default
// 0: Ed's screen stays clean. Defined here (the Lua host); ui_frame.cpp
// shares it via extern.
VARP(lua_uidebug, 0, 0, 1);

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
    static bool spells_script_loaded = false; // data/lua/ui/spells_frame.lua (Phase 4)
    static bool social_script_loaded = false; // data/lua/ui/social_frame.lua (Dec 11)
    static bool journal_script_loaded = false; // data/lua/ui/journal_frame.lua (Dec 11)
    static bool inventory_script_loaded = false; // data/lua/ui/inventory_frame.lua (Dec 11)
    static bool character_script_loaded = false; // data/lua/ui/character_frame.lua (Dec 11)
    static bool shop_script_loaded = false;      // data/lua/ui/shop_frame.lua (Dec 11)
    static bool clan_script_loaded = false;      // data/lua/ui/clan_frame.lua (Dec 11)
    static bool craft_script_loaded = false;     // data/lua/ui/craft_frame.lua (Dec 11)
    static bool tutorial_script_loaded = false;  // data/lua/ui/tutorial_frame.lua (Dec 13)
    static bool theme_script_loaded = false;  // data/lua/ui/theme.lua (Godot item 11)
    static bool addons_loaded = false;        // data/addons/*/ (Phase 4)

    // Phase 4 — defined below init() (the loader section, before
    // run_global); forward-declared so init() can call them.
    static int l_savevariables(lua_State *L);
    static void load_addons();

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
            // Dec 11: CubeScript string vars declared in cfg are
            // aliases (rpgsoc_*), not SVARs; read them as strings.
            case ID_ALIAS: lua_pushstring(L, id->getstr()); break;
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
            case ID_ALIAS: alias(name, luaL_checkstring(L, 2)); break;
            default: lua_pushboolean(L, 0); return 1;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    // ------------------------------------------------------------------
    // Godot item 25 (Dec 11): signal bus. Panels/addons Connect to a
    // named event instead of polling in OnUpdate. Slice scope: the
    // bus + panel_opened/panel_closed producers (social/journal/
    // inventory). Existing polling panels are untouched; migrating
    // them onto events is follow-up, one panel at a time.
    //   local h = C_Events.Connect("panel_opened", function(name) end)
    //   C_Events.Disconnect(h); C_Events.Emit("x", arg); C_Events.Count("x")
    // ------------------------------------------------------------------
    struct EventSub { char event[64]; int ref; int handle; };
    static vector<EventSub> event_subs;
    static int event_next_handle = 1;

    static int l_events_connect(lua_State *L)
    {
        const char *event = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        lua_pushvalue(L, 2);
        EventSub &sub = event_subs.add();
        copystring(sub.event, event, sizeof(sub.event));
        sub.ref = luaL_ref(L, LUA_REGISTRYINDEX);
        sub.handle = event_next_handle++;
        lua_pushinteger(L, sub.handle);
        return 1;
    }
    static int l_events_disconnect(lua_State *L)
    {
        int handle = (int)luaL_checkinteger(L, 1);
        loopv(event_subs) if(event_subs[i].handle == handle)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, event_subs[i].ref);
            event_subs.remove(i);
            lua_pushboolean(L, 1);
            return 1;
        }
        lua_pushboolean(L, 0);
        return 1;
    }
    static void emit_event(lua_State *L, const char *event, const char *arg)
    {
        // Snapshot refs first: a handler may Connect/Disconnect.
        int refs[64]; int n = 0;
        loopv(event_subs)
            if(!strcmp(event_subs[i].event, event) && n < 64) refs[n++] = event_subs[i].ref;
        loopi(n)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, refs[i]);
            if(arg) lua_pushstring(L, arg); else lua_pushnil(L);
            if(pcall_budgeted(L, 1, 0) != 0)
            {
                conoutf(CON_ERROR, "lua_ui: event %s handler error: %s", event, lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        }
    }
    static int l_events_emit(lua_State *L)
    {
        const char *event = luaL_checkstring(L, 1);
        const char *arg = lua_isnoneornil(L, 2) ? NULL : luaL_checkstring(L, 2);
        // Copy: handler calls may move the Lua string.
        string ev, av; copystring(ev, event); copystring(av, arg ? arg : "");
        emit_event(L, ev, arg ? av : NULL);
        return 0;
    }
    static int l_events_count(lua_State *L)
    {
        const char *event = luaL_checkstring(L, 1);
        int n = 0;
        loopv(event_subs) if(!strcmp(event_subs[i].event, event)) n++;
        lua_pushinteger(L, n);
        return 1;
    }
    static const luaL_Reg events_funcs[] =
    {
        { "Connect", l_events_connect },
        { "Disconnect", l_events_disconnect },
        { "Emit", l_events_emit },
        { "Count", l_events_count },
        { NULL, NULL }
    };
    // C++ producer entry (panel open/close). No-op before init.
    static void emit_panel_event(const char *event, const char *panel)
    {
        if(L) emit_event(L, event, panel);
    }

    // Dec 29 defect lane: close the open retained panel, if any, and
    // report whether one was open. cleargui() (menus.cpp) calls this
    // so the Lua journal/craft (and every other retained panel)
    // close on cleargui/Esc like a CubeScript window instead of
    // staying up while the pause menu opens behind them. The
    // panel_closed producer set stays social/journal/inventory
    // (the Dec 11 slice above); other panels close silently, as
    // their X buttons always have. The name is copied before the
    // close so the event arg never aliases freed state, and the
    // event fires after the close so a handler that opens another
    // panel is not undone by this call.
    bool close_open_frame_panel()
    {
        if(!ui_frame::panel_open()) return false;
        char name[64];
        copystring(name, ui_frame::open_panel_name(), sizeof(name));
        ui_frame::close_panel();
        if(!strcmp(name, "LuaSocialPanel") || !strcmp(name, "LuaJournalPanel")
            || !strcmp(name, "LuaInventoryPanel"))
            emit_panel_event("panel_closed", name);
        return true;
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
        else if(!strcmp(s, "Image")) out = ui_frame::FRAME_IMAGE;
        else if(!strcmp(s, "EditBox")) out = ui_frame::FRAME_EDITBOX;
        else return false;
        return true;
    }

    // Reverse of parse_anchor, for the GetPoint binding (Phase 4).
    static const char *anchor_name(ui_frame::UIAnchorPoint p)
    {
        switch(p)
        {
            case ui_frame::ANCHOR_TOPLEFT: return "TOPLEFT";
            case ui_frame::ANCHOR_TOPRIGHT: return "TOPRIGHT";
            case ui_frame::ANCHOR_BOTTOMLEFT: return "BOTTOMLEFT";
            case ui_frame::ANCHOR_BOTTOMRIGHT: return "BOTTOMRIGHT";
            case ui_frame::ANCHOR_TOP: return "TOP";
            case ui_frame::ANCHOR_BOTTOM: return "BOTTOM";
            case ui_frame::ANCHOR_LEFT: return "LEFT";
            case ui_frame::ANCHOR_RIGHT: return "RIGHT";
            case ui_frame::ANCHOR_CENTER: default: return "CENTER";
        }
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
        // Same close path as cleargui/toggle, so an X-button close
        // emits panel_closed for the producer panels too.
        close_open_frame_panel();
        lua_pushboolean(L, 1);
        return 1;
    }

    static int l_frame_setsize(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        f->setSize((float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3));
        return 0;
    }

    // Phase 4 fix (Dec 5) — text fit, the guitextfit equivalent:
    // SetFitWidth(FONTW) caps how wide a TEXT/TITLE frame's text may
    // draw; longer text scales down to the bound instead of clipping.
    static int l_frame_setfitwidth(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        f->setFitWidth((float)luaL_checknumber(L, 2));
        return 0;
    }

    // Dec 11 social migration: per-frame text scale + button min width.
    static int l_frame_settextscale(lua_State *L)
    {
        check_frame(L, 1)->setTextScale((float)luaL_checknumber(L, 2));
        return 0;
    }

    static int l_frame_setminwidth(lua_State *L)
    {
        check_frame(L, 1)->setMinWidth((float)luaL_checknumber(L, 2));
        return 0;
    }
    static int l_frame_setsubtext(lua_State *L)
    {
        check_frame(L, 1)->setSubText(luaL_checkstring(L, 2),
            (int)luaL_optinteger(L, 3, 0xAAAAAA));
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
        int which = -1; // 0 OnClick, 1 OnValueChanged, 2 OnHover, 3 OnDrag, 4 OnScroll, 5 OnUpdate
        if(!strcmp(ev, "OnClick")) { old = f->getOnClickRef(); which = 0; }
        else if(!strcmp(ev, "OnValueChanged")) { old = f->getOnChangeRef(); which = 1; }
        else if(!strcmp(ev, "OnHover")) { old = f->getOnHoverRef(); which = 2; }
        else if(!strcmp(ev, "OnDrag")) { old = f->getOnDragRef(); which = 3; }
        else if(!strcmp(ev, "OnScroll")) { old = f->getOnScrollRef(); which = 4; }
        else if(!strcmp(ev, "OnUpdate")) { old = f->getOnUpdateRef(); which = 5; }
        else return luaL_argerror(L, 2, "unknown event (want OnClick, OnValueChanged, OnHover, OnDrag, OnScroll or OnUpdate)");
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
            case 5: f->setOnUpdateRef(ref); break;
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

    // Phase 4 — first anchor (point, relative frame name, relative
    // point, x, y offsets). The SavedVariables position save reads the
    // anchor offsets back exactly, instead of a one-frame-stale solved
    // rect. relativeTo is the frame's parent when the anchor is
    // parent-relative (nil relativeTo in SetPoint), reported by name.
    static int l_frame_getpoint(lua_State *L)
    {
        ui_frame::UIFrame *f = check_frame(L, 1);
        ui_frame::UIAnchorPoint point, relPoint;
        ui_frame::UIFrame *rel = NULL;
        float x = 0, y = 0;
        if(!f->getFirstAnchor(point, rel, relPoint, x, y)) { lua_pushnil(L); return 1; }
        lua_pushstring(L, anchor_name(point));
        lua_pushstring(L, rel ? rel->getName() : "");
        lua_pushstring(L, anchor_name(relPoint));
        lua_pushnumber(L, x);
        lua_pushnumber(L, y);
        return 5;
    }

    // Phase 4 — texture path for FRAME_IMAGE frames.
    static int l_frame_settexture(lua_State *L)
    {
        check_frame(L, 1)->setTexture(luaL_checkstring(L, 2));
        return 0;
    }

    // Dec 11 inventory migration: Shift+drag action on Image frames.
    static int l_frame_setdragaction(lua_State *L)
    {
        check_frame(L, 1)->setDragAction(luaL_checkstring(L, 2));
        return 0;
    }

    // Dec 11 character migration: layered slot-frame texture.
    static int l_frame_setbackgroundtexture(lua_State *L)
    {
        check_frame(L, 1)->setBackgroundTexture(luaL_checkstring(L, 2));
        return 0;
    }

    static int l_frame_getopencount(lua_State *L)
    {
        lua_pushinteger(L, check_frame(L, 1)->getStateInt("openCount", 0));
        return 1;
    }

    static const luaL_Reg frame_methods[] =
    {
        { "SetSize", l_frame_setsize },
        { "SetFitWidth", l_frame_setfitwidth },
        { "SetTextScale", l_frame_settextscale },
        { "SetMinWidth", l_frame_setminwidth },
        { "SetSubText", l_frame_setsubtext },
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
        { "GetPoint", l_frame_getpoint },
        { "SetTexture", l_frame_settexture },
        { "SetDragAction", l_frame_setdragaction },
        { "SetBackgroundTexture", l_frame_setbackgroundtexture },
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
        // rpginvid returns the item id STRING ("" = empty slot);
        // the Phase 2 wrapper read it as an int, which always gave 0.
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvid %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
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

    // Dec 11 inventory migration: cell art, stat line, currency and
    // the engine drag state, same thin-wrapper pattern. Actions
    // (rpgequip/rpguse/rpgdrop/rpgsell/rpginvmove via guidefer) go
    // through C_Engine.Execute with the exact CubeScript strings.
    static int l_inv_cell(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgcell %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_inv_stat(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpginvstat %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_inv_money(lua_State *L) { return l_exec_str(L, "rpgmoney"); }
    static int l_inv_embers(lua_State *L) { return l_exec_int(L, "rpgembers"); }
    static int l_inv_dragstate(lua_State *L) { return l_exec_int(L, "guidragstate"); }
    static int l_inv_dragpress(lua_State *L) { return l_exec_str(L, "guidragpress"); }
    static int l_inv_draghover(lua_State *L) { return l_exec_str(L, "guidraghover"); }
    static int l_inv_dragfrom(lua_State *L) { return l_exec_str(L, "guidragfrom"); }
    static int l_inv_dragto(lua_State *L) { return l_exec_str(L, "guidragto"); }

    static const luaL_Reg inventory_funcs[] =
    {
        { "GetCount", l_inv_count },
        { "GetId", l_inv_id },
        { "GetName", l_inv_name },
        { "GetIcon", l_inv_icon },
        { "GetNum", l_inv_num },
        { "GetType", l_inv_type },
        { "GetCell", l_inv_cell },
        { "GetStat", l_inv_stat },
        { "GetMoney", l_inv_money },
        { "GetEmbers", l_inv_embers },
        { "GetDragState", l_inv_dragstate },
        { "GetDragPress", l_inv_dragpress },
        { "GetDragHover", l_inv_draghover },
        { "GetDragFrom", l_inv_dragfrom },
        { "GetDragTo", l_inv_dragto },
        { NULL, NULL }
    };

    // Phase 4 — C_Spells: thin wrappers over the existing client
    // ICOMMANDs, same l_exec_int/l_exec_str pattern as C_Player /
    // C_Inventory — NO new data accessors. GetSpellId maps a class-list
    // slot (0..5) to an ability id, -1 when the slot is empty; the rest
    // take an ability id. Actions (rpghotbarassign / rpghotbarunassign)
    // are deliberately NOT wrapped here — they go through
    // C_Engine.Execute from frame callbacks, which run inside the
    // ScopedHardwareEvent that process_frame_events() provides (the
    // Phase 2 Reset pattern); both ICOMMANDs are hardware-gated.
    static int l_spells_id(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgspellid %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static int l_spells_name(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabname %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_spells_desc(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabdesc %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_spells_dmg(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabdmg %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static int l_spells_mana(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabmana %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static int l_spells_cd(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabcdstr %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_spells_icon(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgabicon %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static int l_spells_hotbarslot(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpghotbarslot %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }

    static const luaL_Reg spells_funcs[] =
    {
        { "GetSpellId", l_spells_id },
        { "GetName", l_spells_name },
        { "GetDesc", l_spells_desc },
        { "GetDamage", l_spells_dmg },
        { "GetMana", l_spells_mana },
        { "GetCooldown", l_spells_cd },
        { "GetIcon", l_spells_icon },
        { "GetHotbarSlot", l_spells_hotbarslot },
        { NULL, NULL }
    };

    // Dec 11: C_Social, thin wrappers over the rpgsocial_* client
    // ICOMMANDs, same pattern as C_Spells. No new data accessors, no
    // protocol change. The social cache stays in rpg.cpp; Lua reads it
    // through these and acts through C_Engine.Execute with the exact
    // command strings the CubeScript window used (rpgsocialcmd /
    // rpgsocialreq / rpgsocial_settab / rpgchat).
    static int l_social_tab(lua_State *L) { return l_exec_int(L, "rpgsocial_tab"); }
    static int l_social_inclan(lua_State *L) { return l_exec_int(L, "rpgsocial_inclan"); }
    static int l_social_mode(lua_State *L) { return l_exec_int(L, "rpgsocial_mode"); }
    static int l_social_showoff(lua_State *L) { return l_exec_int(L, "rpgsocial_showoff"); }
    static int l_social_sel(lua_State *L) { return l_exec_int(L, "rpgsocial_sel"); }
    static int l_social_ignorerows(lua_State *L) { return l_exec_int(L, "rpgsocial_ignorerows"); }
    static int l_social_rows(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_rows %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }
    static int l_social_can(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_can %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }
    static int l_social_row(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_row %d %d", (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
        return l_exec_str(L, buf);
    }
    static int l_social_cell(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_cell %d %d %d", (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2), (int)luaL_checkinteger(L, 3));
        return l_exec_str(L, buf);
    }
    static int l_social_rowheader(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_rowheader %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_social_claninfo(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_claninfo %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_social_claninfoint(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_claninfo %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }
    static int l_social_selinfo(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_selinfo %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_social_selinfoint(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_selinfo %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }
    static int l_social_ignorecell(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_ignorecell %d %d", (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
        return l_exec_str(L, buf);
    }
    static int l_social_rankrows(lua_State *L) { return l_exec_int(L, "rpgsocial_rankrows"); }
    static int l_social_ranksel(lua_State *L) { return l_exec_int(L, "rpgsocial_ranksel"); }
    static int l_social_rankprivs(lua_State *L) { return l_exec_int(L, "rpgsocial_rankprivs_sel"); }
    static int l_social_logrows(lua_State *L) { return l_exec_int(L, "rpgsocial_logrows"); }
    static int l_social_clanresult(lua_State *L) { return l_exec_str(L, "rpgsocial_clanresult"); }
    static int l_social_clanresultok(lua_State *L) { return l_exec_int(L, "rpgsocial_clanresultok"); }
    static int l_social_rankcell(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_rankcell %d %d", (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
        return l_exec_str(L, buf);
    }
    static int l_social_logline(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgsocial_logline %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static const luaL_Reg social_funcs[] =
    {
        { "GetTab", l_social_tab },
        { "InClan", l_social_inclan },
        { "GetMode", l_social_mode },
        { "GetShowOff", l_social_showoff },
        { "GetSel", l_social_sel },
        { "GetRows", l_social_rows },
        { "GetRow", l_social_row },
        { "GetCell", l_social_cell },
        { "GetRowHeader", l_social_rowheader },
        { "GetClanInfo", l_social_claninfo },
        { "GetClanInfoInt", l_social_claninfoint },
        { "GetSelInfo", l_social_selinfo },
        { "GetSelInfoInt", l_social_selinfoint },
        { "Can", l_social_can },
        { "GetIgnoreRows", l_social_ignorerows },
        { "GetIgnoreCell", l_social_ignorecell },
        { "GetRankRows", l_social_rankrows },
        { "GetRankSel", l_social_ranksel },
        { "GetRankCell", l_social_rankcell },
        { "GetRankPrivsSel", l_social_rankprivs },
        { "GetLogRows", l_social_logrows },
        { "GetLogLine", l_social_logline },
        { "GetClanResult", l_social_clanresult },
        { "GetClanResultOk", l_social_clanresultok },
        { NULL, NULL }
    };

    // Dec 11: C_Quests, thin wrappers over the rpg_journal_* client
    // ICOMMANDs (structured rows recorded by rpg_buildjournal).
    // Same pattern as C_Social: no new data accessors beyond the
    // row view, no protocol change. Actions execute the exact
    // command strings the CubeScript journal used (rpgjournalreq /
    // rpgquestabandon).
    static int l_quests_rows(lua_State *L) { return l_exec_int(L, "rpg_journal_rows"); }
    static int l_quests_rowint(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpg_journal_row_int %d %d",
            (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
        return l_exec_int(L, buf);
    }
    static int l_quests_rowstr(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpg_journal_row_str %d %d",
            (int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
        return l_exec_str(L, buf);
    }
    static const luaL_Reg quests_funcs[] =
    {
        { "GetRows", l_quests_rows },
        { "GetRowInt", l_quests_rowint },
        { "GetRowStr", l_quests_rowstr },
        { NULL, NULL }
    };

    // Dec 11: C_Character, thin wrappers over the character-sheet
    // client ICOMMANDs (getname/rpgxp/rpgeq*/rpgattr*/rpggearline/
    // playermodeldir). Same pattern as C_Social/C_Quests: no new
    // data accessors, no protocol change. Actions execute the exact
    // command strings the CubeScript sheet used (rpgcharreq /
    // rpgunequip / rpg_togglespells).
    static int l_char_name(lua_State *L) { return l_exec_str(L, "getname"); }
    static int l_char_xp(lua_State *L) { return l_exec_int(L, "rpgxp"); }
    static int l_char_modeldir(lua_State *L) { return l_exec_str(L, "playermodeldir"); }
    static int l_char_gearline(lua_State *L) { return l_exec_str(L, "rpggearline"); }
    static int l_char_eqname(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgeqname %s", luaL_checkstring(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_char_eqcell(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgeqcell %s", luaL_checkstring(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_char_eqstat(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgeqstat %s", luaL_checkstring(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_char_eqvalue(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgeqvalue %s", luaL_checkstring(L, 1));
        return l_exec_int(L, buf);
    }
    static int l_char_attrname(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgattrname %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_char_attr(lua_State *L)
    {
        char buf[64]; snprintf(buf, sizeof(buf), "rpgattr %d", (int)luaL_checkinteger(L, 1));
        return l_exec_int(L, buf);
    }
    static const luaL_Reg character_funcs[] =
    {
        { "GetName", l_char_name },
        { "GetXP", l_char_xp },
        { "GetModelDir", l_char_modeldir },
        { "GetGearLine", l_char_gearline },
        { "GetEqName", l_char_eqname },
        { "GetEqCell", l_char_eqcell },
        { "GetEqStat", l_char_eqstat },
        { "GetEqValue", l_char_eqvalue },
        { "GetAttrName", l_char_attrname },
        { "GetAttr", l_char_attr },
        { NULL, NULL }
    };


    // Dec 11 crafting migration: C_Craft, thin wrappers over the
    // rpgcraftslotname/rpgcraftsloticon/rpg_craft_result*/
    // rpg_recipe_* ICOMMANDs. Actions (rpgcraftadd/rpgcraftclear/
    // rpgcraftsend/rpgcraftrecipe) go through C_Engine.Execute with
    // the exact CubeScript strings.
    static int l_craft_slotname(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgcraftslotname %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_craft_sloticon(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpgcraftsloticon %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }
    static int l_craft_result(lua_State *L) { return l_exec_str(L, "rpg_craft_result"); }
    static int l_craft_resultok(lua_State *L) { return l_exec_int(L, "rpg_craft_result_ok"); }
    static int l_craft_resulthas(lua_State *L) { return l_exec_int(L, "rpg_craft_result_has"); }
    static int l_craft_recipelines(lua_State *L) { return l_exec_int(L, "rpg_recipe_lines"); }
    static int l_craft_recipeline(lua_State *L)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "rpg_recipe_line %d", (int)luaL_checkinteger(L, 1));
        return l_exec_str(L, buf);
    }

    static const luaL_Reg craft_funcs[] =
    {
        { "GetSlotName", l_craft_slotname },
        { "GetSlotIcon", l_craft_sloticon },
        { "GetResult", l_craft_result },
        { "GetResultOk", l_craft_resultok },
        { "GetResultHas", l_craft_resulthas },
        { "GetRecipeLines", l_craft_recipelines },
        { "GetRecipeLine", l_craft_recipeline },
        { NULL, NULL }
    };

    // Dec 11: UITextWidth(text, scale), measured text width in FONTW
    // units at the given text scale, from the real font. Layout code
    // centers button rows from measured widths instead of guessing
    // string lengths: the padding-overflow class this migration ends.
    static int l_uitextwidth(lua_State *L)
    {
        const char *t = luaL_checkstring(L, 1);
        float scale = (float)luaL_optnumber(L, 2, 1.0);
        lua_pushnumber(L, double(text_width(t)) / double(FONTW) * scale);
        return 1;
    }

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
        // Phase 4 tables.
        lua_newtable(L);
        luaL_register(L, NULL, spells_funcs);
        lua_setglobal(L, "C_Spells");
        // Dec 11 social migration table + measured-text global.
        lua_newtable(L);
        luaL_register(L, NULL, social_funcs);
        lua_setglobal(L, "C_Social");
        lua_newtable(L);
        luaL_register(L, NULL, quests_funcs);
        lua_setglobal(L, "C_Quests");
        lua_newtable(L);
        luaL_register(L, NULL, character_funcs);
        lua_setglobal(L, "C_Character");
        lua_newtable(L);
        luaL_register(L, NULL, craft_funcs);
        lua_setglobal(L, "C_Craft");
        lua_newtable(L);
        luaL_register(L, NULL, events_funcs);
        lua_setglobal(L, "C_Events");
        lua_pushcfunction(L, l_uitextwidth); lua_setglobal(L, "UITextWidth");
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
        // Phase 4: the add-on save function, then the add-on loader
        // (it needs every global above — CreateFrame, C_Spells, ... —
        // registered first, and it runs under the same sandbox).
        lua_pushcfunction(L, l_savevariables); lua_setglobal(L, "SaveVariables");
        load_addons();
        if(lua_uidebug) conoutf("lua_ui: LuaJIT state created");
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

    // ------------------------------------------------------------------
    // Phase 4 — add-on loader (data/addons/, .toc manifests,
    // SavedVariables).
    //
    // .toc format (WoW-style, this loader's design — a file named
    // <AddOn>/<AddOn>.toc inside data/addons/<AddOn>/):
    //   ## Title: Sample HUD            (display name, optional)
    //   ## Version: 1.0                 (optional)
    //   ## SavedVariables: SampleHudDB  (one global table, optional)
    //   main.lua                         (one Lua file per line, relative
    //                                     to the add-on's folder)
    // Lines starting with '#' other than the '## Key: Value' metadata
    // are comments; blank lines are ignored.
    //
    // The loader scans data/addons/*/ for a .toc file at Lua init (see
    // init(), after the API tables are registered), loads each add-on's
    // SavedVariables file first, then its listed Lua files — all under
    // the SAME Lua state and the SAME sandbox (JIT-off, instruction
    // budget, stripped os/io/debug/ffi/loadfile/dofile/loadstring).
    // Add-ons get no second state and no weaker sandbox; the sandbox
    // test (data/lua/ui/sandbox_test.lua) also runs against an add-on
    // script in the gate to prove it.
    //
    // SavedVariables: a per-add-on table persisted to disk in the home
    // dir at config/addons/<AddOnName>.lua (the same place config.cfg
    // lives, .shattered-shield/config/). The loader reads it before the
    // add-on's files run, so the add-on reads its saved state at load
    // (the file is a plain Lua chunk assigning the declared global).
    // Saving is EXPLICIT, not automatic: an add-on calls the
    // SaveVariables(name) Lua function when its state changes (the
    // sample add-on saves on drag-drop). There is no auto-save on
    // frame close or quit — one trigger, documented here, so a save is
    // never a surprise write.
    // ------------------------------------------------------------------
    struct AddOnInfo
    {
        std::string name, title, version, savedVar;
        std::vector<std::string> files;
    };
    static std::vector<AddOnInfo> s_addons;

    static const AddOnInfo *find_addon(const char *name)
    {
        for(size_t i = 0; i < s_addons.size(); i++)
            if(s_addons[i].name == name) return &s_addons[i];
        return NULL;
    }

    // Like load_script, but silent when the file does not exist (a
    // missing SavedVariables file just means a fresh add-on, not an
    // error). Still budgeted and still sandboxed.
    static bool load_script_quiet(const char *file)
    {
        size_t len = 0;
        char *buf = loadfile(path(file, false), &len);
        if(!buf) return false;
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

    // Serialize one Lua value (at stack index idx) into a SavedVariables
    // file. Tables recurse (depth-capped); functions, userdata and
    // threads are skipped, not written. Strings are escaped.
    static void save_write_value(stream *f, int idx, int depth)
    {
        int t = lua_type(L, idx);
        switch(t)
        {
            case LUA_TNIL: f->printf("nil"); break;
            case LUA_TBOOLEAN: f->printf(lua_toboolean(L, idx) ? "true" : "false"); break;
            case LUA_TNUMBER: f->printf("%.17g", lua_tonumber(L, idx)); break;
            case LUA_TSTRING:
            {
                const char *s = lua_tostring(L, idx);
                f->printf("\"");
                for(const char *c = s; *c; c++)
                {
                    if(*c == '"' || *c == '\\') f->printf("\\%c", *c);
                    else if(*c == '\n') f->printf("\\n");
                    else if(*c == '\r') f->printf("\\r");
                    else if(*c == '\t') f->printf("\\t");
                    else f->putchar(*c);
                }
                f->printf("\"");
                break;
            }
            case LUA_TTABLE:
            {
                if(depth >= 4) { f->printf("{}"); break; }
                f->printf("{");
                lua_pushnil(L); // first key
                bool first = true;
                while(lua_next(L, idx < 0 ? idx - 1 : idx) != 0)
                {
                    // key at -2, value at -1. Only string/number keys
                    // and serializable values are written.
                    int kt = lua_type(L, -2), vt = lua_type(L, -1);
                    if((kt == LUA_TSTRING || kt == LUA_TNUMBER) &&
                       (vt == LUA_TSTRING || vt == LUA_TNUMBER || vt == LUA_TBOOLEAN || vt == LUA_TTABLE || vt == LUA_TNIL))
                    {
                        if(!first) f->printf(", ");
                        first = false;
                        f->printf("[");
                        save_write_value(f, -2, depth + 1);
                        f->printf("] = ");
                        save_write_value(f, -1, depth + 1);
                    }
                    lua_pop(L, 1); // value; key stays for next()
                }
                f->printf("}");
                break;
            }
            default: f->printf("nil"); break;
        }
    }

    // SaveVariables(name): write the add-on's declared SavedVariables
    // global to config/addons/<name>.lua in the home dir. Returns true
    // when a table was written. No-op (false) when the add-on is
    // unknown, declares no SavedVariables global, or the global is not
    // a table yet.
    static int l_savevariables(lua_State *L)
    {
        const char *name = luaL_checkstring(L, 1);
        const AddOnInfo *info = find_addon(name);
        if(!info || info->savedVar.empty()) { lua_pushboolean(L, 0); return 1; }
        lua_getglobal(L, info->savedVar.c_str());
        if(!lua_istable(L, -1)) { lua_pop(L, 1); lua_pushboolean(L, 0); return 1; }
        char rel[256];
        snprintf(rel, sizeof(rel), "config/addons/%s.lua", name);
        // Pass the RELATIVE path straight to openutf8file: openrawfile
        // calls findfile() again, so resolving it here first would
        // prepend the home dir a second time (findfile always prepends
        // homedir, even for an absolute path — and its result is a
        // static buffer, so passing it back in aliases the format).
        // The first save wrote to a doubled home path and the real
        // config/addons/<name>.lua was never created (caught by the
        // Phase 4 gate: the drag fired but no file appeared).
        stream *f = openutf8file(rel, "w");
        if(!f) { lua_pop(L, 1); lua_pushboolean(L, 0); return 1; }
        f->printf("-- SavedVariables for %s (written by the Lua UI add-on loader; do not edit by hand)\n", name);
        f->printf("%s = ", info->savedVar.c_str());
        save_write_value(f, -1, 0);
        f->printf("\n");
        delete f;
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
        return 1;
    }

    static void load_addons()
    {
        if(addons_loaded) return;
        addons_loaded = true;
        vector<char *> entries;
        listfiles("data/addons", NULL, entries);
        loopv(entries)
        {
            const char *dir = entries[i];
            if(!dir || !dir[0] || !strcmp(dir, ".") || !strcmp(dir, "..")) continue;
            // The .toc is named after its folder: data/addons/<D>/<D>.toc.
            char tocpath[512];
            snprintf(tocpath, sizeof(tocpath), "data/addons/%s/%s.toc", dir, dir);
            size_t len = 0;
            char *buf = loadfile(path(tocpath, false), &len);
            if(!buf) continue; // not an add-on folder (a stray file, or no .toc)
            AddOnInfo info;
            info.name = dir;
            // Parse: '## Key: Value' metadata, then one Lua file per
            // line. Manual line split (strtok_r is POSIX-only; the
            // Windows build has no such symbol).
            for(char *p = buf; p && *p; )
            {
                char *line = p;
                char *nl = strchr(p, '\n');
                if(nl) { *nl = '\0'; p = nl + 1; }
                else p = NULL;
                while(*line == ' ' || *line == '\t' || *line == '\r') line++;
                char *end = line + strlen(line);
                while(end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = '\0';
                if(!line[0] || line[0] == '#')
                {
                    if(line[0] == '#' && line[1] == '#')
                    {
                        char *kv = line + 2;
                        while(*kv == ' ') kv++;
                        char *colon = strchr(kv, ':');
                        if(!colon) continue;
                        *colon = '\0';
                        char *val = colon + 1;
                        while(*val == ' ') val++;
                        if(!strcmp(kv, "Title")) info.title = val;
                        else if(!strcmp(kv, "Version")) info.version = val;
                        else if(!strcmp(kv, "SavedVariables")) info.savedVar = val;
                    }
                    continue;
                }
                info.files.push_back(line);
            }
            delete[] buf;
            if(info.files.empty())
            {
                conoutf(CON_WARN, "lua_ui: add-on '%s' has a .toc but no Lua files", dir);
                continue;
            }
            if(info.title.empty()) { if(lua_uidebug) conoutf("lua_ui: loading add-on '%s'", dir); }
            else if(lua_uidebug) conoutf("lua_ui: loading add-on '%s' ('%s' version '%s')", dir, info.title.c_str(), info.version.c_str());
            // SavedVariables first, so the add-on reads its saved state
            // at load; a missing file is a fresh add-on (silent).
            if(!info.savedVar.empty())
            {
                char svpath[512];
                snprintf(svpath, sizeof(svpath), "config/addons/%s.lua", dir);
                load_script_quiet(svpath);
            }
            s_addons.push_back(info);
            const AddOnInfo &added = s_addons.back();
            for(size_t fi = 0; fi < added.files.size(); fi++)
            {
                char fpath[512];
                snprintf(fpath, sizeof(fpath), "data/addons/%s/%s", dir, added.files[fi].c_str());
                if(!load_script(fpath))
                    conoutf(CON_ERROR, "lua_ui: add-on '%s' failed to load '%s'", dir, added.files[fi].c_str());
            }
        }
        loopv(entries) delete[] entries[i];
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
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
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
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/input_test.lua", input_test_script_loaded)) return false;
        if(!run_global("open_frame_input_test"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_input_test not defined in input_test.lua");
            return false;
        }
        return true;
    }

    // Phase 4 — the retained Spells panel (data/lua/ui/spells_frame.lua).
    // Opened from the character sheet's Spells button via
    // rpg_togglespells (data/menus/rpg.cfg); the CubeScript rpgspells
    // definition stays intact — the retained panel replaces the entry
    // point, not the definition.
    bool open_frame_spells()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/spells_frame.lua", spells_script_loaded)) return false;
        if(!run_global("open_frame_spells"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_spells not defined in spells_frame.lua");
            return false;
        }
        return true;
    }

    // Phase 4 — list the loaded add-ons (name, title, version, files).
    // Dec 11: the retained Social panel (data/lua/ui/social_frame.lua).
    // Toggle: the O key / HUD icon / clan sub-window returns all call
    // lua_ui_frame_social; calling it while the social panel is the open
    // panel closes it. The CubeScript newgui rpgsocial definition stays
    // intact; the retained panel replaces the entry point, not the
    // definition (Spells precedent). Data requests ride the Lua open
    // (rpgsocialreq, the same kinds rpgsocial requested).
    bool open_frame_social()
    {
        ScopedHardwareEvent hwe;
        if(ui_frame::panel_open() && !strcmp(ui_frame::open_panel_name(), "LuaSocialPanel"))
        {
            close_open_frame_panel();
            return true;
        }
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/social_frame.lua", social_script_loaded)) return false;
        if(!run_global("open_frame_social"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_social not defined in social_frame.lua");
            return false;
        }
        emit_panel_event("panel_opened", "LuaSocialPanel");
        return true;
    }

    // Dec 11: the retained Quest Log panel
    // (data/lua/ui/journal_frame.lua). Toggle like social: the J key
    // calls lua_ui_frame_journal; calling it while the journal is
    // the open panel closes it. The CubeScript newgui rpgjournal /
    // rpgabandonconfirm definitions stay intact.
    bool open_frame_journal()
    {
        ScopedHardwareEvent hwe;
        if(ui_frame::panel_open() && !strcmp(ui_frame::open_panel_name(), "LuaJournalPanel"))
        {
            close_open_frame_panel();
            return true;
        }
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/journal_frame.lua", journal_script_loaded)) return false;
        if(!run_global("open_frame_journal"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_journal not defined in journal_frame.lua");
            return false;
        }
        emit_panel_event("panel_opened", "LuaJournalPanel");
        return true;
    }

    // Dec 11: the retained Inventory panel
    // (data/lua/ui/inventory_frame.lua). Toggle like social/journal:
    // the I key calls lua_ui_frame_inventory; calling it while the
    // inventory is the open panel closes it. The CubeScript
    // newgui rpginv definition stays intact. The sync request rides
    // the Lua open (rpginvreq, the N_RPG_INVL half of rpginventory).
    bool open_frame_inventory()
    {
        ScopedHardwareEvent hwe;
        if(ui_frame::panel_open() && !strcmp(ui_frame::open_panel_name(), "LuaInventoryPanel"))
        {
            close_open_frame_panel();
            return true;
        }
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/inventory_frame.lua", inventory_script_loaded)) return false;
        if(!run_global("open_frame_inventory"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_inventory not defined in inventory_frame.lua");
            return false;
        }
        emit_panel_event("panel_opened", "LuaInventoryPanel");
        return true;
    }

    // Dec 11: the retained Character sheet panel
    // (data/lua/ui/character_frame.lua). Toggle like social/journal/
    // inventory: the C key calls lua_ui_frame_character; calling it
    // while the sheet is the open panel closes it. The CubeScript
    // newgui rpgchar definition stays intact. The sync request rides
    // the Lua open (rpgcharreq, the N_RPG_INVL half of rpgcharacter).
    bool open_frame_character()
    {
        ScopedHardwareEvent hwe;
        if(ui_frame::panel_open() && !strcmp(ui_frame::open_panel_name(), "LuaCharacterPanel"))
        {
            ui_frame::close_panel();
            return true;
        }
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/character_frame.lua", character_script_loaded)) return false;
        if(!run_global("open_frame_character"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_character not defined in character_frame.lua");
            return false;
        }
        return true;
    }

    // Dec 11: the retained vendor shop panel
    // (data/lua/ui/shop_frame.lua). No toggle: talking to a vendor
    // always opens/refreshes their shop. The CubeScript rpgvendor /
    // rpgvendor_pvp definitions stay intact; rpg_atvendor is set by
    // the rpgvendoropen aliases before this runs, as before.
    bool open_frame_shop(bool pvp)
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/shop_frame.lua", shop_script_loaded)) return false;
        if(!run_global(pvp ? "open_frame_shop_pvp" : "open_frame_shop"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_shop not defined in shop_frame.lua");
            return false;
        }
        return true;
    }

    // Dec 11: the retained Clan Control / Clan Information panels
    // (data/lua/ui/clan_frame.lua), opened from the Lua Social Clan
    // tab. No toggle: the tab always opens them; X/Back returns to
    // Social. The CubeScript rpgclancontrol / rpgclaninfo
    // definitions stay intact. Data requests (rpgsocialreq 4 / 3)
    // ride the Social buttons, as they did before showgui.
    bool open_frame_clancontrol()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/clan_frame.lua", clan_script_loaded)) return false;
        if(!run_global("open_frame_clancontrol"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_clancontrol not defined in clan_frame.lua");
            return false;
        }
        return true;
    }

    bool open_frame_claninfo()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/clan_frame.lua", clan_script_loaded)) return false;
        if(!run_global("open_frame_claninfo"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_claninfo not defined in clan_frame.lua");
            return false;
        }
        return true;
    }


    // Dec 11: open the retained Crafting panel
    // (data/lua/ui/craft_frame.lua). No toggle (shop precedent):
    // rpgcraft/rpgcraftopen sync then call this, and the craft
    // send/refuse re-show lands here so the window stays open.
    // The CubeScript rpgcraft definition stays intact.
    bool open_frame_craft()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/craft_frame.lua", craft_script_loaded)) return false;
        if(!run_global("open_frame_craft"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_craft not defined in craft_frame.lua");
            return false;
        }
        return true;
    }

    // Dec 13: open the Getting Started tutorial panel
    // (data/lua/ui/tutorial_frame.lua), photo pages for a new
    // character's first load. No toggle: the spawn trigger and the
    // console command both always open at page 1.
    bool open_frame_tutorial()
    {
        ScopedHardwareEvent hwe;
        if(!init()) { conoutf(CON_ERROR, "lua_ui: could not create Lua state"); return false; }
        if(!ensure_script("data/lua/ui/theme.lua", theme_script_loaded)) return false;
        if(!ensure_script("data/lua/ui/tutorial_frame.lua", tutorial_script_loaded)) return false;
        if(!run_global("open_frame_tutorial"))
        {
            conoutf(CON_ERROR, "lua_ui: open_frame_tutorial not defined in tutorial_frame.lua");
            return false;
        }
        emit_panel_event("panel_opened", "LuaTutorialPanel");
        return true;
    }

    void list_addons()
    {
        if(!init()) return;
        if(s_addons.empty()) { if(lua_uidebug) conoutf("lua_ui: no add-ons loaded"); return; }
        for(size_t i = 0; i < s_addons.size(); i++)
        {
            const AddOnInfo &a = s_addons[i];
            if(lua_uidebug) conoutf("lua_ui: add-on '%s' ('%s' version '%s', %d file%s%s%s)",
                a.name.c_str(), a.title.c_str(), a.version.c_str(),
                (int)a.files.size(), a.files.size() == 1 ? "" : "s",
                a.savedVar.empty() ? "" : ", SavedVariables ", a.savedVar.empty() ? "" : a.savedVar.c_str());
        }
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
        // Dec 11: OnUpdate for the open panel root, once per
        // menuprocess (value = totalmillis; the script throttles).
        if(ui_frame::panel_open())
        {
            ui_frame::UIFrame *root = ui_frame::open_panel_frame();
            if(root && root->getOnUpdateRef() >= 0)
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, root->getOnUpdateRef());
                if(lua_isfunction(L, -1))
                {
                    push_frame(L, root);
                    lua_pushinteger(L, totalmillis);
                    ScopedHardwareEvent hwe;
                    if(pcall_budgeted(L, 2, 0) != LUA_OK)
                    {
                        conoutf(CON_ERROR, "lua_ui: OnUpdate '%s': %s", root->getName(), lua_tostring(L, -1));
                        lua_pop(L, 1);
                    }
                }
                else lua_pop(L, 1);
            }
        }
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
ICOMMAND(lua_ui_frame_spells, "", (), lua_ui::open_frame_spells());
ICOMMAND(lua_ui_frame_social, "", (), lua_ui::open_frame_social());
ICOMMAND(lua_ui_frame_journal, "", (), lua_ui::open_frame_journal());
ICOMMAND(lua_ui_frame_inventory, "", (), lua_ui::open_frame_inventory());
ICOMMAND(lua_ui_frame_character, "", (), lua_ui::open_frame_character());
ICOMMAND(lua_ui_frame_shop, "", (), lua_ui::open_frame_shop(false));
ICOMMAND(lua_ui_frame_shop_pvp, "", (), lua_ui::open_frame_shop(true));
ICOMMAND(lua_ui_frame_clancontrol, "", (), lua_ui::open_frame_clancontrol());
ICOMMAND(lua_ui_frame_claninfo, "", (), lua_ui::open_frame_claninfo());
ICOMMAND(lua_ui_frame_craft, "", (), lua_ui::open_frame_craft());
ICOMMAND(lua_ui_frame_tutorial, "", (), lua_ui::open_frame_tutorial());
ICOMMAND(lua_ui_addons, "", (), lua_ui::list_addons());
ICOMMAND(lua_ui_call, "s", (char *name), lua_ui::call(name));
ICOMMAND(lua_ui_sandbox, "s", (char *file), lua_ui::run_test_script(file));
