-- craft_frame.lua: retained-mode crafting window (Ed, Dec 11 2026,
-- next Lua menu after social/journal/inventory/character/shop/clan).
-- Measured layout, Craft | Recipes tabs.
--
-- The CubeScript `newgui rpgcraft` definition stays INTACT in
-- data/menus/rpg.cfg; this panel replaces the entry points
-- (rpgcraft / rpgcraftopen in client.cpp now sync, then call
-- lua_ui_frame_craft; the craft send/refuse re-show also lands
-- here so the window stays open, the .34 rule). Data reads go
-- through C_Craft (slot name/icon, result line, recipe lines) and
-- C_Inventory (count/name/num/type), thin wrappers over the
-- existing rpgcraft*/rpginv*/rpg_recipe* ICOMMANDs. Actions
-- execute the exact commands the CubeScript window executed:
-- rpgcraftclear N on a slot click, rpgcraftadd N on Add,
-- rpgcraftsend on Craft, "rpgcraftrecipe N; rpg_crafttab = 0" on
-- a recipe Craft, rpg_crafttab = N on tab switch. Material
-- combination and discovered-only Recipes are unchanged;
-- failed combinations still cost nothing (server rule, footer
-- kept). No protocol change.
--
-- Panel height sizes to the tab: Craft carries the fixed slot /
-- action section over a scrolling Materials+Gear list, Recipes
-- is a scrolling list of discovered recipes only.

local PANEL_W = 41
local MARGIN = 3.5 -- glass inset plus scroll clearance (was steel 5.0)
local COL_W = PANEL_W - 2 * MARGIN -- 34
local MAX_ROWS = 50   -- inventory is 48 fixed slots
local MAX_RECIPES = 64
local ROW_H = 0.95
local LIST_Y = 11.2
local LIST_H = 7.6
local RECIPE_Y = 4.5
local RECIPE_H = 11.4

local panel = nil
local W = {}
local tab = 0 -- 0 Craft, 1 Recipes (mirrors rpg_crafttab)
local lastSig = nil
local lastCheck = 0

