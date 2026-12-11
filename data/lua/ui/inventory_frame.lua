-- inventory_frame.lua: retained-mode Inventory panel (Ed, Dec 11 2026,
-- next Lua menu after social/journal). Measured layout, 8x6 grid.
--
-- The CubeScript `newgui rpginv` definition stays INTACT in
-- data/menus/rpg.cfg; this panel replaces the entry point
-- (lua_ui_frame_inventory: I key, shop Open Inventory button), the
-- Spells/social/journal precedent. Data reads go through C_Inventory
-- (thin wrappers over rpginv*/rpgcell/rpginvstat/rpgmoney/rpgembers
-- and the guidrag* state). Actions execute the exact commands the
-- CubeScript window executed: rpginvreq on open (the N_RPG_INVL sync
-- half of rpginventory), rpgequip/rpguse/rpgdrop/rpgsell <item id>
-- on the action buttons, and rpginvmove <from> <to> on a
-- Shift+drag drop. No protocol change.
--
-- Behavior preserved from rpginv: 48 fixed slots (empty = no item
-- id), click toggles selection, hover tooltip after ~0.5 s locks to
-- the selection once clicked, Use for consumables (type 2) else
-- Equip (orange main action), Sell instead of Drop at a vendor
-- (rpg_atvendor), stack counts bottom-left in each cell, coin +
-- Embers line, Shift+drag move/swap/stack with the engine ghost
-- (guidragimage via SetDragAction; empty cells are drop targets
-- that never start a move), drag hint footer. Fixed panel size in
-- every state (detail zone reserved), so nothing reflows.
--
-- Layout: panel 40 wide, content column 36 at a 2 FONTW margin,
-- cells 3.9 x 1.95 (square in gui px), grid centered in the column.

local PANEL_W = 40
local PANEL_H = 22.2
local MARGIN = 2
local COL_W = PANEL_W - 2 * MARGIN -- 36
local COLS, ROWS = 8, 6
local CELL_W, CELL_H = 3.9, 1.95
local GAP_X, GAP_Y = 0.35, 0.3
local GRID_W = COLS * CELL_W + (COLS - 1) * GAP_X
local GRID_X = MARGIN + (COL_W - GRID_W) / 2
local GRID_Y = 3.5
local GRID_H = ROWS * CELL_H + (ROWS - 1) * GAP_Y
local DETAIL_Y = GRID_Y + GRID_H + 0.45
local SLOT_TEX = "packages/ui/rpg/slots/slot.png"

local panel = nil
local W = {}
local sel = -1
local hover = -1
local hoverSince = 0
local selPrev = -1
local lastMillis = 0
local lastSig = nil
local lastCheck = 0

