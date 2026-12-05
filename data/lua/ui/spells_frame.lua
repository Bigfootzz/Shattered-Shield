-- spells_frame.lua: Phase 4 retained-mode Spells panel (Ed, Dec 4).
-- A retained frame tree mirroring the CubeScript `rpgspells` panel
-- (data/menus/rpg.cfg, newgui rpgspells): gold SPELLS title centered,
-- 6 spell rows in a scroll list (viewport exactly 3 items), each row
-- = icon (FRAME_IMAGE, from C_Spells) + name + desc + "dmg / mana /
-- cd" line, left-aligned info; an ADD TO BAR framed button per row
-- (centered on the panel, orange main action) that becomes
-- "ON BAR <slot>" once assigned (clicking it unassigns).
--
-- The CubeScript `newgui rpgspells` definition stays INTACT in rpg.cfg
-- — this panel replaces the entry point (rpg_togglespells), not the
-- definition. Open with: lua_ui_frame_spells  (ICOMMAND, wired from
-- rpg_togglespells). Close with the X button (which also clears the
-- rpgshowspells flag, like the CubeScript X) or: ui_frame_close
--
-- Rows are built from LIVE spell data on open (C_Spells is read each
-- open, so the panel reflects the current character/class): only slots
-- with rpgspellid >= 0 are shown, compacted to the top of the list.
-- The row frames themselves are built once and refilled on open
-- (their button OnClick reads the ability id from the button's own
-- retained state, so a reopen with a different class cannot fire a
-- stale id). Assign/unassign go through C_Engine.Execute from the
-- frame callback, inside the ScopedHardwareEvent that
-- process_frame_events() provides (the Phase 2 Reset pattern) — both
-- ICOMMANDs are hardware-gated.
--
-- Layout notes (the row emitter is row-based — see ui_frame.cpp):
-- every vertical gap between consecutive rows is 0 or > 0.5 FONTH, so
-- the rendered position matches the solved rect exactly. One scroll
-- item is 4.6 FONTH (3 FONTH of info + 1 FONTH button + 0.6 gap), so
-- the 13.8-FONTH viewport shows exactly 3 items, like the CubeScript
-- 8.9-FONTH viewport shows 3 info rows. The icon box (4x2) and the
-- text column (21x3) share the item's top edge, so they form one row;
-- the icon is top-aligned with the name line (a 2-FONTH icon inside a
-- 3-FONTH row would fold the desc line under it).
-- TEXT FIT (Dec 5 fix): the name/desc/stats frames fit to the
-- 21-FONTW text column via SetFitWidth — the guitextfit equivalent
-- (ui_frame.h). The descs run up to ~29.7 FONTW at full scale and the
-- stats lines ~25-27, so without the fit they ran past the column and
-- were clipped mid-text by the scroll viewport. With it, a long line
-- scales down just enough to stay inside the column and draws at full
-- scale when it fits; the descs, the panel size and the column width
-- are unchanged. FIT BOUND (Dec 5 playtest cleanup): the bound is 20.8,
-- not 21 — a fitted line used to end exactly at the column edge, ~1 px
-- from the scroll thumb/track (720p: glyphs ended x≈836-839, thumb at
-- 840-841). The 0.2 FONTW shave leaves clear space, the CubeScript
-- panel's 1.5 FONTW trailing-pad fix for the same overlap, in fit form.

local ORANGE = 0xB34700 -- $rpg_mainbtn_orange (data/menus/rpg.cfg)
local ITEM_H = 4.6
local MAX_ROWS = 6

local panel = nil
local list = nil
local rows = {}
local icons = {}
local names = {}
local descs = {}
local stats = {}
local btns = {}

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end

