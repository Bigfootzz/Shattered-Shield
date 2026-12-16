-- tutorial_frame.lua: Getting Started tutorial (Ed, Dec 13 2026,
-- tester feedback): opens on first load into the game with a new
-- character; photo pages with brief descriptions, flip page to
-- page, X to close, checkbox "don't show again" for the next new
-- character.
--
-- Trigger (client-only, no protocol change): rpg_on_charcreateres
-- sets the persisted SVARP rpg_tutorial_pending to the new
-- character's name; the N_SPAWNSTATE handler fires
-- lua_ui_frame_tutorial on that character's first spawn in rpg_01
-- unless the persisted VARP rpg_tutorial_dontshow is checked.
-- Closing (X or DONE) clears the pending name, so it shows once
-- per new character; a crash with it open re-shows it next entry.
-- Manual open for testing/re-reading: lua_ui_frame_tutorial.
--
-- Photos are square crops (the FRAME_IMAGE emitter lays out a
-- square box, ui_frame.h) captured in game, shipped in
-- packages/ui/rpg/tutorial/. A missing texture draws nothing, so
-- keep these paths exact.
--
-- Binds below are the real defaults (data/defaults.cfg +
-- data/menus/rpg.cfg map_changed): WASD move, Space jump, hold
-- right mouse to look, wheel zoom, F talk, 1-0 action bar,
-- I/C/J/O panels, Y chat, Tab target. T is deliberately unbound.
-- Quest cursor: "?" = quest available, "!" = turn-in
-- (fps.cpp hoverstate). Mana orb LEFT (blue), health orb RIGHT
-- (red) -- opposite of Diablo, say so plainly.

-- Height 23.35: nav row at y=19.4, "Don't show again" centered
-- on its own row below it at y=20.75 (Ed, Dec 13), same bottom
-- margin the nav row had when the checkbox shared its row.
local PANEL_W, PANEL_H = 40, 23.35

local pages = {
    {
        title = "Welcome to Shattered Shield",
        photo = "packages/ui/rpg/tutorial/page_move.png",
        lines = {
            "Move with W, A, S and D. Space jumps.",
            "Hold right mouse and drag to look around;",
            "the mouse wheel zooms the camera.",
            "Left-click a creature or person to select them.",
        },
    },
    {
        title = "Your Orbs and Action Bar",
        photo = "packages/ui/rpg/tutorial/page_orbs.png",
        lines = {
            "Blue orb (left) is mana. Red orb (right) is health.",
            "The thin bar above fills toward your next level.",
            "Abilities sit in the numbered slots: press 1-0",
            "or click a slot to use it. Tab cycles targets.",
        },
    },
    {
        title = "The Map and Its Icons",
        photo = "packages/ui/rpg/tutorial/page_map.png",
        lines = {
            "The round map (top right) turns with your camera.",
            "Cyan arrow is you. Gold dots are village people;",
            "orange is a quest target, green is a gather node.",
            "Circles around the map open panels. Click them.",
        },
    },
    {
        title = "Quests, Talking and Panels",
        photo = "packages/ui/rpg/tutorial/page_quests.png",
        lines = {
            "Hover a person: ? means they have a quest for you,",
            "! means you can turn one in. Press F to talk.",
            "I inventory, C character, J quest log, O social.",
            "Y opens chat. Support icon by the clock: GM Jarvis.",
        },
    },
}

local panel = nil
local W = {}
local page = 1

local function record_event(name, value)
    if panel then panel:SetState("lastEvent", name .. "=" .. tostring(value)) end
end
function tutorial_lastevent()
    if panel then
        engine.execute('echo "TUTORIAL-LASTEVENT ' .. panel:GetState("lastEvent", "none") .. '"')
    end
end

local function place(f, x, y)
    f:ClearPoints()
    f:SetPoint("TOPLEFT", panel, "TOPLEFT", x, y)
end

local function center(f, text, scale, y)
    -- SetTextScale MUST match the scale centerText measures at:
    -- without it text renders full-size from a centered-at-small-
    -- scale x, shifted right and overflowing (Ed, Dec 13 proof).
    f:SetTextScale(scale)
    f:SetText(text)
    UIContainer.centerText(panel, f, text, scale, { y = y, width = PANEL_W })
end

local function close_tutorial()
    -- Consume only this character's pending flag on close (pending
    -- is a per-character list now): crash with the tutorial open
    -- and it comes back on next entry. Manual opens consume nothing.
    C_Engine.Execute("rpg_tutorial_closed")
    CloseFramePanel()
end

