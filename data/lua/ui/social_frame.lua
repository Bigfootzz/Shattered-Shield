-- social_frame.lua: retained-mode Social panel (Ed, Dec 11 2026:
-- "work on the Lua menus now"; the CubeScript window "still screams
-- CubeScript" even after the overflow fix). First proof of the Lua
-- migration: real measured layout instead of padding arithmetic.
--
-- The CubeScript `newgui rpgsocial` definition stays INTACT in
-- data/menus/rpg.cfg; this panel replaces the entry point
-- (lua_ui_frame_social: O key, HUD icon, clan sub-window returns),
-- the Spells precedent. Clan Control / Clan Info are the Lua
-- sub-windows in clan_frame.lua; their Back/X return here.
--
-- Functionality is the .177 window, command for command: every button
-- executes the exact string the CubeScript button executed
-- (rpgsocialcmd / rpgsocialreq / rpgsocial_settab / rpgchat), data
-- reads go through C_Social (thin wrappers over the rpgsocial_*
-- ICOMMANDs, no new accessors, no protocol change), and text fields
-- bind the same rpgsoc_* CubeScript vars through FRAME_EDITBOX (the
-- guifield path, so keyboard capture is the engine's own).
--
-- Layout: panel 48x23.2, content column 44 wide at a 2 FONTW margin.
-- Every row's y is accumulated from measured row heights (text scale
-- = row height) in refresh(); button rows center as a group from
-- UITextWidth-measured widths (UIContainer.centerRow); the scroll
-- list takes whatever height remains. Nothing is positioned by
-- hand-tuned pads, so a conditional button (Promote, Remove, ...)
-- re-centers its row and the list shrinks instead of overflowing.
-- Refresh runs from OnUpdate (250 ms signature check): the social
-- cache is server-synced, so the panel re-reads it like the
-- CubeScript window rebuilt every frame, without rebuilding when
-- nothing changed. The 15 s data heartbeat the CubeScript window had
-- in client.cpp rides OnUpdate here (same six rpgsocialreq kinds).

local PANEL_W, PANEL_H = 45, 21.2
local MARGIN = 2.5 -- glass inset (was steel 4.0; Ed Dec 29 tighten)
local COL_W = PANEL_W - 2 * MARGIN -- 40
-- WoW polish (Ed Dec 11, WoW Friends/Guild refs): tabs along the
-- BOTTOM, actions pinned in a bottom bar, list takes the middle.
local PANE_Y = 2.7 -- >0.15 rowTol below divider or emitter groups pane beside divider -- below glass title + divider
local TAB_Y = PANEL_H - 1.95 -- tabs clear glass bottom edge
local PANE_H = TAB_Y - PANE_Y - 0.25
local MAX_ROWS = 48
local MAX_IGNORE = 3

local panel = nil
local panes = {} -- [0]=friends [1]=clan [2]=who
local tabBtns = {}
local W = {} -- named widgets per pane
local lastSig = nil
local clanLocalError = "" -- client-side create validation, shown in-window
local lastCheck = 0
local lastBeat = 0

local function exec(s) C_Engine.Execute(s) end
local function esc(s) return (tostring(s or ""):gsub('[\\"]', '\\%0')) end
local function selname() return C_Social.GetSelInfo(0) or "" end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function social_lastevent()
    if panel then
        engine.execute('echo "SOCIAL-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

-- Widget constructors -------------------------------------------------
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

local function mkfield(parent, name, var, maxlength)
    local f = CreateFrame("EditBox", name, parent)
    f:SetCVar(var)
    f:SetMinMax(0, maxlength)
    f:SetSize(maxlength + 1, 1)
    f:SetColor(UITheme.color.white)
    return f
end

local function mklist(parent, name, scale)
    local list = CreateFrame("ScrollList", name, parent)
    list:SetSize(COL_W, 4)
    list:SetStrata("medium")
    local rows = {}
    for i = 1, MAX_ROWS do
        local r = CreateFrame("Button", name .. "Row" .. i, list)
        r:SetText("")
        r:SetTextScale(scale or 0.72)
        r:SetMinWidth(COL_W)
        r:SetColor(UITheme.color.white)
        r:SetState("index", tostring(i - 1))
        r:SetScript("OnClick", function(self, value)
            record_event(name .. "Row", self:GetState("index", "?"))
            exec("rpgsocial_setsel " .. self:GetState("index", "-1"))
            lastSig = nil
        end)
        rows[i] = r
    end
    local empty1 = mktext(list, name .. "Empty1", 0.7, UITheme.color.text)
    local empty2 = mktext(list, name .. "Empty2", 0.62, UITheme.color.faint)
    return { list = list, rows = rows, empty1 = empty1, empty2 = empty2 }
end


-- Clan roster rows: TRUE absolute columns (Ed Dec 11, second report:
-- space-padding still drifted). Each row is a Rect container (fill =
-- selected/secondary, OnClick = full-row click target) holding four
-- Text cells anchored at fixed FONTW x positions; header cells use
-- the same x. No padding arithmetic anywhere in the row.
local CLAN_COLX = { 0.35, 13.5, 24.0, 27.8 }
local CLAN_COLW = { 12.75, 10.1, 3.4, 11.85 } -- inside COL_W 40
local function mkclanlist(parent, name)
    local list = CreateFrame("ScrollList", name, parent)
    list:SetSize(COL_W, 4)
    list:SetStrata("medium")
    local rows = {}
    for i = 1, MAX_ROWS do
        local r = CreateFrame("Rect", name .. "Row" .. i, list)
        r:SetSize(COL_W, 0.72)
        r:SetFillColor(0x1E2433)
        r:SetState("index", tostring(i - 1))
        r:SetScript("OnClick", function(self, value)
            record_event(name .. "Row", self:GetState("index", "?"))
            exec("rpgsocial_setsel " .. self:GetState("index", "-1"))
            lastSig = nil
        end)
        local cells = {}
        for c = 1, 4 do
            local t = CreateFrame("Text", name .. "Row" .. i .. "C" .. c, r)
            t:SetText("")
            t:SetTextScale(0.72)
            -- NO SetFitWidth: textfit's bound is in scaled FONTW, so
            -- long cells double-shrank and flow advance fell short of
            -- the solved rect, drifting every later column left.
            -- trunc_w already caps text to the column.
            t:SetColor(0xDDDDDD)
            t:ClearPoints()
            t:SetPoint("TOPLEFT", r, "TOPLEFT", CLAN_COLX[c], 0)
            cells[c] = t
        end
        rows[i] = { frame = r, cells = cells }
    end
    local empty1 = mktext(list, name .. "Empty1", 0.7, UITheme.color.text)
    local empty2 = mktext(list, name .. "Empty2", 0.62, UITheme.color.faint)
    return { list = list, rows = rows, empty1 = empty1, empty2 = empty2 }
end

-- Layout helpers ------------------------------------------------------
local function place(f, parent, x, y)
    f:ClearPoints()
    f:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y)
end

local function center_text(f, parent, text, scale, y)
    f:SetText(text)
    UIContainer.centerText(parent, f, text, scale, { y = y, width = COL_W })
    return scale
end

-- items: { {frame=, w=, visible=} } -> centered row of the visible ones
local function center_row(parent, items, y, spacing)
    local vis = {}
    for _, it in ipairs(items) do
        it.frame:SetVisible(it.visible ~= false)
        if it.visible ~= false then vis[#vis + 1] = it end
    end
    if #vis > 0 then
        UIContainer.centerRow(parent, vis,
            { y = y, spacing = spacing or 1.0, width = COL_W })
    end
    return #vis
end

local function btn_item(b, text, scale, visible)
    b:SetText(text)
    return { frame = b, w = UIContainer.buttonWidth(text, scale), visible = visible }
end

-- Build ---------------------------------------------------------------
local function build()
    panel = CreateFrame("Frame", "LuaSocialPanel", UIParent)
    panel:SetSize(PANEL_W, PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        if lastBeat < 0 then lastBeat = millis end
        if millis - lastBeat >= 15000 then
            lastBeat = millis
            for kind = 0, 5 do exec('rpgsocialreq ' .. kind .. ' ""') end
        end
        if millis - lastCheck >= 250 then
            lastCheck = millis
            refresh_social()
        end
    end)

    UITheme.header(panel, "LuaSocialTitle", "Social", "LuaSocialClose",
        function() CloseFramePanel() end)

    -- Tabs: grey | separators (UI standards), active tab yellow on a
    -- lighter fill, inactive dark. Click commands are the CubeScript
    -- tab buttons' exact sequences.
    local tabDefs = {
        { label = "Friends", cmd = 'rpgsocial_settab 0; rpgsocialreq 1 ""' },
        { label = "Clan", cmd = nil }, -- depends on inclan, set in refresh
        { label = "Who", cmd = 'rpgsocial_settab 2; rpgsocialreq 2 ""' },
    }
    for i, def in ipairs(tabDefs) do
        local idx = i - 1
        tabBtns[idx] = mkbtn(panel, "LuaSocialTab" .. idx, def.label, 0.8, nil,
            function()
                if idx == 1 and C_Social.InClan() == 1 then
                    exec('rpgsocial_settab 1; rpgsocialreq 0 ""; rpgsocialreq 4 ""')
                elseif idx == 1 then
                    exec('rpgsocial_settab 1; rpgsocialreq 0 ""')
                else
                    exec(def.cmd)
                end
                lastSig = nil
            end)
    end
    W.sep1 = mktext(panel, "LuaSocialSep1", 0.8, 0x888888)
    W.sep1:SetText("|")
    W.sep2 = mktext(panel, "LuaSocialSep2", 0.8, 0x888888)
    W.sep2:SetText("|")

    local divider = CreateFrame("Rect", "LuaSocialDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 2.4)

    for tab = 0, 2 do
        local pane = CreateFrame("Rect", "LuaSocialPane" .. tab, panel)
        pane:SetSize(COL_W, PANE_H)
        pane:SetFillColor(UITheme.color.panel)
        place(pane, panel, MARGIN, PANE_Y)
        panes[tab] = pane
    end

    -- Friends pane
    local fp = panes[0]
    W.fCount = mktext(fp, "LuaSocialFCount", 0.62, UITheme.color.faint)
    W.fAddField = mkfield(fp, "LuaSocialFAddField", "rpgsoc_addfriend", 15)
    W.fAddBtn = mkbtn(fp, "LuaSocialFAddBtn", "Add Friend", 0.72,
        UITheme.button.mainFill, function()
            exec("rpgsocialcmd /friendadd " .. (C_Engine.GetCVar("rpgsoc_addfriend") or ""))
            C_Engine.SetCVar("rpgsoc_addfriend", "")
            exec('rpgsocialreq 1 ""')
            lastSig = nil
        end)
    W.fCardName = mktext(fp, "LuaSocialFCardName", 0.8, UITheme.color.title)
    W.fCardDetail = mktext(fp, "LuaSocialFCardDetail", 0.62, UITheme.color.muted)
    W.fHint = mktext(fp, "LuaSocialFHint", 0.62, UITheme.color.faint)
    W.fWhisper = mkbtn(fp, "LuaSocialFWhisper", "Send Message", 0.72,
        UITheme.button.mainFill, function()
            exec('rpgchat "/w ' .. esc(selname()) .. ' "')
        end)
    W.fInvite = mkbtn(fp, "LuaSocialFInvite", "Group Invite", 0.72, nil, function()
        exec("rpgsocialcmd /pinvite " .. selname())
    end)
    W.fRemove = mkbtn(fp, "LuaSocialFRemove", "Remove", 0.72, nil, function()
        exec("rpgsocialcmd /friendremove " .. selname())
        exec('rpgsocialreq 1 ""')
        lastSig = nil
    end)
    W.fMute = mkbtn(fp, "LuaSocialFMute", "Mute", 0.72, nil, function()
        exec("rpgsocialcmd /mute " .. selname())
        lastSig = nil
    end)
    W.fBlock = mkbtn(fp, "LuaSocialFBlock", "Block", 0.72, nil, function()
        exec("rpgsocialcmd /block " .. selname())
        lastSig = nil
    end)
    W.ignore = {}
    for i = 1, MAX_IGNORE do
        local t = mktext(fp, "LuaSocialIgnore" .. i, 0.62, UITheme.color.faint)
        local b = mkbtn(fp, "LuaSocialUnignore" .. i, "Unignore", 0.72, nil,
            function(self)
                exec("rpgsocial_unignore " .. self:GetState("index", "-1"))
                lastSig = nil
            end)
        b:SetState("index", tostring(i - 1))
        W.ignore[i] = { text = t, btn = b }
    end
    W.ignoreMore = mktext(fp, "LuaSocialIgnoreMore", 0.62, UITheme.color.faint)
    W.fHeader = mktext(fp, "LuaSocialFHeader", 0.72, UITheme.color.faint)
    W.fList = mklist(fp, "LuaSocialFriends", 0.78)

    -- Clan pane
    local cp = panes[1]
    W.cName = mktext(cp, "LuaSocialCName", 0.9, UITheme.color.title)
    W.cLeader = mktext(cp, "LuaSocialCLeader", 0.62, UITheme.color.faint)
    W.cMotd = mktext(cp, "LuaSocialCMotd", 0.62, UITheme.color.muted)
    W.cMode = mkbtn(cp, "LuaSocialCMode", "Show Guild Status", 0.72, nil, function()
        exec("rpgsocial_setmode " .. (C_Social.GetMode() == 0 and 1 or 0))
        lastSig = nil
    end)
    W.cShowOff = mkbtn(cp, "LuaSocialCShowOff", "Show Offline: ON", 0.72, nil, function()
        exec("rpgsocial_setshowoff " .. (C_Social.GetShowOff() == 1 and 0 or 1))
        lastSig = nil
    end)
    W.cCardName = mktext(cp, "LuaSocialCCardName", 0.8, UITheme.color.title)
    W.cCardDetail = mktext(cp, "LuaSocialCCardDetail", 0.62, UITheme.color.muted)
    W.cMotdLabel = mktext(cp, "LuaSocialCMotdLabel", 0.62, UITheme.color.faint)
    W.cMotdText = mktext(cp, "LuaSocialCMotdText", 0.62, UITheme.color.muted)
    W.cHint = mktext(cp, "LuaSocialCHint", 0.62, UITheme.color.faint)
    W.cWhisper = mkbtn(cp, "LuaSocialCWhisper", "Send Message", 0.72,
        UITheme.button.mainFill, function()
            exec('rpgchat "/w ' .. esc(selname()) .. ' "')
        end)
    W.cInvite = mkbtn(cp, "LuaSocialCInvite", "Group Invite", 0.72, nil, function()
        exec("rpgsocialcmd /pinvite " .. selname())
    end)
    W.cPromote = mkbtn(cp, "LuaSocialCPromote", "Promote", 0.72, nil, function()
        exec("rpgsocialcmd /clanpromote " .. selname())
        exec('rpgsocialreq 0 ""')
        lastSig = nil
    end)
    W.cDemote = mkbtn(cp, "LuaSocialCDemote", "Demote", 0.72, nil, function()
        exec("rpgsocialcmd /clandemote " .. selname())
        exec('rpgsocialreq 0 ""')
        lastSig = nil
    end)
    W.cKick = mkbtn(cp, "LuaSocialCKick", "Remove", 0.72, nil, function()
        exec("rpgsocialcmd /clankick " .. selname())
        exec('rpgsocialreq 0 ""')
        lastSig = nil
    end)
    W.cAddField = mkfield(cp, "LuaSocialCAddField", "rpgsoc_addmember", 15)
    W.cAddField:SetSize(13, 1) -- display narrower than maxlength so the clan action bar fits COL_W
    W.cAddBtn = mkbtn(cp, "LuaSocialCAddBtn", "Add Member", 0.66,
        UITheme.button.mainFill, function()
            exec("rpgsocialcmd /claninvite " ..
                (C_Engine.GetCVar("rpgsoc_addmember") or ""))
            C_Engine.SetCVar("rpgsoc_addmember", "")
        end)
    W.cControl = mkbtn(cp, "LuaSocialCControl", "Clan Control", 0.66, nil, function()
        exec('rpgsocialreq 4 ""')
        CloseFramePanel()
        exec("lua_ui_frame_clancontrol")
    end)
    W.cInfo = mkbtn(cp, "LuaSocialCInfo", "Clan Info", 0.66, nil, function()
        exec('rpgsocialreq 3 ""')
        CloseFramePanel()
        exec("lua_ui_frame_claninfo")
    end)
    W.cHeader = mktext(cp, "LuaSocialCHeader", 0.72, UITheme.color.faint)
    W.cHeader:SetVisible(false) -- retired: header is absolute cells
    W.cHeadCells = {}
    for c = 1, 4 do
        local t = mktext(cp, "LuaSocialCHead" .. c, 0.72, UITheme.color.faint)
        t:SetFitWidth(0) -- see mkclanlist: fitWidth double-shrinks
        W.cHeadCells[c] = t
    end
    W.cList = mkclanlist(cp, "LuaSocialRoster")
    -- Not-in-a-clan form (same pane, toggled)
    W.cNoClan = mktext(cp, "LuaSocialCNoClan", 0.9, UITheme.color.text)
    W.cNoClanSub = mktext(cp, "LuaSocialCNoClanSub", 0.62, UITheme.color.faint)
    W.cNameLabel = mktext(cp, "LuaSocialCNameLabel", 0.62, UITheme.color.faint)
    W.cNameField = mkfield(cp, "LuaSocialCNameField", "rpgsoc_clanname", 22)
    W.cTagLabel = mktext(cp, "LuaSocialCTagLabel", 0.62, UITheme.color.faint)
    W.cTagField = mkfield(cp, "LuaSocialCTagField", "rpgsoc_clantag", 5)
    W.cReq = mktext(cp, "LuaSocialCReq", 0.85, UITheme.color.title)
    W.cReq2 = mktext(cp, "LuaSocialCReq2", 0.8, UITheme.color.text)
    W.cReq3 = mktext(cp, "LuaSocialCReq3", 0.8, UITheme.color.text)
    -- No fit-width: it double-shrinks long lines (clan cells lesson).
    W.cReq:SetFitWidth(0); W.cReq2:SetFitWidth(0); W.cReq3:SetFitWidth(0)
    W.cResult = mktext(cp, "LuaSocialCResult", 0.72, UITheme.color.white)
    W.cCreate = mkbtn(cp, "LuaSocialCCreate", "Create Clan", 0.72,
        UITheme.button.mainFill, function()
            -- Validate here for an instant in-window error; the server
            -- re-validates everything (incl. the 1 gold fee) and pushes
            -- its own result back into this window. Fields are NOT
            -- cleared on click, so a rejection keeps the typed name/tag.
            local name = (C_Engine.GetCVar("rpgsoc_clanname") or "")
                :gsub("^%s+", ""):gsub("%s+$", ""):gsub("%s+", " ")
            local tag = (C_Engine.GetCVar("rpgsoc_clantag") or "")
                :gsub("^%s+", ""):gsub("%s+$", "")
            if #name < 3 or #name > 32 then
                clanLocalError = "Clan name must be 3-32 characters (spaces allowed)."
            elseif #tag < 2 or #tag > 5 or tag:find("%s") then
                clanLocalError = "Clan tag must be 2-5 characters, no spaces."
            else
                clanLocalError = ""
                exec("rpgsocialcmd /clancreate " .. name .. " " .. tag)
                exec('rpgsocialreq 0 ""')
            end
            lastSig = nil
        end)

    -- Who pane
    local wp = panes[2]
    W.wCount = mktext(wp, "LuaSocialWCount", 0.62, UITheme.color.faint)
    W.wZoneField = mkfield(wp, "LuaSocialWZoneField", "rpgsoc_whozone", 20)
    W.wZoneField:SetSize(18, 1)
    W.wFilter = mkbtn(wp, "LuaSocialWFilter", "Filter Zone", 0.72,
        UITheme.button.mainFill, function()
            exec('rpgsocialreq 2 "' ..
                esc(C_Engine.GetCVar("rpgsoc_whozone") or "") .. '"')
            lastSig = nil
        end)
    W.wCardName = mktext(wp, "LuaSocialWCardName", 0.8, UITheme.color.title)
    W.wCardDetail = mktext(wp, "LuaSocialWCardDetail", 0.62, UITheme.color.muted)
    W.wHint = mktext(wp, "LuaSocialWHint", 0.62, UITheme.color.faint)
    W.wWhisper = mkbtn(wp, "LuaSocialWWhisper", "Send Message", 0.72,
        UITheme.button.mainFill, function()
            exec('rpgchat "/w ' .. esc(selname()) .. ' "')
        end)
    W.wInvite = mkbtn(wp, "LuaSocialWInvite", "Group Invite", 0.72, nil, function()
        exec("rpgsocialcmd /pinvite " .. selname())
    end)
    W.wAdd = mkbtn(wp, "LuaSocialWAdd", "Add Friend", 0.72, nil, function()
        exec("rpgsocialcmd /friendadd " .. selname())
        exec('rpgsocialreq 1 ""')
        lastSig = nil
    end)
    W.wHeader = mktext(wp, "LuaSocialWHeader", 0.72, UITheme.color.faint)
    W.wList = mklist(wp, "LuaSocialWho", 0.78)
end

-- Refresh -------------------------------------------------------------
local function online_of(tab, i)
    local row = C_Social.GetRow(tab, i) or ""
    return row:sub(1, 3) == "0+" or row:find("+", 1, true) ~= nil
        and row:sub(1, 2) == "0"
end

-- Clan roster columns: absolute cells (see mkclanlist). Cell text
-- truncates by measured width to its column; nothing is padded, so
-- Zone/Lvl/Class start at CLAN_COLX on every row and the header.
local ROW_SCALE = 0.72
local function trunc_w(s, maxw)
    s = tostring(s or "")
    if UITextWidth(s, ROW_SCALE) <= maxw then return s end
    while #s > 1 and UITextWidth(s .. "..", ROW_SCALE) > maxw do
        s = s:sub(1, -2)
    end
    return s .. ".."
end

local function fill_clan_list(L, sel, empty1, empty2)
    local rows = C_Social.GetRows(1)
    local mode = C_Social.GetMode()
    for i = 1, MAX_ROWS do
        local row = L.rows[i]
        if i <= rows then
            local idx = i - 1
            local name = C_Social.GetCell(1, idx, 0) or ""
            local on = online_of(1, idx)
            local dot = on and "\f0+ " or "\f4- "
            row.cells[1]:SetText(dot .. trunc_w(name, CLAN_COLW[1] - 1.2))
            if mode == 0 then
                row.cells[2]:SetText(trunc_w(C_Social.GetCell(1, idx, 1), CLAN_COLW[2] - 0.4))
                row.cells[3]:SetText(trunc_w(C_Social.GetCell(1, idx, 2), CLAN_COLW[3] - 0.4))
                row.cells[4]:SetText(trunc_w(C_Social.GetCell(1, idx, 3), CLAN_COLW[4] - 0.4))
                row.cells[4]:SetVisible(true)
            else
                row.cells[2]:SetText(trunc_w(C_Social.GetCell(1, idx, 1), CLAN_COLW[2] - 0.4))
                row.cells[3]:SetText(trunc_w(C_Social.GetCell(1, idx, 3), CLAN_COLW[3] + CLAN_COLW[4] - 0.4))
                row.cells[4]:SetVisible(false)
            end
            row.frame:SetFillColor(idx == sel and 0x2E3A55 or 0x1E2433)
            place(row.frame, L.list, 0, idx * 0.78)
            row.frame:SetVisible(true)
        else
            row.frame:SetVisible(false)
        end
    end
    local empty = rows == 0
    L.empty1:SetVisible(empty)
    L.empty2:SetVisible(empty)
    if empty then
        center_text(L.empty1, L.list, empty1, 0.7, 1.5)
        center_text(L.empty2, L.list, empty2, 0.62, 2.4)
    end
    return rows
end

local function fill_list(L, tab, sel, empty1, empty2)
    local rows = C_Social.GetRows(tab)
    local pitch = tab == 1 and 0.78 or 1.52
    for i = 1, MAX_ROWS do
        local r = L.rows[i]
        if i <= rows then
            local idx = i - 1
            local name = C_Social.GetCell(tab, idx, 0) or ""
            local on = online_of(tab, idx)
            local dot = on and "0+ " or "4- "
            do
                r:SetText(dot .. name .. "7, Level " ..
                    (C_Social.GetCell(tab, idx, 2) or "?") .. " " ..
                    (C_Social.GetCell(tab, idx, 3) or ""))
                local zone = C_Social.GetCell(tab, idx, 1) or ""
                local seen = tab == 0 and (C_Social.GetCell(tab, idx, 4) or "") or ""
                r:SetSubText(on and zone or (seen ~= "" and seen or zone),
                    0x999999)
            end
            r:SetFillColor(idx == sel and 0x2E3A55 or 0x1E2433)
            place(r, L.list, 0, idx * pitch)
            r:SetVisible(true)
        else
            r:SetVisible(false)
        end
    end
    local empty = rows == 0
    L.empty1:SetVisible(empty)
    L.empty2:SetVisible(empty)
    if empty then
        center_text(L.empty1, L.list, empty1, 0.7, 1.5)
        center_text(L.empty2, L.list, empty2, 0.62, 2.4)
    end
    return rows
end

local function signature()
    local parts = {
        C_Social.GetTab(), C_Social.InClan(), C_Social.GetMode(),
        C_Social.GetShowOff(), C_Social.GetSel(),
        C_Social.GetRows(0), C_Social.GetRows(1), C_Social.GetRows(2),
        C_Social.GetIgnoreRows(),
        C_Social.GetClanInfo(0), C_Social.GetClanInfo(3),
        C_Social.GetClanInfoInt(5), C_Social.GetClanInfoInt(6),
        C_Social.GetClanInfoInt(7), selname(),
        C_Social.GetClanResult(), C_Social.GetClanResultOk(),
        clanLocalError,
    }
    local tab = C_Social.GetTab()
    for i = 0, math.min(C_Social.GetRows(tab), MAX_ROWS) - 1 do
        parts[#parts + 1] = C_Social.GetRow(tab, i)
    end
    for i = 0, math.min(C_Social.GetIgnoreRows(), MAX_IGNORE) - 1 do
        parts[#parts + 1] = C_Social.GetIgnoreCell(i, 0)
        parts[#parts + 1] = C_Social.GetIgnoreCell(i, 1)
    end
    return table.concat(parts, "\30")
end

function refresh_social()
    if not panel then return end
    local sig = signature()
    if sig == lastSig then return end
    lastSig = sig

    local tab = C_Social.GetTab()
    local inclan = C_Social.InClan() == 1
    local sel = C_Social.GetSel()

    -- Tabs along the bottom (WoW), centered as a group.
    local tabItems = {}
    local labels = { "Friends", "Clan", "Who" }
    for i = 0, 2 do
        local b = tabBtns[i]
        b:SetColor(i == tab and UITheme.color.title or UITheme.color.white)
        b:SetFillColor(i == tab and 0x2A2A3A or UITheme.color.secondary)
        tabItems[#tabItems + 1] =
            { frame = b, w = UIContainer.buttonWidth(labels[i + 1], 0.8) }
        if i < 2 then
            local sep = i == 0 and W.sep1 or W.sep2
            tabItems[#tabItems + 1] =
                { frame = sep, w = UITextWidth("|", 0.9) }
        end
    end
    UIContainer.centerRow(panel, tabItems,
        { y = TAB_Y, spacing = 0.6, width = PANEL_W })

    for t = 0, 2 do panes[t]:SetVisible(t == tab) end
    -- Selected-card texts retired in the WoW layout (the row itself
    -- carries name/level/class/zone); keep them hidden.
    for _, f in ipairs({ W.fCardName, W.fCardDetail, W.wCardName,
        W.wCardDetail }) do f:SetVisible(false) end

    if tab == 0 then
        local fp = panes[0]
        local actY = PANE_H - 2.35 -- selected-actions row
        local addY = PANE_H - 1.1  -- add-friend bar (bottom)
        W.fCount:SetVisible(true)
        center_text(W.fCount, fp, "Friends (" .. C_Social.GetRows(0) .. ")", 0.62, 0.3)
        W.fHeader:SetVisible(false)
        -- Ignore block sits above the action bar.
        local ign = C_Social.GetIgnoreRows()
        local ignH = math.min(ign, MAX_IGNORE) * 0.87 +
            (ign > MAX_IGNORE and 0.77 or 0)
        local listY = 1.05
        W.fList.list:SetSize(COL_W, math.max(actY - ignH - listY - 0.15, 1.52))
        place(W.fList.list, fp, 0, listY)
        fill_list(W.fList, 0, sel, "No friends yet.", "Add one by name below.")
        local y = actY - ignH
        for i = 1, MAX_IGNORE do
            local row = W.ignore[i]
            if i <= ign then
                local text = "Ignored: " ..
                    (C_Social.GetIgnoreCell(i - 1, 0) or "") .. "  " ..
                    (C_Social.GetIgnoreCell(i - 1, 1) or "")
                row.text:SetText(text)
                row.text:SetVisible(true)
                row.btn:SetVisible(true)
                center_row(fp, {
                    { frame = row.text, w = UITextWidth(text, 0.62) },
                    btn_item(row.btn, "Unignore", 0.72),
                }, y)
                y = y + 0.87
            else
                row.text:SetVisible(false)
                row.btn:SetVisible(false)
            end
        end
        if ign > MAX_IGNORE then
            W.ignoreMore:SetVisible(true)
            center_text(W.ignoreMore, fp,
                "+ " .. (ign - MAX_IGNORE) .. " more ignored", 0.62, y)
        else
            W.ignoreMore:SetVisible(false)
        end
        if sel >= 0 then
            W.fHint:SetVisible(false)
            center_row(fp, {
                btn_item(W.fWhisper, "Send Message", 0.72),
                btn_item(W.fInvite, "Group Invite", 0.72),
                btn_item(W.fRemove, "Remove", 0.72),
                btn_item(W.fMute, "Mute", 0.72),
                btn_item(W.fBlock, "Block", 0.72),
            }, actY)
        else
            for _, b in ipairs({ W.fWhisper, W.fInvite, W.fRemove, W.fMute, W.fBlock }) do
                b:SetVisible(false)
            end
            W.fHint:SetVisible(true)
            center_text(W.fHint, fp,
                "Select a friend to message, invite, remove, mute or block.", 0.62, actY + 0.1)
        end
        center_row(fp, {
            { frame = W.fAddField, w = 16 },
            btn_item(W.fAddBtn, "Add Friend", 0.72),
        }, addY)
    elseif tab == 1 and inclan then
        local cp = panes[1]
        for _, f in ipairs({ W.cNoClan, W.cNoClanSub, W.cNameLabel,
            W.cNameField, W.cTagLabel, W.cTagField, W.cCreate,
            W.cReq, W.cReq2, W.cReq3, W.cResult }) do
            f:SetVisible(false)
        end
        if C_Social.GetClanResultOk() == 1 then
            if (C_Engine.GetCVar("rpgsoc_clanname") or "") ~= "" then
                C_Engine.SetCVar("rpgsoc_clanname", "")
            end
            if (C_Engine.GetCVar("rpgsoc_clantag") or "") ~= "" then
                C_Engine.SetCVar("rpgsoc_clantag", "")
            end
        end
        local y = 0
        y = y + center_text(W.cName, cp,
            (C_Social.GetClanInfo(0) or "") .. " [" ..
            (C_Social.GetClanInfo(1) or "") .. "]", 0.9, y) + 0.05
        local count = C_Social.GetClanInfoInt(5)
        y = y + center_text(W.cLeader, cp,
            "Leader: " .. (C_Social.GetClanInfo(2) or ""), 0.62, y) + 0.15
        center_row(cp, {
            btn_item(W.cMode, C_Social.GetMode() == 0
                and "Show Guild Status" or "Show Player Status", 0.72),
            btn_item(W.cShowOff, C_Social.GetShowOff() == 1
                and "Show Offline: ON" or "Show Offline: OFF", 0.72),
        }, y)
        y = y + 0.72 + 0.25
        W.cHeader:SetVisible(false)
        local heads = C_Social.GetMode() == 0
            and { "Name", "Zone", "Lvl", "Class" }
            or { "Name", "Rank", "Last Online", "" }
        for c = 1, 4 do
            local t = W.cHeadCells[c]
            t:SetText(heads[c])
            t:SetVisible(heads[c] ~= "")
            place(t, cp, CLAN_COLX[c], y)
        end
        y = y + 0.82
        -- Bottom stack, anchored: count line, MOTD, action bars.
        local barY = PANE_H - 1.1       -- info/control (+add) bar
        local motdY = barY - 1.55       -- MOTD label+text
        local countY = motdY - 0.85
        local selH = 0.85 -- hint line when nothing selected
        if sel >= 0 then
            selH = 0.72 + 1.05 + 1.05
        end
        W.cList.list:SetVisible(true)
        W.cList.list:SetSize(COL_W, math.max(countY - selH - y - 0.15, 0.78))
        place(W.cList.list, cp, 0, y)
        fill_clan_list(W.cList, sel, "No members online.",
            "Turn on Show Offline to see the full roster.")
        local sy = countY - selH
        if sel >= 0 then
            W.cHint:SetVisible(false)
            W.cCardName:SetVisible(false)
            W.cCardDetail:SetVisible(true)
            local detail = selname() .. "  -  " ..
                (C_Social.GetSelInfo(2) or "")
            sy = sy + center_text(W.cCardDetail, cp, detail, 0.62, sy) + 0.1
            center_row(cp, {
                btn_item(W.cWhisper, "Send Message", 0.72),
                btn_item(W.cInvite, "Group Invite", 0.72),
                btn_item(W.cPromote, "Promote", 0.72, C_Social.Can(4) == 1),
            }, sy)
            sy = sy + 1.05
            local n2 = center_row(cp, {
                btn_item(W.cDemote, "Demote", 0.72, C_Social.Can(4) == 1),
                btn_item(W.cKick, "Remove", 0.72, C_Social.Can(2) == 1),
            }, sy)
            sy = sy + 1.05
        else
            for _, f in ipairs({ W.cCardName, W.cCardDetail,
                W.cWhisper, W.cInvite, W.cPromote, W.cDemote,
                W.cKick }) do
                f:SetVisible(false)
            end
            W.cHint:SetVisible(true)
            center_text(W.cHint, cp,
                "Select a member for whisper, invite and rank actions.",
                0.62, countY - 0.7)
        end
        W.cLeader:SetVisible(true)
        -- Member count + online, WoW guild-footer style.
        W.cMotd:SetVisible(true)
        local countText = count .. (count == 1 and " Clan Member  (" or " Clan Members  (") ..
            C_Social.GetClanInfoInt(6) .. " Online)"
        -- reuse cHint slot? no: count rides the MOTD widget pair below
        center_text(W.cMotd, cp, countText, 0.72, countY)
        -- MOTD anchored above the action bar.
        W.cName:SetVisible(true)
        local motd = C_Social.GetClanInfo(3) or ""
        W.cMotdLabel:SetVisible(true)
        W.cMotdLabel:SetText("Message of the Day")
        place(W.cMotdLabel, cp, 3.0, motdY)
        W.cMotdText:SetVisible(true)
        W.cMotdText:SetText(motd ~= "" and motd or "(none set)")
        place(W.cMotdText, cp, 3.0, motdY + 0.72)
        -- Bottom action bar: Add Member field+button, Info, Control.
        -- Buttons at 0.66, spacing 0.8 (Ed Dec 11: shrink a little):
        -- at 0.85 (and still at 0.72) the
        -- row total passed the 44-wide column, started left of the
        -- pane, and the emitter clamped the field behind Add Member.
        if C_Social.Can(1) == 1 then
            center_row(cp, {
                { frame = W.cAddField, w = 13 },
                btn_item(W.cAddBtn, "Add Member", 0.66),
                btn_item(W.cInfo, "Clan Info", 0.66),
                btn_item(W.cControl, "Clan Control", 0.66, C_Social.Can(128) == 1),
            }, barY, 0.6)
        else
            W.cAddField:SetVisible(false)
            W.cAddBtn:SetVisible(false)
            center_row(cp, {
                btn_item(W.cInfo, "Clan Info", 0.66),
                btn_item(W.cControl, "Clan Control", 0.66, C_Social.Can(128) == 1),
            }, barY)
        end
    elseif tab == 1 then
        local cp, y = panes[1], 0.6
        for _, f in ipairs({ W.cName, W.cLeader, W.cMotd, W.cMode,
            W.cShowOff, W.cCardName, W.cCardDetail, W.cMotdLabel,
            W.cMotdText, W.cHint, W.cWhisper, W.cInvite, W.cPromote,
            W.cDemote, W.cKick, W.cAddField, W.cAddBtn, W.cControl,
            W.cInfo, W.cHeader, W.cHeadCells[1], W.cHeadCells[2],
            W.cHeadCells[3], W.cHeadCells[4] }) do
            f:SetVisible(false)
        end
        W.cList.list:SetVisible(false)
        for _, f in ipairs({ W.cNoClan, W.cNoClanSub, W.cNameLabel,
            W.cNameField, W.cTagLabel, W.cTagField, W.cCreate,
            W.cReq, W.cReq2, W.cReq3, W.cResult }) do
            f:SetVisible(true)
        end
        y = y + center_text(W.cNoClan, cp, "You are not in a clan.", 0.9, y) + 0.15
        y = y + center_text(W.cNoClanSub, cp,
            "Create one to use clan chat, ranks and the roster.", 0.62, y) + 0.6
        -- Requirements ABOVE the form, prominent (Ed Dec 13: the small
        -- line under the button was missed; people must see the cost
        -- and name/tag rules before they try).
        y = y + center_text(W.cReq, cp, "Clan requirements", 0.85, y) + 0.15
        y = y + center_text(W.cReq2, cp,
            "Name: 3-32 characters, spaces allowed", 0.8, y) + 0.1
        y = y + center_text(W.cReq3, cp,
            "Tag: 2-5 characters   |   Cost: 1 gold", 0.8, y) + 0.8
        -- Shared label column: both fields start at the same x,
        -- group centered as one block (name row defines the width).
        local labelW = UITextWidth("Clan name", 0.62)
        local formX = (COL_W - (labelW + 1.0 + 23)) / 2
        local fieldX = formX + labelW + 1.0
        W.cNameLabel:SetText("Clan name")
        place(W.cNameLabel, cp, formX, y)
        place(W.cNameField, cp, fieldX, y)
        y = y + 1.0 + 0.3
        W.cTagLabel:SetText("Tag")
        place(W.cTagLabel, cp, formX, y)
        place(W.cTagField, cp, fieldX, y)
        y = y + 1.0 + 0.5
        center_row(cp, { btn_item(W.cCreate, "Create Clan", 0.72) }, y)
        y = y + 0.85 + 0.5
        local result = clanLocalError
        local resultOk = 0
        if result == "" then
            result = C_Social.GetClanResult() or ""
            resultOk = C_Social.GetClanResultOk()
        end
        if result ~= "" then
            W.cResult:SetVisible(true)
            center_text(W.cResult, cp,
                (resultOk == 1 and "\f0" or "\f3") .. result, 0.72, y)
        else
            -- Hide, don't just blank: a visible unanchored frame
            -- defaults to pane-centered and overlaps the form rows
            -- (Dec 13 LuaSocialPane1 overlapping-children error).
            W.cResult:SetText("")
            W.cResult:SetVisible(false)
        end
    else
        local wp = panes[2]
        local actY = PANE_H - 1.1
        W.wCount:SetVisible(true)
        center_text(W.wCount, wp, "Online (" .. C_Social.GetRows(2) .. ")", 0.62, 0.3)
        center_row(wp, {
            { frame = W.wZoneField, w = 18 },
            btn_item(W.wFilter, "Filter Zone", 0.72),
        }, 1.05)
        W.wHeader:SetVisible(false)
        W.wList.list:SetSize(COL_W, math.max(actY - 2.1, 1.52))
        place(W.wList.list, wp, 0, 2.1)
        fill_list(W.wList, 2, sel, "Nobody else is online.",
            "Clear the zone filter to see everyone.")
        if sel >= 0 then
            W.wHint:SetVisible(false)
            center_row(wp, {
                btn_item(W.wWhisper, "Send Message", 0.72),
                btn_item(W.wInvite, "Group Invite", 0.72),
                btn_item(W.wAdd, "Add Friend", 0.72),
            }, actY)
        else
            for _, b in ipairs({ W.wWhisper, W.wInvite, W.wAdd }) do
                b:SetVisible(false)
            end
            W.wHint:SetVisible(true)
            center_text(W.wHint, wp,
                "Select a player to whisper, invite or add as a friend.",
                0.62, actY + 0.1)
        end
    end
    record_event("refresh tab=" .. tab, sel)
end

local built = false

function open_frame_social()
    if not built then
        build()
        built = true
    end
    -- Same data requests rpgsocial made on open (roster, friends, who,
    -- ignore); the heartbeat in OnUpdate keeps them fresh.
    exec('rpgsocialreq 0 ""')
    exec('rpgsocialreq 1 ""')
    exec('rpgsocialreq 2 ""')
    exec('rpgsocialreq 5 ""')
    lastBeat = -1
    lastSig = nil
    local count = OpenFramePanel("LuaSocialPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_social()
end
