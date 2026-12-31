-- character_frame.lua: retained-mode Character sheet (Ed, Dec 11
-- 2026, next Lua menu after social/journal/inventory). Measured
-- layout, paperdoll portrait flanked by equipment columns.
--
-- The CubeScript `newgui rpgchar` definition stays INTACT in
-- data/menus/rpg.cfg; this panel replaces the entry points
-- (lua_ui_frame_character: C key x2, minimap character icon), the
-- Spells/social/journal/inventory precedent. Data reads go through
-- C_Character / C_Player (thin wrappers over getname/rpglevel/
-- rpgclass/rpgxp/rpgeq*/rpgattr*/rpggearline/playermodeldir).
-- Actions execute the exact commands the CubeScript sheet executed:
-- rpgcharreq on open (the N_RPG_INVL sync half of rpgcharacter),
-- rpgunequip <slot> on a filled cell click, rpg_togglespells on
-- the Spells button, and the X sequence hidegui rpgspells +
-- rpgshowspells = 0 + close. No protocol change.
--
-- Behavior preserved from rpgchar: name title, Level/class/XP line,
-- 11 paperdoll slots (mainhand/torso/legs/feet left, head/neck/
-- ring1/ring2 right, cape/offhand/shoulder labeled bottom row),
-- ghost art on empty slots, item cell art when equipped, click a
-- filled cell to unequip (empty cells are no-ops), hover tooltip
-- after ~0.5 s (name + slot/stat/value detail) replacing the hint
-- line in a fixed-height footer, CHARACTER STATS Primary page
-- (6 attributes, Max HP, Max Mana, gear line when present),
-- Primary | Spells tab row (Spells orange-framed when closed,
-- plain title when open). Fixed panel size in every state.
-- Note: the sheet has no stats paging and no money line in the
-- current CubeScript (Primary is the only page since Note 87;
-- currency lives on the inventory), so neither is invented here.
--
-- Layout: panel 40 wide (inventory standard), slot cells 3.9 x 1.95 (the inventory
-- tile, square in gui px), portrait centered between the columns.

local PANEL_W = 37
local PANEL_H = 21.4
local MARGIN = 2.5 -- glass inset (was steel 4.0; Ed Dec 29 tighten)
local COL_W = PANEL_W - 2 * MARGIN -- 32
local CELL_W, CELL_H = 3.5, 1.75 -- square in gui px: FONTW = FONTH/2
local CELL_GAP = 0.25
local EQUIP_Y = 3.25
local EQUIP_H = 4 * CELL_H + 3 * CELL_GAP -- 7.75
local BOTTOM_Y = EQUIP_Y + EQUIP_H + 0.3
local STATS_Y = BOTTOM_Y + CELL_H + 0.75 -- below bottom labels
-- Equipment group centered as one block: left column, portrait
-- (1:2 art, drawn width = EQUIP_H FONTW), right column, equal gaps.
-- The image emitter now lays out the exact rect (imagebox), so no
-- drift compensation is needed or wanted (Ed Dec 16: icons were
-- clipped by the right frame and off-center).
local EQUIP_GAP = 4.2 -- Ed Dec 29: slots pushed out a bit from portrait (was 3.0)
local LEFT_X = (PANEL_W - (2 * CELL_W + 2 * EQUIP_GAP + EQUIP_H)) / 2
local RIGHT_X = PANEL_W - LEFT_X - CELL_W

local LEFT_SLOTS = { "mainhand", "torso", "legs", "feet" }
local RIGHT_SLOTS = { "head", "neck", "ring1", "ring2" }
local BOTTOM_SLOTS = {
    { slot = "cape", label = "Cape" },
    { slot = "offhand", label = "Off Hand" },
    { slot = "shoulder", label = "Shoulder" },
}
local SLOT_LABEL = {
    mainhand = "Main Hand", head = "Head", neck = "Neck",
    torso = "Chest", legs = "Legs", feet = "Feet",
    ring1 = "Ring 1", ring2 = "Ring 2", cape = "Cape",
    offhand = "Off Hand", shoulder = "Shoulder",
}

local panel = nil
local W = {}
local hoverSlot = nil
local hoverSince = 0
local lastMillis = 0
local lastSig = nil
local lastCheck = 0

