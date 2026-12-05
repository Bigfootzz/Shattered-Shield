// ui_frame.h: Phase 1 of the Lua retained-mode UI framework (Ed, Dec 4) —
// the C++ frame core. A UIFrame is a retained widget: it owns its
// children, its layout (WoW-style anchors) and its state, so a panel's
// state survives close/reopen. Rendering reuses the existing 3dgui
// primitives (skin, text, textured backgrounds) through the real engine
// path — there is no separate renderer.
//
// Phase 1 scope (see ~/workspace/ss-proof/lua-retained-mode-plan-2026-12-04.md
// §4): frame tree + retained state + anchor solver + 3dgui rendering +
// a C++-driven test panel. No Lua bindings (Phase 2), no input/event
// dispatch or hit-testing (Phase 3).
//
// Corrections to Gemini Doc 2 applied here (plan §6): raw LuaJIT C API
// only (no sol2 — Phase 2), LuaJIT not plain Lua 5.4, greenfield paths,
// free cursor on RPG maps, renderer reuses 3dgui.cpp.

#ifndef __UI_FRAME_H__
#define __UI_FRAME_H__

#include <string>
#include <vector>
#include <map>

struct g3d_gui;
struct Texture;

namespace ui_frame
{
    // WoW anchor points. A point is a fraction of a frame's rect:
    // TOPLEFT (0,0), TOP (0.5,0), TOPRIGHT (1,0), LEFT (0,0.5),
    // CENTER (0.5,0.5), RIGHT (1,0.5), BOTTOMLEFT (0,1),
    // BOTTOM (0.5,1), BOTTOMRIGHT (1,1).
    enum UIAnchorPoint
    {
        ANCHOR_TOPLEFT = 0,
        ANCHOR_TOPRIGHT,
        ANCHOR_BOTTOMLEFT,
        ANCHOR_BOTTOMRIGHT,
        ANCHOR_TOP,
        ANCHOR_BOTTOM,
        ANCHOR_LEFT,
        ANCHOR_RIGHT,
        ANCHOR_CENTER
    };

    // Layering. Phase 1 stores it only; hit-testing and draw-order
    // enforcement by strata is Phase 3.
    enum UIStrata
    {
        STRATA_BACKGROUND = 0,
        STRATA_LOW,
        STRATA_MEDIUM,
        STRATA_HIGH,
        STRATA_DIALOG,
        STRATA_TOOLTIP
    };

    // What a frame draws (Phase 1 kinds + Phase 2 interactive kinds).
    enum UIFrameKind
    {
        FRAME_PANEL = 0, // root container; textured background, children in rows
        FRAME_TEXT,      // one line of text, left-aligned at its rect
        FRAME_TITLE,     // one line of text, drawn via g3d_gui::title
        FRAME_BUTTON,    // framed button (3dgui framed style), OnClick callback
        FRAME_RECT,      // flat color fill; may hold children
        FRAME_SLIDER,    // 3dgui slider bound to a cvar (Phase 2)
        FRAME_CHECKBOX   // button with checkbox_on/off icon, bound to a cvar (Phase 2)
    };

    struct UIAnchor
    {
        UIAnchorPoint point;        // point on this frame
        class UIFrame *relativeTo;  // NULL = parent
        UIAnchorPoint relativePoint;
        float x, y;                 // offsets in FONTW / FONTH units
        UIAnchor() : point(ANCHOR_TOPLEFT), relativeTo(NULL), relativePoint(ANCHOR_TOPLEFT), x(0), y(0) {}
    };

    class UIFrame
    {
    public:
        // Retained registry: create() returns the existing frame when the
        // name is already taken, so a panel rebuilt on reopen keeps its
        // frames and their state. Geometry/state are NOT reset on reuse.
        static UIFrame *create(const char *name, UIFrame *parent = NULL);
        static UIFrame *find(const char *name);
        // The root of every tree. Its rect is the active panel's content
        // box (set by the solver from the panel's SetSize); frames anchor
        // to it exactly like WoW frames anchor to UIParent.
        static UIFrame *ui_parent();

