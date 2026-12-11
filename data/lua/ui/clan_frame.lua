-- clan_frame.lua: retained-mode Clan Control + Clan Information
-- panels (Ed, Dec 11 2026 Lua menus push). The last CubeScript
-- social sub-windows, migrated with the same measured layout as
-- social_frame.lua: panel 48x22.4, content column 44 at a 2 FONTW
-- margin, rows accumulated from measured heights, button rows
-- centered as groups from UITextWidth, scroll lists take the
-- remaining height. Nothing positioned by hand-tuned pads.
--
-- The CubeScript `newgui rpgclancontrol` / `newgui rpgclaninfo`
-- definitions stay INTACT in data/menus/rpg.cfg; these panels
-- replace the entry points (lua_ui_frame_clancontrol /
-- lua_ui_frame_claninfo, opened from the Lua Social Clan tab),
-- the Spells/social precedent. X / Back returns to Lua Social.
--
-- Functionality is the CubeScript windows, command for command:
--   Control: rpgsocial_setranksel <i> on rank click,
--     /clanrankname <sel> <name>, nine /clanrankpriv <sel> <priv>
--     <0|1> toggles (invite/kick/promote/motd/note/onote/info/
--     control/chat), /clanrankadd, /clanrankdel, each followed by
--     rpgsocialreq 4 "" exactly as before.
--   Info: /clanmotd <text> (priv 8), /claninfo <text> (priv 64),
--     each followed by rpgsocialreq 0 ""; clan log scrolls.
-- There is no disband/leave in either window (checked Dec 11);
-- none invented. Data reads go through C_Social thin wrappers
-- over the rpgsocial_* ICOMMANDs; fields bind the same rpgsoc_*
-- CubeScript vars through FRAME_EDITBOX. No protocol change.
-- Refresh is a 250 ms signature check from OnUpdate, so a sync
-- while open (rank privs after a toggle) rebuilds live.

local PANEL_W, PANEL_H = 48, 22.4
local MARGIN = 2
local COL_W = PANEL_W - 2 * MARGIN -- 44
local MAX_RANKS = 16
local MAX_LOG = 64

local ctrl, info = nil, nil
local C, I = {}, {} -- widgets
local ctrlSig, infoSig = nil, nil
local ctrlCheck, infoCheck = 0, 0

local function exec(s) C_Engine.Execute(s) end