local function show_page(i)
    page = math.max(1, math.min(#pages, i))
    local p = pages[page]
    center(W.pageTitle, p.title, 0.9, 2.3)
    W.photo:SetTexture(p.photo)
    -- Body lines share one left edge (block centered by its widest
    -- line) so the paragraph reads aligned, not ragged-centered.
    local bodyScale, widest = 0.68, 0
    for n = 1, 4 do
        if p.lines[n] then
            widest = math.max(widest, UITextWidth(p.lines[n], bodyScale))
        end
    end
    local bodyX = (PANEL_W - widest) / 2 + 2.4 -- emitter x-scale, measured Dec 13
    for n = 1, 4 do
        if p.lines[n] then
            W.lines[n]:SetVisible(true)
            W.lines[n]:SetTextScale(bodyScale)
            W.lines[n]:SetText(p.lines[n])
            place(W.lines[n], bodyX, 14.7 + (n - 1) * 1.05)
        else
            W.lines[n]:SetVisible(false)
        end
    end
    center(W.indicator, page .. " / " .. #pages, 0.8, 19.4)
    W.prev:SetVisible(page > 1)
    W.next:SetText(page == #pages and "DONE" or "NEXT")
    record_event("page", page)
end

local function build()
    panel = CreateFrame("Frame", "LuaTutorialPanel", UIParent)
    panel:SetSize(PANEL_W, PANEL_H)
    panel:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    panel:SetStrata("medium")
    panel:SetFillColor(UITheme.color.panel)

    local title = CreateFrame("Title", "LuaTutorialTitle", panel)
    title:SetText("GETTING STARTED")
    title:SetColor(UITheme.color.title)
    title:SetPoint("TOP", panel, "TOP", 0, UITheme.spacing.titleY)

    local xbtn = CreateFrame("Button", "LuaTutorialClose", panel)
    xbtn:SetText("X")
    xbtn:SetColor(UITheme.color.white)
    xbtn:SetPoint("TOPRIGHT", panel, "TOPRIGHT",
        UITheme.spacing.closeX, UITheme.spacing.titleY)
    xbtn:SetScript("OnClick", function(self, value)
        record_event("close", value)
        close_tutorial()
    end)

    W.pageTitle = CreateFrame("Text", "LuaTutorialPageTitle", panel)
    W.pageTitle:SetColor(UITheme.color.title)
    W.pageTitle:SetFitWidth(PANEL_W - 2)

    -- Square photo: 20 FONTW x 10 FONTH is square in gui px.
    W.photo = CreateFrame("Image", "LuaTutorialPhoto", panel)
    -- Drawn photo is square on screen (~16.6 FONTW wide at 10 FONTH
    -- tall on 16:9), narrower than its 20-FONTW rect was, so it sat
    -- left of center; size the rect to the drawn square.
    W.photo:SetSize(16.6, 10)
    place(W.photo, 10.0, 3.9) -- drawn square centers on panel, measured
    W.photo:SetStrata("medium")

    W.lines = {}
    for n = 1, 4 do
        local t = CreateFrame("Text", "LuaTutorialLine" .. n, panel)
        t:SetColor(UITheme.color.text)
        -- Dec 15: no SetFitWidth on body lines. Fit-width shrinks
        -- each line individually, so longer lines rendered smaller
        -- than shorter ones (Ed's screenshot). One shared scale,
        -- block width from the widest line: constant font size.
        W.lines[n] = t
    end

    local cb = CreateFrame("CheckBox", "LuaTutorialDontShow", panel)
    cb:SetTextScale(0.8)
    cb:SetText("Don't show again")
    cb:SetColor(UITheme.color.white)
    cb:SetCVar("rpg_tutorial_dontshow")
    -- Centered on its own row below the BACK / indicator / NEXT
    -- nav row (Ed, Dec 13). Checkbox layout width is text plus
    -- icon/padding at its text scale; the solver's 3 FONTW pad
    -- (ui_frame.cpp refreshContentSize) overstates the drawn
    -- width by ~0.5 FONTW (measured Dec 13: drawn center 955 vs
    -- panel center 960 at 1920x1080), so center on 2.34.
    local cbW = UITextWidth("Don't show again", 0.8) + 2.34 * 0.8
    place(cb, (PANEL_W - cbW) / 2, 20.75)
    cb:SetScript("OnValueChanged", function(self, value)
        record_event("dontshow", value)
        C_Engine.Execute("writecfg")
    end)

    W.indicator = CreateFrame("Text", "LuaTutorialIndicator", panel)
    W.indicator:SetColor(UITheme.color.muted)

    W.prev = CreateFrame("Button", "LuaTutorialPrev", panel)
    W.prev:SetTextScale(0.8)
    W.prev:SetText("BACK")
    W.prev:SetColor(UITheme.button.secondaryText)
    W.prev:SetFillColor(UITheme.button.secondaryFill)
    W.prev:SetMinWidth(7)
    place(W.prev, PANEL_W - 15.7, 19.4)
    W.prev:SetScript("OnClick", function(self, value)
        show_page(page - 1)
    end)

    W.next = CreateFrame("Button", "LuaTutorialNext", panel)
    W.next:SetTextScale(0.8)
    W.next:SetText("NEXT")
    W.next:SetColor(UITheme.button.mainText)
    W.next:SetFillColor(UITheme.button.mainFill)
    W.next:SetMinWidth(7)
    place(W.next, PANEL_W - 7.7, 19.4)
    W.next:SetScript("OnClick", function(self, value)
        if page == #pages then
            record_event("done", value)
            close_tutorial()
        else
            show_page(page + 1)
        end
    end)
end

local built = false

function open_frame_tutorial()
    if not built then
        build()
        built = true
    end
    show_page(1)
    local count = OpenFramePanel("LuaTutorialPanel")
    if panel and count then
        panel:SetState("openCount", tostring(count))
    end
end
