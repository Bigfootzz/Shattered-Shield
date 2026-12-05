-- SampleHud: Phase 4 sample add-on (Ed, Dec 4).
-- One draggable HUD frame on UIScreen whose position persists across
-- restart via SavedVariables. Proves the add-on loader works end to
-- end: .toc manifest + Lua file load under the sandbox, frame
-- registration on UIScreen, and SavedVariables persistence.
-- Minimal by design: one frame, one saved value (its position, as
-- anchor offsets in FONTW/FONTH units, read back exactly with
-- GetPoint — not a one-frame-stale solved rect).
--
-- Save trigger (Phase 4 decision, documented in lua_ui.cpp): EXPLICIT.
-- The OnDrag handler saves when a drag drops. There is no auto-save
-- on frame close or quit.

local db = SampleHudDB or {}
SampleHudDB = db

local frame = CreateFrame("Rect", "SampleHudFrame", UIScreen)
frame:SetSize(12, 2)
frame:SetStrata("medium")
frame:SetFillColor(0xCC9933)
frame:SetDraggable(true)
frame:ClearPoints()
frame:SetPoint("TOPLEFT", UIScreen, "TOPLEFT", db.x or 1, db.y or 1)

local text = CreateFrame("Text", "SampleHudText", frame)
text:SetText("SAMPLE HUD")
text:SetColor(0x111111)
text:SetPoint("TOPLEFT", frame, "TOPLEFT", 1.0, 0.6)

frame:SetScript("OnClick", function(self, value)
    frame:SetState("lastEvent", "click SampleHud=" .. tostring(value))
end)

frame:SetScript("OnDrag", function(self, value)
    local point, rel, relPoint, x, y = self:GetPoint()
    SampleHudDB.x = x
    SampleHudDB.y = y
    SaveVariables("SampleHud")
    frame:SetState("lastEvent", "drag SampleHud=" .. tostring(value))
end)

-- Gate hook: echo the last event (no console output otherwise, so the
-- proof screenshots stay clean).
function samplehud_lastevent()
    engine.execute('echo "SAMPLEHUD-LASTEVENT ' .. frame:GetState("lastEvent", "none") .. '"')
end