local function exec(s) C_Engine.Execute(s) end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function craft_lastevent()
    if panel then
        engine.execute('echo "CRAFT-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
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
    f:SetColor(color or UITheme.color.text)
    return f
end

local function center(f, text, scale, y)
    -- Fit bound is in panel FONTW (ui_frame.h SetFitWidth): cap at the
    -- content column so a long result line scales down inside the
    -- frame instead of running past it, and center by the FITTED
    -- width (centering by the natural width would push a fitted
    -- line left of center).
    local w = math.min(UITextWidth(text, scale), COL_W)
    f:SetText(text)
    f:SetFitWidth(COL_W)
    place(f, panel, (PANEL_W - w) / 2, y)
end

local function mkbtn(parent, name, text, scale, fill, onclick)
    local b = CreateFrame("Button", name, parent)
    b:SetText(text)
    b:SetTextScale(scale)
    b:SetColor(UITheme.color.white)
    if fill then b:SetFillColor(fill) end
    b:SetScript("OnClick", function(self, value)
        record_event(name, value)
        onclick(self)
    end)
    return b
end

local function set_tab(n)
    tab = n
    exec("rpg_crafttab = " .. n)
    lastSig = nil
    refresh_craft()
end

local function build()
    panel = CreateFrame("Frame", "LuaCraftPanel", UIParent)
    panel:SetSize(PANEL_W, 20)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        if millis - lastCheck >= 250 then
            lastCheck = millis
            refresh_craft()
        end
    end)

    W.title = UITheme.header(panel, "LuaCraftTitle", "Crafting",
        "LuaCraftClose", function() CloseFramePanel() end)

    W.tabCraft = mkbtn(panel, "LuaCraftTabCraft", "Craft", 0.8, nil,
        function() set_tab(0) end)
    W.tabSep = mktext(panel, "LuaCraftTabSep", 0.8, UITheme.color.faint)
    W.tabSep:SetText("|")
    W.tabRecipes = mkbtn(panel, "LuaCraftTabRecipes", "Recipes", 0.8, nil,
        function() set_tab(1) end)

    local divider = CreateFrame("Rect", "LuaCraftDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 3.25)

    -- Craft tab fixed section.
    W.instr = mktext(panel, "LuaCraftInstr", 0.72, UITheme.color.text)
    W.slots = {}
    W.slotNames = {}
    for i = 0, 1 do
        local img = CreateFrame("Image", "LuaCraftSlot" .. i, panel)
        img:SetSize(3.6, 1.8)
        img:SetColor(0xFFFFFF)
        img:SetState("slot", tostring(i))
        img:SetScript("OnClick", function(self)
            local s = self:GetState("slot", "0")
            record_event("clear", s)
            exec("rpgcraftclear " .. s)
            lastSig = nil
            refresh_craft()
        end)
        W.slots[i] = img
        W.slotNames[i] = mktext(panel, "LuaCraftSlotName" .. i, 0.72,
            UITheme.color.white)
    end
    W.plus = mktext(panel, "LuaCraftPlus", 0.72, UITheme.color.muted)
    W.plus:SetText("+")
    W.hint = mktext(panel, "LuaCraftHint", 0.72, UITheme.color.muted)
    W.craftBtn = mkbtn(panel, "LuaCraftSend", "Craft", 0.72,
        UITheme.button.mainFill, function()
            record_event("send", 1)
            exec("rpgcraftsend")
            lastSig = nil
        end)
    W.result = mktext(panel, "LuaCraftResult", 0.72, UITheme.color.text)
    W.failed = mktext(panel, "LuaCraftFailed", 0.72, UITheme.color.muted)

    -- Materials + Gear scrolling list (one list, two sections,
    -- as the CubeScript guiscroll held both).
    W.list = CreateFrame("ScrollList", "LuaCraftList", panel)
    W.list:SetSize(COL_W, LIST_H)
    W.list:SetStrata("medium")
    place(W.list, panel, MARGIN, LIST_Y)
    W.matHead = mktext(W.list, "LuaCraftMatHead", 0.85, UITheme.color.title)
    W.gearHead = mktext(W.list, "LuaCraftGearHead", 0.85, UITheme.color.title)
    W.matEmpty = mktext(W.list, "LuaCraftMatEmpty", 0.72, UITheme.color.faint)
    W.gearEmpty = mktext(W.list, "LuaCraftGearEmpty", 0.72, UITheme.color.faint)
    W.rows = {}
    for i = 1, MAX_ROWS do
        local t = mktext(W.list, "LuaCraftRowName" .. i, 0.72,
            UITheme.color.white)
        local b = mkbtn(W.list, "LuaCraftAdd" .. i, "Add", 0.72, nil,
            function(self)
                local idx = self:GetState("index", "-1")
                record_event("add", idx)
                exec("rpgcraftadd " .. idx)
                lastSig = nil
                refresh_craft()
            end)
        W.rows[i] = { name = t, add = b }
    end

    -- Recipes tab.
    W.recHead = mktext(panel, "LuaCraftRecHead", 0.85, UITheme.color.title)
    W.recEmpty = mktext(panel, "LuaCraftRecEmpty", 0.72, UITheme.color.faint)
    W.recList = CreateFrame("ScrollList", "LuaCraftRecipeList", panel)
    W.recList:SetSize(COL_W, RECIPE_H)
    W.recList:SetStrata("medium")
    place(W.recList, panel, MARGIN, RECIPE_Y)
    W.recRows = {}
    for i = 1, MAX_RECIPES do
        local t = mktext(W.recList, "LuaCraftRecipeLine" .. i, 0.72,
            UITheme.color.white)
        local b = mkbtn(W.recList, "LuaCraftRecipeCraft" .. i, "Craft",
            0.72, UITheme.button.mainFill, function(self)
                local idx = self:GetState("index", "-1")
                record_event("recipe", idx)
                exec("rpgcraftrecipe " .. idx .. "; rpg_crafttab = 0")
                tab = 0
                lastSig = nil
                refresh_craft()
            end)
        W.recRows[i] = { line = t, craft = b }
    end
end

local function signature()
    local parts = { tab }
    for i = 0, 1 do
        parts[#parts + 1] = C_Craft.GetSlotName(i) or ""
        parts[#parts + 1] = C_Craft.GetSlotIcon(i) or ""
    end
    parts[#parts + 1] = C_Craft.GetResultHas()
    parts[#parts + 1] = C_Craft.GetResult() or ""
    local n = C_Inventory.GetCount()
    parts[#parts + 1] = n
    for i = 0, n - 1 do
        local ty = C_Inventory.GetType(i)
        if ty == 1 or ty == 3 then
            parts[#parts + 1] = i .. ":" .. ty .. ":"
                .. (C_Inventory.GetName(i) or "") .. "x"
                .. C_Inventory.GetNum(i)
        end
    end
    local rn = C_Craft.GetRecipeLines()
    parts[#parts + 1] = rn
    for i = 0, rn - 1 do
        parts[#parts + 1] = C_Craft.GetRecipeLine(i) or ""
    end
    return table.concat(parts, "\30")
end

local function show_craft_widgets(v)
    W.instr:SetVisible(v)
    for i = 0, 1 do
        W.slots[i]:SetVisible(v)
        W.slotNames[i]:SetVisible(v)
    end
    W.plus:SetVisible(v)
    W.hint:SetVisible(v)
    W.craftBtn:SetVisible(v)
    W.failed:SetVisible(v)
    W.list:SetVisible(v)
    if not v then W.result:SetVisible(false) end
end

local function show_recipe_widgets(v)
    W.recHead:SetVisible(v)
    W.recList:SetVisible(v)
    if not v then W.recEmpty:SetVisible(false) end
end

function refresh_craft()
    if not panel then return end
    local sig = signature()
    if sig == lastSig then return end
    lastSig = sig

    -- Tabs centered as a measured group, active gold.
    local cw = UIContainer.buttonWidth("Craft", 0.8)
    local rw = UIContainer.buttonWidth("Recipes", 0.8)
    local sw = UITextWidth("|", 0.8)
    local total = cw + 0.8 + sw + 0.8 + rw
    local tx = (PANEL_W - total) / 2
    place(W.tabCraft, panel, tx, 2.35)
    place(W.tabSep, panel, tx + cw + 0.8, 2.35)
    place(W.tabRecipes, panel, tx + cw + 0.8 + sw + 0.8, 2.35)
    W.tabCraft:SetColor(tab == 0 and UITheme.color.title
        or UITheme.color.white)
    W.tabRecipes:SetColor(tab == 1 and UITheme.color.title
        or UITheme.color.white)

    if tab == 0 then
        show_recipe_widgets(false)
        show_craft_widgets(true)
        center(W.instr, "Pick a gear piece and a material.", 0.72, 3.55)

        -- Slots centered as a pair with + between. The pair is spread
        -- wide enough for the names under the icons: at the old 2.2
        -- gap the slot centers sat 5.8 FONTW apart, so ore + ore
        -- ("Copper Ore" measures 7.09 FONTW at 0.72 in Cinzel, 5.49
        -- in Oswald) ran together across the + and the row emitter
        -- logged a LuaCraftSlotName overlap-clamp. Centers are now
        -- 10 FONTW apart and each name is fit-capped at 8.6 FONTW
        -- (panel units, ui_frame.h SetFitWidth), so a longer gear
        -- name scales down inside its own half instead of reaching
        -- the + (0.43 FONTW clear each side at the cap) or its
        -- neighbour. Placement centers by the fitted width.
        local slotW, gap, nameW = 3.6, 6.4, 8.6
        local sx = (PANEL_W - (slotW * 2 + gap)) / 2
        for i = 0, 1 do
            local x = sx + i * (slotW + gap)
            W.slots[i]:SetTexture(C_Craft.GetSlotIcon(i)
                or "packages/ui/rpg/slots/slot_glass.png")
            place(W.slots[i], panel, x, 4.45)
            local name = C_Craft.GetSlotName(i) or "(empty)"
            local nw = math.min(UITextWidth(name, 0.72), nameW)
            W.slotNames[i]:SetText(name)
            W.slotNames[i]:SetFitWidth(nameW)
            place(W.slotNames[i], panel, x + (slotW - nw) / 2, 6.4)
        end
        place(W.plus, panel, sx + slotW + (gap - UITextWidth("+", 0.72)) / 2,
            6.4)

        center(W.hint,
            "Click a slot to clear it.",
            0.72, 7.35)
        UIContainer.centerRow(panel, {
            { frame = W.craftBtn,
              w = UIContainer.buttonWidth("Craft", 0.72) },
        }, { y = 8.25, spacing = 1.2, width = PANEL_W })

        if C_Craft.GetResultHas() == 1 then
            local res = C_Craft.GetResult() or ""
            center(W.result, res, 0.72, 9.45)
            W.result:SetColor(C_Craft.GetResultOk() == 1
                and UITheme.color.title or UITheme.color.muted)
            W.result:SetVisible(true)
        else
            W.result:SetVisible(false)
        end
        center(W.failed, "Failed combinations cost nothing.", 0.72, 10.25)

        -- Materials (type 3) then Gear (type 1), inventory order.
        local ri, y = 0, 0
        local function section(head, headText, empty, ty)
            head:SetText(headText)
            place(head, W.list, 0, y)
            head:SetVisible(true)
            y = y + 1.05
            local any = false
            local n = C_Inventory.GetCount()
            for i = 0, n - 1 do
                if C_Inventory.GetType(i) == ty and ri < MAX_ROWS then
                    any = true
                    ri = ri + 1
                    local row = W.rows[ri]
                    local label = (C_Inventory.GetName(i) or "")
                        .. " x" .. C_Inventory.GetNum(i)
                    row.name:SetText(label)
                    place(row.name, W.list, 0.4, y)
                    row.name:SetVisible(true)
                    local bw = UIContainer.buttonWidth("Add", 0.72)
                    place(row.add, W.list, COL_W - bw, y)
                    row.add:SetState("index", tostring(i))
                    row.add:SetVisible(true)
                    y = y + ROW_H
                end
            end
            if not any then
                empty:SetText("(none)")
                place(empty, W.list, 0.4, y)
                empty:SetVisible(true)
                y = y + ROW_H
            else
                empty:SetVisible(false)
            end
            y = y + 0.35
        end
        section(W.matHead, "Materials:", W.matEmpty, 3)
        section(W.gearHead, "Gear:", W.gearEmpty, 1)
        for i = ri + 1, MAX_ROWS do
            W.rows[i].name:SetVisible(false)
            W.rows[i].add:SetVisible(false)
        end
        panel:SetSize(PANEL_W, LIST_Y + LIST_H + 1.3)
        record_event("refresh tab=0 rows", ri)
    else
        show_craft_widgets(false)
        show_recipe_widgets(true)
        W.recHead:SetText("Discovered recipes:")
        place(W.recHead, panel, MARGIN, 3.55)
        local rn = C_Craft.GetRecipeLines()
        if rn == 0 then
            center(W.recEmpty, "No recipes discovered yet.", 0.72, 5.1)
            W.recEmpty:SetVisible(true)
            W.recList:SetVisible(false)
            panel:SetSize(PANEL_W, 7.6)
        else
            W.recEmpty:SetVisible(false)
            local y = 0
            for i = 0, rn - 1 do
                if i < MAX_RECIPES then
                    local row = W.recRows[i + 1]
                    row.line:SetText(C_Craft.GetRecipeLine(i) or "")
                    place(row.line, W.recList, 0.4, y)
                    row.line:SetVisible(true)
                    place(row.craft, W.recList, 0.4, y + 0.85)
                    row.craft:SetState("index", tostring(i))
                    row.craft:SetVisible(true)
                    y = y + 1.95
                end
            end
            local listH = math.min(math.max(y, 2.0), RECIPE_H)
            W.recList:SetSize(COL_W, listH)
            panel:SetSize(PANEL_W, RECIPE_Y + listH + 1.3)
        end
        for i = rn + 1, MAX_RECIPES do
            W.recRows[i].line:SetVisible(false)
            W.recRows[i].craft:SetVisible(false)
        end
        record_event("refresh tab=1 recipes", rn)
    end
end

local built = false

function open_frame_craft()
    if not built then
        build()
        built = true
    end
    lastSig = nil
    local count = OpenFramePanel("LuaCraftPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_craft()
end