        const char *getName() const { return name.c_str(); }
        UIFrame *getParent() const { return parent; }
        const std::vector<UIFrame *> &getChildren() const { return children; }

        // Size in FONTW (width) / FONTH (height) units — the engine's UI
        // units. Text/title/button frames ignore SetSize: their size is
        // measured from their text at solve time (see refreshContentSize),
        // so solver and renderer can never disagree about a widget's size.
        void setSize(float w, float h) { sizeW = w; sizeH = h; hasSize = true; }
        bool hasSetSize() const { return hasSize; }
        float getSizeW() const { return sizeW; }
        float getSizeH() const { return sizeH; }

        // WoW-style SetPoint. Multiple anchors per frame are allowed; two
        // anchors pinning opposite edges of one axis derive that axis's
        // size from the anchor distance (SetSize is overridden for it).
        void setPoint(UIAnchorPoint point, UIFrame *relativeTo, UIAnchorPoint relPoint, float x, float y);
        void clearPoints();
        const std::vector<UIAnchor> &getAnchors() const { return anchors; }

        void setStrata(UIStrata s) { strata = s; }
        UIStrata getStrata() const { return strata; }
        const char *strataName() const;

        void setKind(UIFrameKind k) { kind = k; }
        UIFrameKind getKind() const { return kind; }
        const char *kindName() const;
        void setText(const char *t) { text = t ? t : ""; }
        const char *getText() const { return text.c_str(); }
        void setColor(int c) { color = c; }
        int getColor() const { return color; }
        void setFillColor(int c) { fillColor = c; }
        int getFillColor() const { return fillColor; }

        // Phase 2 — cvar binding for SLIDER / CHECKBOX frames. The
        // emitter reads the cvar live every frame and writes it back
        // when the widget changes, so the panel always shows the live
        // value (the same read/write path as guislider/guicheckbox).
        // scale maps the cvar to the slider's integer range: the slider
        // value is round(cvar * scale), so a float cvar like
        // sensitivity (default 3) uses scale 10 with range 10..1000
        // (0.1 steps). Int cvars use scale 1.
        void setBoundVar(const char *v) { boundVar = v ? v : ""; }
        const char *getBoundVar() const { return boundVar.c_str(); }
        void setMinMax(int mn, int mx) { minVal = mn; maxVal = mx; }
        int getMinVal() const { return minVal; }
        int getMaxVal() const { return maxVal; }
        void setScale(float s) { scale = s > 0 ? s : 1; }
        float getScale() const { return scale; }
        // Last value the emitter wrote for this frame (slider position
        // / checkbox state as the panel last showed it).
        void setValue(int v) { value = v; }
        int getValue() const { return value; }
        void setChecked(bool b) { value = b ? 1 : 0; }
        bool getChecked() const { return value != 0; }

        // Phase 2 — Lua event callbacks, stored as Lua registry refs
        // (LUA_REFNIL = none). The emitter never calls Lua directly:
        // it queues a FrameEvent and lua_ui drains the queue from
        // menuprocess() inside a ScopedHardwareEvent, the same deferred
        // path menu button actions take (see lua_ui.h).
        void setOnClickRef(int ref) { onClickRef = ref; }
        int getOnClickRef() const { return onClickRef; }
        void setOnChangeRef(int ref) { onChangeRef = ref; }
        int getOnChangeRef() const { return onChangeRef; }

        // Retained per-frame state store (string-keyed; survives
        // close/reopen because the frame itself is retained).
        void setState(const char *key, const char *value);
        void setStateInt(const char *key, int value);
        const char *getState(const char *key, const char *def = "") const;
        int getStateInt(const char *key, int def = 0) const;

        // Solved rect, in gui-unit pixels, relative to the parent's
        // top-left. Valid after solveTree().
        float rectX() const { return rx; }
        float rectY() const { return ry; }
        float rectW() const { return rw; }
        float rectH() const { return rh; }