local function exec(s) C_Engine.Execute(s) end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function character_lastevent()
    if panel then
        engine.execute('echo "CHARACTER-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

local function place(f, parent, x, y)
    f:ClearPoints()
    f:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y)
end

local function mktext(parent, name, scale, color)
    local f = CreateFrame("Text", name, parent)
    f:SetText("")
    f:SetTextScale(scale)
    f:SetFitWidth(COL_W - 0.2)
    f:SetColor(color or UITheme.color.text)
    return f
end

local function center(f, text, scale, y)
    -- Fit width = measured text: a wide fit bound inflates the
    -- frame rect, the gui grows past the panel, and every row
    -- shifts left of the background (first headless shots).
    f:SetFitWidth(UITextWidth(text, scale) / scale + 0.4) -- textfit bound is unscaled
    UIContainer.centerText(panel, f, text, scale,
        { y = y, width = PANEL_W })
end

local function mkslot(parent, slot, x, y)
    local c = CreateFrame("Image", "LuaCharacterSlot_" .. slot, parent)
    c:SetSize(CELL_W, CELL_H)
    c:SetColor(0xFFFFFF)
    c:SetBackgroundTexture("packages/ui/rpg/slots/slot_glass.png")
    place(c, parent, x, y)
    c:SetState("slot", slot)
    c:SetScript("OnClick", function(self)
        local s = self:GetState("slot", "")
        -- Empty cells carry no action in CubeScript: no-op.
        if (C_Character.GetEqName(s) or "(empty)") == "(empty)" then return end
        record_event("unequip", s)
        exec("rpgunequip " .. s)
        lastSig = nil
        refresh_character()
    end)
    c:SetScript("OnHover", function(self, value)
        local s = self:GetState("slot", "")
        if value == 1 then
            if hoverSlot ~= s then
                hoverSlot = s
                hoverSince = lastMillis
            end
        elseif hoverSlot == s then
            hoverSlot = nil
        end
    end)
    W.slots[slot] = c
    return c
end

