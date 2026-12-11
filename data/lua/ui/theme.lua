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
        margin   = 1.0, -- standard content margin from panel edge
        titleY   = 1.0, -- title offset from panel top
        closeX   = -1.0, -- X button offset from panel top-right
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