function spells_lastevent()
    if panel then
        engine.execute('echo "SPELLS-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

local function refresh_button(btn, id)
    local slot = C_Spells.GetHotbarSlot(id)
    if slot == 0 then btn:SetText("ADD TO BAR")
    else btn:SetText("ON BAR " .. slot) end
end

local function refresh_rows()
    local ids = {}
    for slot = 0, 5 do
        local id = C_Spells.GetSpellId(slot)
        if id and id >= 0 then ids[#ids + 1] = id end
    end
    for i = 1, MAX_ROWS do
        local row = rows[i]
        local id = ids[i]
        if id then
            row:ClearPoints()
            row:SetPoint("TOPLEFT", list, "TOPLEFT", 0, (i - 1) * ITEM_H)
            icons[i]:SetTexture(C_Spells.GetIcon(id) or "")
            names[i]:SetText(C_Spells.GetName(id) or "")
            descs[i]:SetText(C_Spells.GetDesc(id) or "")
            stats[i]:SetText(C_Spells.GetDamage(id) .. " dmg   " .. C_Spells.GetMana(id) .. " mana   " .. (C_Spells.GetCooldown(id) or "") .. " cd")
            btns[i]:SetState("abilityId", tostring(id))
            refresh_button(btns[i], id)
            row:SetVisible(true)
        else
            row:SetVisible(false)
        end
    end
    record_event("refresh rows=" .. #ids, 1)
end

local function build_spells_panel()
    panel = CreateFrame("Frame", "LuaSpellsPanel", UIParent)
    panel:SetSize(29, 17.4)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(0x14141C)

    local title = CreateFrame("Title", "LuaSpellsTitle", panel)
    title:SetText("SPELLS")
    title:SetColor(0xFFCC33)
    title:SetPoint("TOP", panel, "TOP", 0, 1.0)

    local xbtn = CreateFrame("Button", "LuaSpellsClose", panel)
    xbtn:SetText("X")
    xbtn:SetColor(0xFFFFFF)
    xbtn:SetPoint("TOPRIGHT", panel, "TOPRIGHT", -1.0, 1.0)
    xbtn:SetScript("OnClick", function(self, value)
        record_event("close", value)
        C_Engine.Execute("rpgshowspells = 0")
        CloseFramePanel()
    end)

    list = CreateFrame("ScrollList", "LuaSpellsList", panel)
    list:SetSize(27, 13.8)
    list:SetPoint("TOPLEFT", panel, "TOPLEFT", 1.0, 2.6)
    list:SetStrata("medium")
    list:SetScript("OnScroll", function(self, value) record_event("scroll SpellsList", value) end)

    for i = 1, MAX_ROWS do
        local row = CreateFrame("Rect", "LuaSpellsRow" .. i, list)
        row:SetSize(27, ITEM_H)
        row:SetPoint("TOPLEFT", list, "TOPLEFT", 0, (i - 1) * ITEM_H)
        row:SetStrata("medium")
        row:SetFillColor(0x14141C)
        rows[i] = row

        local iconbox = CreateFrame("Rect", "LuaSpellsIconBox" .. i, row)
        iconbox:SetSize(4, 2)
        iconbox:SetPoint("TOPLEFT", row, "TOPLEFT", 1.0, 0)
        iconbox:SetStrata("medium")
        iconbox:SetFillColor(0x14141C)

        local icon = CreateFrame("Image", "LuaSpellsIcon" .. i, iconbox)
        icon:SetSize(4, 2)
        icon:SetPoint("TOPLEFT", iconbox, "TOPLEFT", 0, 0)
        icon:SetStrata("medium")
        icons[i] = icon

        local textcol = CreateFrame("Rect", "LuaSpellsText" .. i, row)
        textcol:SetSize(21, 3)
        textcol:SetPoint("TOPLEFT", row, "TOPLEFT", 6.0, 0)
        textcol:SetStrata("medium")
        textcol:SetFillColor(0x14141C)

        local nm = CreateFrame("Text", "LuaSpellsName" .. i, textcol)
        nm:SetText("")
        nm:SetFitWidth(20.8) -- text column width minus scrollbar clearance (see TEXT FIT note above)
        nm:SetColor(0xDDDDDD)
        nm:SetPoint("TOPLEFT", textcol, "TOPLEFT", 0, 0)
        names[i] = nm

        local dc = CreateFrame("Text", "LuaSpellsDesc" .. i, textcol)
        dc:SetText("")
        dc:SetFitWidth(20.8)
        dc:SetColor(0xCCCCCC)
        dc:SetPoint("TOPLEFT", nm, "BOTTOMLEFT", 0, 0)
        descs[i] = dc

        local st = CreateFrame("Text", "LuaSpellsStats" .. i, textcol)
        st:SetText("")
        st:SetFitWidth(20.8)
        st:SetColor(0xCCCCCC)
        st:SetPoint("TOPLEFT", dc, "BOTTOMLEFT", 0, 0)
        stats[i] = st

        local btn = CreateFrame("Button", "LuaSpellsBtn" .. i, row)
        btn:SetText("ADD TO BAR")
        btn:SetColor(0xFFFFFF)
        btn:SetFillColor(ORANGE)
        btn:SetPoint("TOP", row, "TOP", 0, 3.6)
        btn:SetState("abilityId", "-1")
        btn:SetScript("OnClick", function(self, value)
            local id = tonumber(self:GetState("abilityId", "-1")) or -1
            if id < 0 then return end
            if C_Spells.GetHotbarSlot(id) == 0 then
                C_Engine.Execute("rpghotbarassign " .. id)
            else
                C_Engine.Execute("rpghotbarunassign " .. id)
            end
            refresh_button(self, id)
            record_event("spells " .. id .. " slot " .. C_Spells.GetHotbarSlot(id), value)
        end)
        btns[i] = btn
    end
end

local built = false

function open_frame_spells()
    if not built then
        build_spells_panel()
        built = true
    end
    -- Rows are refilled from live spell data on EVERY open.
    refresh_rows()
    local count = OpenFramePanel("LuaSpellsPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
end
