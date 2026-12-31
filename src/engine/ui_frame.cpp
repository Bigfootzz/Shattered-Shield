// ui_frame.cpp: Phase 1 + Phase 2 of the Lua retained-mode UI framework
// (Ed, Dec 4) — the C++ frame core: retained frame tree, WoW-style anchor
// solver, rendering through the existing 3dgui primitives, a C++-driven
// test panel, and (Phase 2) SLIDER/CHECKBOX widget kinds with cvar
// binding, a generic panel host for Lua-built frame trees, and a
// deferred Lua event queue drained from menuprocess(). No input/event
// dispatch or hit-testing beyond what 3dgui already does (Phase 3).
//
// Rendering path (the real engine path, no separate renderer): the test
// panel is a g3d_callback registered once per frame from g3d_render()
// (see the ui_frame::addgui() call in src/engine/3dgui.cpp) via
// g3d_addgui, exactly like menus. The callback drives the real `gui`
// object (skin, text, framed buttons, backgroundtex) with flow
// operations derived from the anchor solver's rects: nested lists +
// space()/strut() offsets, so the solver stays the single source of
// truth for geometry and the flow engine only realizes it.
//
// Renderer limitation (Phase 1, stated plainly): emission is row-based —
// children sharing a top edge form a row, rows stack top to bottom, and
// gaps come from the solved rects. The SOLVER is fully general (any
// anchors, any positions); the emitter assumes children in a row share
// a top edge. Overlapping children that break that assumption are
// clamped and warned about, not silently misplaced.

#include "engine.h"
#include "ui_frame.h"

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <algorithm>

// The HUD gui's scale: the HUD gui starts at 0.03f like the panel (see
// HudCallback), so basescale is 0.03*0.025*hudscalefactor. Declared at
// global scope like 3dgui.cpp:16 does for the same function.
namespace game { float hudscalefactor(int h); }

// lua_uidebug (defined in lua_ui.cpp): the framework's informational
// chatter prints only when it is 1 — see the note at the VARP. Default
// 0 keeps Ed's screen clean; errors/warnings always print.
extern int lua_uidebug;

namespace ui_frame
{
    static std::map<std::string, UIFrame*> registry;
    static UIFrame *s_uiParent = NULL;
    static UIFrame *s_uiScreen = NULL;   // Phase 3: the screen root (full-screen UIParent equivalent)
    static UIFrame *s_panel = NULL;      // the Phase 1 C++ test panel
    static UIFrame *s_openPanel = NULL;  // Phase 2: the currently open panel (test or Lua-built)
    static bool s_cycleDetected = false;
    // Phase 2: deferred Lua events, queued by the emitter during the
    // render pass and drained by lua_ui from menuprocess().
    static std::vector<FrameEvent> s_events;
    // Phase 3: frame-level input dispatch state (see input_tick()).
    // The hover frame is the topmost frame under the cursor after modal
    // gating; the press frame is where the current press began; the
    // release topmost is the topmost frame at release (this frame only,
    // read by the emitter's click_delivers() before it is cleared).
    static UIFrame *s_hoverFrame = NULL;
    static UIFrame *s_focusFrame = NULL; // Godot item 24 keyboard focus
    static UIFrame *s_pressFrame = NULL;
    static UIFrame *s_releaseTopmost = NULL;
    static int s_pressSpace = 0; // 0 panel, 1 modal, 2 HUD (which root space the press is in)
    static float s_pressX = 0, s_pressY = 0; // press point, in the press space
    static bool s_dragLive = false;
    static UIFrame *s_dragFrame = NULL;
    static float s_dragGrabOffX = 0, s_dragGrabOffY = 0; // cursor minus frame top-left at press, gui px
    static bool s_hudArmed = false; // cursor over a HUD frame last tick (and no modal): the HUD gui claims input
    // input_tick() runs once per render pass, not once per callback.
    // The tick is called from all three guis' gui() (panel, HUD,
    // modal), and the drag's nudge reads the solved rect — which
    // solveTree only refreshes once per frame (in addgui, before the
    // layout pass). Without this guard the drag nudged once per
    // callback per frame (2x with no modal open: panel + HUD ticks),
    // so a dragged frame moved twice the cursor displacement.
    // addgui() resets it each frame (it runs once per frame, before
    // the layout pass); the first callback's tick sets it and the
    // other two skip. The tick already computes all three spaces in
    // one call, so once per frame is sufficient.
    static bool s_inputTickDone = false;
    // The HUD gui's scale: the HUD gui starts at 0.03f like the panel
    // (see HudCallback), so basescale is 0.03*0.025*hudscalefactor.
    // (Declared at global scope, above namespace ui_frame, like
    // 3dgui.cpp:16 does for the same function.)
    static std::map<std::string, int> s_lastScroll; // scroll-list name -> last seen engine offset
    // Drag threshold, gui px (the engine's inventory drag uses 12 screen
    // px; at the panel's scale 12 gui px is the same order).
    static const float DRAG_THRESHOLD = 12.0f;

    // ------------------------------------------------------------------
    // UIFrame
    // ------------------------------------------------------------------

    UIFrame::UIFrame(const char *n, UIFrame *p) :
        name(n ? n : ""), parent(p),
        sizeW(0), sizeH(0), hasSize(false), fitWidth(0), textScale(1.0f), minWidth(0),
        strata(STRATA_MEDIUM), kind(FRAME_RECT),
        color(0xFFFFFF), fillColor(0x14141C), hasFillColor(false),
        textureCache(NULL), bgTextureCache(NULL),
        minVal(0), maxVal(100), scale(1.0f), value(0),
        onClickRef(-1), onChangeRef(-1),
        onHoverRef(-1), onDragRef(-1), onScrollRef(-1), onUpdateRef(-1),
        visible(true), modal(false), draggable(false),
        rx(0), ry(0), rw(0), rh(0),
        solved(false), solveState(0), cycleReported(false)
    {
        if(parent) parent->children.push_back(this);
        registry[name] = this;
    }

    UIFrame *UIFrame::create(const char *name, UIFrame *parent)
    {
        if(!name || !name[0]) return NULL;
        std::map<std::string, UIFrame*>::iterator it = registry.find(name);
        if(it != registry.end()) return it->second; // retained: reuse, do not reset
        return new UIFrame(name, parent);
    }

    UIFrame *UIFrame::find(const char *name)
    {
        if(!name) return NULL;
        std::map<std::string, UIFrame*>::iterator it = registry.find(name);
        return it != registry.end() ? it->second : NULL;
    }

    UIFrame *UIFrame::ui_parent()
    {
        if(!s_uiParent) s_uiParent = new UIFrame("UIParent", NULL);
        return s_uiParent;
    }

    UIFrame *UIFrame::ui_screen()
    {
        if(!s_uiScreen) s_uiScreen = new UIFrame("UIScreen", NULL);
        return s_uiScreen;
    }

    bool UIFrame::screen_size_gui(float &w, float &h)
    {
        if(scr_w <= 0 || scr_h <= 0) return false;
        float aspect = forceaspect ? 1.0f/forceaspect : float(scr_h)/float(scr_w);
        float basescale = 0.03f * 0.025f * game::hudscalefactor(scr_h);
        if(basescale <= 0 || aspect <= 0) return false;
        // The HUD gui's content is sized to exactly the screen, so the
        // adjustscale fit is 1 and the screen is 1/scale gui px across.
        w = 1.0f/(aspect*basescale);
        h = 1.0f/basescale;
        return true;
    }

    void UIFrame::setPoint(UIAnchorPoint point, UIFrame *relativeTo, UIAnchorPoint relPoint, float x, float y)
    {
        UIAnchor a;
        a.point = point;
        a.relativeTo = relativeTo;
        a.relativePoint = relPoint;
        a.x = x;
        a.y = y;
        anchors.push_back(a);
        cycleReported = false;
    }

    void UIFrame::clearPoints()
    {
        anchors.clear();
        cycleReported = false;
    }

    const char *UIFrame::strataName() const
    {
        switch(strata)
        {
            case STRATA_BACKGROUND: return "background";
            case STRATA_LOW: return "low";
            case STRATA_MEDIUM: return "medium";
            case STRATA_HIGH: return "high";
            case STRATA_DIALOG: return "dialog";
            case STRATA_TOOLTIP: return "tooltip";
        }
        return "?";
    }

    const char *UIFrame::kindName() const
    {
        switch(kind)
        {
            case FRAME_PANEL: return "panel";
            case FRAME_TEXT: return "text";
            case FRAME_TITLE: return "title";
            case FRAME_BUTTON: return "button";
            case FRAME_RECT: return "rect";
            case FRAME_SLIDER: return "slider";
            case FRAME_CHECKBOX: return "checkbox";
            case FRAME_SCROLLLIST: return "scrolllist";
            case FRAME_IMAGE: return "image";
            case FRAME_EDITBOX: return "editbox";
        }
        return "?";
    }

    // Phase 4 — FRAME_IMAGE texture. A new path drops the cached
    // Texture* so the next emission reloads it; texture() loads
    // lazily with no console message on a missing file (a bad icon
    // path must not spam the log every frame — the emitter skips a
    // missing texture silently).
    void UIFrame::setTexture(const char *t)
    {
        texturePath = t ? t : "";
        textureCache = NULL;
    }

    void UIFrame::setBackgroundTexture(const char *t)
    {
        bgTexturePath = t ? t : "";
        bgTextureCache = NULL;
    }

    Texture *UIFrame::backgroundTexture()
    {
        if(!bgTextureCache && bgTexturePath[0])
            bgTextureCache = textureload(bgTexturePath.c_str(), 0, true, false);
        return bgTextureCache;
    }

    Texture *UIFrame::texture()
    {
        if(!textureCache && texturePath[0])
        {
            textureCache = textureload(texturePath.c_str(), 0, true, false);
            if(textureCache == notexture) textureCache = NULL;
        }
        return textureCache;
    }

    bool UIFrame::getFirstAnchor(UIAnchorPoint &point, UIFrame *&relativeTo, UIAnchorPoint &relPoint, float &x, float &y) const
    {
        if(anchors.empty()) return false;
        point = anchors[0].point;
        relativeTo = anchors[0].relativeTo ? anchors[0].relativeTo : parent;
        relPoint = anchors[0].relativePoint;
        x = anchors[0].x;
        y = anchors[0].y;
        return true;
    }

    // Shift every anchor's offsets by (dx, dy) FONTW/FONTH units. The
    // drag implementation moves a frame by shifting its anchors, so a
    // single TOPLEFT anchor moves exactly and a multi-anchor frame keeps
    // its shape. Called from the input tick (render pass); the solver
    // picks the new offsets up on the next frame.
    void UIFrame::nudge(float dx, float dy)
    {
        for(size_t i = 0; i < anchors.size(); i++) { anchors[i].x += dx; anchors[i].y += dy; }
    }

    void UIFrame::setState(const char *key, const char *value)
    {
        if(key) state[key] = value ? value : "";
    }

