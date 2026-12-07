-- settings.lua: Lua Settings panel proof-of-concept (Ed, Dec 4).
-- The panel is data: a Lua table of rows. open_settings() turns that
-- table into a CubeScript newgui definition (via engine.execute) and
-- shows it. Widgets bind directly to engine cvars, so values are live;
-- the Lua side owns the structure and the Reset action. Nothing here
-- touches game state, the server, or drag-and-drop.

-- One row per setting.
--   kind: "slider" (numeric cvar, shown with a slider) or
--         "checkbox" (0/1 cvar, shown with a toggle button).
--   var: an existing engine cvar. min/max are the slider range.
local rows = {
    { kind = "slider",   label = "Field of view",     var = "fov",         min = 10, max = 150 },
    { kind = "slider",   label = "Mouse sensitivity", var = "sensitivity", min = 1,  max = 100 },
    { kind = "slider",   label = "Sound volume",      var = "soundvol",    min = 0,  max = 255 },
    { kind = "slider",   label = "Music volume",      var = "musicvol",    min = 0,  max = 255 },
    { kind = "checkbox", label = "Fullscreen",        var = "fullscreen" },
    { kind = "checkbox", label = "Show FPS",          var = "showfps" },
}

-- Defaults, for Reset to Defaults: the values the game starts with.
-- NOTE: data/defaults.cfg overrides two VAR declaration defaults at
-- startup: sensitivity is 6 (VAR default 3) and musicvol is 60 (VAR
-- default 128). The existing CubeScript Options menu's Default button
-- agrees on musicvol 60 (sound.cfg).
local defaults = {
    fov = 100, sensitivity = 6, soundvol = 255,
    musicvol = 60, fullscreen = 0, showfps = 1,
}

function settings_reset()
    for var, val in pairs(defaults) do
        engine.setvar(var, val)
    end
end

local function slider_row(r)
    return "        guilist [\n"
        .. "            guitext \"^fa" .. r.label .. "\" \"\" 0\n"
        .. "            guispring 1\n"
        .. "            guitext $" .. r.var .. " \"\" 0\n"
        .. "        ]\n"
        .. "        guislider " .. r.var .. " " .. r.min .. " " .. r.max .. "\n"
end

local function checkbox_row(r)
    return "        guicheckbox \"" .. r.label .. "\" " .. r.var .. "\n"
end

function open_settings()
    local out = {}
    out[#out + 1] = "newgui lua_settings ["
    out[#out + 1] = "    guistayopen ["
    out[#out + 1] = "        guibackgroundtex \"packages/ui/rpg/windows/window_dark_noframe.png\""
    out[#out + 1] = "        guiminbox $ssmenu_frame_w $ssmenu_frame_h ["
    out[#out + 1] = "            guistrut $ssmenu_pad 0"
    out[#out + 1] = "            guilist ["
    out[#out + 1] = "                guistrut $ssmenu_col_w 1"
    out[#out + 1] = "                guistrut 1.0 0"
    out[#out + 1] = "                guispring 1"
    out[#out + 1] = "                guialign 0 [ guifont cinzel [ guitextscale 1.5 [ guitext \"^fwLUA SETTINGS\" \"\" 0 ] ] ]"
    out[#out + 1] = "                guistrut 1"
    out[#out + 1] = "                guibar"
    out[#out + 1] = "                guistrut 1"
    for _, r in ipairs(rows) do
        if r.kind == "slider" then
            out[#out + 1] = slider_row(r)
        elseif r.kind == "checkbox" then
            out[#out + 1] = checkbox_row(r)
        end
        out[#out + 1] = "                guistrut 0.5"
    end
    out[#out + 1] = "                guistrut 0.5"
    out[#out + 1] = "                guibar"
    out[#out + 1] = "                guistrut 1"
    out[#out + 1] = "                guialign 0 [ guifont cinzel [ guibutton \"Reset to Defaults\" [lua_ui_call settings_reset] \"0\" ] ]"
    out[#out + 1] = "                guistrut 1"
    out[#out + 1] = "                guialign 0 [ guifont cinzel [ guibutton \"Back\" [showgui main] \"0\" ] ]"
    out[#out + 1] = "                guispring 1"
    out[#out + 1] = "                guistrut 1.0 0"
    out[#out + 1] = "            ]"
    out[#out + 1] = "            guistrut $ssmenu_pad 0"
    out[#out + 1] = "        ]"
    out[#out + 1] = "    ]"
    out[#out + 1] = "] [ guinoskin ] 0"
    engine.execute(table.concat(out, "\n"))
    engine.execute("showgui lua_settings")
    -- PoC diagnostic: prove engine.getvar reads live cvar values.
    -- (One console line per open; proves the read path end to end.)
    -- Pre-playtest cleanup (Dec 5): gated behind lua_uidebug like the
    -- C++ framework chatter — the screen stays clean for Ed unless
    -- the flag is set (console: lua_uidebug 1).
    if C_Engine and C_Engine.GetCVar("lua_uidebug") == 1 then
        engine.execute('echo "lua_ui: fov=' .. engine.getvar("fov")
            .. ' sensitivity=' .. engine.getvar("sensitivity")
            .. ' soundvol=' .. engine.getvar("soundvol")
            .. ' fullscreen=' .. engine.getvar("fullscreen")
            .. ' showfps=' .. engine.getvar("showfps") .. '"')
    end
end
