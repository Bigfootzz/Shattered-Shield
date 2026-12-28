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
struct g3d_callback;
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

    // What a frame draws (Phase 1 kinds + Phase 2 interactive kinds +
    // Phase 3 scroll kind).
    enum UIFrameKind
    {
        FRAME_PANEL = 0, // root container; textured background, children in rows
        FRAME_TEXT,      // one line of text, left-aligned at its rect
        FRAME_TITLE,     // one line of text, drawn via g3d_gui::title
        FRAME_BUTTON,    // framed button (3dgui framed style), OnClick callback
        FRAME_RECT,      // flat color fill; may hold children
        FRAME_SLIDER,    // 3dgui slider bound to a cvar (Phase 2)
        FRAME_CHECKBOX,  // button with checkbox_on/off icon, bound to a cvar (Phase 2)
        FRAME_SCROLLLIST, // scrollable viewport (Phase 3): children in rows,
                         // clipped to the viewport, wheel scrolls it (the
                         // engine's named scrollstate, keyed by frame name)
        FRAME_IMAGE,     // Phase 4: a texture drawn at the frame's rect
                         // through the 3dgui image primitive (g.image).
                         // The texture path is set with SetTexture; the
                         // emitter derives the image scale from the
                         // solved rect height so the flow engine lays
                         // out exactly the solved box. The solved rect
                         // must be SQUARE in gui px (width FONTW =
                         // 2x height FONTH, e.g. SetSize(4, 2)) or the
                         // row's horizontal gaps will not match the
                         // rendered image.
        FRAME_EDITBOX    // Dec 11 social migration: single-line text field
                         // bound to a CubeScript string var (SetCVar names
                         // it, SetMinMax's max is the char length), drawn
                         // through g3d_gui::field — the guifield path, so
                         // focus, caret, commit-on-wander and the Dec 11
                         // keyboard capture are the engine's own.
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
        // Phase 3 — the screen root. HUD-style frames anchor to
        // UIScreen, whose rect is the whole screen in gui px (see
        // screen_size_gui). UIParent stays panel-sized (Phase 2
        // decision); UIScreen is the separate root for screen-anchored
        // frames, so a panel's anchors never move when HUD frames exist.
        // A frame parented to UIScreen is rendered by the HUD gui (own
        // 2D gui, noskin, full-screen), not by the panel gui.
        static UIFrame *ui_screen();
        // Screen size in gui px, from the HUD gui's scale: the HUD gui
        // starts at 0.03f like the panel, so basescale is
        // 0.03*0.025*hudscalefactor(scr_h); the screen is 1/scale gui px
        // wide and high when the fit is 1 (the HUD content is sized to
        // exactly the screen, so adjustscale never shrinks it).
        static bool screen_size_gui(float &w, float &h);

        const char *getName() const { return name.c_str(); }
        UIFrame *getParent() const { return parent; }
        const std::vector<UIFrame *> &getChildren() const { return children; }

        // Size in FONTW (width) / FONTH (height) units — the engine's UI
        // units. Text/title/button frames ignore SetSize: their size is
        // measured from their text at solve time (see refreshContentSize),
        // so solver and renderer can never disagree about a widget's size.
        // (SetFitWidth below is the one exception to "SetSize is ignored
        // for text": it caps how wide the text may DRAW, not the frame.)
        void setSize(float w, float h) { sizeW = w; sizeH = h; hasSize = true; }
        bool hasSetSize() const { return hasSize; }
        float getSizeW() const { return sizeW; }
        float getSizeH() const { return sizeH; }

        // Phase 4 fix (Dec 5) — text fit, the guitextfit equivalent.
        // A TEXT or TITLE frame with a fit width scales its text down
        // to fit inside that width when the text's natural width
        // exceeds it, exactly like guitextfit(text, width, scale) in
        // 3dgui: the preferred (full) scale is used unchanged when the
        // text fits, and the scale drops just enough to stay inside
        // the bound when it does not — never clipped, never a fixed
        // shrink. The bound is in FONTW units (the UI units, so it
        // scales with the UI at every resolution). 0 = no fit (the
        // default): the frame draws at full scale exactly as before,
        // so panels that never call SetFitWidth are unaffected.
        // The solver measures the fitted width (min(natural, fit)),
        // so solver and renderer can never disagree about a fitted
        // frame's size; the emitter draws it with g.textfit at the
        // current text scale (scale 0 = keep it). Why a separate bound
        // instead of fit-to-SetSize: text frames measure their size
        // from their text, so SetSize is ignored for them — overloading
        // it would silently change what every existing SetSize call
        // means. The explicit bound keeps the two ideas apart: SetSize
        // sizes a frame, SetFitWidth caps how wide its text may draw.
        // (The Spells panel regressed this: its descs are up to 29.7
        // FONTW at full scale in a 21-FONTW column and were clipped
        // mid-text by the scroll viewport. SetFitWidth(21) on the row
        // text frames restores the CubeScript guitextfit behaviour.)
        void setFitWidth(float w) { fitWidth = w > 0 ? w : 0; }
        float getFitWidth() const { return fitWidth; }

        // Dec 11 social migration — per-frame text scale (the
        // guitextscale equivalent). CubeScript panels authored rows at
        // 0.62-0.9; the retained solver measured every text/button at
        // full scale, so a migrated panel could not match its density.
        // The solver measures width/height at this scale and the
        // emitter wraps the widget in settextscale(scale), so solved
        // and rendered geometry agree. 1 = full scale (default, every
        // existing panel unchanged). Applies to TEXT/TITLE/BUTTON/
        // CHECKBOX; EDITBOX stays full scale (the editor's caret math
        // is in unscaled FONTW).
        void setTextScale(float s) { textScale = s > 0 ? s : 1.0f; }
        float getTextScale() const { return textScale; }

        // Dec 11 social migration — minimum button width in FONTW
        // (the guibuttonframed minwidth equivalent, but in layout
        // units, not spaces). List rows are full-width framed buttons;
        // without this the solver/emitter size them to their text and
        // the row reads as a ragged stack. 0 = measured width only.
        void setMinWidth(float w) { minWidth = w > 0 ? w : 0; }
        float getMinWidth() const { return minWidth; }

        // Dec 11 WoW polish: optional second line on a BUTTON row
        // (name/level/class over zone, WoW friends style). Solver
        // height grows to 1.8x text scale; emitter passes it to
        // button_ which draws one framed box around both lines, so
        // the selected fill covers the whole row. Empty = single
        // line, every existing button unchanged.
        void setSubText(const char *t, int c) { subText = t ? t : ""; subColor = c; }
        const char *getSubText() const { return subText.c_str(); }
        int getSubColor() const { return subColor; }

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
        void setFillColor(int c) { fillColor = c; hasFillColor = true; }
        int getFillColor() const { return fillColor; }
        // True once SetFillColor has been called. The emitter passes
        // the fill color to framed buttons ONLY when set (Phase 4):
        // the default fill must stay 0 (the engine's dark fill), or
        // every existing button would change appearance.
        bool getHasFillColor() const { return hasFillColor; }
        // Phase 4 — texture path for FRAME_IMAGE frames. Setting a new
        // path drops the cached Texture* so the next emission reloads
        // it. texture() loads lazily (textureload, no console message
        // on a missing file) and caches the result.
        void setTexture(const char *t);
        const char *getTexture() const { return texturePath.c_str(); }
        // Dec 11 inventory migration: Shift+drag action for FRAME_IMAGE
        // (the guidragimage path). Empty = plain image. The action
        // string identifies the cell to the engine drag machine
        // (guidragpress/hover/from/to), exactly as CubeScript cells.
        void setDragAction(const char *a) { dragAction = a ? a : ""; }
        const char *getDragAction() const { return dragAction.c_str(); }
        // Dec 11 character migration: layered background texture for
        // FRAME_IMAGE (slot frame under the ghost/item art, the
        // CubeScript paperdoll's slot.png + slotbg + cell stack).
        // Drawn at the same rect first; one frame, one hit target.
        void setBackgroundTexture(const char *t);
        const char *getBackgroundTexture() const { return bgTexturePath.c_str(); }
        Texture *texture();
        Texture *backgroundTexture();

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

        // Phase 3 — more Lua event callbacks, same registry-ref pattern.
        // OnHover fires with value 1 on enter, 0 on leave; OnDrag fires
        // once on drop (value 1) after a live drag; OnScroll fires when
        // a scroll list's offset changes (value = new offset, gui px).
        void setOnHoverRef(int ref) { onHoverRef = ref; }
        int getOnHoverRef() const { return onHoverRef; }
        void setOnDragRef(int ref) { onDragRef = ref; }
        int getOnDragRef() const { return onDragRef; }
        void setOnScrollRef(int ref) { onScrollRef = ref; }
        int getOnScrollRef() const { return onScrollRef; }
        // Dec 11 social migration — OnUpdate: fired by lua_ui once per
        // frame while this frame is the open panel root (value =
        // totalmillis). Retained panels over live server data (social
        // lists) refresh from it; the script throttles and diffs, so a
        // quiet panel costs one signature check, not a rebuild.
        void setOnUpdateRef(int ref) { onUpdateRef = ref; }
        int getOnUpdateRef() const { return onUpdateRef; }

        // Phase 3 — visibility, modality, draggability. Invisible frames
        // are not emitted and never hit-tested (their subtrees either).
        // A visible modal frame captures input: while one is open, only
        // frames inside its subtree receive hover/click/drag/scroll.
        // A draggable frame follows the cursor while held (press, move
        // past the drag threshold, release); its new anchor offsets are
        // retained, so the position persists across close/reopen.
        void setVisible(bool v) { visible = v; }
        bool isVisible() const { return visible; }
        void setModal(bool m) { modal = m; }
        bool isModal() const { return modal; }
        void setDraggable(bool d) { draggable = d; }
        bool isDraggable() const { return draggable; }

        // Phase 3 — move the frame by shifting every anchor's offsets
        // by (dx, dy) FONTW/FONTH units (the drag implementation). The
        // solver picks the new offsets up on the next frame.
        void nudge(float dx, float dy);

        // Phase 4 — first anchor, for the Lua GetPoint binding (the
        // SavedVariables position save reads the anchor offsets back
        // exactly, instead of a one-frame-stale solved rect). Returns
        // false when the frame has no anchors.
        bool getFirstAnchor(UIAnchorPoint &point, UIFrame *&relativeTo, UIAnchorPoint &relPoint, float &x, float &y) const;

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
        // Phase 4 fix: text-fit bound in FONTW units, 0 = no fit.
        float fitWidth;
        float textScale; // Dec 11: guitextscale equivalent, 1 = full
        float minWidth;  // Dec 11: button minimum width, FONTW, 0 = none
        UIStrata strata;
        UIFrameKind kind;
        std::string text;
        std::string subText;
        int subColor = 0xAAAAAA;
        int color, fillColor;
        bool hasFillColor;
        // Phase 4: FRAME_IMAGE texture path + lazily loaded Texture*.
        std::string texturePath;
        std::string dragAction;
        std::string bgTexturePath;
        Texture *textureCache;
        Texture *bgTextureCache;
        // Phase 2: cvar binding + Lua callback refs (see setters above).
        std::string boundVar;
        int minVal, maxVal;
        float scale;
        int value;
        int onClickRef, onChangeRef;
        // Phase 3: more callback refs + input state (see setters above).
        int onHoverRef, onDragRef, onScrollRef, onUpdateRef;
        bool visible, modal, draggable;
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
    // Godot item 24: keyboard focus navigation. Tab/Down next,
    // Up prev, Enter/Space activate focused button/checkbox.
    // Returns true when the key was consumed. Focus resets on
    // panel open/close; highlight reuses hover lighten + alias.
    bool focus_key(int code);
    const char *focus_name();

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

    // Phase 3 — frame-level input dispatch. The emitter drives the real
    // gui object, so 3dgui already routes clicks to SLIDER/CHECKBOX/
    // BUTTON widgets; the dispatcher adds the FRAME layer on top: given
    // the cursor, find the topmost UIFrame (highest strata, then emitter
    // draw order) and route hover/click/drag/scroll to it, queuing
    // FrameEvents the same way Phase 2 does (deferred, drained from
    // menuprocess() inside a ScopedHardwareEvent).
    //
    // Cursor model (project-lead decision, Phase 3): the VIRTUAL GUI
    // cursor (current menus), NOT a freed OS cursor. On RPG maps the
    // mouse is already a free cursor (allowmouselook() false), so
    // camera-spinning is moot where Ed plays, and every menu in the game
    // already runs on the virtual cursor — freeing the OS cursor would
    // diverge from all of them and need the focus-gain re-grab extension
    // (main.cpp:1026) the BG queue overlay needed. The HUD gui only
    // claims the cursor while it is over a HUD frame (hud_input_armed);
    // otherwise it is passthrough and motion/clicks flow to the game. A
    // real gameplay HUD (clickable with no panel open, virtual cursor
    // frozen) needs the freed-OS-cursor approach (BG queue precedent) —
    // Phase 4 work, not Phase 3. Phase 4 BUILT it: see hud_free_cursor()
    // below — the OS cursor is freed while a HUD frame is visible with
    // no panel open, the virtual cursor tracks the absolute pointer
    // position, and the cursor is re-grabbed when a panel opens or the
    // last HUD frame hides.
    //
    // Movement (Phase 3 default, flagged for Ed's final review before
    // any publish): menus do NOT block movement — the current behavior,
    // kept unchanged. There is no resetmovement() in this fork (zero
    // hits in src/), so a movement-blocking mechanism would have to be
    // built; it is NOT built here. A held movement key keeps moving the
    // character while a panel (or modal) is open, exactly as with every
    // CubeScript menu today.
    //
    // input_tick() runs once per render pass from each frame gui's
    // callback (panel / modal / HUD — the first one to run does the
    // work; re-running in the same frame is idempotent, so no time
    // guard). It reads the cursor from the winning gui's coords (see
    // g3d_gui_cursor) and the HUD position from the raw cursor
    // fractions, updates hover/press/drag/scroll state, and queues
    // FrameEvents. The emitter consults click_delivers() before it
    // queues a widget event or writes a bound cvar, so a click that
    // lands on a lower frame (or outside a modal) never fires.
    void input_tick();
    // The frame under the cursor right now (topmost hit), or NULL.
    UIFrame *hover_frame();
    // The visible modal frame (highest strata when several), or NULL.
    UIFrame *modal_frame();
    // True when the cursor is over a HUD frame and no modal is open —
    // the HUD gui's allowinput for the next frame. False means the HUD
    // gui is passthrough: it draws, but claims no cursor and no clicks.
    bool hud_input_armed();
    // True when a widget event for f may fire: the press began on f,
    // the release is over f, and no modal blocks f. Also true when no
    // press is in progress and f is the hover frame (hover-only use).
    bool click_delivers(UIFrame *f);
    // Topmost frame under (x, y) in root's own space (relative to
    // root's top-left), root included. Strata first, then emitter draw
    // order (later-drawn wins ties). Invisible frames and modal frames
    // (rendered by the modal gui, not their parent) are skipped;
    // scroll-list children are tested with the list's scroll offset
    // applied and clipped to the viewport.
    UIFrame *hit_test(UIFrame *root, float x, float y);
    // Engine scroll offset (gui px) for a scroll-list frame, 0 when the
    // list has no scrollstate yet. Read through the 3dgui accessor so
    // the frame layer never touches scrollstate internals.
    int scroll_offset(UIFrame *f);
    // Clear press/drag/hover state (close_panel calls this so a press
    // held across a close cannot deliver to a reopened panel).
    void reset_input_state();
    // Write the dispatcher's state to a file (hover/press/drag/modal/
    // HUD-armed/scroll offsets). Headless-gate diagnostic, like the
    // rect dump — not console output.
    bool input_dump(const char *path);

    // The panel / HUD / modal gui callbacks (for the 3dgui noskin check
    // and the input tick's coordinate-space test: those guis draw no
    // engine skin — the HUD gui is full-screen, the modal gui is a
    // centered dialog drawn by the frame layer).
    g3d_callback *panel_callback();
    g3d_callback *hud_callback();
    g3d_callback *modal_callback();

    // Phase 4 — freed-OS-cursor HUD. hud_visible() is true while any
    // UIScreen child is visible. hud_free_cursor() is the condition
    // under which the OS cursor is freed so a HUD frame is clickable
    // with no panel open: a HUD frame is visible, no panel is open,
    // and the client is not at the main menu (the main menu keeps its
    // virtual cursor). game::freezecursor() includes it, so the
    // focus-gain handler does not re-grab; ui_frame::addgui() frees
    // the cursor every frame while it holds and re-grabs when it ends
    // (the BG queue precedent in fps.cpp). The SDL motion handler
    // drives the virtual GUI cursor from the ABSOLUTE pointer position
    // (g3d_setcursor) while the condition holds, so the HUD gui's
    // windowhit/hit-test see the real cursor — and game::cursormove
    // keeps the world cursor tracking the same deltas, so gameplay
    // clicks still land where the OS cursor is. When a panel opens,
    // the condition ends, the cursor is re-grabbed, and the virtual
    // cursor takes over again exactly as in Phase 3.
    bool hud_visible();
    bool hud_free_cursor();
}