    void UIFrame::setStateInt(const char *key, int value)
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", value);
        setState(key, buf);
    }

    const char *UIFrame::getState(const char *key, const char *def) const
    {
        if(!key) return def;
        std::map<std::string, std::string>::const_iterator it = state.find(key);
        return it != state.end() ? it->second.c_str() : def;
    }

    int UIFrame::getStateInt(const char *key, int def) const
    {
        const char *v = getState(key, NULL);
        return v ? atoi(v) : def;
    }

    void UIFrame::pointFractions(UIAnchorPoint p, float &fx, float &fy)
    {
        switch(p)
        {
            case ANCHOR_TOPLEFT: fx = 0; fy = 0; break;
            case ANCHOR_TOPRIGHT: fx = 1; fy = 0; break;
            case ANCHOR_BOTTOMLEFT: fx = 0; fy = 1; break;
            case ANCHOR_BOTTOMRIGHT: fx = 1; fy = 1; break;
            case ANCHOR_TOP: fx = 0.5f; fy = 0; break;
            case ANCHOR_BOTTOM: fx = 0.5f; fy = 1; break;
            case ANCHOR_LEFT: fx = 0; fy = 0.5f; break;
            case ANCHOR_RIGHT: fx = 1; fy = 0.5f; break;
            case ANCHOR_CENTER: default: fx = 0.5f; fy = 0.5f; break;
        }
    }

    void UIFrame::pointPos(float x, float y, float w, float h, UIAnchorPoint p, float &px, float &py)
    {
        float fx, fy;
        pointFractions(p, fx, fy);
        px = x + fx*w;
        py = y + fy*h;
    }

    // Text/title/button sizes are measured from the real font at solve
    // time, with the same formulas the 3dgui renderer uses (button_:
    // text_width plus 2*FONTW padding each side for framed buttons), so
    // the solver and the renderer can never disagree about a widget.
    void UIFrame::refreshContentSize()
    {
        if(kind == FRAME_TEXT || kind == FRAME_TITLE)
        {
            // Phase 4 fix — text fit: the measured width is the FITTED
            // width (min(natural, fitWidth)), so the solved rect is
            // exactly what the emitter draws with g.textfit and the
            // row math never sees a width past the fit bound. With no
            // fit width set this is the natural width, unchanged.
            float nat = text[0] ? float(text_width(text.c_str()))/float(FONTW) * textScale : 0;
            sizeW = (fitWidth > 0 && nat > fitWidth) ? fitWidth : nat;
            sizeH = textScale;
            hasSize = true;
        }
        else if(kind == FRAME_BUTTON || kind == FRAME_CHECKBOX)
        {
            // Button width: text plus 2*FONTW padding each side (framed
            // buttons); checkbox adds roughly one icon width.
            // Checkbox drawn width: icon (FONTH at scale = 2 FONTW)
            // + 10px padding + text, all at text scale except the
            // fixed 10px. The old flat 3 FONTW pad overstated it and
            // centered checkboxes sat left of true center.
            sizeW = (text[0] ? float(text_width(text.c_str()))/float(FONTW) * textScale : 0.0f)
                + (kind == FRAME_CHECKBOX ? 2.0f*textScale + 10.0f/float(FONTW) : 2.0f*textScale);
            if(minWidth > sizeW) sizeW = minWidth;
            sizeH = textScale * (subText.empty() ? 1.0f : 1.8f);
            hasSize = true;
        }
        else if(kind == FRAME_SLIDER)
        {
            // A slider spans the panel width in the flow engine, so its
            // solved width only matters for the container-width strut and
            // the row math: keep an explicit SetSize, default 36x1.
            if(!hasSize) { sizeW = 36.0f; sizeH = 1.0f; hasSize = true; }
        }
        else if(kind == FRAME_SCROLLLIST)
        {
            // A scroll list is a fixed viewport: keep an explicit
            // SetSize, default 18x6 (viewport 6 rows of 1 FONTH).
            if(!hasSize) { sizeW = 18.0f; sizeH = 6.0f; hasSize = true; }
        }
        else if(kind == FRAME_EDITBOX)
        {
            // Field width is maxlength chars + 1 FONTW of box padding
            // (field_ lays out length*FONTW + FONTW), height 1 FONTH.
            // An explicit SetSize wins, like the scroll list.
            if(!hasSize) { sizeW = float(maxVal > 0 ? maxVal : 12) + 1.0f; sizeH = 1.0f; hasSize = true; }
        }
        else if(kind == FRAME_IMAGE)
        {
            // An image is square in the flow engine (g.image lays out
            // size+SHADOW in both axes), so the solved rect must be
            // square in gui px: width FONTW = 2x height FONTH.
            // Default 4x2 (4 FONTW = 2 FONTH = 128 gui px at 720p).
            if(!hasSize) { sizeW = 4.0f; sizeH = 2.0f; hasSize = true; }
        }
    }

    void UIFrame::solveFallbackCentered()
    {
        float px = 0, py = 0, pw = 0, ph = 0;
        if(parent) { px = parent->rx; py = parent->ry; pw = parent->rw; ph = parent->rh; }
        float w = hasSize ? sizeW*FONTW : 0;
        float h = hasSize ? sizeH*FONTH : 0;
        rx = px + (pw - w)/2;
        ry = py + (ph - h)/2;
        rw = w;
        rh = h;
        solved = true;
    }

    // Resolve one frame. Its parent and every frame it anchors to are
    // solved first (DFS); a dependency found mid-visit is an anchor
    // cycle — reported once, and the frame falls back to centered.
    bool UIFrame::solveFrame(UIFrame *f, bool log)
    {
        if(!f) return true;
        if(f->solveState == 2) return f->solved;
        if(f->solveState == 1)
        {
            if(!f->cycleReported)
            {
                conoutf(CON_ERROR, "ui_frame: anchor cycle detected involving '%s' — using centered fallback", f->name.c_str());
                f->cycleReported = true;
            }
            s_cycleDetected = true;
            f->solveFallbackCentered();
            f->solveState = 2;
            f->solved = false;
            return false;
        }
        f->solveState = 1;
        bool ok = true;
        if(f->parent && f->parent != f)
        {
            if(!solveFrame(f->parent, log)) ok = false;
        }
        for(size_t i = 0; i < f->anchors.size(); i++)
        {
            UIFrame *rel = f->anchors[i].relativeTo ? f->anchors[i].relativeTo : f->parent;
            if(!rel || rel == f) continue; // self-anchor: skipped below, counted as a cycle there
            if(!solveFrame(rel, log)) ok = false;
        }
        // A self-anchor (relativeTo == self) can never resolve.
        for(size_t i = 0; i < f->anchors.size(); i++)
        {
            UIFrame *rel = f->anchors[i].relativeTo ? f->anchors[i].relativeTo : f->parent;
            if(rel == f && !f->cycleReported)
            {
                conoutf(CON_ERROR, "ui_frame: frame '%s' anchors to itself — using centered fallback", f->name.c_str());
                f->cycleReported = true;
                s_cycleDetected = true;
                ok = false;
            }
        }
        f->solveOne(log);
        f->solveState = 2;
        f->solved = ok;
        return ok;
    }

    bool UIFrame::solveOne(bool log)
    {
        float px = 0, py = 0, pw = 0, ph = 0;
        if(parent) { px = parent->rx; py = parent->ry; pw = parent->rw; ph = parent->rh; }
        float w = hasSize ? sizeW*FONTW : 0;
        float h = hasSize ? sizeH*FONTH : 0;
        float x = px + (pw - w)/2, y = py + (ph - h)/2; // no-anchor default: centered on parent
        if(!anchors.empty())
        {
            // Per-axis pins. First pin of each kind wins; a second pin of
            // the same kind is ignored (WoW-like determinism, logged on
            // verbose solves). Two opposite-edge pins derive that axis's
            // size from the anchor distance, overriding SetSize.
            bool hasLeft = false, hasRight = false, hasCenterX = false;
            bool hasTop = false, hasBottom = false, hasCenterY = false;
            float leftX = 0, rightX = 0, centerX = 0;
            float topY = 0, bottomY = 0, centerY = 0;
            for(size_t i = 0; i < anchors.size(); i++)
            {
                UIAnchor &a = anchors[i];
                UIFrame *rel = a.relativeTo ? a.relativeTo : parent;
                if(!rel || rel == this) continue;
                float tx, ty;
                pointPos(rel->rx, rel->ry, rel->rw, rel->rh, a.relativePoint, tx, ty);
                tx += a.x*FONTW;
                ty += a.y*FONTH;
                float fx, fy;
                pointFractions(a.point, fx, fy);
                if(fx == 0 && !hasLeft) { hasLeft = true; leftX = tx; }
                else if(fx == 1 && !hasRight) { hasRight = true; rightX = tx; }
                else if(fx == 0.5f && !hasCenterX) { hasCenterX = true; centerX = tx; }
                if(fy == 0 && !hasTop) { hasTop = true; topY = ty; }
                else if(fy == 1 && !hasBottom) { hasBottom = true; bottomY = ty; }
                else if(fy == 0.5f && !hasCenterY) { hasCenterY = true; centerY = ty; }
            }
            if(hasLeft && hasRight)
            {
                w = rightX - leftX;
                if(w < 0)
                {
                    if(log) conoutf(CON_ERROR, "ui_frame: '%s' anchors cross (right < left) — width clamped to 0", name.c_str());
                    w = 0;
                }
                x = leftX;
            }
            else if(hasLeft) x = leftX;
            else if(hasRight) x = rightX - w;
            else if(hasCenterX) x = centerX - w/2;
            if(hasTop && hasBottom)
            {
                h = bottomY - topY;
                if(h < 0)
                {
                    if(log) conoutf(CON_ERROR, "ui_frame: '%s' anchors cross (bottom < top) — height clamped to 0", name.c_str());
                    h = 0;
                }
                y = topY;
            }
            else if(hasTop) y = topY;
            else if(hasBottom) y = bottomY - h;
            else if(hasCenterY) y = centerY - h/2;
        }
        rx = x; ry = y; rw = w; rh = h;
        solved = true;
        // Per-frame decisions are recorded by testpanel_dump(), not
        // conoutf'd here — solveTree runs every frame while the panel
        // is open, and console lines would spam the log and the
        // on-screen console overlay in the proof screenshots.
        return true;
    }

    static bool reachesRoot(UIFrame *f, UIFrame *root)
    {
        for(int guard = 0; f && guard < 1024; guard++)
        {
            if(f == root) return true;
            f = f->getParent();
        }
        return false;
    }

    static bool reachesUIParent(UIFrame *f) { return reachesRoot(f, s_uiParent); }

    bool UIFrame::solveTree(bool log)
    {
        if(!s_uiParent) ui_parent();
        if(!s_uiScreen) ui_screen();
        // Content sizes first (font-dependent), then a clean DFS.
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            it->second->refreshContentSize();
            it->second->solveState = 0;
        }
        // UIParent spans the open panel's content box, so frames that
        // anchor to it see the panel box. (Phase 2 decision, see
        // open_panel() in ui_frame.h: panel-sized UIParent, NOT
        // full-screen — full-screen is what HUD-style frames need in
        // Phase 3/4, not what a Settings panel needs.)
        float pw = 0, ph = 0;
        if(s_openPanel && s_openPanel->hasSetSize()) { pw = s_openPanel->getSizeW()*FONTW; ph = s_openPanel->getSizeH()*FONTH; }
        s_uiParent->setSolvedRect(0, 0, pw, ph);
        s_uiParent->solveState = 2;
        s_uiParent->solved = true;
        // Phase 3: UIScreen spans the whole screen in gui px, so frames
        // that anchor to it see the screen (HUD-style frames). It is
        // solved even with no panel open — a HUD must not depend on a
        // panel being up. UIParent is untouched by this: panel anchors
        // still see the panel box.
        float sw = 0, sh = 0;
        if(screen_size_gui(sw, sh)) s_uiScreen->setSolvedRect(0, 0, sw, sh);
        else s_uiScreen->setSolvedRect(0, 0, 0, 0);
        s_uiScreen->solveState = 2;
        s_uiScreen->solved = true;
        bool ok = true;
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(f == s_uiParent || f == s_uiScreen || (!reachesUIParent(f) && !reachesRoot(f, s_uiScreen))) continue;
            if(!solveFrame(f, log)) ok = false;
        }
        if(log && lua_uidebug) conoutf("ui_frame: solved tree (%s)", ok ? "no cycles" : "CYCLE DETECTED");
        return ok;
    }

    bool UIFrame::cycleDetected() { return s_cycleDetected; }

    // Self-test detail lines are kept for the dump file (see
    // s_selftestLines); only the one-line summary goes to the console,
    // so the proof screenshot stays clean.
    static std::vector<std::string> s_selftestLines;
    static void selftestLog(const char *fmt, ...)
    {
        char buf[256];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        s_selftestLines.push_back(buf);
    }

    // One-time solver self-test on throwaway frames (never rendered):
    // default-centering, sibling-after-sibling ordering, cycle detection.
    bool UIFrame::selftest()
    {
        bool pass = true;
        // (1) No anchors defaults to centered on the parent.
        UIFrame *root = create("SelfTestRoot", NULL);
        root->setSolvedRect(0, 0, 20*FONTW, 10*FONTH);
        root->solveState = 2;
        root->solved = true;
        UIFrame *par = create("SelfTestParent", root);
        par->setKind(FRAME_RECT);
        par->setSize(20, 10);
        par->setPoint(ANCHOR_TOPLEFT, root, ANCHOR_TOPLEFT, 0, 0);
        UIFrame *cen = create("SelfTestCentered", par);
        cen->setKind(FRAME_TEXT);
        cen->setText("X");
        cen->refreshContentSize();
        solveFrame(par, false);
        solveFrame(cen, false);
        float ex = (20*FONTW - cen->rectW())/2, ey = (10*FONTH - cen->rectH())/2;
        bool ok1 = fabsf(cen->rectX() - ex) < 0.6f && fabsf(cen->rectY() - ey) < 0.6f;
        selftestLog("UIFRAME-SELFTEST default-center %s (got %.1f,%.1f want %.1f,%.1f)", ok1 ? "PASS" : "FAIL", cen->rectX(), cen->rectY(), ex, ey);
        pass = pass && ok1;
        // (2) A frame anchored to a sibling resolves after that sibling,
        // even though the sibling was created after it.
        UIFrame *a = create("SelfTestA", par);
        a->setKind(FRAME_RECT);
        a->setSize(3, 1);
        UIFrame *b = create("SelfTestB", par);
        b->setKind(FRAME_RECT);
        b->setSize(4, 1);
        b->setPoint(ANCHOR_TOPLEFT, par, ANCHOR_TOPLEFT, 5.0f, 1.0f);
        a->setPoint(ANCHOR_LEFT, b, ANCHOR_RIGHT, 1.0f, 0);
        solveFrame(a, false);
        float wantA = b->rectX() + b->rectW() + 1.0f*FONTW;
        bool ok2 = fabsf(a->rectX() - wantA) < 0.6f && fabsf(a->rectY() - (b->rectY() + b->rectH()/2 - a->rectH()/2)) < 0.6f;
        selftestLog("UIFRAME-SELFTEST sibling-order %s (A x=%.1f want %.1f, B solved first=%s)", ok2 ? "PASS" : "FAIL", a->rectX(), wantA, b->solved ? "yes" : "no");
        pass = pass && ok2;
        // (3) An anchor cycle is detected, reported, and does not hang.
        s_cycleDetected = false;
        UIFrame *cx = create("SelfTestX", par);
        cx->setKind(FRAME_RECT);
        cx->setSize(2, 1);
        UIFrame *cy = create("SelfTestY", par);
        cy->setKind(FRAME_RECT);
        cy->setSize(2, 1);
        cx->setPoint(ANCHOR_TOPLEFT, cy, ANCHOR_TOPLEFT, 0, 0);
        cy->setPoint(ANCHOR_TOPLEFT, cx, ANCHOR_TOPLEFT, 0, 0);
        solveFrame(cx, false);
        bool ok3 = s_cycleDetected && cx->rectW() >= 0 && cy->rectW() >= 0;
        selftestLog("UIFRAME-SELFTEST cycle-detect %s (cycle=%s, X %.1fx%.1f, Y %.1fx%.1f)", ok3 ? "PASS" : "FAIL", s_cycleDetected ? "yes" : "no", cx->rectW(), cx->rectH(), cy->rectW(), cy->rectH());
        pass = pass && ok3;
        s_cycleDetected = false; // do not taint the real panel solve
        selftestLog("UIFRAME-SELFTEST %s", pass ? "ALL PASS" : "FAILURES ABOVE");
        if(lua_uidebug) conoutf("ui_frame: solver self-test %s", pass ? "ALL PASS" : "FAILURES (see dump)");
        return pass;
    }

    // ------------------------------------------------------------------
    // Phase 3 — frame-level input dispatch (hit-testing, modal capture,
    // drag, scroll). See ui_frame.h for the cursor/movement decisions.
    // The callbacks (below) call input_tick() once per render pass, in
    // the first callback to run; re-running in the same frame is
    // idempotent (every transition is edge-triggered), so no time guard.
    // ------------------------------------------------------------------

    // Emitter order within a container: rows sorted by (rectY, rectX),
    // children drawn in that order; a parent draws before its children.
    static void sort_emitter_order(std::vector<UIFrame*> &kids)
    {
        // Row tolerance is 0.15 FONTH, not 0.5px: title (y 0.55) and
        // close X (y 0.65) differ by 0.1 FONTH and the px tolerance
        // split them into two rows, emitting the X a full row below
        // the title plaque (Ed, Dec 16). 0.15 stays under the
        // smallest intentional row pitch (divider over pane, 0.23),
        // so stacked containers still split into separate rows.
        const float rowTol = 0.15f * FONTH;
        std::sort(kids.begin(), kids.end(), [rowTol](UIFrame *a, UIFrame *b)
        {
            if(fabsf(a->rectY() - b->rectY()) > rowTol) return a->rectY() < b->rectY();
            return a->rectX() < b->rectX();
        });
    }

    int scroll_offset(UIFrame *f)
    {
        if(!f) return 0;
        int off = g3d_scroll_offset(f->getName());
        return off > 0 ? off : 0;
    }

    static bool effectively_visible(UIFrame *f)
    {
        for(int guard = 0; f && guard < 1024; guard++)
        {
            if(!f->isVisible()) return false;
            f = f->getParent();
        }
        return true;
    }

    UIFrame *modal_frame()
    {
        UIFrame *best = NULL;
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(!f->isModal() || !effectively_visible(f)) continue;
            if(!best || f->getStrata() > best->getStrata()) best = f;
        }
        return best;
    }

    static bool is_in_subtree(UIFrame *f, UIFrame *root)
    {
        for(int guard = 0; f && guard < 1024; guard++)
        {
            if(f == root) return true;
            f = f->getParent();
        }
        return false;
    }

    // Recursive topmost search. (x, y) are in `container`'s own space
    // (relative to container's top-left). `best` is updated in place: a
    // candidate replaces it on strictly higher strata, or on equal
    // strata when visited later (later-drawn wins ties, matching the
    // emitter, which draws parents before children and rows top-down).
    // NOTE: every frame's rect is ABSOLUTE (the solver accumulates the
    // parent chain — see solveOne), so a child's rect relative to the
    // container is (child.rx - container.rx, child.ry - container.ry);
    // using the raw rect as parent-relative would misplace every nested
    // frame (UpperBox, scroll rows, modal children).
    static void hit_test_into(UIFrame *container, float x, float y, UIFrame *&best)
    {
        std::vector<UIFrame*> kids = container->getChildren();
        sort_emitter_order(kids);
        float cx = container->rectX(), cy = container->rectY();
        for(size_t i = 0; i < kids.size(); i++)
        {
            UIFrame *c = kids[i];
            // Modal frames are hit-tested in modal space, not their
            // parent's — and invisible frames (and their subtrees) never.
            if(!c->isVisible() || c->isModal()) continue;
            float relX = c->rectX() - cx, relY = c->rectY() - cy;
            if(x < relX || x >= relX+c->rectW() || y < relY || y >= relY+c->rectH()) continue;
            // A child under the cursor is drawn on top of its parent,
            // so it beats an ancestor as `best` regardless of strata
            // (is_in_subtree(c, best): best is c or an ancestor of c);
            // strata only decides among non-ancestors (siblings). The
            // old `>=` alone broke modal children: the modal root is
            // DIALOG while its children are MEDIUM, so no child could
            // ever replace it and modalHit was always the modal itself
            // — the ModalClose press recorded the modal, so
            // click_delivers(button) never held and its OnClick never
            // fired (the engine button still showed pressed/red).
            // Phase 4: label frames (Text/Title) never receive input —
            // they are mouse-transparent, so a press on one falls
            // through to the nearest input-bearing ancestor (WoW
            // semantics: a label is not a mouse target). Without this,
            // a press on a HUD frame's label recorded the label as the
            // press frame, so the parent Rect's OnClick never fired
            // (click_delivers requires press and release on the same
            // frame) and no drag started (a drag only starts when the
            // press frame itself is draggable) — the SampleHud drag
            // and click both silently did nothing. Children of a label
            // are still recursed into below, so a button nested under
            // one still wins.
            bool label = c->getKind() == FRAME_TEXT || c->getKind() == FRAME_TITLE;
            if(!label && (!best || is_in_subtree(c, best) || c->getStrata() >= best->getStrata())) best = c;
            if(c->getKind() == FRAME_SCROLLLIST)
            {
                // Clipped to the viewport (checked above: the point is
                // inside c's rect) and scrolled: children are shifted
                // up by the engine scroll offset, so test them at y +
                // scroll (the cursor is further down the content).
                hit_test_into(c, x - relX, y - relY + scroll_offset(c), best);
            }
            else hit_test_into(c, x - relX, y - relY, best);
        }
    }

    UIFrame *hit_test(UIFrame *root, float x, float y)
    {
        if(!root || !root->isVisible()) return NULL;
        if(x < 0 || x >= root->rectW() || y < 0 || y >= root->rectH()) return NULL;
        UIFrame *best = root;
        hit_test_into(root, x, y, best);
        return best;
    }

    UIFrame *hover_frame() { return s_hoverFrame; }
    bool hud_input_armed() { return s_hudArmed; }

    // Phase 4 — freed-OS-cursor HUD condition. hud_visible() is true
    // while any UIScreen child is visible (a HUD frame exists on
    // screen). hud_free_cursor() adds the panel/main-menu exclusions:
    // the cursor stays virtual while a panel is open (panels own the
    // virtual cursor, Phase 3) and at the main menu (the menu keeps
    // its virtual cursor — freeing there would show the OS cursor
    // alongside the menu's own).
    bool hud_visible()
    {
        UIFrame *screen = UIFrame::ui_screen();
        for(size_t i = 0; i < screen->getChildren().size(); i++)
            if(screen->getChildren()[i]->isVisible()) return true;
        return false;
    }

    bool hud_free_cursor()
    {
        return hud_visible() && !s_openPanel && !mainmenu;
    }

    static bool modal_allows(UIFrame *f)
    {
        UIFrame *m = modal_frame();
        return !m || is_in_subtree(f, m);
    }

    // True while the current press began on f (used for slider drags,
    // which write continuously while held, not just on release).
    static bool press_began_on(UIFrame *f)
    {
        return f && s_pressFrame == f && modal_allows(f);
    }

    bool click_delivers(UIFrame *f)
    {
        return f && s_pressFrame == f && s_releaseTopmost == f && modal_allows(f);
    }

    void reset_input_state()
    {
        s_hoverFrame = NULL;
        s_pressFrame = NULL;
        s_releaseTopmost = NULL;
        s_dragLive = false;
        s_dragFrame = NULL;
        s_hudArmed = false;
    }

    // Rendered position of f relative to `root`'s top-left. Every
    // frame's rect is ABSOLUTE (the solver accumulates the parent
    // chain), so the position relative to `root` is just the difference
    // — except scroll-list ancestors, whose children render shifted up
    // by the engine scroll offset. Used for the drag grab offset, so a
    // dragged frame follows the cursor rigidly.
    static void absolute_rect(UIFrame *f, UIFrame *root, float &ax, float &ay)
    {
        ax = f->rectX() - root->rectX();
        ay = f->rectY() - root->rectY();
        for(int guard = 0; f && f != root && guard < 1024; guard++)
        {
            UIFrame *p = f->getParent();
            if(p && p->getKind() == FRAME_SCROLLLIST) ay -= scroll_offset(p);
            f = p;
        }
    }

    // Cursor position in one of the three root spaces. Panel/modal come
    // from the winning gui's coords (only valid when that gui won
    // windowhit — the cursor is over it); HUD comes from the raw cursor
    // fractions converted with the HUD gui's own origin/scale (see the
    // space-2 branch: the fraction mapping alone is wrong when the
    // HUD gui's fit is capped by maxscale). space: 0 panel, 1 modal,
    // 2 HUD.
    static bool cursor_in_space(int space, float hx, float hy, void *winnerCb, float &x, float &y)
    {
        if(space == 0)
        {
            if(winnerCb != (void*)panel_callback() || !s_openPanel) return false;
            x = hx + s_openPanel->rectW()/2; y = hy + s_openPanel->rectH();
            return true;
        }
        if(space == 1)
        {
            UIFrame *m = modal_frame();
            if(winnerCb != (void*)modal_callback() || !m) return false;
            x = hx + m->rectW()/2; y = hy + m->rectH();
            return true;
        }
        // HUD: convert the raw cursor fractions with the HUD gui's own
        // adjustscale result (origin + scale), NOT the fraction mapping
        // (cursor*screen) — that is only exact when the HUD gui's fit
        // is 1, but maxscale caps it (0.833 at 720p), so the content
        // renders scaled-down and centered. The fraction mapping put
        // the cursor ~160 gui px off in HUD space and the HUD frame
        // never hit-tested. Falls back to the fraction mapping when
        // the HUD gui is not in guis2d (no HUD frames visible).
        float cx = 0.5f, cy = 0.5f;
        g3d_cursorpos(cx, cy);
        float sw = 0, sh = 0;
        if(!UIFrame::screen_size_gui(sw, sh)) return false;
        float ox = 0, oy = 0, sx = 0, sy = 0;
        if(g3d_gui_hud_frame(ox, oy, sx, sy) && sx > 0 && sy > 0)
        {
            x = (cx - ox)/sx + sw/2; y = (cy - oy)/sy + sh;
        }
        else { x = cx*sw; y = cy*sh; }
        return true;
    }

    void input_tick()
    {
        // Once per render pass (see s_inputTickDone above).
        if(s_inputTickDone) return;
        s_inputTickDone = true;
        // Cursor, per space. The winning gui's coords (hitx/hity) are
        // from this frame's layout pass; the HUD position is from the
        // raw cursor fractions.
        float hx = 0, hy = 0; void *winnerCb = NULL;
        bool haveGuiCursor = g3d_gui_cursor(hx, hy, winnerCb);
        int buttons = g3d_gui_buttons();
        bool down = (buttons & G3D_DOWN) != 0;
        bool up = (buttons & G3D_UP) != 0;
        bool pressed = (buttons & G3D_PRESSED) != 0;

        UIFrame *modal = modal_frame();
        UIFrame *screen = UIFrame::ui_screen();

        // Hit-test each space the cursor could be in.
        UIFrame *panelHit = NULL, *modalHit = NULL, *hudHit = NULL;
        float panelX = 0, panelY = 0, modalX = 0, modalY = 0, hudX = 0, hudY = 0;
        if(cursor_in_space(0, hx, hy, winnerCb, panelX, panelY) && s_openPanel)
            panelHit = hit_test(s_openPanel, panelX, panelY);
        if(cursor_in_space(1, hx, hy, winnerCb, modalX, modalY) && modal)
            modalHit = hit_test(modal, modalX, modalY);
        if(cursor_in_space(2, hx, hy, winnerCb, hudX, hudY))
            hudHit = hit_test(screen, hudX, hudY);

        // Effective hover: the modal captures everything when open; the
        // panel occludes the HUD when it won windowhit; otherwise the
        // HUD (winner is the HUD gui, or none — cursor over empty space
        // or a HUD frame).
        UIFrame *hover = NULL;
        if(modal) hover = modalHit;
        else if(haveGuiCursor && winnerCb == (void*)panel_callback()) hover = panelHit;
        else hover = hudHit;

        // HUD arming for the next frame: the cursor is over a real HUD
        // frame (a child of UIScreen — NOT UIScreen itself, whose rect
        // is the whole screen: arming on the root would let the
        // full-screen HUD gui win windowhit over empty space and eat
        // game clicks) and neither the panel nor a modal claims it.
        s_hudArmed = !modal && hudHit != NULL && hudHit != UIFrame::ui_screen() && winnerCb != (void*)panel_callback() && winnerCb != (void*)modal_callback();

        // Hover change -> OnHover leave/enter (deferred, like all events).
        if(hover != s_hoverFrame)
        {
            if(s_hoverFrame && s_hoverFrame->getOnHoverRef() >= 0)
                queue_frame_event(s_hoverFrame, s_hoverFrame->getOnHoverRef(), 0);
            s_hoverFrame = hover;
            if(s_hoverFrame && s_hoverFrame->getOnHoverRef() >= 0)
                queue_frame_event(s_hoverFrame, s_hoverFrame->getOnHoverRef(), 1);
        }

        // A release from the previous tick clears the press state now
        // that the emitter has read it (the emitter runs after the tick
        // in the same render pass, so the state must survive until then;
        // the frame after the release, no button is held and no edge is
        // pending, so this clears it).
        if(!pressed && !down && !up && s_pressFrame)
        {
            s_pressFrame = NULL; s_releaseTopmost = NULL;
            s_dragLive = false; s_dragFrame = NULL;
        }

        // Press: record the frame + the space + the grab offset.
        if(down && !s_pressFrame && hover)
        {
            s_pressFrame = hover;
            // Which space is the press frame in? The modal subtree is
            // modal space; a UIScreen descendant is HUD space; else
            // panel space.
            if(modal && is_in_subtree(hover, modal)) s_pressSpace = 1;
            else if(is_in_subtree(hover, screen)) s_pressSpace = 2;
            else s_pressSpace = 0;
            float px = 0, py = 0;
            if(cursor_in_space(s_pressSpace, hx, hy, winnerCb, px, py))
            {
                s_pressX = px; s_pressY = py;
                UIFrame *root = s_pressSpace == 1 ? modal : (s_pressSpace == 2 ? screen : s_openPanel);
                float ax = 0, ay = 0;
                absolute_rect(hover, root, ax, ay);
                s_dragGrabOffX = px - ax; s_dragGrabOffY = py - ay;
            }
            else { s_pressX = 0; s_pressY = 0; s_dragGrabOffX = 0; s_dragGrabOffY = 0; }
            s_dragLive = false; s_dragFrame = NULL;
        }

        // Drag: past the threshold, the press frame (if draggable) goes
        // live and follows the cursor; its new anchor offsets are
        // retained, so the position persists.
        if(pressed && s_pressFrame && !s_dragLive && s_pressFrame->isDraggable())
        {
            float cx = 0, cy = 0;
            if(cursor_in_space(s_pressSpace, hx, hy, winnerCb, cx, cy))
            {
                float dx = cx - s_pressX, dy = cy - s_pressY;
                if(dx*dx + dy*dy > DRAG_THRESHOLD*DRAG_THRESHOLD)
                {
                    s_dragLive = true;
                    s_dragFrame = s_pressFrame;
                }
            }
        }
        if(s_dragLive && s_dragFrame && pressed)
        {
            float cx = 0, cy = 0;
            if(cursor_in_space(s_pressSpace, hx, hy, winnerCb, cx, cy))
            {
                UIFrame *root = s_pressSpace == 1 ? modal_frame() : (s_pressSpace == 2 ? UIFrame::ui_screen() : s_openPanel);
                if(root)
                {
                    float ax = 0, ay = 0;
                    absolute_rect(s_dragFrame, root, ax, ay);
                    float wantX = cx - s_dragGrabOffX, wantY = cy - s_dragGrabOffY;
                    s_dragFrame->nudge((wantX - ax)/FONTW, (wantY - ay)/FONTH);
                }
            }
        }

        // Release: a live drag drops (OnDrag, no click); otherwise a
        // click on the press frame — for non-widget frames queued here,
        // for BUTTON/CHECKBOX/SLIDER queued by the emitter, which
        // consults click_delivers() (the press state survives until the
        // next tick, so the emitter still sees it).
        if(up && s_pressFrame)
        {
            s_releaseTopmost = hover;
            if(s_dragLive)
            {
                if(s_dragFrame && s_dragFrame->getOnDragRef() >= 0)
                    queue_frame_event(s_dragFrame, s_dragFrame->getOnDragRef(), 1);
            }
            else if(s_releaseTopmost == s_pressFrame && g3d_gui_dragstate() != 3)
            {
                // Dec 11: state 3 = a Shift+drag just dropped on this
                // release; the drop is not a click (guidragimage masks
                // G3D_UP for CubeScript the same way).
                UIFrameKind k = s_pressFrame->getKind();
                if(k != FRAME_BUTTON && k != FRAME_CHECKBOX && k != FRAME_SLIDER && s_pressFrame->getOnClickRef() >= 0)
                    queue_frame_event(s_pressFrame, s_pressFrame->getOnClickRef(), 1);
            }
        }

        // Scroll: a scroll list's engine offset changed -> OnScroll
        // with the new offset. (The wheel handler in menukey updates
        // the offset at keypress time; the tick sees it on the next
        // render pass.)
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(f->getKind() != FRAME_SCROLLLIST || !effectively_visible(f)) continue;
            int off = scroll_offset(f);
            std::map<std::string, int>::iterator lit = s_lastScroll.find(f->getName());
            int last = lit == s_lastScroll.end() ? 0 : lit->second;
            if(off != last)
            {
                s_lastScroll[f->getName()] = off;
                if(f->getOnScrollRef() >= 0) queue_frame_event(f, f->getOnScrollRef(), off);
            }
        }
    }

    bool input_dump(const char *path)
    {
        if(!path || !path[0]) return false;
        FILE *fp = fopen(path, "w");
        if(!fp)
        {
            conoutf(CON_ERROR, "ui_frame: could not write %s", path);
            return false;
        }
        UIFrame *modal = modal_frame();
        fprintf(fp, "hover=%s\n", s_hoverFrame ? s_hoverFrame->getName() : "(none)");
        fprintf(fp, "press=%s\n", s_pressFrame ? s_pressFrame->getName() : "(none)");
        fprintf(fp, "releaseTopmost=%s\n", s_releaseTopmost ? s_releaseTopmost->getName() : "(none)");
        fprintf(fp, "dragLive=%d dragFrame=%s\n", s_dragLive ? 1 : 0, s_dragFrame ? s_dragFrame->getName() : "(none)");
        fprintf(fp, "modal=%s\n", modal ? modal->getName() : "(none)");
        fprintf(fp, "hudArmed=%d\n", s_hudArmed ? 1 : 0);
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(f->getKind() != FRAME_SCROLLLIST) continue;
            fprintf(fp, "scroll %s=%d\n", f->getName(), scroll_offset(f));
        }
        fclose(fp);
        return true;
    }

    // ------------------------------------------------------------------
    // Renderer: g3d_callback driving the real `gui` object
    // ------------------------------------------------------------------

    static bool s_panelOpen = false;
    static int s_openTime = 0;
    static bool s_built = false;
    static bool s_selftestDone = false;
    static bool s_overlapWarned = false;
    static Texture *s_panelTex = NULL;

    // Phase 2 — cvar access for bound widgets. Reads/writes the live
    // cvar (ID_VAR as int, ID_FVAR as float), exactly like the
    // engine.getvar/setvar Lua bindings. Returns false when the name is
    // not a cvar, so a misbound widget reads 0 instead of crashing.
    static bool get_cvar_float(const char *name, float &out)
    {
        if(!name || !name[0]) return false;
        ident *id = getident(name);
        if(!id) return false;
        switch(id->type)
        {
            case ID_VAR: out = float(*id->storage.i); return true;
            case ID_FVAR: out = *id->storage.f; return true;
            default: return false;
        }
    }

    static bool set_cvar_float(const char *name, float val)
    {
        if(!name || !name[0]) return false;
        ident *id = getident(name);
        if(!id) return false;
        switch(id->type)
        {
            case ID_VAR: setvar(name, int(val)); return true;
            case ID_FVAR: setfvar(name, val); return true;
            default: return false;
        }
    }

    static void emitRows(g3d_gui &g, UIFrame *container);
    // Phase 2: emit one slider in the container's vertical flow (NOT
    // inside a horizontal row list — gui::slider is a horizontal
    // widget when the current list is vertical, and a vertical one
    // when it is horizontal). Reads the bound cvar live, draws the
    // slider with the live value as its label, writes the cvar back
    // when a drag changes it, and queues the Lua OnValueChanged event.
    // The slider's line_ consumes exactly 1 FONTH of vertical flow,
    // matching its solved height, so rows below it do not drift.
    static void emitSlider(g3d_gui &g, UIFrame *f)
    {
        float cur = 0;
        get_cvar_float(f->getBoundVar(), cur);
        int val = int(cur * f->getScale() + 0.5f);
        if(val < f->getMinVal()) val = f->getMinVal();
        if(val > f->getMaxVal()) val = f->getMaxVal();
        char label[32];
        if(f->getScale() == 1.0f) snprintf(label, sizeof(label), "%d", int(cur + 0.5f));
        else snprintf(label, sizeof(label), "%.1f", cur);
        int oldval = val;
        if(f->rectW() > 0.5f) g.strut(f->rectW() / FONTW); // slider spans its solved rect, not the whole panel
        g.slider(val, f->getMinVal(), f->getMaxVal(), f->getColor(), label);
        if(val != oldval)
        {
            // Phase 3: the value only writes back when the press began
            // on this slider (topmost frame at press time, modal
            // allowing). A press on a higher frame overlapping the
            // slider, or outside an open modal, moves the thumb for one
            // frame but never writes the cvar — the next frame the
            // slider re-reads the live value. This keeps the engine's
            // click-to-jump-on-press behavior (carry-over (b), Ed's
            // review) for real presses.
            if(press_began_on(f))
            {
                float nv = float(val) / f->getScale();
                set_cvar_float(f->getBoundVar(), nv);
                f->setValue(val);
                if(f->getOnChangeRef() >= 0) queue_frame_event(f, f->getOnChangeRef(), val);
            }
            else f->setValue(oldval);
        }
        else f->setValue(val);
    }

    // Lighten a 0xRRGGBB fill 35% toward white (hover highlight).
    static int lighten_fill(int color)
    {
        int r = (color >> 16) & 0xFF, g = (color >> 8) & 0xFF, b = color & 0xFF;
        r += (255 - r) * 35 / 100; g += (255 - g) * 35 / 100; b += (255 - b) * 35 / 100;
        return (r << 16) | (g << 8) | b;
    }

    static void emitFrame(g3d_gui &g, UIFrame *f)
    {
        switch(f->getKind())
        {
            case FRAME_TEXT:
                // Dec 11: per-frame text scale (guitextscale equivalent).
                // textfit takes the scale directly; plain text wraps in
                // settextscale so glyphs and layout shrink together,
                // exactly as the solver measured them.
                // Phase 4 fix — text fit (see ui_frame.h SetFitWidth):
                // with a fit width the line draws through g.textfit, so
                // it scales down to the bound instead of running past
                // its frame and being clipped by a scroll viewport.
                // Scale 0 keeps the current text scale: full scale when
                // the text fits, reduced just enough when it does not.
                // No fit width: the plain g.text path, unchanged.
                if(f->getFitWidth() > 0) g.textfit(f->getText(), f->getColor(), f->getFitWidth(), f->getTextScale());
                else { settextscale(f->getTextScale()); g.text(f->getText(), f->getColor()); settextscale(1.0f); }
                break;
            case FRAME_TITLE:
                // Same fit path as FRAME_TEXT. A title's centering comes
                // from its solved rect (the emitter always draws inside
                // a horizontal row list, where button_'s center flag is
                // inert), so textfit renders it identically modulo the
                // fit. No fit width: the plain g.title path, unchanged.
                if(f->getFitWidth() > 0) g.textfit(f->getText(), f->getColor(), f->getFitWidth(), f->getTextScale());
                else { settextscale(f->getTextScale()); g.title(f->getText(), f->getColor()); settextscale(1.0f); }
                break;
            case FRAME_BUTTON:
            {
                // Phase 2: a click queues the Lua OnClick event (deferred
                // to menuprocess, never called during the render pass).
                // Rollover mirrors guibutton so the harness can confirm
                // the cursor is over this widget (rpgtestguistate).
                // Phase 3: the event only queues when the frame layer
                // says the click delivers (press began on this button,
                // release over it, no modal blocking it) — a click on a
                // lower frame, or outside an open modal, never fires.
                // Phase 4: the button is also drawn non-clickable while
                // a modal blocks it (modal_allows), so a button under an
                // open modal no longer flashes pressed/red when pressed
                // — the engine drew the pressed state before the frame
                // layer could veto the event (carry-over (d)). The
                // fill color is passed only when SetFillColor was
                // called (orange main actions); otherwise the engine's
                // default dark fill is kept.
                // MinWidth (FONTW) -> button_'s minwidth (spaces at the
                // current text scale): total layout = max(text, spaces)
                // + 2 framed pads, all scaled; solve for spaces so the
                // total equals the solver's rect width.
                // Panel-style button: frame exactly inside the solved
                // layout box. Legacy framed buttons draw the frame
                // 1 FONTW left of the box, so a button solved flush
                // inside the steel frame still bled over its edge
                // (Ed, Dec 16). minwidth is fractional spaces solved
                // so the drawn width equals the rect width.
                float minw = 0;
                if(f->getMinWidth() > 0)
                {
                    float sp = float(text_width(" "))/float(FONTW);
                    float spaces = (f->getMinWidth() - 2.0f*f->getTextScale()) / (f->getTextScale() * (sp > 0 ? sp : 0.5f));
                    if(spaces > 0) minw = spaces;
                }
                settextscale(f->getTextScale());
                int ret = g.buttonpanel(f->getText(), f->getColor(), minw, f == s_focusFrame ? lighten_fill(f->getHasFillColor() ? f->getFillColor() : 0x23232E) : (f->getHasFillColor() ? f->getFillColor() : 0), modal_allows(f), f->getSubText()[0] ? f->getSubText() : NULL, f->getSubColor(), !f->getSubText()[0]); // framed inside box; focused = lightened fill; two-line rows keep left-aligned name
                settextscale(1.0f);
                if(ret&G3D_UP)
                {
                    if(f->getOnClickRef() >= 0 && click_delivers(f)) queue_frame_event(f, f->getOnClickRef(), 1);
                }
                else if(ret&G3D_ROLLOVER) alias("guirollovername", f->getName());
                break;
            }
            case FRAME_CHECKBOX:
            {
                // Phase 2: same shape as guicheckbox — a button with the
                // checkbox_on/off icon, toggling the bound cvar on click
                // (the cvar write happens here, in the render pass, exactly
                // like guicheckbox's updateval; the Lua OnValueChanged
                // callback is deferred like a button click).
                // Phase 3: the toggle only happens when the click
                // delivers (see FRAME_BUTTON above).
                // Phase 4: drawn non-clickable while a modal blocks it,
                // like FRAME_BUTTON (same pressed-flash fix).
                float cur = 0;
                get_cvar_float(f->getBoundVar(), cur);
                bool enabled = cur != 0;
                settextscale(f->getTextScale());
                int ret = g.button(f->getText(), f->getColor(), enabled ? "checkbox_on" : "checkbox_off", 0, false, 0, modal_allows(f));
                settextscale(1.0f);
                if(ret&G3D_UP)
                {
                    if(click_delivers(f))
                    {
                        bool nv = !enabled;
                        set_cvar_float(f->getBoundVar(), nv ? 1.0f : 0.0f);
                        f->setChecked(nv);
                        if(f->getOnChangeRef() >= 0) queue_frame_event(f, f->getOnChangeRef(), nv ? 1 : 0);
                    }
                }
                else
                {
                    f->setChecked(enabled);
                    if(ret&G3D_ROLLOVER) alias("guirollovername", f->getName());
                }
                break;
            }
            case FRAME_SLIDER:
                // Sliders are emitted by emitRows in vertical flow (see
                // above); reaching here means one was nested where a row
                // could not split it out — draw it inline as a fallback.
                emitSlider(g, f);
                break;
            case FRAME_SCROLLLIST:
            {
                // Phase 3: a real engine scroll region (guiscroll),
                // keyed by the frame name. The viewport is the frame's
                // solved size; the wheel handler in menukey scrolls it
                // when the cursor is over the viewport (the same path as
                // the Spells panel). The scroll offset is engine state,
                // retained across close/reopen; OnScroll fires from the
                // input tick when it changes.
                g.scrollbegin(f->getName(), f->rectH()/FONTH, f->rectW()/FONTW);
                emitRows(g, f);
                g.scrollend();
                break;
            }
            case FRAME_IMAGE:
            {
                // Phase 4: draw the texture at the frame's solved rect
                // through the 3dgui image primitive. The scale is
                // derived from the rect height (size = scale*2*FONTH -
                // SHADOW, laid out as size+SHADOW = rectH), so the flow
                // engine lays out exactly the solved box — solver and
                // renderer agree. A missing texture draws nothing (the
                // texture() load is silent); a zero-height rect is
                // skipped, so an unsolved frame never divides by zero.
                Texture *t = f->texture();
                if(t && f->rectH() > 0.5f)
                {
                    float scale = f->rectH() / (2.0f * FONTH);
                    // Dec 11 inventory: a drag action routes through
                    // guidragimage (Shift+drag ghost, drop reporting),
                    // the exact widget CubeScript cells used.
                    // Dec 11 inventory: frame text on an Image is a
                    // bottom-left overlay (stack count), drawn the
                    // CubeScript cell way: vertical mini-list, image,
                    // back up, count over the cell's bottom-left. The
                    // list lays out exactly the image box.
                    bool overlay = f->getText()[0] != 0;
                    // Dec 11 character: layered slot frame under the
                    // main art. Vertical mini-list, background image,
                    // back up over it, main image on top; the list
                    // lays out exactly the image box (overlay trick).
                    Texture *bgt = f->backgroundTexture();
                    if(bgt && bgt != notexture)
                    {
                        g.pushlist();
                        g.imagebox(bgt, f->rectW()/FONTW, f->rectH()/FONTH, f->getColor());
                        g.space(-f->rectH() / FONTH);
                        g.pushlist();
                        if(f->getDragAction()[0])
                            g.dragimage(t, scale, false, f->getColor(), f->getDragAction(), f->getTexture());
                        else
                            g.imagebox(t, f->rectW()/FONTW, f->rectH()/FONTH, f->getColor());
                        if(overlay)
                        {
                            g.space(-0.7f);
                            g.pushlist();
                            g.space(0.25f);
                            settextscale(0.65f);
                            g.text(f->getText(), 0xFFFFFF);
                            settextscale(1.0f);
                            g.poplist();
                        }
                        g.poplist();
                        g.poplist();
                        break;
                    }
                    if(overlay) g.pushlist();
                    if(f->getDragAction()[0])
                        g.dragimage(t, scale, false, f->getColor(), f->getDragAction(), f->getTexture());
                    else
                        g.imagebox(t, f->rectW()/FONTW, f->rectH()/FONTH, f->getColor());
                    if(overlay)
                    {
                        g.space(-0.7f); // count glyphs sit in the cell bottom
                        g.pushlist();
                        g.space(0.25f);
                        settextscale(0.65f);
                        g.text(f->getText(), 0xFFFFFF);
                        settextscale(1.0f);
                        g.poplist();
                        g.poplist();
                    }
                }
                break;
            }
            case FRAME_EDITBOX:
            {
                // Dec 11: the guifield path. The bound CubeScript string
                // var is the field's editor name and its initial value;
                // g.field returns the committed text on Enter / wander-
                // out, written back to the var exactly like guifield's
                // updateval. Focus, caret and keyboard capture are
                // 3dgui's (menukey fieldmode), unchanged.
                const char *var = f->getBoundVar();
                // Field vars are CubeScript aliases (rpgsoc_* = "" in
                // rpg.cfg), not SVARs: read/write them the way
                // guifield's getsval/updateval do, alias first.
                const char *initval = var[0] ? getalias(var) : NULL;
                if(!initval)
                {
                    ident *id = var[0] ? getident(var) : NULL;
                    initval = (id && id->type == ID_SVAR && *id->storage.s) ? *id->storage.s : "";
                }
                int len = f->getMaxVal() > 0 ? f->getMaxVal() : 12;
                // Display width from the solved rect (field_ adds
                // 1 FONTW of box padding), so a field narrower than
                // its maxlength lays out exactly as solved instead
                // of drifting the rest of its row.
                float displayw = f->rectW()/FONTW - 1.0f;
                char *result = displayw > 0 ? g.fieldw(var, f->getColor(), len, displayw, initval)
                                            : g.field(var, f->getColor(), len, 0, initval);
                if(result && var[0]) alias(var, result);
                break;
            }
            case FRAME_RECT:
            case FRAME_PANEL:
            default:
                // Flat fill over this list's box (recorded in the layout
                // pass), then children in rows over it. Phase 3: a
                // hovered frame that opted into OnHover gets a lightened
                // fill, so the hover is visible (the proof panel's status
                // text records it too).
                g.pushlist();
                // Panel-colored containers are layout only: the steel
                // frame texture is the background. Drawing their
                // translucent dark fill over it produced the faint
                // black rectangle extending past the frame.
                if(f->getFillColor() != 0x14141C)
                    g.background((f == hover_frame() && f->getOnHoverRef() >= 0) || f == s_focusFrame ? lighten_fill(f->getFillColor()) : f->getFillColor());
                emitRows(g, f);
                g.poplist();
                break;
        }
    }

    // Row-based emission: children sharing a top edge form a row; rows
    // stack top to bottom; every gap comes from the solved rects, so the
    // flow engine realizes the solver's geometry instead of inventing
    // its own. A trailing space + a width strut force the container to
    // its exact solved size in the layout pass.
    static void emitRows(g3d_gui &g, UIFrame *container)
    {
        std::vector<UIFrame *> kids = container->getChildren();
        // Phase 3: invisible frames are not part of the flow, and modal
        // frames are rendered by the modal gui, not their parent — so
        // neither contributes rows (or negative gaps) here.
        std::vector<UIFrame *> vis;
        for(size_t i = 0; i < kids.size(); i++)
            if(kids[i]->isVisible() && !kids[i]->isModal()) vis.push_back(kids[i]);
        kids.swap(vis);
        // Row tolerance is 0.15 FONTH, not 0.5px: title (y 0.55) and
        // close X (y 0.65) differ by 0.1 FONTH and the px tolerance
        // split them into two rows, emitting the X a full row below
        // the title plaque (Ed, Dec 16). 0.15 stays under the
        // smallest intentional row pitch (divider over pane, 0.23),
        // so stacked containers still split into separate rows.
        const float rowTol = 0.15f * FONTH;
        std::sort(kids.begin(), kids.end(), [rowTol](UIFrame *a, UIFrame *b)
        {
            if(fabsf(a->rectY() - b->rectY()) > rowTol) return a->rectY() < b->rectY();
            return a->rectX() < b->rectX();
        });
        // NOTE: every frame's rect is ABSOLUTE (the solver accumulates
        // the parent chain), so the row bookkeeping starts at the
        // container's own absolute top-left — starting at 0 would
        // inflate the first row's gap by the container's offset and
        // misplace every nested frame (Phase 2 had no nested
        // containers, so 0 was correct there; the input-test panel is
        // the first to nest them).
        float prevBottom = container->rectY();
        const char *prevRowName = "";
        size_t i = 0;
        while(i < kids.size())
        {
            float rowY = kids[i]->rectY();
            float rowH = 0;
            size_t j = i;
            while(j < kids.size() && fabsf(kids[j]->rectY() - rowY) <= rowTol)
            {
                // A child stacked under an earlier row member (top
                // edge offset, X ranges overlapping) is the NEXT
                // row, not a row neighbour: the tolerance above
                // exists for side-by-side frames with slightly
                // different tops (title/close X), whose X ranges
                // are disjoint. Merging a stacked child emitted it
                // after the full width of the frame above it —
                // the inventory divider (y 3.22, full column width)
                // merged with grid row 1 (y 3.35, 0.13 FONTH
                // below, inside rowTol) and shoved the whole row
                // right of the panel (Ed, Dec 31). Same-top
                // overlaps keep the old clamped behaviour.
                if(fabsf(kids[j]->rectY() - rowY) > 0.5f)
                {
                    bool xoverlap = false;
                    for(size_t k = i; k < j; k++)
                        if(kids[j]->rectX() < kids[k]->rectX() + kids[k]->rectW() &&
                           kids[k]->rectX() < kids[j]->rectX() + kids[j]->rectW())
                        { xoverlap = true; break; }
                    if(xoverlap) break;
                }
                rowH = std::max(rowH, kids[j]->rectH());
                j++;
            }
            float gap = rowY - prevBottom;
            if(gap < -0.5f)
            {
                // Overlapping children break the row assumption; clamp
                // and warn instead of emitting a negative space.
                if(!s_overlapWarned)
                {
                    conoutf(CON_ERROR, "ui_frame: '%s' has overlapping children ('%s' row at %.1f overlaps '%s' bottom %.1f) — row-based emitter clamped the gap", container->getName(), kids[i]->getName(), rowY, prevRowName, prevBottom);
                    s_overlapWarned = true;
                }
                gap = 0;
            }
            if(gap > 0.5f) g.space(gap / FONTH);
            // Phase 2: a row holding a single slider is emitted in the
            // container's vertical flow, not inside a horizontal row
            // list — gui::slider reads the current list direction and
            // would draw a vertical slider inside a horizontal list.
            if(j == i+1 && kids[i]->getKind() == FRAME_SLIDER)
            {
                emitSlider(g, kids[i]);
                prevBottom = rowY + rowH;
                prevRowName = kids[i]->getName();
                i = j;
                continue;
            }
            g.pushlist();
            if(rowH > 0.5f) g.strut(rowH / FONTH); // force the row height
            float prevRight = container->rectX();
            for(size_t k = i; k < j; k++)
            {
                float gapx = kids[k]->rectX() - prevRight;
                if(gapx > 0.5f) g.space(gapx / FONTW);
                else if(gapx < -0.5f && !s_overlapWarned)
                {
                    conoutf(CON_ERROR, "ui_frame: '%s' child '%s' overlaps its row neighbour — clamped", container->getName(), kids[k]->getName());
                    s_overlapWarned = true;
                }
                emitFrame(g, kids[k]);
                prevRight = kids[k]->rectX() + kids[k]->rectW();
            }
            g.poplist();
            prevBottom = rowY + rowH;
            prevRowName = kids[i]->getName();
            i = j;
        }
        // Tail: the container's absolute bottom minus the content's
        // absolute bottom (same absolute-rect note as above — using the
        // bare rectH would under-fill every nested container).
        float tail = (container->rectY() + container->rectH()) - prevBottom;
        if(tail > 0.5f) g.space(tail / FONTH);
        if(container->rectW() > 0.5f) g.strut(container->rectW() / FONTW); // force the container width
    }

    // Phase 2: one callback renders whatever panel is open (the Phase 1
    // test panel or a Lua-built frame tree) — the same g3d_addgui path
    // menus take, with the panel texture as the background.
    struct PanelCallback : g3d_callback
    {
        void gui(g3d_gui &g, bool firstpass)
        {
            if(!firstpass) input_tick();
            if(!s_openPanel) return;
            if(!s_panelTex) s_panelTex = textureload("packages/ui/rpg/windows/window_steel.png", 0, true, false);
            g.start(s_openTime, 0.03f);
            // Glass skin, trialled on the inventory only. Falls back to steel if the texture is missing.
            static Texture *s_glassTex = NULL;
            Texture *skin = s_panelTex;
            if(!strcmp(s_openPanel->getName(), "LuaInventoryPanel"))
            {
                if(!s_glassTex) s_glassTex = textureload("packages/ui/rpg/windows/window_glass.png", 3, true, false);
                if(s_glassTex && s_glassTex != notexture) skin = s_glassTex;
            }
            if(skin && skin != notexture) g.backgroundtex(skin, 2.8f, 1.4f, 5.5f); // 9-slice window frame
            emitRows(g, s_openPanel);
            g.end();
        }
    };
    static PanelCallback s_callback;

    // Phase 3 — the HUD gui: screen-anchored frames (children of
    // UIScreen), rendered as their own 2D gui so they have their own
    // scale/origin/windowhit and render with no panel open. Noskin (the
    // 3dgui noskin check, via hud_callback): a full-screen skin would
    // frame the whole screen and its margins would break the exact
    // full-screen fit. starttime 0: no fade-in (a HUD must not scale
    // in over 300 ms — during the fade passthrough is true and the gui
    // could not win windowhit). allowinput is the HUD arming from the
    // last input tick: true only while the cursor is over a HUD frame,
    // so otherwise this gui is passthrough and motion/clicks flow to
    // the game.
    struct HudCallback : g3d_callback
    {
        void gui(g3d_gui &g, bool firstpass)
        {
            if(!firstpass) input_tick();
            UIFrame *screen = UIFrame::ui_screen();
            bool any = false;
            for(size_t i = 0; i < screen->getChildren().size(); i++)
                if(screen->getChildren()[i]->isVisible()) { any = true; break; }
            if(!any) return;
            g.start(0, 0.03f, NULL, hud_input_armed());
            emitRows(g, screen);
            g.end();
        }
    };
    static HudCallback s_hudCallback;

    // Phase 3 — the modal gui: the visible modal frame, rendered as its
    // own 2D gui so it centers on the screen and layers above the
    // panel (its g3d_addgui origin is the camera, distance 0, so it
    // sorts first for windowhit and draws last). Noskin, no fade, and
    // it always claims input while open — it is a modal. The panel
    // texture is its background, like the panel gui.
    struct ModalCallback : g3d_callback
    {
        void gui(g3d_gui &g, bool firstpass)
        {
            if(!firstpass) input_tick();
            UIFrame *modal = modal_frame();
            if(!modal) return;
            if(!s_panelTex) s_panelTex = textureload("packages/ui/rpg/windows/window_steel.png", 0, true, false);
            g.start(0, 0.03f);
            if(s_panelTex && s_panelTex != notexture) g.backgroundtex(s_panelTex, 2.8f, 1.4f, 5.5f); // Lua panels: 9-slice steel frame; side slice holds plaque caps, interior inset ~3.0 FONTW, content margin 4.0
            emitRows(g, modal);
            g.end();
        }
    };
    static ModalCallback s_modalCallback;

    g3d_callback *panel_callback() { return &s_callback; }
    g3d_callback *hud_callback() { return &s_hudCallback; }
    g3d_callback *modal_callback() { return &s_modalCallback; }

    void addgui()
    {
        // New frame: the input tick may run again (see s_inputTickDone).
        s_inputTickDone = false;
        UIFrame::solveTree(false);
        // Phase 4 — freed-OS-cursor HUD (see hud_free_cursor() below):
        // while a HUD frame is visible with no panel open, the OS
        // cursor is freed every frame (the BG queue precedent) and
        // re-grabbed the moment the condition ends (a panel opens, or
        // the last HUD frame hides). The re-grab is explicit — nothing
        // else re-grabs on panel open, and the focus-gain handler is
        // held off by freezecursor() while the condition holds.
        static bool s_hudCursorFreed = false;
        if(hud_free_cursor())
        {
            if(grabinput)
            {
                grabinput = false; inputgrab(false);
                // Warp the OS pointer onto the virtual cursor before it
                // can generate a motion event: leaving relative mode
                // drops the pointer at its last absolute position
                // (screen centre on a real machine, (0,0) under Xvfb),
                // and the motion handler's absolute sync would yank the
                // virtual cursor there — the P2 regression's close/reopen
                // Reset chain missed for exactly this reason (the cursor
                // jumped to (0,0) on close). Warping to the virtual
                // cursor keeps the two in agreement, so the next real
                // motion continues from where the panel left it. Drain
                // the synthetic motion events (the mode switch's, and
                // the warp's) so they don't move the world cursor
                // (game::cursormove) by the warp delta.
                float cx = 0.5f, cy = 0.5f;
                g3d_cursorpos(cx, cy);
                if(screen) SDL_WarpMouseInWindow(screen, int(cx*scr_w), int(cy*scr_h));
                SDL_Event e;
                SDL_PumpEvents();
                while(SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_MOUSEMOTION, SDL_MOUSEMOTION) > 0);
            }
            s_hudCursorFreed = true;
        }
        else if(s_hudCursorFreed)
        {
            s_hudCursorFreed = false;
            grabinput = true; inputgrab(true);
        }
        if(s_openPanel)
        {
            // Phase 4: the panel gui's origin is the camera (dist ~0),
            // like the modal gui — so an open retained panel sorts
            // above any CubeScript menu (the main menu, the character
            // sheet) and wins windowhit over it. The origin is
            // overwritten by adjustscale for 2D guis; only the distance
            // (sort order) uses it. The +0.001 z offset keeps the panel
            // a hair behind the modal gui (dist 0), so a modal still
            // sorts above its panel. Before Phase 4 the origin was the
            // fixed (0.5, 0.5, 0), whose distance from the main-menu
            // camera exceeded the menu's own distance — the panel
            // rendered behind the main menu and its clicks lost to it.
            static vec origin(0.5f, 0.5f, 0);
            origin = camera1 ? camera1->o : vec(0.5f, 0.5f, 0);
            origin.z += 0.001f;
            g3d_addgui(&s_callback, origin, GUI_2D | GUI_FOLLOW);
        }
        // Phase 3: the HUD gui is registered whenever a visible HUD
        // frame exists (even with no panel open — a HUD must not depend
        // on a panel being up). GUI_BOTTOM gives it distance 1e16, so
        // it sorts last for windowhit (the panel/modal win over their
        // own areas first) and draws first (behind them). The origin is
        // overwritten by adjustscale for 2D guis; only the distance
        // (sort order) uses it.
        UIFrame *screen = UIFrame::ui_screen();
        bool hudVisible = false;
        for(size_t i = 0; i < screen->getChildren().size(); i++)
            if(screen->getChildren()[i]->isVisible()) { hudVisible = true; break; }
        if(hudVisible)
        {
            static vec hudOrigin(0.5f, 0.5f, 0);
            g3d_addgui(&s_hudCallback, hudOrigin, GUI_2D | GUI_FOLLOW | GUI_BOTTOM);
        }
        // Phase 3: the modal gui is registered whenever a modal frame
        // is visible. Its origin is the camera (distance 0), so it
        // sorts first for windowhit (the topmost layer) and draws last
        // (on top). The origin is overwritten by adjustscale for 2D
        // guis; only the distance uses it.
        UIFrame *modal = modal_frame();
        if(modal)
        {
            static vec modalOrigin(0, 0, 0);
            modalOrigin = camera1 ? camera1->o : vec(0, 0, 0);
            g3d_addgui(&s_modalCallback, modalOrigin, GUI_2D | GUI_FOLLOW);
        }
    }

    // ------------------------------------------------------------------
    // Phase 2 — generic panel host + deferred event queue
    // ------------------------------------------------------------------

    bool open_panel(const char *name)
    {
        UIFrame *panel = UIFrame::find(name);
        if(!panel) { conoutf(CON_ERROR, "ui_frame: no panel frame named '%s'", name ? name : ""); return false; }
        // Opening a different panel replaces the test panel's slot; the
        // test toggle tracks its own panel, not whichever panel is open.
        if(panel != s_panel) s_panelOpen = false;
        s_openPanel = panel;
        s_focusFrame = NULL;
        s_openTime = totalmillis;
        s_overlapWarned = false;
        // Retained state: the root frame persists across close/reopen,
        // so the open count survives.
        int count = panel->getStateInt("openCount", 0) + 1;
        panel->setStateInt("openCount", count);
        UIFrame::solveTree(false);
        if(lua_uidebug) conoutf("ui_frame: panel '%s' opened (count %d, state retained)", name, count);
        return true;
    }

    void close_panel()
    {
        if(s_openPanel && lua_uidebug) conoutf("ui_frame: panel '%s' closed", s_openPanel->getName());
        // Phase 3: a modal is part of the panel it belongs to — closing
        // the panel hides it too, so a modal cannot outlive its panel
        // (and a reopened panel starts with no modal open).
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
            if(it->second->isModal()) it->second->setVisible(false);
        s_openPanel = NULL;
        s_focusFrame = NULL;
        s_panelOpen = false;
        // Phase 3: drop any press/drag/hover state so a press held
        // across a close cannot deliver to a reopened panel.
        reset_input_state();
    }

    bool panel_open() { return s_openPanel != NULL; }
    const char *open_panel_name() { return s_openPanel ? s_openPanel->getName() : ""; }
    UIFrame *open_panel_frame() { return s_openPanel; }


    static void collect_focusable(UIFrame *f, std::vector<UIFrame*> &out)
    {
        if(!f || !f->isVisible()) return;
        UIFrameKind k = f->getKind();
        if((k == FRAME_BUTTON || k == FRAME_CHECKBOX || k == FRAME_RECT) && f->getOnClickRef() >= 0)
            out.push_back(f);
        const std::vector<UIFrame*> &kids = f->getChildren();
        for(size_t i = 0; i < kids.size(); i++) collect_focusable(kids[i], out);
    }
    const char *focus_name() { return s_focusFrame ? s_focusFrame->getName() : ""; }
    bool focus_key(int code)
    {
        if(!s_openPanel) return false;
        const int KEY_TAB = 9, KEY_RETURN = 13, KEY_SPACE = 32;
        const int KEY_UP = 1073741906, KEY_DOWN = 1073741905, KEY_KP_ENTER = 1073741912;
        bool next = (code == KEY_TAB || code == KEY_DOWN);
        bool prev = (code == KEY_UP);
        bool act = (code == KEY_RETURN || code == KEY_KP_ENTER || code == KEY_SPACE);
        if(!next && !prev && !act) return false;
        std::vector<UIFrame*> list;
        collect_focusable(s_openPanel, list);
        if(list.empty()) return false;
        int idx = -1;
        for(size_t i = 0; i < list.size(); i++) if(list[i] == s_focusFrame) idx = (int)i;
        if(act)
        {
            if(idx < 0) return false; // nothing focused: Enter stays game input
            queue_frame_event(s_focusFrame, s_focusFrame->getOnClickRef(), 1);
            return true;
        }
        idx = next ? (idx + 1) % (int)list.size()
                   : (idx <= 0 ? (int)list.size() - 1 : idx - 1);
        s_focusFrame = list[idx];
        alias("guifocusname", s_focusFrame->getName());
        return true;
    }

    void queue_frame_event(UIFrame *f, int ref, int value)
    {
        if(!f || ref < 0) return;
        FrameEvent ev;
        ev.frame = f; ev.callbackRef = ref; ev.value = value;
        s_events.push_back(ev);
    }

    bool poll_frame_event(FrameEvent &ev)
    {
        if(s_events.empty()) return false;
        ev = s_events.front();
        s_events.erase(s_events.begin());
        return true;
    }

    // ------------------------------------------------------------------
    // Test panel: header + button row + content area, all anchors
    // ------------------------------------------------------------------

    static void buildTestPanel()
    {
        if(s_built) return;
        s_built = true;
        UIFrame *panel = UIFrame::create("TestPanel", UIFrame::ui_parent());
        s_panel = panel;
        panel->setKind(FRAME_PANEL);
        panel->setSize(44, 22); // FONTW x FONTH, like the real panels (Spells 29x16, Crafting 34x26)
        panel->setStrata(STRATA_MEDIUM);
        panel->setPoint(ANCHOR_TOPLEFT, UIFrame::ui_parent(), ANCHOR_TOPLEFT, 0, 0);

        UIFrame *title = UIFrame::create("TestTitle", panel);
        title->setKind(FRAME_TITLE);
        title->setText("SHATTERED SHIELD  -  UI FRAME TEST");
        title->setColor(0xFFCC33);
        title->setStrata(STRATA_MEDIUM);
        title->setPoint(ANCHOR_TOP, panel, ANCHOR_TOP, 0, 1.0f);

        UIFrame *sub = UIFrame::create("TestSubtitle", panel);
        sub->setKind(FRAME_TEXT);
        sub->setText("Opened 1 time - state retained");
        sub->setColor(0xCCCCCC);
        sub->setStrata(STRATA_MEDIUM);
        sub->setPoint(ANCHOR_TOP, title, ANCHOR_BOTTOM, 0, 0.4f); // sibling anchor

        UIFrame *b1 = UIFrame::create("TestBtnAccept", panel);
        b1->setKind(FRAME_BUTTON);
        b1->setText("ACCEPT");
        b1->setColor(0xFFFFFF);
        b1->setStrata(STRATA_MEDIUM);
        b1->setPoint(ANCHOR_BOTTOMLEFT, panel, ANCHOR_BOTTOMLEFT, 1.5f, -1.2f);

        UIFrame *b2 = UIFrame::create("TestBtnCancel", panel);
        b2->setKind(FRAME_BUTTON);
        b2->setText("CANCEL");
        b2->setColor(0xFFFFFF);
        b2->setStrata(STRATA_MEDIUM);
        b2->setPoint(ANCHOR_LEFT, b1, ANCHOR_RIGHT, 1.0f, 0); // sibling anchor, row builds left to right

        UIFrame *b3 = UIFrame::create("TestBtnClose", panel);
        b3->setKind(FRAME_BUTTON);
        b3->setText("CLOSE");
        b3->setColor(0xFFFFFF);
        b3->setStrata(STRATA_MEDIUM);
        b3->setPoint(ANCHOR_LEFT, b2, ANCHOR_RIGHT, 1.0f, 0); // sibling anchor

        UIFrame *content = UIFrame::create("TestContent", panel);
        content->setKind(FRAME_RECT);
        content->setFillColor(0x14141C);
        content->setStrata(STRATA_MEDIUM);
        // Two-anchor sizing: width/height derive from the anchors, no SetSize.
        content->setPoint(ANCHOR_TOPLEFT, panel, ANCHOR_TOPLEFT, 1.0f, 4.2f);
        content->setPoint(ANCHOR_BOTTOMRIGHT, panel, ANCHOR_BOTTOMRIGHT, -1.0f, -2.6f);

        UIFrame *l1 = UIFrame::create("TestLine1", content);
        l1->setKind(FRAME_TEXT);
        l1->setText("Anchors resolve top-down, parents first.");
        l1->setColor(0xDDDDDD);
        l1->setPoint(ANCHOR_TOPLEFT, content, ANCHOR_TOPLEFT, 1.0f, 0.8f);

        UIFrame *l2 = UIFrame::create("TestLine2", content);
        l2->setKind(FRAME_TEXT);
        l2->setText("State survives close and reopen.");
        l2->setColor(0xDDDDDD);
        l2->setPoint(ANCHOR_TOPLEFT, l1, ANCHOR_BOTTOMLEFT, 0, 0.4f); // sibling anchor

        UIFrame *l3 = UIFrame::create("TestLine3", content);
        l3->setKind(FRAME_TEXT);
        l3->setText("Title, buttons, content: all via 3dgui.");
        l3->setColor(0xDDDDDD);
        l3->setPoint(ANCHOR_TOPLEFT, l2, ANCHOR_BOTTOMLEFT, 0, 0.4f); // sibling anchor
    }

    void testpanel_toggle()
    {
        if(!s_panelOpen)
        {
            buildTestPanel();
            if(!s_selftestDone) { s_selftestDone = true; UIFrame::selftest(); }
            // Retained state lives on the panel frame (open_panel
            // increments openCount); the subtitle reads it back.
            s_panelOpen = true;
            open_panel("TestPanel");
            UIFrame *sub = UIFrame::find("TestSubtitle");
            if(sub)
            {
                int count = s_panel->getStateInt("openCount", 0);
                char buf[128];
                snprintf(buf, sizeof(buf), "Opened %d time%s - state retained", count, count == 1 ? "" : "s");
                sub->setText(buf);
            }
            if(lua_uidebug) conoutf("ui_frame: test panel opened (count %d, state retained)", s_panel->getStateInt("openCount", 0));
        }
        else { s_panelOpen = false; if(s_openPanel == s_panel) close_panel(); }
    }

    bool testpanel_open() { return s_panelOpen; }

    bool testpanel_dump(const char *path)
    {
        if(!path || !path[0]) return false;
        UIFrame::solveTree(true);
        FILE *fp = fopen(path, "w");
        if(!fp)
        {
            conoutf(CON_ERROR, "ui_frame: could not write %s", path);
            return false;
        }
        fprintf(fp, "# ui_frame rects (gui-unit px, origin top-left of parent)\n");
        fprintf(fp, "# FONTW=%d FONTH=%d cycle=%s\n", FONTW, FONTH, UIFrame::cycleDetected() ? "yes" : "no");
        for(size_t i = 0; i < s_selftestLines.size(); i++) fprintf(fp, "# %s\n", s_selftestLines[i].c_str());
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(f == s_uiParent || f == s_uiScreen || (!reachesUIParent(f) && !reachesRoot(f, s_uiScreen))) continue;
            fprintf(fp, "%-16s %-6s %-10s x=%7.1f y=%7.1f w=%7.1f h=%7.1f  wFONTW=%.2f hFONTH=%.2f\n",
                f->getName(), f->kindName(), f->strataName(),
                f->rectX(), f->rectY(), f->rectW(), f->rectH(),
                FONTW ? f->rectW()/FONTW : 0, FONTH ? f->rectH()/FONTH : 0);
        }
        UIFrame *up = UIFrame::ui_parent();
        fprintf(fp, "%-16s %-6s %-10s x=%7.1f y=%7.1f w=%7.1f h=%7.1f  wFONTW=%.2f hFONTH=%.2f\n",
            up->getName(), up->kindName(), up->strataName(),
            up->rectX(), up->rectY(), up->rectW(), up->rectH(),
            FONTW ? up->rectW()/FONTW : 0, FONTH ? up->rectH()/FONTH : 0);
        UIFrame *us = UIFrame::ui_screen();
        fprintf(fp, "%-16s %-6s %-10s x=%7.1f y=%7.1f w=%7.1f h=%7.1f  wFONTW=%.2f hFONTH=%.2f\n",
            us->getName(), us->kindName(), us->strataName(),
            us->rectX(), us->rectY(), us->rectW(), us->rectH(),
            FONTW ? us->rectW()/FONTW : 0, FONTH ? us->rectH()/FONTH : 0);
        fclose(fp);
        if(lua_uidebug) conoutf("ui_frame: rects dumped to %s", path);
        return true;
    }
}

ICOMMAND(ui_testpanel, "", (), ui_frame::testpanel_toggle());
ICOMMAND(ui_frame_dump, "s", (char *path), ui_frame::testpanel_dump(path));
ICOMMAND(ui_frame_input, "s", (char *path), ui_frame::input_dump(path));
ICOMMAND(ui_frame_panel, "s", (char *name), ui_frame::open_panel(name));
ICOMMAND(ui_frame_close, "", (), ui_frame::close_panel());
ICOMMAND(uifocusnext, "", (), ui_frame::focus_key(9));
ICOMMAND(uifocusprev, "", (), ui_frame::focus_key(1073741906));
ICOMMAND(uifocusactivate, "", (), ui_frame::focus_key(13));