local function build()
    panel = CreateFrame("Frame", "LuaCharacterPanel", UIParent)
    panel:SetSize(PANEL_W, PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        lastMillis = millis
        if millis - lastCheck >= 120 then
            lastCheck = millis
            refresh_character()
        end
    end)

    W.title = UITheme.header(panel, "LuaCharacterTitle", "",
        "LuaCharacterClose", function()
            record_event("close", 1)
            exec("hidegui rpgspells")
            exec("rpgshowspells = 0")
            CloseFramePanel()
        end)

    W.levelLine = mktext(panel, "LuaCharacterLevel", 0.85,
        UITheme.color.text)
    local divider = CreateFrame("Rect", "LuaCharacterDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, EQUIP_Y - 0.17) -- below level line rect

    -- Equipment area is ONE emitter row: left column container,
    -- portrait, right column container, all sharing EQUIP_Y. The
    -- row-based emitter stacks overlapping rows sequentially, so
    -- the tall portrait must not share a container with the slot
    -- rows below its top (proven in the first headless shot).
    W.slots = {}
    local function slot_column(name, slots, x)
        local col = CreateFrame("Rect", name, panel)
        col:SetSize(CELL_W, EQUIP_H)
        col:SetFillColor(UITheme.color.panel)
        place(col, panel, x, EQUIP_Y)
        for i, slot in ipairs(slots) do
            mkslot(col, slot, 0, (i - 1) * (CELL_H + CELL_GAP))
        end
        return col
    end
    slot_column("LuaCharacterLeftCol", LEFT_SLOTS, LEFT_X)
    slot_column("LuaCharacterRightCol", RIGHT_SLOTS, RIGHT_X)

    -- Portrait: 1:2 art, height = equipment column height. The
    -- Image emitter derives draw width from rect height and the
    -- texture aspect, so the rect width only anchors the box.
    W.portrait = CreateFrame("Image", "LuaCharacterPortrait", panel)
    local portraitW = EQUIP_H -- 1:2 art drawn width in FONTW
    W.portrait:SetSize(portraitW, EQUIP_H)
    W.portrait:SetColor(0xFFFFFF)
    place(W.portrait, panel, (PANEL_W - portraitW) / 2, EQUIP_Y)

    local bottomW = 3 * CELL_W + 2 * 2.6 -- spread with side columns (was 1.8)
    local bottomX = (PANEL_W - bottomW) / 2
    for i, entry in ipairs(BOTTOM_SLOTS) do
        local x = bottomX + (i - 1) * (CELL_W + 2.6)
        mkslot(panel, entry.slot, x, BOTTOM_Y)
        local label = mktext(panel, "LuaCharacterLabel_" .. entry.slot,
            0.55, UITheme.color.muted)
        label:SetFitWidth(UITextWidth(entry.label, 0.55) / 0.55 + 0.4)
        label:SetText(entry.label)
        local lw = UITextWidth(entry.label, 0.55)
        place(label, panel, x + (CELL_W - lw) / 2, BOTTOM_Y + CELL_H + 0.03)
    end

    local divider2 = CreateFrame("Rect", "LuaCharacterDivider2", panel)
    divider2:SetSize(COL_W, 0.08)
    divider2:SetFillColor(0x3A3A4A)
    place(divider2, panel, MARGIN, STATS_Y - 0.17) -- > row tolerance from stats head

    W.statsHead = mktext(panel, "LuaCharacterStatsHead", 0.9,
        UITheme.color.text)
    W.statsHead:SetText("CHARACTER STATS")
    center(W.statsHead, "CHARACTER STATS", 0.9, STATS_Y)

    W.statL = {}
    W.statR = {}
    W.statColL = CreateFrame("Rect", "LuaCharacterStatColL", panel)
    W.statColL:SetFillColor(UITheme.color.panel)
    W.statColR = CreateFrame("Rect", "LuaCharacterStatColR", panel)
    W.statColR:SetFillColor(UITheme.color.panel)
    for i = 1, 4 do
        W.statL[i] = mktext(W.statColL, "LuaCharacterStatL" .. i, 0.68,
            UITheme.color.text)
        W.statR[i] = mktext(W.statColR, "LuaCharacterStatR" .. i, 0.68,
            UITheme.color.text)
    end
    W.gearLine = mktext(panel, "LuaCharacterGear", 0.62,
        UITheme.color.muted)

    -- Primary | Spells tab row: grey separator, Spells orange
    -- framed button when closed, plain gold title when open
    -- (the CubeScript guititle state; not clickable while open).
    W.primaryTab = mktext(panel, "LuaCharacterPrimary", 0.8,
        UITheme.color.title)
    W.primaryTab:SetText("Primary")
    W.tabSep = mktext(panel, "LuaCharacterTabSep", 0.8, 0x888888)
    W.tabSep:SetText("|")
    W.spellsTab = mktext(panel, "LuaCharacterSpellsTitle", 0.8,
        UITheme.color.title)
    W.spellsTab:SetText("Spells")
    W.spellsBtn = CreateFrame("Button", "LuaCharacterSpells", panel)
    W.spellsBtn:SetText("Spells")
    W.spellsBtn:SetTextScale(0.8)
    W.spellsBtn:SetColor(UITheme.color.white)
    W.spellsBtn:SetFillColor(UITheme.button.mainFill)
    W.spellsBtn:SetScript("OnClick", function()
        record_event("spells", 1)
        exec("rpg_togglespells")
    end)

    -- Footer: hover tooltip replaces the hint, fixed height.
    W.tipIcon = CreateFrame("Image", "LuaCharacterTipIcon", panel)
    W.tipIcon:SetSize(2.2, 1.1)
    W.tipIcon:SetColor(0xFFFFFF)
    W.tipCol = CreateFrame("Rect", "LuaCharacterTipCol", panel)
    W.tipCol:SetSize(COL_W - 3.1, 1.27) -- name 0.7 + gap + detail 0.55
    W.tipCol:SetFillColor(UITheme.color.panel)
    W.tipName = mktext(W.tipCol, "LuaCharacterTipName", 0.7,
        UITheme.color.white)
    W.tipDetail = mktext(W.tipCol, "LuaCharacterTipDetail", 0.55,
        UITheme.color.muted)
    W.hint = mktext(panel, "LuaCharacterHint", 0.75,
        UITheme.color.faint)
    W.hint:SetText("Click an equipped item to unequip it.")
end

local function tip_slot()
    if hoverSlot and lastMillis - hoverSince >= 500
        and (C_Character.GetEqName(hoverSlot) or "(empty)") ~= "(empty)" then
        return hoverSlot
    end
    return nil
end

local function signature(tip)
    local parts = {
        C_Character.GetName() or "", C_Player.GetLevel(),
        C_Player.GetClass() or "", C_Character.GetXP(),
        C_Character.GetModelDir() or "",
        tostring(C_Engine.GetCVar("rpgshowspells")),
        tip or "", C_Character.GetGearLine() or "",
        C_Player.GetMaxHP(), C_Player.GetMaxMana(),
    }
    for _, slot in ipairs(LEFT_SLOTS) do
        parts[#parts + 1] = C_Character.GetEqName(slot) or ""
    end
    for _, slot in ipairs(RIGHT_SLOTS) do
        parts[#parts + 1] = C_Character.GetEqName(slot) or ""
    end
    for _, entry in ipairs(BOTTOM_SLOTS) do
        parts[#parts + 1] = C_Character.GetEqName(entry.slot) or ""
    end
    for i = 0, 5 do
        parts[#parts + 1] = C_Character.GetAttr(i)
    end
    return table.concat(parts, "\30")
end

function refresh_character()
    if not panel then return end
    local tip = tip_slot()
    local sig = signature(tip)
    if sig == lastSig then return end
    lastSig = sig

    local name = C_Character.GetName() or ""
    W.title:SetText(name)

    local class = C_Player.GetClass() or ""
    local levelLine = "Level " .. C_Player.GetLevel()
        .. (class ~= "" and (" " .. class) or "")
        .. "   XP: " .. C_Character.GetXP()
    W.levelLine:SetText(levelLine)
    center(W.levelLine, levelLine, 0.85, 2.15)

    local stems = {ranger_male="human_ranger_male",ranger_female="human_ranger_female",ranger_male_elf="forest-elf_ranger_male",ranger_female_elf="forest-elf_ranger_female",ranger_male_dwarf="mountain-dwarf_ranger_male",ranger_female_dwarf="mountain-dwarf_ranger_female",warrior_male_dwarf="mountain-dwarf_warrior_male",warrior_female_dwarf="mountain-dwarf_warrior_female",warrior_male_elf="forest-elf_warrior_male",warrior_female_elf="forest-elf_warrior_female",warrior_male_human="human_warrior_male",warrior_female_human="human_warrior_female",wizard_male="forest-elf_magi_male",sorceress_female="forest-elf_magi_female",magi_male_dwarf="mountain-dwarf_magi_male",magi_female_dwarf="mountain-dwarf_magi_female",magi_male_human="human_magi_male",magi_female_human="human_magi_female"}
    local dir = C_Character.GetModelDir() or ""
    W.portrait:SetTexture("packages/ui/rpg/portraits/portrait_" .. (stems[dir] or dir) .. ".png")

    for slot, c in pairs(W.slots) do
        if (C_Character.GetEqName(slot) or "(empty)") ~= "(empty)" then
            c:SetTexture(C_Character.GetEqCell(slot)
                or "packages/ui/rpg/slots/slot_glass.png")
        elseif slot == "offhand" then
            -- slotbg_offhand.png is fully transparent (no ghost
            -- art yet); the plain slot box is the empty off-hand.
            c:SetTexture("packages/ui/rpg/slots/slot_glass.png")
        else
            c:SetTexture("packages/ui/rpg/slots/slotbg_" .. slot .. ".png")
        end
    end

    local left = {
        C_Character.GetAttrName(0) .. ": " .. C_Character.GetAttr(0),
        C_Character.GetAttrName(1) .. ": " .. C_Character.GetAttr(1),
        C_Character.GetAttrName(2) .. ": " .. C_Character.GetAttr(2),
        "Max HP: " .. C_Player.GetMaxHP(),
    }
    local right = {
        C_Character.GetAttrName(3) .. ": " .. C_Character.GetAttr(3),
        C_Character.GetAttrName(4) .. ": " .. C_Character.GetAttr(4),
        C_Character.GetAttrName(5) .. ": " .. C_Character.GetAttr(5),
        "Max Mana: " .. C_Player.GetMaxMana(),
    }
    -- Two stat columns centered as one measured group.
    local lw, rw = 0, 0
    for i = 1, 4 do
        lw = math.max(lw, UITextWidth(left[i], 0.68))
        rw = math.max(rw, UITextWidth(right[i], 0.68))
    end
    local groupX = (PANEL_W - (lw + 2.4 + rw)) / 2
    W.statColL:SetSize(lw, 4 * 0.70)
    place(W.statColL, panel, groupX, STATS_Y + 0.95)
    W.statColR:SetSize(rw, 4 * 0.70)
    place(W.statColR, panel, groupX + lw + 2.4, STATS_Y + 0.95)
    for i = 1, 4 do
        local y = (i - 1) * 0.70
        W.statL[i]:SetFitWidth(lw / 0.68 + 0.4)
        W.statR[i]:SetFitWidth(rw / 0.68 + 0.4)
        W.statL[i]:SetText(left[i])
        place(W.statL[i], W.statColL, 0, y)
        W.statR[i]:SetText(right[i])
        place(W.statR[i], W.statColR, 0, y)
    end

    local gear = C_Character.GetGearLine() or ""
    if gear ~= "" then
        local line = "Gear: " .. gear
        W.gearLine:SetText(line)
        center(W.gearLine, line, 0.62, STATS_Y + 0.95 + 4 * 0.70)
        W.gearLine:SetVisible(true)
    else
        W.gearLine:SetVisible(false)
    end

    local tabY = PANEL_H - 3.47
    local spellsOpen = tonumber(C_Engine.GetCVar("rpgshowspells")) == 1
    local pw = UITextWidth("Primary", 0.8)
    local sepw = UITextWidth("|", 0.8)
    local sw = spellsOpen and UITextWidth("Spells", 0.8)
        or UIContainer.buttonWidth("Spells", 0.8)
    local tabX = (PANEL_W - (pw + 0.7 + sepw + 0.7 + sw)) / 2
    place(W.primaryTab, panel, tabX, tabY)
    place(W.tabSep, panel, tabX + pw + 0.7, tabY)
    if spellsOpen then
        place(W.spellsTab, panel, tabX + pw + 0.7 + sepw + 0.7, tabY)
        W.spellsTab:SetVisible(true)
        W.spellsBtn:SetVisible(false)
    else
        place(W.spellsBtn, panel, tabX + pw + 0.7 + sepw + 0.7, tabY)
        W.spellsTab:SetVisible(false)
        W.spellsBtn:SetVisible(true)
    end

    local footY = PANEL_H - 1.75
    if tip then
        local detail = (SLOT_LABEL[tip] or tip) .. " | "
            .. (C_Character.GetEqStat(tip) or "")
        local value = C_Character.GetEqValue(tip)
        if value > 0 then detail = detail .. " | Value " .. value end
        W.tipIcon:SetTexture(C_Character.GetEqCell(tip)
            or "packages/ui/rpg/slots/slot_glass.png")
        place(W.tipIcon, panel, MARGIN + 0.2, footY - 0.235) -- centered on tipCol
        W.tipIcon:SetVisible(true)
        place(W.tipCol, panel, MARGIN + 2.8, footY - 0.32) -- bottom at interior edge
        W.tipCol:SetVisible(true)
        W.tipName:SetText(C_Character.GetEqName(tip) or "")
        place(W.tipName, W.tipCol, 0, 0)
        W.tipName:SetVisible(true)
        W.tipDetail:SetText(detail)
        place(W.tipDetail, W.tipCol, 0, 0.72) -- below name rect (0.7 high); 0.62 overlapped
        W.tipDetail:SetVisible(true)
        W.hint:SetVisible(false)
    else
        W.tipIcon:SetVisible(false)
        W.tipCol:SetVisible(false)
        W.tipName:SetVisible(false)
        W.tipDetail:SetVisible(false)
        center(W.hint, "Click an equipped item to unequip it.", 0.75, footY)
        W.hint:SetVisible(true)
    end
    record_event("refresh tip=" .. (tip or "none"), spellsOpen and 1 or 0)
end

local built = false

function open_frame_character()
    if not built then
        build()
        built = true
    end
    -- Floating-panel sync: the spells panel cannot be open alongside
    -- this one (single retained panel), so a set flag here is stale
    -- (closed by Escape / replaced), exactly the CubeScript reset.
    if tonumber(C_Engine.GetCVar("rpgshowspells")) == 1 then
        exec("rpgshowspells = 0")
    end
    -- Same sync request rpgcharacter made on open.
    exec("rpgcharreq")
    lastSig = nil
    local count = OpenFramePanel("LuaCharacterPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_character()
end
