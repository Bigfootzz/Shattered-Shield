-- input_test.lua: Phase 3 input/event proof panel (Ed, Dec 4).
-- A retained frame tree demonstrating hover, click (topmost wins),
-- drag, scroll, modal capture and a screen-anchored HUD frame.
-- Open with: lua_ui_frame_input_test  (ICOMMAND, console-only — no
-- main-menu button is wired in Phase 3; menu wiring is the Phase 4
-- migration, carry-over (a)).
--
-- Layout notes (the row emitter is row-based — see ui_frame.cpp):
-- every vertical gap between consecutive rows is 0 or > 0.5 FONTH, so
-- the rendered position matches the solved rect exactly (gaps of
-- 0.5 or less are dropped by the emitter). All content rows anchor
-- absolutely to the panel, so the status text changing width never
-- shifts anything below it.
--
--   * LowerBox (16x4 at (1,5)) with UpperBox (8x3 at (8,1) inside it,
--     dialog strata) — the topmost-click test: clicking UpperBox must
--     fire only UpperBox, clicking LowerBox outside UpperBox only
--     LowerBox.
--   * DragBox (8x2 at (1,11), draggable) — press-drag-release moves
--     it; the new anchor offsets persist across close/reopen.
--   * ScrollList (18x6 at (24,5), 10 rows of 1 FONTH) — wheel over it
--     scrolls; the engine scroll offset is retained state.
--   * Modal (20x8, centered, dialog strata, hidden until OPEN MODAL)
--     — while open, clicks outside it must not reach the panel.
--   * HUD frame (10x2 at (1,1) on UIScreen) — screen-anchored, outside
--     any panel; it stays visible after the panel closes.

local panel = nil
local status = nil

local function record_event(name, value)
    local s = name .. "=" .. tostring(value)
    if panel then panel:SetState("lastEvent", s) end
    if status then status:SetText(s) end
end

