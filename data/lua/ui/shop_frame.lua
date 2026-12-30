-- shop_frame.lua: retained-mode vendor shops (Ed, Dec 11 2026,
-- next Lua menu after social/journal/inventory/character).
-- Measured layout, one panel for both vendors.
--
-- The CubeScript `newgui rpgvendor` / `newgui rpgvendor_pvp`
-- definitions stay INTACT in data/menus/rpg.cfg; this panel
-- replaces the entry points (rpgvendoropen / rpgvendor_pvpopen now
-- call lua_ui_frame_shop / lua_ui_frame_shop_pvp, still setting
-- rpg_atvendor = 1 first), the social/journal precedent. Data
-- reads go through C_Player.GetClass and C_Inventory.GetMoney /
-- GetEmbers (thin wrappers over rpgclass/rpgmoney/rpgembers).
-- Actions execute the exact commands the CubeScript shops
-- executed: rpgbuy <item> on a buy click, lua_ui_frame_inventory
-- on Glimmer's Open Inventory to Sell, and rpg_atvendor = 0 +
-- close on X / Close Shop. No protocol change.
--
-- Stock, labels, prices and class filtering are copied exactly
-- from the CubeScript menus: Glimmer universal + class set,
-- Blasque class set only, unknown class fails closed at Blasque.
-- Panel height sizes to the measured row count, so Blasque's
-- short list leaves no empty lower panel.

local PANEL_W = 37
local MARGIN = 2.5 -- glass inset (was steel 4.0)
local COL_W = PANEL_W - 2 * MARGIN -- 32
local MAX_ROWS = 12
local ROW_H = 1.02
local LIST_Y = 6.2

local panel = nil
local W = {}
local vendor = 0 -- 0 Glimmer, 1 Blasque
local lastSig = nil
local lastCheck = 0

