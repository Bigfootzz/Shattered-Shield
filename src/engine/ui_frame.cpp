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

namespace ui_frame
{
    static std::map<std::string, UIFrame*> registry;
    static UIFrame *s_uiParent = NULL;
    static UIFrame *s_panel = NULL;      // the Phase 1 C++ test panel
    static UIFrame *s_openPanel = NULL;  // Phase 2: the currently open panel (test or Lua-built)
    static bool s_cycleDetected = false;
    // Phase 2: deferred Lua events, queued by the emitter during the
    // render pass and drained by lua_ui from menuprocess().
    static std::vector<FrameEvent> s_events;

    // ------------------------------------------------------------------
    // UIFrame
    // ------------------------------------------------------------------

    UIFrame::UIFrame(const char *n, UIFrame *p) :
        name(n ? n : ""), parent(p),
        sizeW(0), sizeH(0), hasSize(false),
        strata(STRATA_MEDIUM), kind(FRAME_RECT),
        color(0xFFFFFF), fillColor(0x14141C),
        minVal(0), maxVal(100), scale(1.0f), value(0),
        onClickRef(-1), onChangeRef(-1),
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
        }
        return "?";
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
            sizeW = text[0] ? float(text_width(text.c_str()))/float(FONTW) : 0;
            sizeH = 1.0f;
            hasSize = true;
        }
        else if(kind == FRAME_BUTTON || kind == FRAME_CHECKBOX)
        {
            // Button width: text plus 2*FONTW padding each side (framed
            // buttons); checkbox adds roughly one icon width.
            float pad = kind == FRAME_CHECKBOX ? 3.0f*FONTW : 2.0f*FONTW;
            sizeW = text[0] ? float(text_width(text.c_str()) + pad)/float(FONTW) : 2.0f;
            sizeH = 1.0f;
            hasSize = true;
        }
        else if(kind == FRAME_SLIDER)
        {
            // A slider spans the panel width in the flow engine, so its
            // solved width only matters for the container-width strut and
            // the row math: keep an explicit SetSize, default 36x1.
            if(!hasSize) { sizeW = 36.0f; sizeH = 1.0f; hasSize = true; }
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

    static bool reachesUIParent(UIFrame *f)
    {
        for(int guard = 0; f && guard < 1024; guard++)
        {
            if(f == s_uiParent) return true;
            f = f->getParent();
        }
        return false;
    }

    bool UIFrame::solveTree(bool log)
    {
        if(!s_uiParent) ui_parent();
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
        bool ok = true;
        for(std::map<std::string, UIFrame*>::iterator it = registry.begin(); it != registry.end(); ++it)
        {
            UIFrame *f = it->second;
            if(f == s_uiParent || !reachesUIParent(f)) continue;
            if(!solveFrame(f, log)) ok = false;
        }
        if(log) conoutf("ui_frame: solved tree (%s)", ok ? "no cycles" : "CYCLE DETECTED");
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
        conoutf("ui_frame: solver self-test %s", pass ? "ALL PASS" : "FAILURES (see dump)");
        return pass;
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
        g.slider(val, f->getMinVal(), f->getMaxVal(), f->getColor(), label);
        if(val != oldval)
        {
            float nv = float(val) / f->getScale();
            set_cvar_float(f->getBoundVar(), nv);
            f->setValue(val);
            if(f->getOnChangeRef() >= 0) queue_frame_event(f, f->getOnChangeRef(), val);
        }
        else f->setValue(val);
    }

    static void emitFrame(g3d_gui &g, UIFrame *f)
    {
        switch(f->getKind())
        {
            case FRAME_TEXT:
                g.text(f->getText(), f->getColor());
                break;
            case FRAME_TITLE:
                g.title(f->getText(), f->getColor());
                break;
            case FRAME_BUTTON:
            {
                // Phase 2: a click queues the Lua OnClick event (deferred
                // to menuprocess, never called during the render pass).
                // Rollover mirrors guibutton so the harness can confirm
                // the cursor is over this widget (rpgtestguistate).
                int ret = g.button(f->getText(), f->getColor(), NULL, 0, true); // framed
                if(ret&G3D_UP)
                {
                    if(f->getOnClickRef() >= 0) queue_frame_event(f, f->getOnClickRef(), 1);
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
                float cur = 0;
                get_cvar_float(f->getBoundVar(), cur);
                bool enabled = cur != 0;
                int ret = g.button(f->getText(), f->getColor(), enabled ? "checkbox_on" : "checkbox_off");
                if(ret&G3D_UP)
                {
                    bool nv = !enabled;
                    set_cvar_float(f->getBoundVar(), nv ? 1.0f : 0.0f);
                    f->setChecked(nv);
                    if(f->getOnChangeRef() >= 0) queue_frame_event(f, f->getOnChangeRef(), nv ? 1 : 0);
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
            case FRAME_RECT:
            case FRAME_PANEL:
            default:
                // Flat fill over this list's box (recorded in the layout
                // pass), then children in rows over it.
                g.pushlist();
                g.background(f->getFillColor());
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
        std::sort(kids.begin(), kids.end(), [](UIFrame *a, UIFrame *b)
        {
            if(fabsf(a->rectY() - b->rectY()) > 0.5f) return a->rectY() < b->rectY();
            return a->rectX() < b->rectX();
        });
        float prevBottom = 0;
        size_t i = 0;
        while(i < kids.size())
        {
            float rowY = kids[i]->rectY();
            float rowH = 0;
            size_t j = i;
            while(j < kids.size() && fabsf(kids[j]->rectY() - rowY) <= 0.5f)
            {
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
                    conoutf(CON_ERROR, "ui_frame: '%s' has overlapping children (row at %.1f overlaps previous bottom %.1f) — row-based emitter clamped the gap", container->getName(), rowY, prevBottom);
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
                i = j;
                continue;
            }
            g.pushlist();
            if(rowH > 0.5f) g.strut(rowH / FONTH); // force the row height
            float prevRight = 0;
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
            i = j;
        }
        float tail = container->rectH() - prevBottom;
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
            (void)firstpass; // identical emission in layout and render passes
            if(!s_openPanel) return;
            if(!s_panelTex) s_panelTex = textureload("packages/ui/rpg/windows/window_dark.png", 0, true, false);
            g.start(s_openTime, 0.03f);
            if(s_panelTex && s_panelTex != notexture) g.backgroundtex(s_panelTex);
            emitRows(g, s_openPanel);
            g.end();
        }
    };
    static PanelCallback s_callback;

    void addgui()
    {
        if(!s_openPanel) return;
        UIFrame::solveTree(false);
        static vec origin(0.5f, 0.5f, 0);
        g3d_addgui(&s_callback, origin, GUI_2D | GUI_FOLLOW);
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
        s_openTime = totalmillis;
        s_overlapWarned = false;
        // Retained state: the root frame persists across close/reopen,
        // so the open count survives.
        int count = panel->getStateInt("openCount", 0) + 1;
        panel->setStateInt("openCount", count);
        UIFrame::solveTree(false);
        conoutf("ui_frame: panel '%s' opened (count %d, state retained)", name, count);
        return true;
    }

    void close_panel()
    {
        if(s_openPanel) conoutf("ui_frame: panel '%s' closed", s_openPanel->getName());
        s_openPanel = NULL;
        s_panelOpen = false;
    }

    bool panel_open() { return s_openPanel != NULL; }
    const char *open_panel_name() { return s_openPanel ? s_openPanel->getName() : ""; }
    UIFrame *open_panel_frame() { return s_openPanel; }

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
            conoutf("ui_frame: test panel opened (count %d, state retained)", s_panel->getStateInt("openCount", 0));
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
            if(f == s_uiParent || !reachesUIParent(f)) continue;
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
        fclose(fp);
        conoutf("ui_frame: rects dumped to %s", path);
        return true;
    }
}

ICOMMAND(ui_testpanel, "", (), ui_frame::testpanel_toggle());
ICOMMAND(ui_frame_dump, "s", (char *path), ui_frame::testpanel_dump(path));
ICOMMAND(ui_frame_panel, "s", (char *name), ui_frame::open_panel(name));
ICOMMAND(ui_frame_close, "", (), ui_frame::close_panel());