local function record(panel, name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function clan_lastevent()
    local p = ctrl or info
    if p then
        engine.execute('echo "CLAN-LASTEVENT ' .. p:GetState("lastEvent", "none") .. '"')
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

local function mkbtn(parent, panel, name, text, scale, fill, onclick)
    local b = CreateFrame("Button", name, parent)
    b:SetText(text)
    b:SetTextScale(scale)
    b:SetColor(UITheme.color.white)
    if fill then b:SetFillColor(fill) end
    b:SetScript("OnClick", function(self, value)
        record(panel, name, value)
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

local function center_text(f, parent, text, scale, y)
    f:SetText(text)
    UIContainer.centerText(parent, f, text, scale, { y = y, width = COL_W })
    return scale
end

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

-- Measured word wrap (journal precedent).
local function wrap(text, scale, width)
    local lines, line = {}, ""
    for word in tostring(text or ""):gmatch("%S+") do
        local trial = line == "" and word or (line .. " " .. word)
        if UITextWidth(trial, scale) <= width or line == "" then
            line = trial
        else
            lines[#lines + 1] = line
            line = word
        end
    end
    if line ~= "" then lines[#lines + 1] = line end
    if #lines == 0 then lines[1] = "" end
    return lines
end

local function back_to_social()
    CloseFramePanel()
    exec("lua_ui_frame_social")
end

local function mkpanel(name, title, onupdate)
    local panel = CreateFrame("Frame", name, UIParent)
    panel:SetSize(PANEL_W, PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", onupdate)
    local t = CreateFrame("Title", name .. "Title", panel)
    t:SetText(title)
    t:SetTextScale(1.2)
    t:SetColor(UITheme.color.title)
    place(t, panel, (PANEL_W - UITextWidth(title, 1.2)) / 2, 0.55)
    local x = mkbtn(panel, panel, name .. "Close", "X", 1.0, nil, back_to_social)
    x:ClearPoints()
    x:SetPoint("TOPRIGHT", panel, "TOPRIGHT", -1.0, 0.55)
    local divider = CreateFrame("Rect", name .. "Divider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 1.8)
    local pane = CreateFrame("Rect", name .. "Pane", panel)
    pane:SetSize(COL_W, PANEL_H - 2.2)
    pane:SetFillColor(UITheme.color.panel)
    place(pane, panel, MARGIN, 1.95)
    return panel, pane
end

-- Clan Control --------------------------------------------------------
local PRIVS = {
    { bit = 1,   label = "Invite",        cmd = "invite" },
    { bit = 2,   label = "Kick",          cmd = "kick" },
    { bit = 4,   label = "Promote",       cmd = "promote" },
    { bit = 8,   label = "MOTD",          cmd = "motd" },
    { bit = 16,  label = "Note",          cmd = "note" },
    { bit = 32,  label = "Officer Note",  cmd = "onote" },
    { bit = 64,  label = "Clan Info",     cmd = "info" },
    { bit = 128, label = "Clan Control",  cmd = "control" },
    { bit = 256, label = "Clan Chat",     cmd = "chat" },
}

local function build_control()
    local pane
    ctrl, pane = mkpanel("LuaClanControlPanel", "Clan Control",
        function(self, millis)
            if millis - ctrlCheck >= 250 then
                ctrlCheck = millis
                refresh_clancontrol()
            end
        end)
    C.pane = pane
    C.hint = mktext(pane, "LuaClanCtrlHint", 0.62, UITheme.color.faint)
    C.list = CreateFrame("ScrollList", "LuaClanCtrlRanks", pane)
    C.list:SetSize(COL_W, 4)
    C.list:SetStrata("medium")
    C.rows = {}
    for i = 1, MAX_RANKS do
        local r = CreateFrame("Button", "LuaClanCtrlRank" .. i, C.list)
        r:SetText("")
        r:SetTextScale(0.78)
        r:SetMinWidth(COL_W)
        r:SetColor(UITheme.color.white)
        r:SetState("index", tostring(i - 1))
        r:SetScript("OnClick", function(self, value)
            record(ctrl, "LuaClanCtrlRank", self:GetState("index", "?"))
            exec("rpgsocial_setranksel " .. self:GetState("index", "-1"))
            ctrlSig = nil
        end)
        C.rows[i] = r
    end
    C.empty = mktext(C.list, "LuaClanCtrlEmpty", 0.7, UITheme.color.text)
    C.renameField = mkfield(pane, "LuaClanCtrlRenameField", "rpgsoc_rankname", 16)
    C.renameBtn = mkbtn(pane, ctrl, "LuaClanCtrlRename", "Rename Rank", 0.72,
        UITheme.button.mainFill, function()
            exec("rpgsocialcmd /clanrankname " .. C_Social.GetRankSel() ..
                " " .. (C_Engine.GetCVar("rpgsoc_rankname") or ""))
            C_Engine.SetCVar("rpgsoc_rankname", "")
            exec('rpgsocialreq 4 ""')
            ctrlSig = nil
        end)
    C.privLabel = mktext(pane, "LuaClanCtrlPrivLabel", 0.72, UITheme.color.faint)
    C.privs = {}
    for i, p in ipairs(PRIVS) do
        C.privs[i] = mkbtn(pane, ctrl, "LuaClanCtrlPriv" .. i, p.label, 0.72, nil,
            function()
                local on = math.floor(C_Social.GetRankPrivsSel() / p.bit) % 2 == 1
                exec("rpgsocialcmd /clanrankpriv " .. C_Social.GetRankSel() ..
                    " " .. p.cmd .. " " .. (on and "0" or "1"))
                exec('rpgsocialreq 4 ""')
                ctrlSig = nil
            end)
    end
    C.addBtn = mkbtn(pane, ctrl, "LuaClanCtrlAdd", "Add Rank", 0.85, nil, function()
        exec("rpgsocialcmd /clanrankadd")
        exec('rpgsocialreq 4 ""')
        ctrlSig = nil
    end)
    C.delBtn = mkbtn(pane, ctrl, "LuaClanCtrlDel", "Remove Lowest Rank", 0.85, nil,
        function()
            exec("rpgsocialcmd /clanrankdel")
            exec('rpgsocialreq 4 ""')
            ctrlSig = nil
        end)
    C.backBtn = mkbtn(pane, ctrl, "LuaClanCtrlBack", "Back to Social", 0.85, nil,
        back_to_social)
end

function refresh_clancontrol()
    if not ctrl then return end
    local rows, sel = C_Social.GetRankRows(), C_Social.GetRankSel()
    local parts = { rows, sel, C_Social.GetRankPrivsSel() }
    for i = 0, math.min(rows, MAX_RANKS) - 1 do
        parts[#parts + 1] = C_Social.GetRankCell(i, 1)
        parts[#parts + 1] = C_Social.GetRankCell(i, 2)
    end
    local sig = table.concat(parts, "\30")
    if sig == ctrlSig then return end
    ctrlSig = sig

    local pane, paneH = C.pane, PANEL_H - 2.2
    local backY = paneH - 1.1
    local addY = backY - 1.25
    -- Selected-rank block anchored above Add/Remove: rename row,
    -- privileges label, 3x3 toggle grid. List takes the rest.
    local selH = sel >= 0 and (1.1 + 0.95 + 3 * 0.95) or 0.85
    local listY = 0.15
    C.list:SetSize(COL_W, math.max(addY - selH - listY - 0.2, 0.85))
    place(C.list, pane, 0, listY)
    for i = 1, MAX_RANKS do
        local r = C.rows[i]
        if i <= rows then
            local idx = i - 1
            r:SetText((idx == sel and "> " or "  ") ..
                (C_Social.GetRankCell(idx, 1) or ""))
            r:SetFillColor(idx == sel and 0x2E3A55 or UITheme.color.secondary)
            place(r, C.list, 0, idx * 0.85)
            r:SetVisible(true)
        else
            r:SetVisible(false)
        end
    end
    C.empty:SetVisible(rows == 0)
    if rows == 0 then
        center_text(C.empty, C.list, "No ranks loaded yet.", 0.7, 1.0)
    end
    local y = addY - selH
    if sel >= 0 then
        C.hint:SetVisible(false)
        center_row(pane, {
            { frame = C.renameField, w = 17 },
            btn_item(C.renameBtn, "Rename Rank", 0.72),
        }, y)
        y = y + 1.1
        C.privLabel:SetVisible(true)
        center_text(C.privLabel, pane,
            "Privileges (" .. (C_Social.GetRankCell(sel, 1) or "") .. "):",
            0.72, y)
        y = y + 0.95
        local privs = C_Social.GetRankPrivsSel()
        for row = 0, 2 do
            local items = {}
            for col = 1, 3 do
                local i = row * 3 + col
                local p = PRIVS[i]
                local on = math.floor(privs / p.bit) % 2 == 1
                items[#items + 1] = btn_item(C.privs[i],
                    p.label .. ": " .. (on and "ON" or "OFF"), 0.72)
            end
            center_row(pane, items, y, 0.8)
            y = y + 0.95
        end
    else
        C.renameField:SetVisible(false)
        C.renameBtn:SetVisible(false)
        C.privLabel:SetVisible(false)
        for _, b in ipairs(C.privs) do b:SetVisible(false) end
        C.hint:SetVisible(true)
        center_text(C.hint, pane,
            "Select a rank to rename it and set its privileges.", 0.62, y + 0.1)
    end
    center_row(pane, {
        btn_item(C.addBtn, "Add Rank", 0.85),
        btn_item(C.delBtn, "Remove Lowest Rank", 0.85),
    }, addY)
    center_row(pane, { btn_item(C.backBtn, "Back to Social", 0.85) }, backY)
    record(ctrl, "refresh ranks=" .. rows, sel)
end

-- Clan Information ----------------------------------------------------
local function build_info()
    local pane
    info, pane = mkpanel("LuaClanInfoPanel", "Clan Information",
        function(self, millis)
            if millis - infoCheck >= 250 then
                infoCheck = millis
                refresh_claninfo()
            end
        end)
    I.pane = pane
    I.motdLabel = mktext(pane, "LuaClanInfoMotdLabel", 0.72, UITheme.color.faint)
    I.motdLines = {}
    for i = 1, 3 do
        I.motdLines[i] = mktext(pane, "LuaClanInfoMotd" .. i, 0.72,
            UITheme.color.muted)
    end
    I.motdField = mkfield(pane, "LuaClanInfoMotdField", "rpgsoc_motd", 30)
    I.motdBtn = mkbtn(pane, info, "LuaClanInfoSetMotd", "Set MOTD", 0.72,
        UITheme.button.mainFill, function()
            exec("rpgsocialcmd /clanmotd " ..
                (C_Engine.GetCVar("rpgsoc_motd") or ""))
            C_Engine.SetCVar("rpgsoc_motd", "")
            exec('rpgsocialreq 0 ""')
            infoSig = nil
        end)
    I.infoLabel = mktext(pane, "LuaClanInfoInfoLabel", 0.72, UITheme.color.faint)
    I.infoLines = {}
    for i = 1, 3 do
        I.infoLines[i] = mktext(pane, "LuaClanInfoInfo" .. i, 0.72,
            UITheme.color.muted)
    end
    I.infoField = mkfield(pane, "LuaClanInfoInfoField", "rpgsoc_info", 30)
    I.infoBtn = mkbtn(pane, info, "LuaClanInfoSetInfo", "Set Info", 0.72,
        UITheme.button.mainFill, function()
            exec("rpgsocialcmd /claninfo " ..
                (C_Engine.GetCVar("rpgsoc_info") or ""))
            C_Engine.SetCVar("rpgsoc_info", "")
            exec('rpgsocialreq 0 ""')
            infoSig = nil
        end)
    I.logLabel = mktext(pane, "LuaClanInfoLogLabel", 0.72, UITheme.color.faint)
    I.log = CreateFrame("ScrollList", "LuaClanInfoLog", pane)
    I.log:SetSize(COL_W, 4)
    I.log:SetStrata("medium")
    I.logRows = {}
    for i = 1, MAX_LOG do
        I.logRows[i] = mktext(I.log, "LuaClanInfoLogRow" .. i, 0.62,
            UITheme.color.text)
    end
    I.logEmpty = mktext(I.log, "LuaClanInfoLogEmpty", 0.7, UITheme.color.text)
    I.backBtn = mkbtn(pane, info, "LuaClanInfoBack", "Back to Social", 0.85, nil,
        back_to_social)
end

local function place_lines(lines, pane, text, y)
    local wrapped = wrap(text, 0.72, COL_W - 1)
    for i, f in ipairs(lines) do
        if i <= #wrapped then
            f:SetVisible(true)
            f:SetText(wrapped[i])
            place(f, pane, 0.5, y + (i - 1) * 0.8)
        else
            f:SetVisible(false)
        end
    end
    return math.min(#wrapped, #lines) * 0.8
end

function refresh_claninfo()
    if not info then return end
    local logRows = C_Social.GetLogRows()
    local parts = {
        C_Social.GetClanInfo(3), C_Social.GetClanInfo(4),
        C_Social.Can(8), C_Social.Can(64), logRows,
    }
    for i = 0, math.min(logRows, MAX_LOG) - 1 do
        parts[#parts + 1] = C_Social.GetLogLine(i)
    end
    local sig = table.concat(parts, "\30")
    if sig == infoSig then return end
    infoSig = sig

    local pane, paneH = I.pane, PANEL_H - 2.2
    local backY = paneH - 1.1
    local y = 0.15
    I.motdLabel:SetVisible(true)
    I.motdLabel:SetText("Message of the Day")
    place(I.motdLabel, pane, 0.5, y)
    y = y + 0.85
    local motd = C_Social.GetClanInfo(3) or ""
    y = y + place_lines(I.motdLines, pane,
        motd ~= "" and motd or "(none set)", y) + 0.15
    if C_Social.Can(8) == 1 then
        center_row(pane, {
            { frame = I.motdField, w = 31 },
            btn_item(I.motdBtn, "Set MOTD", 0.72),
        }, y, 0.8)
        y = y + 1.2
    else
        I.motdField:SetVisible(false)
        I.motdBtn:SetVisible(false)
    end
    I.infoLabel:SetVisible(true)
    I.infoLabel:SetText("Clan Info")
    place(I.infoLabel, pane, 0.5, y)
    y = y + 0.85
    local inf = C_Social.GetClanInfo(4) or ""
    y = y + place_lines(I.infoLines, pane,
        inf ~= "" and inf or "(none set)", y) + 0.15
    if C_Social.Can(64) == 1 then
        center_row(pane, {
            { frame = I.infoField, w = 31 },
            btn_item(I.infoBtn, "Set Info", 0.72),
        }, y, 0.8)
        y = y + 1.2
    else
        I.infoField:SetVisible(false)
        I.infoBtn:SetVisible(false)
    end
    I.logLabel:SetVisible(true)
    I.logLabel:SetText("Clan Log")
    place(I.logLabel, pane, 0.5, y)
    y = y + 0.85
    I.log:SetSize(COL_W, math.max(backY - y - 0.2, 0.8))
    place(I.log, pane, 0, y)
    for i = 1, MAX_LOG do
        local f = I.logRows[i]
        if i <= logRows then
            f:SetVisible(true)
            f:SetText(C_Social.GetLogLine(i - 1) or "")
            place(f, I.log, 0.5, (i - 1) * 0.72)
        else
            f:SetVisible(false)
        end
    end
    I.logEmpty:SetVisible(logRows == 0)
    if logRows == 0 then
        center_text(I.logEmpty, I.log, "No clan activity yet.", 0.7, 0.8)
    end
    center_row(pane, { btn_item(I.backBtn, "Back to Social", 0.85) }, backY)
    record(info, "refresh log=" .. logRows, C_Social.Can(8))
end

-- Entry points ----------------------------------------------------------
-- The Social Clan tab already sent rpgsocialreq 4 / 3 before closing
-- itself, exactly as it did before showgui; these just open.
function open_frame_clancontrol()
    if not ctrl then build_control() end
    ctrlSig = nil
    OpenFramePanel("LuaClanControlPanel")
    refresh_clancontrol()
end

function open_frame_claninfo()
    if not info then build_info() end
    infoSig = nil
    OpenFramePanel("LuaClanInfoPanel")
    refresh_claninfo()
end
