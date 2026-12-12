-- journal_frame.lua: retained-mode Quest Log panel (Ed, Dec 11 2026,
-- second Lua menu after the social proof: "It looks ok..its getting
-- there"). Measured layout, scroll clipping, panel sized to content.
--
-- The CubeScript `newgui rpgjournal` / `rpgabandonconfirm`
-- definitions stay INTACT in data/menus/rpg.cfg; this panel replaces
-- the entry point (lua_ui_frame_journal: J key), the Spells/social
-- precedent. Data reads go through C_Quests (thin wrappers over the
-- rpg_journal_* ICOMMANDs, structured rows from rpg_buildjournal:
-- qid/pool/stage/have/need/name/giver/detail, ordered Active,
-- Available, Completed). Actions execute the exact commands the
-- CubeScript journal executed: rpgjournalreq on open (the sync half
-- of rpgjournal), rpgquestabandon <qid> on confirm. No protocol
-- change. The abandon confirm is a Lua pane in this panel (same
-- wording as rpgabandonconfirm); Keep returns to the list.
--
-- Quest board (Dec 12): this panel is also the board - Available /
-- Active / Completed sections from the pool rows, Abandon on active
-- rows (existing rpgquestabandon), and an Accept button on available
-- rows. There is no accept-by-qid command and no talk-by-NPC command
-- a panel click may send (rpgtalknear is hardware-gated, rpgtalk
-- talks to the selected/picked NPC, which may not be the giver), so
-- Accept cannot honestly accept from here: it opens a pane naming
-- the giver to speak with (the "!" marker over their head, Dec 12
-- render markers). Active rows whose objective count is met carry
-- the matching "?" prefix and a ready-to-turn-in meta line; talk
-- objectives report need 0, so their "?" lives on the NPC marker
-- only, not on the board row.
--
-- Layout: panel 48 wide, content column 44 at a 2 FONTW margin,
-- height sized to the measured content (capped, then the list
-- scrolls) so short logs do not leave an empty lower panel. Detail
-- text wraps by measured width (UITextWidth), never string-length
-- guesses. Refresh is a 250 ms signature check from OnUpdate, so a
-- quest sync while open (abandon result, progress tick) rebuilds
-- live like the CubeScript window did.

local PANEL_W = 48
local MARGIN = 2
local COL_W = PANEL_W - 2 * MARGIN -- 44
local LIST_Y = 3.2
local MAX_LIST_H = 15.0
local MIN_PANEL_H = 9.0
local MAX_LINES = 160
local MAX_BTNS = 24
local POOL_ACTIVE, POOL_AVAILABLE, POOL_COMPLETED = 2, 1, 3

local panel = nil
local W = {}
local confirmQid, confirmName = nil, ""
local acceptQid, acceptName, acceptGiver = nil, "", ""
local lastSig = nil
local lastCheck = 0

local function exec(s) C_Engine.Execute(s) end

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function journal_lastevent()
    if panel then
        engine.execute('echo "JOURNAL-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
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

-- Measured word wrap: lines that fit width at scale, by real font.
local function wrap(text, scale, width)
    local lines, line = {}, ""
    for word in tostring(text or ""):gmatch("%S+") do
        local trial = line == "" and word or (line .. " " .. word)
        if line ~= "" and UITextWidth(trial, scale) > width then
            lines[#lines + 1] = line
            line = word
        else
            line = trial
        end
    end
    if line ~= "" then lines[#lines + 1] = line end
    if #lines == 0 then lines[1] = "" end
    return lines
end

local function build()
    panel = CreateFrame("Frame", "LuaJournalPanel", UIParent)
    panel:SetSize(PANEL_W, MIN_PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)
    panel:SetScript("OnUpdate", function(self, millis)
        if millis - lastCheck >= 250 then
            lastCheck = millis
            refresh_journal()
        end
    end)

    local title = CreateFrame("Title", "LuaJournalTitle", panel)
    title:SetText("Quest Log")
    title:SetTextScale(1.2)
    title:SetColor(UITheme.color.title)
    local tw = UITextWidth("Quest Log", 1.2)
    place(title, panel, (PANEL_W - tw) / 2, 0.55)

    local xbtn = mkbtn(panel, "LuaJournalClose", "X", 1.0, nil, function()
        CloseFramePanel()
    end)
    xbtn:ClearPoints()
    xbtn:SetPoint("TOPRIGHT", panel, "TOPRIGHT", -1.0, 0.55)

    local divider = CreateFrame("Rect", "LuaJournalDivider", panel)
    divider:SetSize(COL_W, 0.08)
    divider:SetFillColor(0x3A3A4A)
    place(divider, panel, MARGIN, 2.95)

    W.list = CreateFrame("ScrollList", "LuaJournalList", panel)
    W.list:SetSize(COL_W, 4)
    W.list:SetStrata("medium")
    place(W.list, panel, MARGIN, LIST_Y)
    W.lines = {}
    for i = 1, MAX_LINES do
        W.lines[i] = mktext(W.list, "LuaJournalLine" .. i, 0.62, UITheme.color.text)
    end
    W.btns = {}
    for i = 1, MAX_BTNS do
        -- One pool for both row actions: Abandon (active rows) and
        -- Accept (available rows); text/action are set per row in
        -- refresh_journal.
        local b = mkbtn(W.list, "LuaJournalRowBtn" .. i, "Abandon", 0.72, nil,
            function(self)
                if self:GetState("action", "") == "accept" then
                    acceptQid = tonumber(self:GetState("qid", "0"))
                    acceptName = self:GetState("qname", "")
                    acceptGiver = self:GetState("qgiver", "")
                else
                    confirmQid = tonumber(self:GetState("qid", "0"))
                    confirmName = self:GetState("qname", "")
                end
                lastSig = nil
                refresh_journal()
            end)
        W.btns[i] = b
    end

    -- Abandon confirm pane (rpgabandonconfirm wording, Lua layout).
    W.confirm = CreateFrame("Rect", "LuaJournalConfirm", panel)
    W.confirm:SetSize(COL_W, 6)
    W.confirm:SetFillColor(UITheme.color.panel)
    place(W.confirm, panel, MARGIN, LIST_Y)
    W.cTitle = mktext(W.confirm, "LuaJournalCTitle", 0.9, UITheme.color.title)
    W.cBody1 = mktext(W.confirm, "LuaJournalCBody1", 0.62, UITheme.color.text)
    W.cBody2 = mktext(W.confirm, "LuaJournalCBody2", 0.62, UITheme.color.muted)
    W.cAbandon = mkbtn(W.confirm, "LuaJournalCAbandon", "Abandon", 0.85,
        UITheme.button.mainFill, function()
            if confirmQid then exec("rpgquestabandon " .. confirmQid) end
            confirmQid = nil
            CloseFramePanel()
        end)
    W.cKeep = mkbtn(W.confirm, "LuaJournalCKeep", "Keep", 0.85, nil, function()
        confirmQid = nil
        lastSig = nil
        refresh_journal()
    end)
    -- Accept pane's only button (same confirm pane, accept wording).
    W.cBack = mkbtn(W.confirm, "LuaJournalCBack", "Back", 0.85, nil, function()
        acceptQid = nil
        lastSig = nil
        refresh_journal()
    end)
end

local function signature()
    local parts = { tostring(confirmQid), tostring(acceptQid) }
    local rows = C_Quests.GetRows()
    parts[#parts + 1] = rows
    for i = 0, rows - 1 do
        parts[#parts + 1] = C_Quests.GetRowInt(i, 0)
        parts[#parts + 1] = C_Quests.GetRowInt(i, 1)
        parts[#parts + 1] = C_Quests.GetRowInt(i, 2)
        parts[#parts + 1] = C_Quests.GetRowInt(i, 3)
        parts[#parts + 1] = C_Quests.GetRowInt(i, 4)
        parts[#parts + 1] = C_Quests.GetRowStr(i, 2)
    end
    return table.concat(parts, "\30")
end

local function set_panel_height(listH)
    local h = math.max(MIN_PANEL_H, LIST_Y + listH + 0.8)
    panel:SetSize(PANEL_W, h)
    return h
end

function refresh_journal()
    if not panel then return end
    local sig = signature()
    if sig == lastSig then return end
    lastSig = sig

    if confirmQid or acceptQid then
        W.list:SetVisible(false)
        W.confirm:SetVisible(true)
        set_panel_height(6.4)
        local y = 0.6
        local t, body1, body2
        if acceptQid then
            t = "Accept " .. acceptName .. "?"
            body1 = acceptGiver ~= ""
                and ("Speak with " .. acceptGiver .. " to accept this quest.")
                or "Speak with the quest giver to accept this quest."
            body2 = "Look for the ! marker over their head."
        else
            t = "Abandon " .. confirmName .. "?"
            body1 = "Progress is lost."
            body2 = "You can take it again from the quest giver."
        end
        W.cTitle:SetText(t)
        UIContainer.centerText(W.confirm, W.cTitle, t, 0.9,
            { y = y, width = COL_W })
        y = y + 0.9 + 0.4
        for _, item in ipairs({
            { W.cBody1, body1 },
            { W.cBody2, body2 },
        }) do
            item[1]:SetText(item[2])
            UIContainer.centerText(W.confirm, item[1], item[2], 0.62,
                { y = y, width = COL_W })
            y = y + 0.62 + 0.2
        end
        y = y + 0.5
        W.cAbandon:SetVisible(not acceptQid)
        W.cKeep:SetVisible(not acceptQid)
        W.cBack:SetVisible(acceptQid ~= nil)
        if acceptQid then
            UIContainer.centerRow(W.confirm, {
                { frame = W.cBack, w = UIContainer.buttonWidth("Back", 0.85) },
            }, { y = y, spacing = 1.5, width = COL_W })
            record_event("accept", acceptQid)
        else
            UIContainer.centerRow(W.confirm, {
                { frame = W.cAbandon, w = UIContainer.buttonWidth("Abandon", 0.85) },
                { frame = W.cKeep, w = UIContainer.buttonWidth("Keep", 0.85) },
            }, { y = y, spacing = 1.5, width = COL_W })
            record_event("confirm", confirmQid)
        end
        return
    end

    W.confirm:SetVisible(false)
    W.list:SetVisible(true)

    local rows = C_Quests.GetRows()
    local counts = { [POOL_ACTIVE] = 0, [POOL_AVAILABLE] = 0, [POOL_COMPLETED] = 0 }
    for i = 0, rows - 1 do
        local pool = C_Quests.GetRowInt(i, 1)
        if counts[pool] then counts[pool] = counts[pool] + 1 end
    end

    local li, bi, y = 0, 0, 0
    local function line(text, scale, color, x)
        li = li + 1
        if li > MAX_LINES then return end
        local f = W.lines[li]
        f:SetText(text)
        f:SetTextScale(scale)
        f:SetSize(COL_W - 0.2, scale)
        f:SetColor(color)
        place(f, W.list, x or 0, y)
        f:SetVisible(true)
        y = y + scale
    end
    local function wrapped(text, scale, color, x)
        for _, l in ipairs(wrap(text, scale, COL_W - (x or 0) - 0.2)) do
            line(l, scale, color, x)
            y = y + 0.08
        end
    end

    if rows == 0 then
        local t = "No quests yet."
        li = li + 1
        local f = W.lines[li]
        f:SetText(t); f:SetTextScale(0.8); f:SetColor(UITheme.color.text)
        UIContainer.centerText(W.list, f, t, 0.8, { y = 1.2, width = COL_W })
        f:SetVisible(true)
        local h = "Speak with a quest giver in the village to begin."
        li = li + 1
        f = W.lines[li]
        f:SetText(h); f:SetTextScale(0.62); f:SetColor(UITheme.color.faint)
        UIContainer.centerText(W.list, f, h, 0.62, { y = 2.2, width = COL_W })
        f:SetVisible(true)
        y = 3.4
    else
        local sections = {
            { pool = POOL_ACTIVE, label = "Active Quests" },
            { pool = POOL_AVAILABLE, label = "Available" },
            { pool = POOL_COMPLETED, label = "Completed" },
        }
        for _, sec in ipairs(sections) do
            if counts[sec.pool] > 0 then
                if y > 0 then y = y + 0.45 end
                line(sec.label .. " (" .. counts[sec.pool] .. ")",
                    0.72, UITheme.color.faint, 0)
                y = y + 0.25
                for i = 0, rows - 1 do
                    if C_Quests.GetRowInt(i, 1) == sec.pool then
                        local qid = C_Quests.GetRowInt(i, 0)
                        local stage = C_Quests.GetRowInt(i, 2)
                        local have = C_Quests.GetRowInt(i, 3)
                        local need = C_Quests.GetRowInt(i, 4)
                        local name = C_Quests.GetRowStr(i, 0) or ""
                        local giver = C_Quests.GetRowStr(i, 1) or ""
                        local detail = C_Quests.GetRowStr(i, 2) or ""
                        local nameColor = sec.pool == POOL_ACTIVE
                            and UITheme.color.title
                            or (sec.pool == POOL_AVAILABLE
                                and UITheme.color.white or UITheme.color.faint)
                        -- "?" mirrors the NPC turn-in marker when the
                        -- objective count is met (talk objectives
                        -- report need 0; see header note).
                        local ready = sec.pool == POOL_ACTIVE
                            and need > 0 and have >= need
                        local prefix = sec.pool == POOL_AVAILABLE and "! "
                            or (ready and "? "
                                or (sec.pool == POOL_COMPLETED and "* " or ""))
                        local nameY = y
                        line(prefix .. name, 0.8, nameColor, 0.5)
                        if (sec.pool == POOL_ACTIVE
                            or sec.pool == POOL_AVAILABLE)
                            and bi < MAX_BTNS then
                            bi = bi + 1
                            local b = W.btns[bi]
                            local action = sec.pool == POOL_ACTIVE
                                and "Abandon" or "Accept"
                            b:SetText(action)
                            b:SetState("action", string.lower(action))
                            b:SetState("qid", tostring(qid))
                            b:SetState("qname", name)
                            b:SetState("qgiver", giver)
                            local bw = UIContainer.buttonWidth(action, 0.72)
                            place(b, W.list, COL_W - bw, nameY)
                            b:SetVisible(true)
                        end
                        y = y + 0.12
                        local meta = {}
                        if sec.pool == POOL_ACTIVE then
                            if stage > 0 then meta[#meta + 1] = "Stage " .. stage end
                            if need > 0 then
                                meta[#meta + 1] = have .. "/" .. need
                            end
                            if ready then
                                meta[#meta + 1] = "Ready to turn in"
                            end
                        end
                        if giver ~= "" then
                            meta[#meta + 1] = (sec.pool == POOL_AVAILABLE
                                and "Accept from " or "from ") .. giver
                        end
                        if #meta > 0 then
                            line(table.concat(meta, "  -  "), 0.62,
                                UITheme.color.faint, 1.2)
                            y = y + 0.08
                        end
                        if detail ~= "" then
                            wrapped(detail, 0.62, UITheme.color.muted, 1.2)
                        end
                        y = y + 0.35
                    end
                end
            end
        end
    end

    for i = li + 1, MAX_LINES do W.lines[i]:SetVisible(false) end
    for i = bi + 1, MAX_BTNS do W.btns[i]:SetVisible(false) end

    local listH = math.min(math.max(y, 2.0), MAX_LIST_H)
    W.list:SetSize(COL_W, listH)
    set_panel_height(listH)
    record_event("refresh rows=" .. rows, li)
end

local built = false

function open_frame_journal()
    if not built then
        build()
        built = true
    end
    -- Same sync request + rebuild rpgjournal made on open.
    exec("rpgjournalreq")
    confirmQid = nil
    acceptQid = nil
    lastSig = nil
    local count = OpenFramePanel("LuaJournalPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
    refresh_journal()
end