local function exec(s) C_Engine.Execute(s) end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function inventory_lastevent()
    if panel then
        engine.execute('echo "INVENTORY-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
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

-- Parse a drag action ("rpgcellact N" / "rpgcellempty N").
local function parse_action(a)
    if not a or a == "" then return -1, false end
    local n = a:match("^rpgcellact (%d+)$")
    if n then return tonumber(n), false end
    n = a:match("^rpgcellempty (%d+)$")
    if n then return tonumber(n), true end
    return -1, false
end

-- Drag drop handling, the CubeScript rpginv logic verbatim in
-- outcome: outside grid cancels, empty source refused, same cell
-- no-op, otherwise guidefer rpginvmove (server places/swaps/stacks
-- and re-syncs). Runs from OnUpdate; the first read of state 3
-- clears it, so it fires once.
local function poll_drag()
    if C_Inventory.GetDragState() ~= 3 then return end
    local from, fromEmpty = parse_action(C_Inventory.GetDragFrom())
    local to = parse_action(C_Inventory.GetDragTo())
    if to < 0 and (C_Inventory.GetDragTo() or "") == "" then
        exec('echo "DRAG-CANCEL outside grid"')
    elseif fromEmpty or from >= C_Inventory.GetCount() then
        exec('echo "DRAG-REFUSED empty source ' .. from .. '"')
    elseif from == to then
        exec('echo "DRAG-NOOP same cell ' .. from .. '"')
    else
        exec('echo "DRAG-MOVE ' .. from .. ' -> ' .. to .. '"')
        -- Direct, not guidefer: OnUpdate already runs inside
        -- menuprocess's hardware-event scope, and guidefer scheduled
        -- from here would be wiped by menuprocess's updatelater
        -- shrink before it ever ran (proven headless Dec 11).
        exec("rpginvmove " .. from .. " " .. to)
        record_event("dragmove", from .. "->" .. to)
    end
    exec("guidragclear")
    lastSig = nil
end

local function build()
    panel = CreateFrame("Frame", "LuaInventoryPanel", UIParent)
    panel:SetSize(PANEL_W, PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        lastMillis = millis
        poll_drag()
        if millis - lastCheck >= 120 then
            lastCheck = millis
            refresh_inventory()
        end
    end)

    local title = CreateFrame("Title", "LuaInventoryTitle", panel)
    title:SetText("Inventory")
    title:SetTextScale(1.2)
    title:SetColor(UITheme.color.title)
    local tw = UITextWidth("Inventory", 1.2)
    place(title, panel, (PANEL_W - tw) / 2, 0.55)

    local xbtn = mkbtn(panel, "LuaInventoryClose", "X", 1.0, nil, function()
        CloseFramePanel()
    end)
    xbtn:ClearPoints()
    xbtn:SetPoint("TOPRIGHT", panel, "TOPRIGHT", -1.0, 0.55)

    W.money = mktext(panel, "LuaInventoryMoney", 0.7, UITheme.color.text)
    local divider = CreateFrame("Rect", "LuaInventoryDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 3.15)

    W.cells = {}
    for i = 0, COLS * ROWS - 1 do
        local c = CreateFrame("Image", "LuaInventoryCell" .. i, panel)
        c:SetSize(CELL_W, CELL_H)
        c:SetColor(0xFFFFFF)
        place(c, panel,
            GRID_X + (i % COLS) * (CELL_W + GAP_X),
            GRID_Y + math.floor(i / COLS) * (CELL_H + GAP_Y))
        c:SetState("idx", tostring(i))
        c:SetScript("OnClick", function(self)
            local idx = tonumber(self:GetState("idx", "-1"))
            -- Empty cells: plain click is a no-op (CubeScript rule).
            if (C_Inventory.GetId(idx) or "") == "" then return end
            if sel == idx then sel = -1 else sel = idx end
            record_event("select", sel)
            lastSig = nil
            refresh_inventory()
        end)
        c:SetScript("OnHover", function(self, value)
            local idx = tonumber(self:GetState("idx", "-1"))
            if value == 1 then
                if hover ~= idx then
                    hover = idx
                    hoverSince = lastMillis
                end
            elseif hover == idx then
                hover = -1
            end
        end)
        W.cells[i] = c
    end

    local divider2 = CreateFrame("Rect", "LuaInventoryDivider2", panel)
    divider2:SetSize(COL_W, 0.08)
    divider2:SetFillColor(0x3A3A4A)
    place(divider2, panel, MARGIN, DETAIL_Y - 0.25)

    W.tipIcon = CreateFrame("Image", "LuaInventoryTipIcon", panel)
    W.tipIcon:SetSize(3.6, 1.8)
    W.tipIcon:SetColor(0xFFFFFF)
    place(W.tipIcon, panel, MARGIN + 0.5, DETAIL_Y)
    W.tipName = mktext(panel, "LuaInventoryTipName", 0.7, UITheme.color.white)
    place(W.tipName, panel, MARGIN + 4.6, DETAIL_Y)
    W.tipStat = mktext(panel, "LuaInventoryTipStat", 0.55, UITheme.color.muted)
    place(W.tipStat, panel, MARGIN + 0.5, DETAIL_Y + 1.95)

    W.mainBtn = mkbtn(panel, "LuaInventoryMain", "Equip", 0.7,
        UITheme.button.mainFill, function()
            if sel < 0 then return end
            local id = C_Inventory.GetId(sel) or ""
            if id == "" then return end
            if C_Inventory.GetType(sel) == 2 then
                exec("rpguse " .. id)
            else
                exec("rpgequip " .. id)
            end
            sel = -1
            lastSig = nil
            refresh_inventory()
        end)
    W.secondBtn = mkbtn(panel, "LuaInventorySecond", "Drop", 0.7, nil,
        function()
            if sel < 0 then return end
            local id = C_Inventory.GetId(sel) or ""
            if id == "" then return end
            if tonumber(C_Engine.GetCVar("rpg_atvendor")) == 1 then
                exec("rpgsell " .. id)
            else
                exec("rpgdrop " .. id)
            end
            sel = -1
            lastSig = nil
            refresh_inventory()
        end)

    W.hint1 = mktext(panel, "LuaInventoryHint1", 0.62, UITheme.color.faint)
    W.hint2 = mktext(panel, "LuaInventoryHint2", 0.62, UITheme.color.faint)
    local h1 = "Hold Shift and drag to move attacks"
    local h2 = "on the action bar and items in your bags."
    W.hint1:SetText(h1)
    W.hint2:SetText(h2)
    UIContainer.centerText(panel, W.hint1, h1, 0.62,
        { y = PANEL_H - 1.55, width = PANEL_W })
    UIContainer.centerText(panel, W.hint2, h2, 0.62,
        { y = PANEL_H - 0.9, width = PANEL_W })
end

local function tip_index()
    -- Selection locks the tooltip; hover (after ~0.5 s) only when
    -- nothing is selected. A click resets the hover timer.
    if sel ~= selPrev then
        selPrev = sel
        hoverSince = lastMillis
    end
    if sel >= 0 then return sel end
    if hover >= 0 and lastMillis - hoverSince >= 500
        and (C_Inventory.GetId(hover) or "") ~= "" then
        return hover
    end
    return -1
end

local function signature(tip)
    local parts = {
        sel, tip, C_Inventory.GetDragState(),
        C_Inventory.GetDragPress() or "",
        C_Inventory.GetDragHover() or "",
        C_Inventory.GetMoney() or "", C_Inventory.GetEmbers(),
        tostring(C_Engine.GetCVar("rpg_atvendor")),
    }
    for i = 0, COLS * ROWS - 1 do
        parts[#parts + 1] = C_Inventory.GetId(i) or ""
        parts[#parts + 1] = C_Inventory.GetNum(i)
    end
    return table.concat(parts, "\30")
end

function refresh_inventory()
    if not panel then return end
    if sel >= 0 and (C_Inventory.GetId(sel) or "") == "" then sel = -1 end
    local tip = tip_index()
    local sig = signature(tip)
    if sig == lastSig then return end
    lastSig = sig

    local money = "Coin: " .. (C_Inventory.GetMoney() or "")
        .. " Embers: " .. C_Inventory.GetEmbers()
    W.money:SetText(money)
    UIContainer.centerText(panel, W.money, money, 0.7,
        { y = 2.25, width = PANEL_W })

    local dragState = C_Inventory.GetDragState()
    local dragFrom = parse_action(C_Inventory.GetDragPress())
    local dragHover = parse_action(C_Inventory.GetDragHover())
    for i = 0, COLS * ROWS - 1 do
        local c = W.cells[i]
        local id = C_Inventory.GetId(i) or ""
        if id ~= "" then
            c:SetDragAction("rpgcellact " .. i)
            if dragState == 2 and i == dragFrom then
                c:SetTexture(SLOT_TEX)
                c:SetText("")
            else
                local tex = C_Inventory.GetCell(i) or SLOT_TEX
                if i == sel or (dragState == 2 and i == dragHover) then
                    tex = tex:gsub("cell_", "cell_sel_", 1)
                end
                c:SetTexture(tex)
                c:SetText("x" .. C_Inventory.GetNum(i))
            end
        else
            c:SetDragAction("rpgcellempty " .. i)
            c:SetTexture(SLOT_TEX)
            c:SetText("")
        end
    end

    if tip >= 0 then
        W.tipIcon:SetTexture(C_Inventory.GetCell(tip) or SLOT_TEX)
        W.tipIcon:SetVisible(true)
        W.tipName:SetText(C_Inventory.GetName(tip) or "")
        W.tipName:SetVisible(true)
        W.tipStat:SetText(C_Inventory.GetStat(tip) or "")
        W.tipStat:SetVisible(true)
    else
        W.tipIcon:SetVisible(false)
        W.tipName:SetVisible(false)
        W.tipStat:SetVisible(false)
    end

    if tip >= 0 and tip == sel then
        local mainText = C_Inventory.GetType(sel) == 2 and "Use" or "Equip"
        local secondText = tonumber(C_Engine.GetCVar("rpg_atvendor")) == 1
            and "Sell" or "Drop"
        W.mainBtn:SetText(mainText)
        W.secondBtn:SetText(secondText)
        UIContainer.centerRow(panel, {
            { frame = W.mainBtn, w = UIContainer.buttonWidth(mainText, 0.7) },
            { frame = W.secondBtn, w = UIContainer.buttonWidth(secondText, 0.7) },
        }, { y = DETAIL_Y + 1.95, spacing = 1.2, width = PANEL_W })
        W.mainBtn:SetVisible(true)
        W.secondBtn:SetVisible(true)
    else
        W.mainBtn:SetVisible(false)
        W.secondBtn:SetVisible(false)
    end
    record_event("refresh sel=" .. sel .. " tip=" .. tip, dragState)
end

local built = false

function open_frame_inventory()
    if not built then
        build()
        built = true
    end
    -- Same sync request rpginventory made on open.
    exec("rpginvreq")
    lastSig = nil
    local count = OpenFramePanel("LuaInventoryPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_inventory()
end
