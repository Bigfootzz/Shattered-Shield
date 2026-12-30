-- settings_frame.lua: Phase 2 retained-mode Settings panel (Ed, Dec 4).
-- The panel is a REAL retained frame tree: CreateFrame builds it once,
-- the C++ solver lays it out with anchors, the frames (and their state)
-- survive close/reopen, and the widgets bind live to engine cvars.
-- This is NOT the PoC panel (data/lua/ui/settings.lua): that one
-- generates a CubeScript newgui definition through engine.execute and
-- stays intact for comparison. This file uses CreateFrame directly and
-- never generates CubeScript for layout.
--
-- Open with: lua_ui_frame_settings  (ICOMMAND, also the main-menu path
-- once a button points at it). Close with the Back button (which calls
-- CloseFramePanel) or: ui_frame_close
--
-- Layout notes (the row emitter is row-based — see ui_frame.cpp):
--   * Every widget is alone on its row except Reset + Back, which share
--     one row (same top edge, sibling anchors).
--   * A slider spans the FULL panel width in the flow engine (its hit
--     area is the list width), so its solved rect is set to x=0, w=40
--     — the -1.0 x-offset on its anchor cancels the label's 1.0 margin.
--     Solved and rendered geometry agree exactly.
--   * Sliders and checkboxes read/write their cvar live every frame in
--     the C++ emitter (the guislider/guicheckbox path), so no Lua
--     refresh is needed: set fov 120 in the console, open the panel,
--     and the slider sits at 120.

-- Defaults, for Reset to Defaults (same table as the PoC panel):
-- data/defaults.cfg overrides two VAR declaration defaults at startup:
-- sensitivity is 6 (VAR default 3) and musicvol is 60 (VAR default 128).
local defaults = {
    fov = 100, sensitivity = 6, soundvol = 255,
    musicvol = 60, sfxvol = 255, ambiencevol = 255,
    fullscreen = 0, showfps = 1, shadowmap = 0,
    rpg_camfollow = 1,
    rpg_chattimestamps = 0, rpg_chatfade = 1,
    rpg_chathistory = 0, rpg_chatdock = 0,
}

-- Only write a cvar when it actually differs from its default:
-- setvar fires the VARF callback unconditionally (no change check),
-- so writing an unchanged fullscreen=0 would still run
-- setfullscreen -> initwarning("windowed") and pop the engine's
-- stock apply-changes dialog for a change that never happened.
function frame_settings_reset()
    for var, val in pairs(defaults) do
        if C_Engine.GetCVar(var) ~= val then
            C_Engine.SetCVar(var, val)
        end
    end
end

-- Last widget event, kept in the panel's retained state (no console
-- output — the gate reads it back with frame_settings_lastevent() after
-- the screenshots, so the proof screenshots stay clean).
local panel = nil
local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end