// 3dgui input accessors, defined in src/engine/3dgui.cpp (Phase 3).
// g3d_gui_cursor: the cursor in the winning gui's coords (hitx/hity,
// set in that gui's layout pass) plus the winning gui's callback, so
// the frame layer knows which coordinate space the coords are in
// (panel / modal / HUD). False when no gui won windowhit. The winning
// gui's content size is the solver's rect for that gui's frame, so no
// size is returned here. g3d_gui_buttons: the mousebuttons bitmask
// (G3D_DOWN/G3D_UP/G3D_PRESSED, iengine.h). g3d_scroll_offset: a named
// scrollstate's scroll (gui px); 0 when the list has never been laid
// out, -1 for an empty name. g3d_gui_hud_frame: the HUD gui's
// adjustscale result (origin + scale); false when the HUD gui is not
// in guis2d. The HUD cursor mapping must use it, not the raw
// fractions — the HUD gui's fit is capped by maxscale (0.833 at
// 720p), so its content renders scaled-down and centered.
bool g3d_gui_cursor(float &hx, float &hy, void *&cb);
bool g3d_gui_hud_frame(float &ox, float &oy, float &sx, float &sy);
int g3d_gui_buttons();
int g3d_scroll_offset(const char *name);
// Dec 11: engine Shift+drag state (guidragstate: 0 idle, 1 armed,
// 2 live, 3 dropped). The frame layer reads it so a drop release
// never also queues a click (CubeScript masked G3D_UP the same way).
int g3d_gui_dragstate();

#endif