local function exec(s) C_Engine.Execute(s) end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function shop_lastevent()
    if panel then
        engine.execute('echo "SHOP-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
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
    f:SetFitWidth(UITextWidth(text, scale) / scale + 0.4)
    UIContainer.centerText(panel, f, text, scale,
        { y = y, width = PANEL_W })
end

local function close_shop()
    record_event("close", vendor)
    exec("rpg_atvendor = 0")
    CloseFramePanel()
end

local function stock(class)
    local rows = {}
    local function add(label, id) rows[#rows + 1] = { label, id } end
    if vendor == 0 then
        add("Puglin Stick - 10c", "puglin_stick")
        add("Copper Necklace - 15c", "copper_necklace")
        add("Copper Ring - 12c", "copper_ring")
        add("Silver Ring - 18c", "silver_ring")
        add("Cape - 20c", "cape")
        if class == "Warrior" then
            add("Vanguard Plate Pauldrons - 50c", "vanguard_plate_pauldrons")
            add("Imp Mace - 60c", "imp_mace")
            add("Warrior Sword - 60c", "warrior_sword")
            add("Vanguard Plate Helm - 25c", "vanguard_plate_helm")
            add("Vanguard Plate Tunic - 45c", "vanguard_plate_tunic")
            add("Vanguard Plate Leggings - 25c", "vanguard_plate_leggings")
            add("Vanguard Plate Boots - 20c", "vanguard_plate_boots")
        else
            add("Pauldron - 50c", "pauldron")
            if class == "Ranger" then
                add("Wooden Bow - 25c", "wooden_bow")
                add("Ranger Tunic - 30c", "ranger_tunic")
                add("Ranger Pants - 15c", "ranger_pants")
                add("Ranger Boots - 12c", "ranger_boots")
            elseif class == "Magi" then
                add("Wooden Staff - 25c", "wooden_staff")
                add("Cloth Helm - 15c", "cloth_helm")
                add("Classic Magi Robe - 30c", "classic_magi_robe")
                add("Classic Magi Tunic - 15c", "classic_magi_tunic")
                add("Classic Magi Shoes - 12c", "classic_magi_shoes")
            end
        end
    elseif class == "Magi" then
        add("Ember Talon Band - 2500 Embers", "pvp_magi_ring")
        add("Talon's Ember Pendant - 5000 Embers", "pvp_magi_necklace")
        add("Ember Stride Boots - 10000 Embers", "pvp_magi_boots")
        add("Liber Umbrarum - 10000 Embers", "pvp_magi_book")
        add("The Gilded Talon - 20000 Embers", "pvp_magi_staff")
    elseif class == "Warrior" then
        add("Thornband - 2500 Embers", "pvp_warrior_ring")
        add("Duskthorn Chain - 5000 Embers", "pvp_warrior_necklace")
        add("Thorn Treads - 10000 Embers", "pvp_warrior_boots")
        add("Duskthorn Aegis - 10000 Embers", "pvp_warrior_shield")
        add("Duskthorn - 20000 Embers", "pvp_warrior_sword")
    elseif class == "Ranger" then
        add("Marrow Band - 2500 Embers", "pvp_ranger_ring")
        add("Bonestring Charm - 5000 Embers", "pvp_ranger_necklace")
        add("Pale Striders - 10000 Embers", "pvp_ranger_boots")
        add("Marrowstring - 20000 Embers", "pvp_ranger_bow")
    end
    return rows
end

local function build()
    panel = CreateFrame("Frame", "LuaShopPanel", UIParent)
    panel:SetSize(PANEL_W, 16)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        if millis - lastCheck >= 250 then
            lastCheck = millis
            refresh_shop()
        end
    end)

    W.title = UITheme.header(panel, "LuaShopTitle", "",
        "LuaShopClose", close_shop)

    W.greeting = mktext(panel, "LuaShopGreeting", 0.85, UITheme.color.muted)
    local divider = CreateFrame("Rect", "LuaShopDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 3.3)

    W.coin = mktext(panel, "LuaShopCoin", 0.9, UITheme.color.text)
    place(W.coin, panel, MARGIN, 3.6)
    local divider2 = CreateFrame("Rect", "LuaShopDivider2", panel)
    divider2:SetSize(COL_W, 0.08)
    divider2:SetFillColor(0x3A3A4A)
    place(divider2, panel, MARGIN, 4.7)

    W.buyHead = mktext(panel, "LuaShopBuyHead", 0.9, UITheme.color.text)
    place(W.buyHead, panel, MARGIN, 5.0)

    W.rows = {}
    for i = 1, MAX_ROWS do
        local b = CreateFrame("Button", "LuaShopBuy" .. i, panel)
        b:SetTextScale(0.72)
        b:SetColor(UITheme.color.white)
        b:SetScript("OnClick", function(self)
            local id = self:GetState("item", "")
            if id == "" then return end
            record_event("buy", id)
            exec("rpgbuy " .. id)
            lastSig = nil
        end)
        place(b, panel, MARGIN, LIST_Y + (i - 1) * ROW_H)
        W.rows[i] = b
    end

    W.empty = mktext(panel, "LuaShopEmpty", 0.8, UITheme.color.muted)
    W.note = mktext(panel, "LuaShopNote", 0.72, UITheme.color.faint)

    W.invBtn = CreateFrame("Button", "LuaShopInventory", panel)
    W.invBtn:SetText("Open Inventory to Sell")
    W.invBtn:SetTextScale(0.72)
    W.invBtn:SetColor(UITheme.color.white)
    W.invBtn:SetFillColor(UITheme.button.mainFill)
    W.invBtn:SetScript("OnClick", function()
        record_event("inventory", 1)
        exec("lua_ui_frame_inventory")
    end)

    W.closeBtn = CreateFrame("Button", "LuaShopCloseShop", panel)
    W.closeBtn:SetText("Close Shop")
    W.closeBtn:SetTextScale(0.72)
    W.closeBtn:SetColor(UITheme.color.white)
    W.closeBtn:SetScript("OnClick", close_shop)
end

function refresh_shop()
    if not panel then return end
    local class = C_Player.GetClass() or ""
    local coin = vendor == 0
        and ("Your coin: " .. (C_Inventory.GetMoney() or ""))
        or ("Your Embers: " .. C_Inventory.GetEmbers())
    local sig = vendor .. "\30" .. class .. "\30" .. coin
    if sig == lastSig then return end
    lastSig = sig

    local name = vendor == 0 and "Glimmer" or "Blasque"
    local title = name .. "'s Wares"
    W.title:SetText(title)

    local greeting = vendor == 0
        and "Shiny things for shiny coins!"
        or "Ember-forged gear for the arena."
    W.greeting:SetText(greeting)
    center(W.greeting, greeting, 0.85, 2.3) -- below glass title

    W.coin:SetText(coin)
    W.coin:SetFitWidth(UITextWidth(coin, 0.9) / 0.9 + 0.4)
    W.buyHead:SetText("Buy from " .. name .. " (click to buy):")

    local rows = stock(class)
    -- Ed, Dec 16: buy buttons are only as long as the longest label
    -- in this vendor's current list, centered as one column. The
    -- same measured width serves Glimmer and Blasque.
    local buyW = 0
    for _, row in ipairs(rows) do
        buyW = math.max(buyW, UIContainer.buttonWidth(row[1], 0.72))
    end
    buyW = math.min(buyW, COL_W)
    local buyX = (PANEL_W - buyW) / 2
    for i = 1, MAX_ROWS do
        local b = W.rows[i]
        if rows[i] then
            b:SetText(rows[i][1])
            b:SetMinWidth(buyW)
            place(b, panel, buyX, LIST_Y + (i - 1) * ROW_H)
            b:SetState("item", rows[i][2])
            b:SetVisible(true)
        else
            b:SetState("item", "")
            b:SetVisible(false)
        end
    end

    local listBottom = LIST_Y + math.max(#rows, 1) * ROW_H
    if #rows == 0 then
        local msg = "Your class is unknown, so no wares are shown."
        W.empty:SetText(msg)
        center(W.empty, msg, 0.8, LIST_Y + 0.1)
        W.empty:SetVisible(true)
    else
        W.empty:SetVisible(false)
    end

    local note = vendor == 0
        and "Sell via inventory (half value)."
        or "PvP gear only reduces damage from players."
    W.note:SetText(note)
    center(W.note, note, 0.72, listBottom + 0.25)

    local footY = listBottom + 1.15
    if vendor == 0 then
        UIContainer.centerRow(panel, {
            { frame = W.invBtn,
              w = UIContainer.buttonWidth("Open Inventory to Sell", 0.72) },
            { frame = W.closeBtn,
              w = UIContainer.buttonWidth("Close Shop", 0.72) },
        }, { y = footY, spacing = 1.2, width = PANEL_W })
        W.invBtn:SetVisible(true)
    else
        UIContainer.centerRow(panel, {
            { frame = W.closeBtn,
              w = UIContainer.buttonWidth("Close Shop", 0.72) },
        }, { y = footY, spacing = 1.2, width = PANEL_W })
        W.invBtn:SetVisible(false)
    end
    panel:SetSize(PANEL_W, footY + 1.8) -- buttons clear glass bottom edge
end

local built = false

local function open_shop(v)
    vendor = v
    if not built then
        build()
        built = true
    end
    lastSig = nil
    local count = OpenFramePanel("LuaShopPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_shop()
end

function open_frame_shop() open_shop(0) end
function open_frame_shop_pvp() open_shop(1) end
