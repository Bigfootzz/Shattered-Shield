-- theme.lua: central UI theme + container helpers for the Lua frame
-- system (Godot item 11, Dec 11 2026). Loaded by lua_ui.cpp before
-- any frame script, so every panel reads its look from one place
-- instead of scattering literals. Values are the ones the existing
-- panels already used (spells_frame.lua / settings_frame.lua) and
-- the UI standards (~/workspace/ui-buttons-crafting/UI_STANDARDS.md):
-- dark steel panels, gold titles, burnt-orange main action only.
-- Changing a value here restyles every migrated panel at once;
-- nothing here changes layout by itself.
--
-- Units are FONTW (x) / FONTH (y), the frame system's native units.

UITheme = {
    color = {
        panel      = 0x14141C, -- window background (dark steel)
        title      = 0xFFCC33, -- gold panel titles
        text       = 0xDDDDDD, -- primary row/label text
        muted      = 0xCCCCCC, -- secondary text (desc, stats, counts)
        faint      = 0xAAAAAA, -- help/hint lines
        white      = 0xFFFFFF, -- button labels, sliders, checkboxes
        mainAction = 0xB34700, -- burnt orange, main action ONLY
                               -- ($rpg_mainbtn_orange in rpg.cfg)
        secondary  = 0x14141C, -- secondary buttons: dark, same as panel
    },
    spacing = {
        margin   = 4.0, -- content margin: steel interior inset is ~3.0 FONTW, so 4.0 leaves real padding inside the frame (Ed Dec 16)
        -- Header standard (Ed, Dec 16): EVERY window's title sits at
        -- titleY in the plaque and its X at the same y, right edge
        -- closeInset FONTW inside the panel's right edge -- one
        -- constant spot, never bleeding over the frame. Panels must
        -- use UITheme.header() instead of hand-placing title/X.
        titleY     = 0.65,
        titleScale = 1.2,
        closeInset = 5.3, -- X right edge inside the plaque's right end (plaque dark ends ~4.95 FONTW from panel edge), never on the frame
        closeScale = 0.85,
        -- Button standard (Ed, Dec 16): action buttons at 0.72,
        -- tabs at 0.8; nothing bigger inside a window.
        buttonScale = 0.72,
        tabScale    = 0.8,
        rowGap   = 0.6, -- vertical gap between content rows
        labelGap = 0.2, -- label-to-control gap
    },
    font = {
        -- Text frames render at the engine UI scale; fit width is the
        -- guitextfit bound. fitClearance is the scrollbar shave the
        -- Spells panel measured Dec 5 (column 21 -> bound 20.8).
        fitClearance = 0.2,
    },
    button = {
        mainFill      = 0xB34700,
        mainText      = 0xFFFFFF,
        secondaryFill = 0x14141C,
        secondaryText = 0xFFFFFF,
    },
}

-- UITheme.header(panel, titleName, titleText, closeName, onClose)
-- The one window header: gold title centered in the plaque at
-- titleY, X button at the same y with its right edge closeInset
-- FONTW inside the panel right edge. Returns title, xbtn so panels
-- with a dynamic title (character name, shop vendor) can SetText.
function UITheme.header(panel, titleName, titleText, closeName, onClose)
    local title = CreateFrame("Title", titleName, panel)
    title:SetText(titleText or "")
    title:SetTextScale(UITheme.spacing.titleScale)
    title:SetColor(UITheme.color.title)
    title:SetPoint("TOP", panel, "TOP", 0, UITheme.spacing.titleY)
    local xbtn = CreateFrame("Button", closeName, panel)
    xbtn:SetText("X")
    xbtn:SetTextScale(UITheme.spacing.closeScale)
    xbtn:SetColor(UITheme.color.white)
    xbtn:SetPoint("TOPRIGHT", panel, "TOPRIGHT",
        -UITheme.spacing.closeInset, UITheme.spacing.titleY)
    if onClose then xbtn:SetScript("OnClick", onClose) end
    return title, xbtn
end