function frame_settings_lastevent()
    if panel then
        engine.execute('echo "FRAME-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

local function build_settings_panel()
    panel = CreateFrame("Frame", "LuaSettingsPanel", UIParent)
    -- Height 22.8 (was 20): the SFX/Ambience rows (audio buses, Dec 11)
    -- pushed content past the old frame; Reset/Back sat mid-panel and
    -- Show FPS hid behind the hotbar. Row gaps tightened to match.
    panel:SetSize(37, 25.0) -- glass tighten Dec 29 (was 40x26.4 steel)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(0x14141C)

    UITheme.header(panel, "LuaSettingsTitle", "SETTINGS",
        "LuaSettingsClose", function() CloseFramePanel() end)

    local count = CreateFrame("Text", "LuaSettingsCount", panel)
    count:SetText("Opened 1 time - state retained")
    count:SetTextScale(0.72)
    count:SetColor(0xCCCCCC)
    -- Left-aligned at the 1.0 margin (not centered): the rows below
    -- chain off this frame's BOTTOMLEFT with x=0, so they inherit the
    -- 1.0 left edge exactly instead of accumulating +1.0 per row.
    count:SetPoint("TOPLEFT", panel, "TOPLEFT", 3.1, 2.2)
    count:SetVisible(false) -- retained-state proof stays in state, not on screen (Ed Dec 16 review)

    -- Chain bookkeeping: every content row anchors TOPLEFT to the row
    -- above's BOTTOMLEFT. The x offset is the DIFFERENCE between this
    -- row's target left edge and the previous row's left edge — labels
    -- and checkboxes sit at the 1.0 margin, sliders at 0 (full width).
    -- A fixed +1.0/-1.0 per row would accumulate down the chain (each
    -- slider would shift every row below it 1.0 left); the running
    -- prev_x below keeps every row exactly on its target edge.
    local prev = count
    local prev_x = 3.1
    local function anchor_below(widget, target_x, yoff)
        widget:SetPoint("TOPLEFT", prev, "BOTTOMLEFT", target_x - prev_x, yoff)
        prev = widget
        prev_x = target_x
    end

    local function slider_row(label, var, minv, maxv, scale)
        local lab = CreateFrame("Text", "LuaSettingsLab_" .. var, panel)
        lab:SetText(label)
        lab:SetTextScale(0.72)
        lab:SetColor(0xDDDDDD)
        anchor_below(lab, 3.1, 0.2)
        local box = CreateFrame("Rect", "LuaSettingsSliderBox_" .. var, panel)
        -- Track inset from both margins: the value label centers on
        -- the thumb, so at min/max it extends ~1.5 FONTW past the
        -- track ends -- a full-width track clipped 255 on the frame.
        box:SetSize(28, 1.0) -- height = slider layout height
        box:SetFillColor(0x14141C)
        anchor_below(box, 4.5, 0.15)
        local sl = CreateFrame("Slider", "LuaSettingsSlider_" .. var, box)
        sl:SetSize(28, 1.0)
        sl:SetPoint("TOPLEFT", box, "TOPLEFT", 0, 0)
        sl:SetCVar(var)
        sl:SetMinMax(minv, maxv)
        sl:SetScale(scale)
        sl:SetColor(0xFFFFFF)
        -- Slider spans its inset box, inside the steel frame.
        prev = box; prev_x = 4.5
        sl:SetScript("OnValueChanged", function(self, value) record_event(var, value) end)
        return sl
    end

    slider_row("Field of view", "fov", 10, 150, 1)
    slider_row("Mouse sensitivity", "sensitivity", 10, 1000, 10)
    -- Camera Following Style (Ed, Dec 7, Note 5): how the follow camera
    -- recentres behind the player. 0 Never, 1 Only when moving
    -- (default, the WoW default), 2 Always. The slider snaps to whole
    -- numbers (min 0, max 2, scale 1); the line below names the values.
    slider_row("Camera following", "rpg_camfollow", 0, 2, 1)
    local camhelp = CreateFrame("Text", "LuaSettingsCamHelp", panel)
    camhelp:SetText("0 Never, 1 Moving, 2 Always")
    camhelp:SetTextScale(0.72)
    camhelp:SetColor(0xAAAAAA)
    anchor_below(camhelp, 3.1, 0.2)
    slider_row("Master volume", "soundvol", 0, 255, 1)
    slider_row("Music volume", "musicvol", 0, 255, 1)
    slider_row("SFX volume", "sfxvol", 0, 255, 1)
    slider_row("Ambience volume", "ambiencevol", 0, 255, 1)

    local function checkbox_row(label, var)
        local cb = CreateFrame("CheckBox", "LuaSettingsCheck_" .. var, panel)
        cb:SetText(label)
        cb:SetTextScale(0.72)
        cb:SetColor(0xFFFFFF)
        cb:SetCVar(var)
        anchor_below(cb, 3.1, 0.2)
        cb:SetScript("OnValueChanged", function(self, value) record_event(var, value) end)
        return cb
    end

    -- Checkboxes two per row (same top edge, Reset/Back precedent):
    -- one-per-row overflowed the panel into the hotbar once Glow
    -- (Godot 27) and Shadows (Godot 32) were added (proof Dec 11).
    local function checkbox_beside(anchor, label, var)
        local cb = CreateFrame("CheckBox", "LuaSettingsCheck_" .. var, panel)
        cb:SetText(label)
        cb:SetTextScale(0.72)
        cb:SetColor(0xFFFFFF)
        cb:SetCVar(var)
        cb:SetPoint("LEFT", anchor, "RIGHT", 6.0, 0)
        cb:SetScript("OnValueChanged", function(self, value) record_event(var, value) end)
        return cb
    end
    local fullscreen_cb = checkbox_row("Fullscreen", "fullscreen")
    checkbox_beside(fullscreen_cb, "Show FPS", "showfps")
    local glow_cb = checkbox_row("Glow", "glare")
    checkbox_beside(glow_cb, "Shadows", "shadowmap")
    -- Chat toggles (Dec 22): timestamps/fade were console-only VARPs;
    -- history is the stock-WoW opt-in (off = fresh scrollback on
    -- login), dock left mirrors the chat box to the bottom-left.
    local chatts_cb = checkbox_row("Chat timestamps", "rpg_chattimestamps")
    checkbox_beside(chatts_cb, "Chat fade", "rpg_chatfade")
    local chathist_cb = checkbox_row("Chat history", "rpg_chathistory")
    checkbox_beside(chathist_cb, "Chat dock left", "rpg_chatdock")

    local reset = CreateFrame("Button", "LuaSettingsReset", panel)
    reset:SetText("RESET TO DEFAULTS")
    reset:SetTextScale(0.72)
    reset:SetColor(0xFFFFFF)
    reset:SetPoint("TOPLEFT", chathist_cb, "BOTTOMLEFT", 0, 0.35)
    reset:SetScript("OnClick", function(self, value)
        record_event("reset", value)
        frame_settings_reset()
    end)

    local back = CreateFrame("Button", "LuaSettingsBack", panel)
    back:SetText("BACK")
    back:SetTextScale(0.72)
    back:SetColor(0xFFFFFF)
    back:SetPoint("LEFT", reset, "RIGHT", 1.0, 0)
    back:SetScript("OnClick", function(self, value)
        record_event("back", value)
        CloseFramePanel()
    end)
end

local built = false

function open_frame_settings()
    if not built then
        build_settings_panel()
        built = true
    end
    -- OpenFramePanel returns the retained open count (incremented by
    -- the C++ host); the subtitle shows it, proving retained state.
    local count = OpenFramePanel("LuaSettingsPanel")
    local countText = CreateFrame("Text", "LuaSettingsCount", panel)
    if countText and count then
        countText:SetText("Opened " .. tostring(count) .. (count == 1 and " time" or " times") .. " - state retained")
    end
end
