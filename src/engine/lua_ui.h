// lua_ui.h: Lua UI proof-of-concept (Ed, Dec 4) + Phase 2 Lua API for
// the retained-mode UI framework — embeds LuaJIT in the client so Lua
// scripts can drive the existing CubeScript GUI (PoC) and build retained
// frame trees (Phase 2). See src/engine/lua_ui.cpp,
// data/lua/ui/settings.lua (PoC) and data/lua/ui/settings_frame.lua
// (Phase 2 retained Settings panel).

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

    // Phase 2 — open the retained-mode Settings panel
    // (data/lua/ui/settings_frame.lua: CreateFrame trees, no generated
    // CubeScript). Same command shape as open_settings().
    bool open_frame_settings();

    // Phase 3 — open the input/event proof panel
    // (data/lua/ui/input_test.lua). Console-only entry, like
    // open_frame_settings: no main-menu button is wired in Phase 3 —
    // menu wiring is the Phase 4 migration (carry-over (a)).
    bool open_frame_input_test();

    // Phase 4 — open the retained Spells panel
    // (data/lua/ui/spells_frame.lua). Wired from rpg_togglespells
    // (data/menus/rpg.cfg); the CubeScript rpgspells definition stays
    // intact — the retained panel replaces the entry point, not the
    // definition.
    bool open_frame_spells();

    // Dec 11: open/toggle the retained Social panel
    // (data/lua/ui/social_frame.lua). The CubeScript rpgsocial
    // definition stays intact; this replaces the entry point.
    bool open_frame_social();

    // Dec 11: open/toggle the retained Quest Log panel
    // (data/lua/ui/journal_frame.lua). The CubeScript rpgjournal
    // definition stays intact; this replaces the entry point.
    bool open_frame_journal();

    // Dec 11: open/toggle the retained Inventory panel
    // (data/lua/ui/inventory_frame.lua). The CubeScript rpginv
    // definition stays intact; this replaces the entry point.
    bool open_frame_inventory();

    // Dec 11: open/toggle the retained Character sheet panel
    // (data/lua/ui/character_frame.lua). The CubeScript rpgchar
    // definition stays intact; this replaces the entry point.
    bool open_frame_character();

    // Dec 11: open the retained vendor shop panel
    // (data/lua/ui/shop_frame.lua), Glimmer or Blasque. The
    // CubeScript rpgvendor / rpgvendor_pvp definitions stay
    // intact; rpgvendoropen / rpgvendor_pvpopen replace the
    // entry points.
    bool open_frame_shop(bool pvp);

    // Dec 11: open the retained Clan Control / Clan Information
    // panels (data/lua/ui/clan_frame.lua) from the Lua Social Clan
    // tab. The CubeScript rpgclancontrol / rpgclaninfo definitions
    // stay intact; X/Back returns to Social.
    bool open_frame_clancontrol();
    bool open_frame_claninfo();

    // Dec 11: open the retained Crafting panel
    // (data/lua/ui/craft_frame.lua). No toggle; the CubeScript
    // rpgcraft definition stays intact.
    bool open_frame_craft();

    // Dec 13: the Getting Started tutorial panel
    // (data/lua/ui/tutorial_frame.lua). Fired on a new character's
    // first spawn in rpg_01 (client.cpp N_SPAWNSTATE); also open
    // manually with lua_ui_frame_tutorial.
    bool open_frame_tutorial();

    // Phase 4 — list the loaded add-ons (lua_ui_addons).
    void list_addons();

    // Dec 29 defect lane — close the open retained panel, if any;
    // true when one was open. cleargui() (menus.cpp) calls this so
    // Lua panels close on cleargui/Esc like CubeScript windows.
    bool close_open_frame_panel();

    // Phase 2 — drain the deferred frame-event queue (button clicks,
    // slider/checkbox changes queued by the ui_frame emitter during the
    // render pass). Called from menuprocess() inside its
    // ScopedHardwareEvent, so a callback that calls a gameplay command
    // runs in the same scope menu button actions do. Safe to call when
    // Lua is not initialized (no-op).
    void process_frame_events();

    // True once the Lua state exists.
    bool is_initialized();
}

#endif