        // Resolve every frame in the UIParent tree, parents before
        // children, siblings after the siblings they anchor to. Anchor
        // cycles are reported (conoutf CON_ERROR) and the frames in the
        // cycle get a centered fallback rect — the solver never hangs.
        // log=true writes the per-frame decisions; false logs only new
        // cycle errors. Returns false when a cycle was detected.
        static bool solveTree(bool log);
        // True when the last solve detected a cycle.
        static bool cycleDetected();

        // One-time solver self-test (default-centering, sibling order,
        // cycle detection). Runs on throwaway frames, never rendered.
        // Returns true when all checks pass; logs UIFRAME-SELFTEST lines.
        static bool selftest();

    private:
        UIFrame(const char *n, UIFrame *p);
        void setSolvedRect(float x, float y, float w, float h) { rx = x; ry = y; rw = w; rh = h; solved = true; }
        void refreshContentSize();
        bool solveOne(bool log);
        void solveFallbackCentered();

        static bool solveFrame(UIFrame *f, bool log);
        static void pointFractions(UIAnchorPoint p, float &fx, float &fy);
        static void pointPos(float x, float y, float w, float h, UIAnchorPoint p, float &px, float &py);

        std::string name;
        UIFrame *parent;
        std::vector<UIFrame *> children;
        std::vector<UIAnchor> anchors;
        float sizeW, sizeH;
        bool hasSize;
        UIStrata strata;
        UIFrameKind kind;
        std::string text;
        int color, fillColor;
        // Phase 2: cvar binding + Lua callback refs (see setters above).
        std::string boundVar;
        int minVal, maxVal;
        float scale;
        int value;
        int onClickRef, onChangeRef;
        std::map<std::string, std::string> state;
        float rx, ry, rw, rh;
        bool solved;
        int solveState; // 0 unvisited, 1 visiting, 2 done (cycle detection)
        bool cycleReported;
    };

    // Renderer hook, called from g3d_render() once per frame. Solves the
    // tree and registers the open panel as a 2D gui through
    // g3d_addgui — the same path menus take. No-op when no panel is open.
    void addgui();

    // Phase 2 — generic panel host. Any retained PANEL frame can be
    // opened as the active panel (Lua-built frame trees, not just the
    // C++ test panel). Opening increments the root frame's "openCount"
    // retained state (the proof the panel remembers across close/reopen)
    // and returns the new count. Closing hides the panel; the frames
    // stay retained, so reopening restores them and their state.
    // UIParent decision (Phase 2, project lead): UIParent spans the
    // open panel's content box, NOT the whole screen — the Settings
    // panel IS a panel, and a panel-sized UIParent is the natural fit
    // that matches how the Phase 1 test panel works. Full-screen
    // UIParent is what HUD-style frames need, and those arrive in
    // Phase 3/4 with the input work; gold-plating it now would mean
    // building a second emission path for a panel that does not need
    // it. If a later panel needs screen anchoring, the solver already
    // supports it — only the UIParent sizing in solveTree changes.
    bool open_panel(const char *name);
    void close_panel();
    bool panel_open();
    const char *open_panel_name();
    UIFrame *open_panel_frame();

    // Phase 2 — deferred Lua event queue. The emitter queues one entry
    // per widget activation (button click, slider change, checkbox
    // toggle); lua_ui::process_frame_events() drains it from
    // menuprocess() inside a ScopedHardwareEvent. callbackRef is the
    // Lua registry ref stored on the frame; value is the widget's new
    // value (button: 1; slider: new slider value; checkbox: 0/1).
    struct FrameEvent
    {
        UIFrame *frame;
        int callbackRef;
        int value;
    };
    void queue_frame_event(UIFrame *f, int ref, int value);
    bool poll_frame_event(FrameEvent &ev);

    // Test panel (the Phase 1 proof): a real panel laid out with anchors
    // and rendered through 3dgui. Toggle with the ui_testpanel ICOMMAND.
    void testpanel_toggle();
    bool testpanel_open();
    // Write every frame's solved rect to a file (name, x, y, w, h in gui
    // px and in FONTW/FONTH units). Used by the headless gate; the rects
    // go to a file, not the console, so the proof screenshot stays clean.
    bool testpanel_dump(const char *path);
}

#endif