function input_test_lastevent()
    if panel then
        engine.execute('echo "INPUT-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

local function build_input_test_panel()
    panel = CreateFrame("Frame", "InputTestPanel", UIParent)
    panel:SetSize(44, 20)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(0x14141C)

    local title = CreateFrame("Title", "InputTestTitle", panel)
    title:SetText("INPUT TEST")
    title:SetColor(0xFFCC33)
    title:SetPoint("TOP", panel, "TOP", 0, 1.0)

    status = CreateFrame("Text", "InputTestStatus", panel)
    status:SetText("Ready")
    status:SetColor(0xCCCCCC)
    status:SetPoint("TOPLEFT", panel, "TOPLEFT", 1.0, 3.0)

    -- Lower box (click/hover target) with the upper box on top of it.
    local lower = CreateFrame("Rect", "InputTestLower", panel)
    lower:SetSize(16, 4)
    lower:SetPoint("TOPLEFT", panel, "TOPLEFT", 1, 5)
    lower:SetStrata("medium")
    lower:SetFillColor(0x334455)
    lower:SetScript("OnHover", function(self, value) record_event("hover LowerBox", value) end)
    lower:SetScript("OnClick", function(self, value) record_event("click LowerBox", value) end)

    local upper = CreateFrame("Rect", "InputTestUpper", lower)
    upper:SetSize(8, 3)
    upper:SetPoint("TOPLEFT", lower, "TOPLEFT", 8, 1.0)
    upper:SetStrata("dialog")
    upper:SetFillColor(0x883344)
    upper:SetScript("OnHover", function(self, value) record_event("hover UpperBox", value) end)
    upper:SetScript("OnClick", function(self, value) record_event("click UpperBox", value) end)

    -- Draggable box: press-drag-release moves it; the new position is
    -- retained in its anchor offsets.
    local drag = CreateFrame("Rect", "InputTestDrag", panel)
    drag:SetSize(8, 2)
    drag:SetPoint("TOPLEFT", panel, "TOPLEFT", 1, 11)
    drag:SetStrata("medium")
    drag:SetFillColor(0x336633)
    drag:SetDraggable(true)
    drag:SetScript("OnClick", function(self, value) record_event("click DragBox", value) end)
    drag:SetScript("OnDrag", function(self, value)
        local x, y, w, h = self:GetRect()
        record_event("drag DragBox", value .. " at " .. string.format("%.0f,%.0f", x, y))
    end)

    -- Scrollable list: 10 rows of 1 FONTH in a 6-FONTH viewport
    -- (max scroll 4 rows = 256 gui px, 2 wheel notches per row).
    local list = CreateFrame("ScrollList", "InputTestScroll", panel)
    list:SetSize(18, 6)
    list:SetPoint("TOPLEFT", panel, "TOPLEFT", 24, 5)
    list:SetStrata("medium")
    list:SetScript("OnScroll", function(self, value) record_event("scroll ScrollList", value) end)
    local prev = nil
    for i = 1, 10 do
        local row = CreateFrame("Text", "InputTestRow" .. i, list)
        row:SetSize(18, 1)
        row:SetText("Row " .. i)
        row:SetColor(0xDDDDDD)
        if prev then
            row:SetPoint("TOPLEFT", prev, "BOTTOMLEFT", 0, 0)
        else
            row:SetPoint("TOPLEFT", list, "TOPLEFT", 0, 0)
        end
        prev = row
    end

    -- Modal dialog: a child of the panel, but rendered + hit-tested by
    -- the modal gui (centered, on top). Hidden until OPEN MODAL.
    local modal = CreateFrame("Frame", "InputTestModal", panel)
    modal:SetSize(20, 8)
    modal:SetPoint("CENTER", panel, "CENTER", 0, 0)
    modal:SetStrata("dialog")
    modal:SetFillColor(0x221133)
    modal:SetModal(true)
    modal:SetVisible(false)
    local mbody = CreateFrame("Rect", "InputTestModalBody", modal)
    mbody:SetSize(20, 8)
    mbody:SetPoint("TOPLEFT", modal, "TOPLEFT", 0, 0)
    mbody:SetStrata("medium")
    mbody:SetFillColor(0x221133)
    local mtitle = CreateFrame("Title", "InputTestModalTitle", mbody)
    mtitle:SetText("MODAL PANEL")
    mtitle:SetColor(0xFFCC33)
    mtitle:SetPoint("TOP", mbody, "TOP", 0, 1.0)
    local mclose = CreateFrame("Button", "InputTestModalClose", mbody)
    mclose:SetText("CLOSE MODAL")
    mclose:SetColor(0xFFFFFF)
    mclose:SetPoint("BOTTOM", mbody, "BOTTOM", 0, -1.0)
    mclose:SetScript("OnClick", function(self, value)
        record_event("click ModalClose", value)
        modal:SetVisible(false)
    end)

    local openmodal = CreateFrame("Button", "InputTestOpenModal", panel)
    openmodal:SetText("OPEN MODAL")
    openmodal:SetColor(0xFFFFFF)
    openmodal:SetPoint("BOTTOMLEFT", panel, "BOTTOMLEFT", 1.5, -1.2)
    openmodal:SetScript("OnClick", function(self, value)
        record_event("click OpenModal", value)
        modal:SetVisible(true)
    end)

    local close = CreateFrame("Button", "InputTestClose", panel)
    close:SetText("CLOSE")
    close:SetColor(0xFFFFFF)
    close:SetPoint("BOTTOMRIGHT", panel, "BOTTOMRIGHT", -1.5, -1.2)
    close:SetScript("OnClick", function(self, value)
        record_event("click Close", value)
        CloseFramePanel()
    end)

    -- HUD frame: anchored to the screen (UIScreen), not to any panel.
    -- It stays visible after the panel closes.
    local hud = CreateFrame("Rect", "InputTestHud", UIScreen)
    hud:SetSize(10, 2)
    hud:SetPoint("TOPLEFT", UIScreen, "TOPLEFT", 1, 1)
    hud:SetStrata("medium")
    hud:SetFillColor(0xCC9933)
    hud:SetScript("OnHover", function(self, value) record_event("hover Hud", value) end)
    hud:SetScript("OnClick", function(self, value) record_event("click Hud", value) end)
    local hudtext = CreateFrame("Text", "InputTestHudText", hud)
    hudtext:SetText("HUD")
    hudtext:SetColor(0x111111)
    hudtext:SetPoint("TOPLEFT", hud, "TOPLEFT", 1.0, 0.6)
end

local built = false

function open_frame_input_test()
    if not built then
        build_input_test_panel()
        built = true
    end
    local count = OpenFramePanel("InputTestPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
end