-- Container helpers (Godot VBox/HBox, adapted): stack already-created
-- frames by anchoring each to the previous one, so callers stop
-- hand-chaining BOTTOMLEFT/RIGHT anchors and accumulating offsets.
-- The frame API has no GetSize, so callers pass each item's extent.
--
-- UIContainer.vstack(parent, items, opts)
--   items: array of { frame = f, h = height, x = xOffset (default 0) }
--   opts:  { x = first x offset, y = first y offset, spacing = gap }
--   First item anchors TOPLEFT to parent's TOPLEFT at (x, y); each
--   next anchors TOPLEFT to the previous item's BOTTOMLEFT at
--   (item.x - prev.x, spacing). Returns total height consumed.
-- UIContainer.hstack(parent, items, opts)
--   items: array of { frame = f, w = width, y = yOffset (default 0) }
--   Same idea left-to-right with LEFT/RIGHT anchors. Returns width.
UIContainer = {}

function UIContainer.vstack(parent, items, opts)
    opts = opts or {}
    local spacing = opts.spacing or 0
    local prev, prev_x, total = nil, 0, 0
    for i, item in ipairs(items) do
        local x = item.x or 0
        item.frame:ClearPoints()
        if prev then
            item.frame:SetPoint("TOPLEFT", prev, "BOTTOMLEFT", x - prev_x, spacing)
            total = total + spacing
        else
            item.frame:SetPoint("TOPLEFT", parent, "TOPLEFT", (opts.x or 0) + x, opts.y or 0)
        end
        total = total + (item.h or 0)
        prev, prev_x = item.frame, x
    end
    return total
end

function UIContainer.hstack(parent, items, opts)
    opts = opts or {}
    local spacing = opts.spacing or 0
    local prev, prev_y, total = nil, 0, 0
    for i, item in ipairs(items) do
        local y = item.y or 0
        item.frame:ClearPoints()
        if prev then
            item.frame:SetPoint("LEFT", prev, "RIGHT", spacing, y - prev_y)
            total = total + spacing
        else
            item.frame:SetPoint("TOPLEFT", parent, "TOPLEFT", opts.x or 0, (opts.y or 0) + y)
        end
        total = total + (item.w or 0)
        prev, prev_y = item.frame, y
    end
    return total
end

-- Measured layout (Dec 11 social migration): widths come from the real
-- font (UITextWidth, lua_ui.cpp), never from string-length guesses or
-- hand-tuned pads. A framed button's layout width is its text plus
-- 1 FONTW of frame padding each side, all at its text scale (the
-- solver's formula in ui_frame.cpp refreshContentSize).
function UIContainer.buttonWidth(text, scale)
    scale = scale or 1
    return UITextWidth(text, scale) + 2 * scale
end

-- UIContainer.centerRow(parent, items, opts)
--   items: array of { frame = f, w = measured width }
--   opts:  { y = row top offset in parent, spacing = gap,
--            width = parent content width (default: parent width is
--            unknown to Lua, so callers pass it) }
-- Anchors the row as one centered group: first item TOPLEFT at
-- ((width - total)/2, y), each next LEFT to the previous RIGHT.
-- Returns total width. Invisible items must be filtered by the
-- caller before the call, so conditional buttons re-center the row.
function UIContainer.centerRow(parent, items, opts)
    opts = opts or {}
    local spacing = opts.spacing or 0
    local total = 0
    for i, item in ipairs(items) do
        total = total + (item.w or 0)
        if i > 1 then total = total + spacing end
    end
    local x = ((opts.width or total) - total) / 2
    local prev = nil
    for i, item in ipairs(items) do
        item.frame:ClearPoints()
        if prev then
            -- TOPLEFT/TOPRIGHT, not LEFT/RIGHT: center anchors offset
            -- the tops of mixed-height items (field 1.0 beside button
            -- 0.85), and the row emitter groups by top edge, so the
            -- button dropped to the next row (Dec 11 social proof).
            item.frame:SetPoint("TOPLEFT", prev, "TOPRIGHT", spacing, 0)
        else
            item.frame:SetPoint("TOPLEFT", parent, "TOPLEFT", x, opts.y or 0)
        end
        prev = item.frame
    end
    return total
end

-- UIContainer.centerText(parent, frame, text, scale, opts)
-- Centers one text frame by its measured width. opts { y, width }.
function UIContainer.centerText(parent, frame, text, scale, opts)
    opts = opts or {}
    local w = UITextWidth(text, scale or 1)
    frame:ClearPoints()
    frame:SetPoint("TOPLEFT", parent, "TOPLEFT",
        ((opts.width or w) - w) / 2, opts.y or 0)
    return w
end
