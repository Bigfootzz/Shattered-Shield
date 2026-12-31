// creates multiple gui windows that float inside the 3d world

// special feature is that its mostly *modeless*: you can use this menu while playing, without turning menus on or off
// implementationwise, it is *stateless*: it keeps no internal gui structure, hit tests are instant, usage & implementation is greatly simplified

#include "engine.h"

#include "textedit.h"
#include "translate.h" //RR -> translatable guis
#include "ui_frame.h"  // Phase 1 Lua retained-mode UI framework (Ed, Dec 4): the test panel registers here

// Shared HUD scale factor (Video tab slider), defined in fpsgame/fps.cpp
// inside namespace game: the same factor the HUD pass uses, so menus and
// HUD scale together. Declared here rather than via a header: the engine
// has no fpsgame header dependency, and 3dgui builds client-only.
namespace game { float hudscalefactor(int h); }

static bool layoutpass, actionon = false;
static int mousebuttons = 0;
static struct gui *windowhit = NULL;

static float firstx, firsty;

enum {FIELDCOMMIT, FIELDABORT, FIELDEDIT, FIELDSHOW, FIELDKEY};

static int fieldmode = FIELDSHOW; 
static bool fieldsactive = false;

static bool hascursor;
static float cursorx = 0.5f, cursory = 0.5f;

#define SHADOW 4
#define ICON_SIZE (FONTH-SHADOW)
#define SKIN_W 256
#define SKIN_H 128
#define SKIN_SCALE 4
#define INSERT (3*SKIN_SCALE)
#define MAXCOLUMNS 16

VARP(guiautotab, 6, 16, 40);
VARP(guiclicktab, 0, 0, 1);
VARP(guifadein, 0, 1, 1);

// RR
FVARP(watermarkalpha, 0.f, .5f, 1.f);

VARP(guimenucolorr, 0, 255, 255);
VARP(guimenucolorg, 0, 170, 255);
VARP(guimenucolorb, 0, 140, 255);

VARP(guiiconcolorr, 0, 255, 255);
VARP(guiiconcolorg, 0, 15, 255);
VARP(guiiconcolorb, 0, 15, 255);
///RR

// Scrollable GUI list (Nov 13, spells panel). The GUI is stateless, so a
// scroll region's offset lives here, keyed by name (same pattern as the
// named text editors). The viewport rect is recorded in GUI coords during
// the render pass so the wheel handler in keypress() can hit-test it
// against the last frame's cursor. A region only scrolls when its content
// is taller than its viewport; otherwise the wheel falls through to the
// stock window-cycling behaviour.
struct scrollstate
{
    char *name;
    int scroll;      // current offset in pixels, 0 = top
    int contenth;    // total content height, pixels (layout pass)
    int maxh;        // viewport cap, pixels (from the script's FONTH value)
    int viewh;       // viewport height, pixels
    int viewx, viewy, vieww; // viewport rect in GUI coords (render pass)
    // Fixed-width frame (Nov 13, guiframe): maxw is the width cap in
    // pixels (0 = no cap, the viewport is the content width, as for
    // guiscroll); contentw is the total content width, pixels.
    int maxw;
    int contentw;
    scrollstate() : name(NULL), scroll(0), contenth(0), maxh(0), viewh(0), viewx(0), viewy(0), vieww(0), maxw(0), contentw(0) {}
};
static vector<scrollstate> scrollstates;
static scrollstate *getscrollstate(const char *name)
{
    loopv(scrollstates) if(scrollstates[i].name && !strcmp(scrollstates[i].name, name)) return &scrollstates[i];
    scrollstate &s = scrollstates.add();
    s.name = newstring(name);
    return &s;
}
// The scroll regions currently open between scrollbegin/scrollend.
// A stack, so a guiscroll nested inside a guiframe (the crafting
// Materials/Gear lists live inside the crafting frame) restores the
// outer region on close instead of losing it.
static vector<scrollstate *> scrollstack;

// Active scroll clip rects, in GUI coords (hitx/hity space). Pushed by
// scrollbegin, popped by scrollend. ishit() rejects hits outside the
// innermost clip so a child drawn below the fold can't steal a click
// meant for a widget underneath the viewport.
struct scrollclip { int x, y, w, h; };
static vector<scrollclip> scrollclips;

// Draggable scrollbar (Nov 13): which region's thumb is being dragged,
// and the cursor's offset below the thumb top at grab time (so the thumb
// doesn't jump to the cursor). scrollwasdown is the button state from
// the previous frame's render, updated once per frame in g3d_render();
// a drag only starts on a fresh press over the track, never when the
// press began on another widget and the cursor drifted onto it.
static scrollstate *dragscroll = NULL;
static int draggraboff = 0;
static bool scrollwasdown = false;

// (drag-and-drop step 7, Dec 1): Shift+drag state for
// drag-aware GUI images (guidragimage, see menus.cpp). Follows the
// scrollbar-drag pattern above: all state lives in C++, the script
// layer only queries it through guidrag* ICOMMANDs. A guiimage action
// fires on click only and the script has no press/hold/release events,
// so the engine must own the drag.
//   - Press: a fresh LEFT press (G3D_DOWN) on a guidragimage while
//     Shift is held arms the drag. Shift is read at press time from
//     SDL_GetModState() (Shift keys fall through ignored in the GUI key
//     handler, menukey, so key events cannot supply it). Under Xvfb no
//     real Shift key is ever down; the harness sets guidragtestshift
//     (guitestshift) instead. Production reads real SDL state only.
//   - Live: the drag goes live only after the cursor moves more than
//     GUIDRAG_PX screen px from the press point. 12 px, the same
//     threshold as the hotbar drag (RPG_RMB_DRAGPX) and the locked
//     design rule for both surfaces; the scrollbar's >2 px is in GUI
//     units and is far too twitchy for a drag that must never fire by
//     accident. A Shift+press released before the threshold is a plain
//     click: the widget's own G3D_UP action fires (select / cast).
//   - Drop: on release, a live drag records from = pressed action,
//     to = hovered dragimage action ("" = outside the grid: the drag
//     cancels, nothing changes). While live, the release never fires
//     the widget under the cursor (G3D_UP masked in dragimage()).
//   - Ghost: the dragged cell's texture follows the cursor, drawn by
//     g3d_render() in screen space; the menu script cannot draw
//     outside its own layout.
// State values (guidragstate): 0 idle, 1 armed, 2 live, 3 dropped
// (a drop is recorded until the script reads it and calls guidragclear).
#define GUIDRAG_PX 12.0f
static bool guidragarmed = false, guidraglive = false;
static float guidragpressx = 0, guidragpressy = 0; // press point, cursor 0..1
static char guidragpressaction[256] = "", guidragpresspath[256] = "";
static Texture *guidragpresstex = NULL;
static float guidragpresssize = 0; // cell box, GUI units (for the ghost)
static float guidragpressscalex = 0, guidragpressscaley = 0; // gui scale at press
static char guidraghover[256] = ""; // dragimage action under the cursor this frame
static int guidragstate = 0;
static char guidragdropfrom[256] = "", guidragdropto[256] = "";
static int guidragtestshift = 0; // harness Shift override (see guitestshift)

struct gui : g3d_gui
{
    struct list
    {
        int parent, w, h, springs, curspring, column;
    };

    int firstlist, nextlist;
    int columns[MAXCOLUMNS];

    static vector<list> lists;
    static float hitx, hity;
    static int curdepth, curlist, xsize, ysize, curx, cury;
    static bool shouldmergehits, shouldautotab;

    static void reset()
    {
        lists.setsize(0);
    }

    static int ty, tx, tpos, *tcurrent, tcolor; //tracking tab size and position since uses different layout method...

    bool allowautotab(bool on)
    {
        bool oldval = shouldautotab;
        shouldautotab = on;
        return oldval;
    }

    void autotab() 
    { 
        if(tcurrent)
        {
            if(layoutpass && !tpos) tcurrent = NULL; //disable tabs because you didn't start with one
            if(shouldautotab && !curdepth && (layoutpass ? 0 : cury) + ysize > guiautotab*FONTH) tab(NULL, tcolor); 
        }
    }

    bool shouldtab()
    {
        if(tcurrent && shouldautotab)
        {
            if(layoutpass)
            {
                int space = guiautotab*FONTH - ysize;
                if(space < 0) return true;
                int l = lists[curlist].parent;
                while(l >= 0)
                {
                    space -= lists[l].h;
                    if(space < 0) return true;
                    l = lists[l].parent;
                }
            }
            else
            {
                int space = guiautotab*FONTH - cury;
                if(ysize > space) return true;
                int l = lists[curlist].parent;
                while(l >= 0)
                {
                    if(lists[l].h > space) return true;
                    l = lists[l].parent;
                }
            }
        }
        return false;
    }

    bool visible() { return (!tcurrent || tpos==*tcurrent) && !layoutpass; }

    //tab is always at top of page
    void tab(const char *name, int color) 
    {
        if(curdepth != 0) return;
        if(color) tcolor = color;
        tpos++; 
        if(!name) name = intstr(tpos); 
        int w = max(text_width(name) - 2*INSERT, 0);
        if(layoutpass) 
        {  
            ty = max(ty, ysize); 
            ysize = 0;
        }
        else 
        {	
            cury = -ysize;
            int h = FONTH-2*INSERT,
                x1 = curx + tx,
                x2 = x1 + w + ((skinx[3]-skinx[2]) + (skinx[5]-skinx[4]))*SKIN_SCALE,
                y1 = cury - ((skiny[6]-skiny[1])-(skiny[3]-skiny[2]))*SKIN_SCALE-h,
                y2 = cury;
            bool hit = tcurrent && windowhit==this && hitx>=x1 && hity>=y1 && hitx<x2 && hity<y2;
            if(hit && (!guiclicktab || mousebuttons&G3D_DOWN)) 
                *tcurrent = tpos; //roll-over to switch tab
            
            if(!guimenuskindisabled())
                drawskin(x1-skinx[visible()?2:6]*SKIN_SCALE, y1-skiny[1]*SKIN_SCALE, w, h, visible()?10:19, 9, gui2d ? 1 : 2, light, alpha);
            text_(name, x1 + (skinx[3]-skinx[2])*SKIN_SCALE - (w ? INSERT : INSERT/2), y1 + (skiny[2]-skiny[1])*SKIN_SCALE - INSERT, tcolor, visible());
        }
        tx += w + ((skinx[5]-skinx[4]) + (skinx[3]-skinx[2]))*SKIN_SCALE; 
    }

    bool ishorizontal() const { return curdepth&1; }
    bool isvertical() const { return !ishorizontal(); }

    void pushlist()
    {
        if(layoutpass)
        {
            if(curlist>=0)
            {
                lists[curlist].w = xsize;
                lists[curlist].h = ysize;
            }
            list &l = lists.add();
            l.parent = curlist;
            l.springs = 0;
            l.column = -1;
            curlist = lists.length()-1;
            xsize = ysize = 0;
        }
        else
        {
            curlist = nextlist++;
            if(curlist >= lists.length()) // should never get here unless script code doesn't use same amount of lists in layout and render passes
            {
                list &l = lists.add();
                l.parent = curlist;
                l.springs = 0;
                l.column = -1;
                l.w = l.h = 0;
            }
            list &l = lists[curlist];
            l.curspring = 0;
            if(l.springs > 0)
            {
                if(ishorizontal()) xsize = l.w; else ysize = l.h;
            }
            else
            {
                xsize = l.w;
                ysize = l.h;
            }
        }
        curdepth++;
    }

    void poplist()
    {
        if(!lists.inrange(curlist)) return;
        list &l = lists[curlist];
        if(layoutpass)
        {
            l.w = xsize;
            l.h = ysize;
            if(l.column >= 0) columns[l.column] = max(columns[l.column], ishorizontal() ? ysize : xsize);
        }
        curlist = l.parent;
        curdepth--;
        if(lists.inrange(curlist))
        {   
            int w = xsize, h = ysize;
            if(ishorizontal()) cury -= h; else curx -= w;
            list &p = lists[curlist];
            xsize = p.w;
            ysize = p.h;
            if(!layoutpass && p.springs > 0)
            {
                list &s = lists[p.parent];
                if(ishorizontal()) xsize = s.w; else ysize = s.h;
            } 
            layout(w, h);
        }
    }

    // Scrollable list (Nov 13, spells panel). Wraps a vertical list in a
    // fixed-height viewport: content taller than maxh is clipped to the
    // viewport (glScissor, same GUI->screen conversion as the model
    // previews) and offset by the scroll amount; the mouse wheel over the
    // viewport moves it (see keypress). The parent only ever reserves the
    // viewport height, so the window never grows past it. maxh is in
    // FONTH units, matching guistrut usage in scripts. The content must
    // be a single vertical guilist (the scroll list itself takes the
    // opposite direction from its parent, so callers wrap the rows in
    // one). The header/bar stay outside the scroll region, fixed.
    // Fixed-width frame (Nov 13, guiframe): maxw is an optional width
    // cap in FONTW units (0 = no cap, the viewport is the content
    // width, as for guiscroll). When maxw > 0 the parent reserves the
    // capped width too, so the region is a fixed-size frame: content
    // wider than maxw is clipped to the frame (no horizontal scroll).
    void scrollbegin(const char *name, float maxh, float maxw = 0)
    {
        scrollstate *st = getscrollstate(name);
        scrollstack.add(st);
        if(layoutpass)
        {
            st->maxh = int(maxh*FONTH);
            st->maxw = int(maxw*FONTW);
            pushlist();
            return;
        }
        // Render pass: clamp the offset to the content measured in the
        // layout pass, then clip + offset the children.
        int maxscroll = max(st->contenth - st->viewh, 0);
        if(st->scroll < 0) st->scroll = 0;
        if(st->scroll > maxscroll) st->scroll = maxscroll;
        pushlist();
        st->viewx = curx;
        st->viewy = cury;
        st->vieww = xsize;
        st->viewh = ysize;
        // Clip when the content overflows the viewport in either
        // dimension: taller than the height (scrolls) or, for a fixed
        // width frame, wider than the width (clipped, no horizontal
        // scroll in Phase 1). Without the width arm, wide content
        // would draw outside the frame's box.
        if(st->contenth > st->viewh || (st->maxw > 0 && st->contentw > st->vieww))
        {
            int x1 = int(floor(scr_w*(st->viewx*scale.x+origin.x))),
                y1 = int(floor(scr_h*(1 - ((st->viewy+st->viewh)*scale.y+origin.y)))),
                x2 = int(ceil(scr_w*((st->viewx+st->vieww)*scale.x+origin.x))),
                y2 = int(ceil(scr_h*(1 - (st->viewy*scale.y+origin.y))));
            glScissor(x1, y1, x2-x1, y2-y1);
            glEnable(GL_SCISSOR_TEST);
            scrollclip &c = scrollclips.add();
            c.x = st->viewx; c.y = st->viewy; c.w = st->vieww; c.h = st->viewh;
        }
        cury -= st->scroll;
    }

    void scrollend()
    {
        // The region is the one scrollbegin opened; the stack restores
        // the outer region when a guiscroll closes inside a guiframe.
        scrollstate *st = NULL;
        if(scrollstack.length()) st = scrollstack.pop();
        if(!st) { poplist(); return; }
        if(layoutpass)
        {
            st->contenth = ysize;
            st->viewh = min(ysize, st->maxh);
            ysize = st->viewh;
            // Fixed-width frame: cap the width the same way, so the
            // parent reserves the frame width, not the content width.
            // The content width is recorded for diagnostics; the clip
            // in the render pass cuts off anything wider than the frame.
            st->contentw = xsize;
            if(st->maxw > 0)
            {
                st->vieww = min(xsize, st->maxw);
                xsize = st->vieww;
            }
            poplist();
            return;
        }
        // The clip in scrollbegin fires on either dimension overflowing
        // (height, or width for a fixed-width frame), so the pop +
        // scissor disable must use the same condition; the scrollbar
        // itself is vertical-only (height overflow).
        bool clipped = st->contenth > st->viewh || (st->maxw > 0 && st->contentw > st->vieww);
        bool overflowing = st->contenth > st->viewh;
        if(clipped)
        {
            if(scrollclips.length()) scrollclips.pop();
            glDisable(GL_SCISSOR_TEST);
        }
        // poplist() restores cury by the list height, so set it to the
        // viewport bottom first (children advanced it by the full
        // content height from the scrolled start).
        cury = st->viewy + st->viewh;
        if(overflowing)
        {
            // Scrollbar indicator on the viewport's right edge: track +
            // thumb sized/placed by the scroll fraction. Drawn, not laid
            // out, so it never moves the cursor. Wheel scrolls; the thumb
            // is draggable (Nov 13): grab it on a fresh press, or jump
            // the track to the cursor and grab from there.
            int barw = 5;
            int trackx = st->viewx + st->vieww - barw;
            int thumbh = max(10, st->viewh * st->viewh / max(st->contenth, 1));
            int maxscroll = max(st->contenth - st->viewh, 1);
            int thumby = st->viewy + (st->viewh - thumbh) * st->scroll / maxscroll;
            glDisable(GL_TEXTURE_2D);
            notextureshader->set();
            glColor3f(0.12f, 0.12f, 0.12f);
            rect_(trackx, st->viewy, barw, st->viewh);
            glColor3f(0.65f, 0.65f, 0.65f);
            rect_(trackx, thumby, barw, thumbh);
            glEnable(GL_TEXTURE_2D);
            defaultshader->set();
            bool isdown = (mousebuttons & G3D_PRESSED) != 0;
            if(dragscroll == st)
            {
                if(isdown)
                {
                    int newscroll = int((gui::hity - draggraboff - st->viewy) * maxscroll / max(st->viewh - thumbh, 1));
                    st->scroll = clamp(newscroll, 0, maxscroll);
                }
                else dragscroll = NULL;
            }
            else if(isdown && !scrollwasdown && !dragscroll)
            {
                if(gui::hitx >= trackx && gui::hitx < trackx + barw && gui::hity >= st->viewy && gui::hity < st->viewy + st->viewh)
                {
                    if(gui::hity >= thumby && gui::hity < thumby + thumbh)
                        draggraboff = int(gui::hity - thumby);
                    else
                    {
                        st->scroll = clamp(int((gui::hity - st->viewy - thumbh/2) * maxscroll / max(st->viewh - thumbh, 1)), 0, maxscroll);
                        draggraboff = thumbh/2;
                    }
                    dragscroll = st;
                }
            }
        }
        poplist();
    }

    // Minimum-size box (Nov 13, Gemini-verified UI fix): enforces a
    // minimum content size with NO scissor clipping and NO scroll. The
    // parent reserves max(content, minimum), so a window holds one size
    // across tabs (all tabs render at the minimum) and grows gracefully
    // if content ever exceeds it, instead of clipping the footer.
    // Uses pushlist()/poplist() so the depth parity matches guiframe
    // exactly (callers keep the same guilist nesting). minw in FONTW,
    // minh in FONTH.
    void minboxbegin(float minw, float minh)
    {
        pushlist();
    }
    void minboxend(float minw, float minh)
    {
        if(layoutpass)
        {
            xsize = max(xsize, int(minw*FONTW));
            ysize = max(ysize, int(minh*FONTH));
        }
        poplist();
    }

    // RR: Add minimum width var
    int text  (const char *text, int color, const char *icon, int minwidth) { autotab(); return button_(text, color, icon, false, false, minwidth); }

    // Fit-to-width text (Nov 27, Ed: text must scale with the UI and stay
    // inside its own box at any resolution -- never a fixed shrink, never
    // clipped): measure the line at the preferred scale; if it is wider
    // than maxw FONTW, reduce the scale just enough to fit. Where the line
    // already fits, the preferred scale is used unchanged, so this is a
    // no-op at resolutions and aspect ratios where the authored scale
    // fits. The bound is in FONTW, so it scales with the UI: the same line
    // fits at 720p, 1080p and 4:3 without the script knowing the
    // resolution. The layout width is the fitted width, so the parent box
    // never grows past maxw and no line runs past a box edge. scale <= 0
    // keeps the current guitextscale.
    int textfit(const char *text, int color, float maxw, float scale)
    {
        autotab();
        float oldscale = gtextscale;
        // Bound is in unscaled FONTW (the solver's fitWidth): measure
        // it BEFORE applying the text scale, or FONTW already includes
        // the scale and the bound shrinks by it, double-shrinking
        // every fitted line and drifting its row (Ed Dec 16).
        int maxwpx = int(maxw * (curfont->scale/2));
        if(scale > 0) gtextscale = scale;
        if(text && maxwpx > 0)
        {
            int w = text_width(text);
            if(w > maxwpx && w > 0) gtextscale = gtextscale * float(maxwpx) / float(w);
        }
        int ret = button_(text, color, NULL, false, false, 0);
        gtextscale = oldscale;
        return ret;
    }
    int button(const char *text, int color, const char *icon, int minwidth, bool framed, int fillcolor = 0, bool clickable = true, const char *subtext = NULL, int subcolor = 0) { autotab(); return button_(text, color, icon, clickable, false, minwidth, framed, fillcolor, subtext, subcolor); }
    // Panel button (account/menu rework): framed, but the frame sits
    // INSIDE the layout box (legacy framed buttons draw it 1 FONTW
    // left of the box, so a full-width button could never align both
    // edges with its panel column) and minwidth is fractional so the
    // frame can be an exact panel-column width. Text is padded by
    // the same 1 FONTW inside the frame.
    int buttonpanel(const char *text, int color, float minwidth, int fillcolor = 0, bool clickable = true, const char *subtext = NULL, int subcolor = 0, bool centerlabel = true) { autotab(); return button_(text, color, NULL, clickable, false, minwidth, true, fillcolor, subtext, subcolor, true, centerlabel); }
    int title (const char *text, int color, const char *icon, int minwidth) { autotab(); return button_(text, color, icon, false, true, minwidth); }
    ///RR
    void separator() { autotab(); line_(FONTH/3); }
    void progress(float percent) { autotab(); line_((FONTH*2)/5, percent); } // RR -> Less high progress bars (?)

    //use to set min size (useful when you have progress bars)
    void strut(float size) { layout(isvertical() ? int(size*FONTW) : 0, isvertical() ? 0 : int(size*FONTH)); }
    //add space between list items
    void space(float size) { layout(isvertical() ? 0 : int(size*FONTW), isvertical() ? int(size*FONTH) : 0); }

    void spring(int weight) 
    { 
        if(curlist < 0) return;
        list &l = lists[curlist];
        if(layoutpass) { if(l.parent >= 0) l.springs += weight; return; }
        int nextspring = min(l.curspring + weight, l.springs);
        if(nextspring <= l.curspring) return;
        if(ishorizontal())
        {
            int w = xsize - l.w;
            layout((w*nextspring)/l.springs - (w*l.curspring)/l.springs, 0);
        }
        else
        {
            int h = ysize - l.h;
            layout(0, (h*nextspring)/l.springs - (h*l.curspring)/l.springs);
        }
        l.curspring = nextspring;
    }

    void column(int col)
    {
        if(curlist < 0 || !layoutpass || col < 0 || col >= MAXCOLUMNS) return;
        list &l = lists[curlist];
        l.column = col;
    }

    int layout(int w, int h)
    {
        if(layoutpass)
        {
            if(ishorizontal())
            {
                xsize += w;
                ysize = max(ysize, h);
            }
            else
            {
                xsize = max(xsize, w);
                ysize += h;
            }
            return 0;
        }
        else
        {
            bool hit = ishit(w, h);
            if(ishorizontal()) curx += w;
            else cury += h;
            return (hit && visible()) ? mousebuttons|G3D_ROLLOVER : 0;
        }
    }

    bool mergehits(bool on) 
    { 
        bool oldval = shouldmergehits;
        shouldmergehits = on; 
        return oldval;
    }

    bool nopressed(bool on)
    {
        bool oldval = gui::shouldnopressed;
        gui::shouldnopressed = on;
        return oldval;
    }

    int layoutbox(int w, int h) { return layout(w, h); }

    bool ishit(int w, int h, int x = curx, int y = cury)
    {
        if(shouldmergehits) return windowhit==this && (ishorizontal() ? hitx>=x && hitx<x+w : hity>=y && hity<y+h);
        if(ishorizontal()) h = ysize;
        else w = xsize;
        if(!(windowhit==this && hitx>=x && hity>=y && hitx<x+w && hity<y+h)) return false;
        // Scrolled-out: the cursor must also be inside every active scroll
        // viewport, or a child drawn below the fold could steal a click
        // meant for a widget underneath the viewport.
        loopv(scrollclips)
        {
            scrollclip &c = scrollclips[i];
            if(!(hitx>=c.x && hitx<c.x+c.w && hity>=c.y && hity<c.y+c.h)) return false;
        }
        // Scrollbar strip: an overflowing region's 5px track owns its
        // right edge, so a click there drags the thumb (see scrollend)
        // instead of reaching the row widget underneath it.
        loopv(scrollstates)
        {
            scrollstate &st = scrollstates[i];
            if(st.contenth > st.viewh && hitx>=st.viewx+st.vieww-5 && hitx<st.viewx+st.vieww && hity>=st.viewy && hity<st.viewy+st.viewh) return false;
        }
        return true;
    }

    // RR: Colorizable images
    int image(Texture *t, float scale, bool overlaid, int colour)
    {
        autotab();
        if(scale==0) scale = 1;
        int size = (int)(scale*2*FONTH)-SHADOW;
        if(visible()) icon_(t, overlaid, curx, cury, size, ishit(size+SHADOW, size+SHADOW), colour);
        return layout(size+SHADOW, size+SHADOW);
    }
    // Exact-box image: layout is w FONTW x h FONTH, art fitted
    // inside preserving aspect and centered (see iengine.h).
    int imagebox(Texture *t, float w, float h, int colour)
    {
        autotab();
        int bw = int(w*FONTW), bh = int(h*FONTH);
        if(visible() && t && t->xs > 0 && t->ys > 0)
        {
            float s = min(float(bw)/t->xs, float(bh)/t->ys);
            float xs = t->xs*s, ys = t->ys*s;
            int x = curx + int((bw-xs)/2), y = cury + int((bh-ys)/2);
            glBindTexture(GL_TEXTURE_2D, t->id);
            vec color = colorfromhex(colour).lerp(light, 1.f);
            glColor3fv(color.v);
            rect_(x, y, xs, ys, 0);
        }
        return layout(bw, bh);
    }
    // (drag-and-drop step 7): drag-aware image. Draws and lays
    // out exactly like image(), but owns the Shift+drag state machine
    // (see the guidrag* statics above). Draw-pass only: the layout pass
    // must not observe button state, or a press would arm twice.
    //   - Hover: any dragimage under the cursor records its action in
    //     guidraghover for this frame (cleared each frame in
    //     g3d_render()), so the drop target is known even when the
    //     release lands on an empty cell or outside the grid ("").
    //   - Arm: fresh press (G3D_DOWN) on this widget while Shift is held
    //     (SDL mod state at press time, or the guitestshift override).
    //     A press without Shift, or on a widget with no action, arms
    //     nothing: the widget behaves exactly like guiimage.
    //   - Release: while a drag is live the release is a drop, never a
    //     click, so G3D_UP is masked out of the return value and the
    //     widget's action does not fire. Before the threshold the drag
    //     never went live, so G3D_UP passes through and the action fires
    //     as a plain click (Shift+click selects the cell).
    // The live transition and the drop recording live in g3d_render():
    // the transition must run even when the cursor is over no widget,
    // and the drop must be recorded even when the release lands outside
    // every widget.
    int dragimage(Texture *t, float scale, bool overlaid, int colour, const char *action, const char *path)
    {
        autotab();
        if(scale==0) scale = 1;
        int size = (int)(scale*2*FONTH)-SHADOW;
        if(visible()) icon_(t, overlaid, curx, cury, size, ishit(size+SHADOW, size+SHADOW), colour);
        if(!layoutpass)
        {
            bool hit = ishit(size+SHADOW, size+SHADOW);
            if(hit && action && action[0]) copystring(guidraghover, action, sizeof(guidraghover));
            if(hit && (mousebuttons & G3D_DOWN) && action && action[0] && !guidragarmed)
            {
                bool shift = (SDL_GetModState() & KMOD_SHIFT) != 0 || guidragtestshift != 0;
                if(shift)
                {
                    guidragarmed = true; guidraglive = false;
                    guidragpressx = cursorx; guidragpressy = cursory;
                    copystring(guidragpressaction, action, sizeof(guidragpressaction));
                    copystring(guidragpresspath, path ? path : "", sizeof(guidragpresspath));
                    guidragpresstex = t;
                    guidragpresssize = float(size); // the icon size, not the layout box: the ghost must match the icon
                    guidragpressscalex = this->scale.x; guidragpressscaley = this->scale.y;
                    guidragstate = 1;
                    guidragdropfrom[0] = guidragdropto[0] = '\0';
                    conoutf("guidrag: armed '%s' (Shift held)", guidragpressaction);
                }
            }
        }
        int ret = layout(size+SHADOW, size+SHADOW);
        if(!layoutpass && guidraglive && (ret & G3D_UP)) ret &= ~G3D_UP;
        return ret;
    }
    // v0.1.27 (item 8): horizontally-centered variants. Same layout
    // bookkeeping as the left-aligned versions, but drawn centered in
    // the box: during the draw pass xsize is the full box width (the
    // layout pass computed it first), exactly how button_ centers
    // titles. During the layout pass nothing draws, so the centering
    // offset only applies when visible.
    int imagecenter(Texture *t, float scale, bool overlaid, int colour)
    {
        autotab();
        if(scale==0) scale = 1;
        int size = (int)(scale*2*FONTH)-SHADOW;
        if(visible())
        {
            int x = curx;
            if(isvertical()) x += (xsize-(size+SHADOW))/2;
            icon_(t, overlaid, x, cury, size, ishit(size+SHADOW, size+SHADOW), colour);
        }
        return layout(size+SHADOW, size+SHADOW);
    }
    int textcenter(const char *text, int color, const char *icon, int minwidth) { autotab(); return button_(text, color, icon, false, true, minwidth); }
    int buttoncenter(const char *text, int color, const char *icon, int minwidth) { autotab(); return button_(text, color, icon, true, true, minwidth); }
    ///RR

    int texture(VSlot &vslot, float scale, bool overlaid)
    {
        autotab();
        if(scale==0) scale = 1;
        int size = (int)(scale*2*FONTH)-SHADOW;
        if(visible()) previewslot(vslot, overlaid, curx, cury, size, ishit(size+SHADOW, size+SHADOW));
        return layout(size+SHADOW, size+SHADOW);
    }

    int playerpreview(int model, int team, int weap, float sizescale, bool overlaid)
    {
        autotab();
        if(sizescale==0) sizescale = 1;
        int size = (int)(sizescale*2*FONTH)-SHADOW;
        if(visible())
        {
            bool hit = ishit(size+SHADOW, size+SHADOW);
            float xs = size, ys = size, xi = curx, yi = cury;
            if(overlaid && hit && actionon)
            {
                glDisable(GL_TEXTURE_2D);
                notextureshader->set();
                glColor4f(0, 0, 0, 0.75f);
                rect_(xi+SHADOW, yi+SHADOW, xs, ys);
                glEnable(GL_TEXTURE_2D);
                defaultshader->set();
            }
            int x1 = int(floor(scr_w*(xi*scale.x+origin.x))), y1 = int(floor(scr_h*(1 - ((yi+ys)*scale.y+origin.y)))),
                x2 = int(ceil(scr_w*((xi+xs)*scale.x+origin.x))), y2 = int(ceil(scr_h*(1 - (yi*scale.y+origin.y))));
            glViewport(x1, y1, x2-x1, y2-y1);
            glScissor(x1, y1, x2-x1, y2-y1);
            glEnable(GL_SCISSOR_TEST);
            glDisable(GL_BLEND);
            modelpreview::start(overlaid);
            game::renderplayerpreview(model, team, weap);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glEnable(GL_BLEND);
            modelpreview::end();
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, scr_w, scr_h);
            if(overlaid)
            {
                if(hit)
                {
                    glDisable(GL_TEXTURE_2D);
                    notextureshader->set();
                    glBlendFunc(GL_ZERO, GL_SRC_COLOR);
                    glColor3f(1, 0.5f, 0.5f);
                    rect_(xi, yi, xs, ys);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glEnable(GL_TEXTURE_2D);
                    defaultshader->set();
                }
                if(!overlaytex) overlaytex = textureload("data/gui/guioverlay.png", 3);
                glColor3fv(light.v);
                glBindTexture(GL_TEXTURE_2D, overlaytex->id);
                rect_(xi, yi, xs, ys, 0);
            }
        }
        return layout(size+SHADOW, size+SHADOW);
    }

    int modelpreview(const char *name, int anim, float sizescale, bool overlaid)
    {
        autotab();
        if(sizescale==0) sizescale = 1;
        int size = (int)(sizescale*2*FONTH)-SHADOW;
        if(visible())
        {
            bool hit = ishit(size+SHADOW, size+SHADOW);
            float xs = size, ys = size, xi = curx, yi = cury;
            if(overlaid && hit && actionon)
            {
                glDisable(GL_TEXTURE_2D);
                notextureshader->set();
                glColor4f(0, 0, 0, 0.75f);
                rect_(xi+SHADOW, yi+SHADOW, xs, ys);
                glEnable(GL_TEXTURE_2D);
                defaultshader->set();
            }
            int x1 = int(floor(scr_w*(xi*scale.x+origin.x))), y1 = int(floor(scr_h*(1 - ((yi+ys)*scale.y+origin.y)))),
                x2 = int(ceil(scr_w*((xi+xs)*scale.x+origin.x))), y2 = int(ceil(scr_h*(1 - (yi*scale.y+origin.y))));
            glViewport(x1, y1, x2-x1, y2-y1);
            glScissor(x1, y1, x2-x1, y2-y1);
            glEnable(GL_SCISSOR_TEST);
            glDisable(GL_BLEND);
            modelpreview::start(overlaid);
            model *m = loadmodel(name);
            if(m)
            {
                entitylight light;
                light.color = vec(1, 1, 1);
                light.dir = vec(0, -1, 2).normalize();
                vec center, radius;
                m->boundbox(center, radius);
                float dist =  2.0f*max(radius.magnitude2(), 1.1f*radius.z),
                      yaw = fmod(lastmillis/10000.0f*360.0f, 360.0f);
                vec o(-center.x, dist - center.y, -0.1f*dist - center.z);
                rendermodel(&light, name, anim, o, yaw, 0, 0, NULL, NULL, 0);
            }
            modelpreview::end();
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glEnable(GL_BLEND);
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, scr_w, scr_h);
            if(overlaid)
            {
                if(hit)
                {
                    glDisable(GL_TEXTURE_2D);
                    notextureshader->set();
                    glBlendFunc(GL_ZERO, GL_SRC_COLOR);
                    glColor3f(1, 0.5f, 0.5f);
                    rect_(xi, yi, xs, ys);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glEnable(GL_TEXTURE_2D);
                    defaultshader->set();
                }
                if(!overlaytex) overlaytex = textureload("data/gui/guioverlay.png", 3);
                glColor3fv(light.v);
                glBindTexture(GL_TEXTURE_2D, overlaytex->id);
                rect_(xi, yi, xs, ys, 0);
            }
        }
        return layout(size+SHADOW, size+SHADOW);
    }

    void slider(int &val, int vmin, int vmax, int color, const char *label)
    {
        autotab();
        int x = curx;
        int y = cury;
        line_((FONTH*2)/3);
        if(visible())
        {
            if(!label) label = intstr(val);
            int w = text_width(label);

            bool hit;
            int px, py;
            if(ishorizontal())
            {
                hit = ishit(FONTH, ysize, x, y);
                px = x + (FONTH-w)/2;
                py = y + (ysize-FONTH) - ((ysize-FONTH)*(val-vmin))/((vmax==vmin) ? 1 : (vmax-vmin)); //vmin at bottom
            }
            else
            {
                hit = ishit(xsize, FONTH, x, y);
                px = x + FONTH/2 - w/2 + ((xsize-w)*(val-vmin))/((vmax==vmin) ? 1 : (vmax-vmin)); //vmin at left
                py = y;
            }

            if(hit) color = 0xFF0000;
            text_(label, px, py, color, hit && actionon, hit);
            if(hit && actionon)
            {
                int vnew = (vmin < vmax ? 1 : -1)+vmax-vmin;
                if(ishorizontal()) vnew = int((vnew*(y+ysize-FONTH/2-hity))/(ysize-FONTH));
                else vnew = int((vnew*(hitx-x-FONTH/2))/(xsize-w));
                vnew += vmin;
                vnew = vmin < vmax ? clamp(vnew, vmin, vmax) : clamp(vnew, vmax, vmin);
                if(vnew != val) val = vnew;
            }
        }
    }

    char *field(const char *name, int color, int length, int height, const char *initval, int initmode)
    {
        return field_(name, color, length, height, initval, initmode, FIELDEDIT);
    }
    // Display width decoupled from maxlength (displayw in FONTW at the
    // current text scale; 0 = legacy maxlength-wide box), and the
    // masked password variant (editor draws dots, value preserved).
    char *fieldw(const char *name, int color, int length, float displayw, const char *initval, int initmode)
    {
        return field_(name, color, length, 0, initval, initmode, FIELDEDIT, false, displayw);
    }
    char *passwordfield(const char *name, int color, int length, float displayw, const char *initval, int initmode)
    {
        return field_(name, color, length, 0, initval, initmode, FIELDEDIT, true, displayw);
    }

    char *keyfield(const char *name, int color, int length, int height, const char *initval, int initmode)
    {
        return field_(name, color, length, height, initval, initmode, FIELDKEY);
    }

    char *field_(const char *name, int color, int length, int height, const char *initval, int initmode, int fieldtype = FIELDEDIT, bool masked = false, float displayw = 0)
    {
        editor *e = useeditor(name, initmode, false, initval); // generate a new editor if necessary
        e->masked = masked;
        if(layoutpass)
        {
            if(initval && e->mode==EDITORFOCUSED && (e!=currentfocus() || fieldmode == FIELDSHOW))
            {
                if(strcmp(e->lines[0].text, initval)) e->clear(initval);
            }
            e->linewrap = (length<0);
            e->maxx = (e->linewrap) ? -1 : length;
            e->maxy = (height<=0)?1:-1;
            e->pixelwidth = displayw > 0 ? int(displayw*FONTW) : abs(length)*FONTW;
            if(e->linewrap && e->maxy==1)
            {
                int temp;
                text_bounds(e->lines[0].text, temp, e->pixelheight, e->pixelwidth); //only single line editors can have variable height
            }
            else
                e->pixelheight = FONTH*max(height, 1);
        }
        int h = e->pixelheight;
        int w = e->pixelwidth + FONTW;

        bool wasvertical = isvertical();
        if(wasvertical && e->maxy != 1) pushlist();

        char *result = NULL;
        if(visible() && !layoutpass)
        {
            e->rendered = true;

            bool hit = ishit(w, h);
            if(hit)
            {
                if(mousebuttons&G3D_DOWN) //mouse request focus
                {
                    if(fieldtype==FIELDKEY) e->clear();
                    useeditor(name, initmode, true);
                    e->mark(false);
                    fieldmode = fieldtype;
                }
            }
            bool editing = (fieldmode != FIELDSHOW) && (e==currentfocus());
            if(hit && editing && (mousebuttons&G3D_PRESSED)!=0 && fieldtype==FIELDEDIT) e->hit(int(floor(hitx-(curx+FONTW/2))), int(floor(hity-cury)), (mousebuttons&G3D_DRAGGED)!=0); //mouse request position
            if(editing && ((fieldmode==FIELDCOMMIT) || (fieldmode==FIELDABORT) || !hit)) // commit field if user pressed enter or wandered out of focus
            {
                if(fieldmode==FIELDCOMMIT || (fieldmode!=FIELDABORT && !hit)) result = e->currentline().text;
                e->active = (e->mode!=EDITORFOCUSED);
                fieldmode = FIELDSHOW;
            }
            else fieldsactive = true;

            e->draw(curx+FONTW/2, cury, color, hit && editing);

            lineshader->set();
            glDisable(GL_TEXTURE_2D);
            glDisable(GL_BLEND);
            if(editing) glColor3f(1, 0, 0);
            else glColor3ub(color>>16, (color>>8)&0xFF, color&0xFF);
            rect_(curx, cury, w, h, true);
            glEnable(GL_TEXTURE_2D);
            glEnable(GL_BLEND);
            defaultshader->set();
        }
        layout(w, h);

        if(e->maxy != 1)
        {
            int slines = e->limitscrolly();
            if(slines > 0)
            {
                int pos = e->scrolly;
                slider(e->scrolly, slines, 0, color, NULL);
                if(pos != e->scrolly) e->cy = e->scrolly;
            }
            if(wasvertical) poplist();
        }

        return result;
    }

    void rect_(float x, float y, float w, float h, bool lines = false)
    {
        glBegin(lines ? GL_LINE_LOOP : GL_TRIANGLE_STRIP);
        glVertex2f(x, y);
        glVertex2f(x + w, y);
        if(lines) glVertex2f(x + w, y + h);
        glVertex2f(x, y + h);
        if(!lines) glVertex2f(x + w, y + h);
        glEnd();
        xtraverts += 4;
    }

    void rect_(float x, float y, float w, float h, int usetc)
    {
        glBegin(GL_TRIANGLE_STRIP);
        static const GLfloat tc[5][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}, {0, 0}};
        glTexCoord2fv(tc[usetc]); glVertex2f(x, y);
        glTexCoord2fv(tc[usetc+1]); glVertex2f(x + w, y);
        glTexCoord2fv(tc[usetc+3]); glVertex2f(x, y + h);
        glTexCoord2fv(tc[usetc+2]); glVertex2f(x + w, y + h);
        glEnd();
        xtraverts += 4;
    }

    void text_(const char *text, int x, int y, int color, bool shadow, bool force = false) 
    {
        // v0.1.8: always draw shadow for readability (Ed: font too faint)
        // v0.1.10 fix 2: skip the black shadow for DARK text (e.g. dark brown
        // on parchment) -- black-on-dark creates a muddy double-image. Light
        // text keeps the shadow for the v0.1.8 readability win.
        int r = color>>16, g = (color>>8)&0xFF, b = color&0xFF;
        int lum = (r*299 + g*587 + b*114) / 1000;
        if(lum > 100)
            draw_text(text, x+SHADOW, y+SHADOW, 0x00, 0x00, 0x00, -0xC0);
        draw_text(text, x, y, r, g, b, force ? -0xFF : 0xFF);
    }

    void background(int color, int inheritw, int inherith)
    {
        if(layoutpass) return;
        glDisable(GL_TEXTURE_2D);
        notextureshader->set();
        glColor4ub(color>>16, (color>>8)&0xFF, color&0xFF, 0x80);
        int w = xsize, h = ysize;
        if(inheritw>0)
        {
            int parentw = curlist, parentdepth = 0;
            for(;parentdepth < inheritw && lists[parentw].parent>=0; parentdepth++)
                parentw = lists[parentw].parent;
            list &p = lists[parentw];
            w = p.springs > 0 && (curdepth-parentdepth)&1 ? lists[p.parent].w : p.w;
        }
        if(inherith>0)
        {
            int parenth = curlist, parentdepth = 0;
            for(;parentdepth < inherith && lists[parenth].parent>=0; parentdepth++)
                parenth = lists[parenth].parent;
            list &p = lists[parenth];
            h = p.springs > 0 && !((curdepth-parentdepth)&1) ? lists[p.parent].h : p.h;
        }
        rect_(curx, cury, w, h);
        glEnable(GL_TEXTURE_2D);
        defaultshader->set();
    }

    // v0.1.36 (WoW-style tight windows, Ed Oct 28): textured background
    // stretched over the CURRENT list's full box (xsize x ysize at
    // curx/cury). Layout pass: no-op, so it contributes no size and no
    // hit target — the menu rect is exactly the content rect. Render
    // pass: draws first (place it as the first child of the menu), so
    // content draws over it. The menu rect is centered on screen by
    // the engine, so the background's center is the menu center in
    // every state: per-window tight frames with aligned centers and
    // no tab-switch center shift, with no per-state size modeling.
    // Tint mirrors icon_() (white lerped to light, which is white for
    // 2D menus), so the parchment looks exactly as it did via guiimage.
    // 3-slice vertical draw (Nov 13, Gemini-verified UI fix): the steel
    // texture is a plain stretch, so a variable-height window squashed
    // or stretched the title plaque. Draw it in 3 vertical bands so the
    // plaque and bottom border keep a fixed height and only the middle
    // body stretches. UV splits: plaque v=[0,0.18], body v=[0.18,0.90],
    // border v=[0.90,1.0]. Top plaque 3.5 FONTH (matches the header
    // guilist: 0.9 top margin + ~1.0 title + 1.6 bottom margin);
    // bottom border 1.5 FONTH.
    void backgroundtex(Texture *t, float top = 3.5f, float bot = 1.5f, float side = 0.0f)
    {
        if(layoutpass) return;
        if(!visible()) return;
        glBindTexture(GL_TEXTURE_2D, t->id);
        vec color = colorfromhex(0xFFFFFF).lerp(light, 1.f);
        glColor3fv(color.v);
        // Lua panels pass side>0 for a true 9-slice: the steel art's
        // frame/plaque borders keep a fixed FONTW/FONTH thickness and
        // only the dark interior stretches, so content laid out to the
        // safe area (side/top/bot) always lands inside the frame.
        // CubeScript menus keep the legacy vertical 3-slice (side=0).
        // Side slice must contain the whole plaque end cap (dark
        // plaque starts at u~0.18 in window_steel.png): at 0.107 the
        // cap lived in the stretching middle slice, so the plaque
        // end -- and any X anchored to it -- moved with panel width
        // and the X landed on the frame (Ed Dec 16).
        const float u_side = side > 0 ? 0.20f : 0.0f;
        const float v_top = side > 0 ? 0.205f : 0.18f;
        const float v_bot = side > 0 ? 0.89f : 0.90f;
        int side_w = side > 0 ? min(xsize/2, int(side * FONTW)) : 0;
        int top_h = min(ysize, int(top * FONTH));
        int bot_h = min(max(0, ysize - top_h), int(bot * FONTH));
        int mid_h = max(0, ysize - top_h - bot_h);
        float xs[4] = { float(curx), float(curx + side_w), float(curx + xsize - side_w), float(curx + xsize) };
        float ys[4] = { float(cury), float(cury + top_h), float(cury + top_h + mid_h), float(cury + top_h + mid_h + bot_h) };
        float us[4] = { 0.0f, u_side, 1.0f - u_side, 1.0f };
        float vs[4] = { 0.0f, v_top, v_bot, 1.0f };
        glBegin(GL_QUADS);
        for(int row = 0; row < 3; row++) for(int col = 0; col < 3; col++)
        {
            if(xs[col+1] <= xs[col] || ys[row+1] <= ys[row]) continue;
            glTexCoord2f(us[col], vs[row]);     glVertex2f(xs[col], ys[row]);
            glTexCoord2f(us[col+1], vs[row]);   glVertex2f(xs[col+1], ys[row]);
            glTexCoord2f(us[col+1], vs[row+1]); glVertex2f(xs[col+1], ys[row+1]);
            glTexCoord2f(us[col], vs[row+1]);   glVertex2f(xs[col], ys[row+1]);
        }
        glEnd();
    }

    // RR -> colorizable icons
    void icon_(Texture *t, bool overlaid, int x, int y, int size, bool hit, int colour = 0xFFFFFF, const char *name = "")
    {
        float scale = float(size)/max(t->xs, t->ys); //scale and preserve aspect ratio
        float xs = t->xs*scale, ys = t->ys*scale;
        x += int((size-xs)/2);
        y += int((size-ys)/2);
        glBindTexture(GL_TEXTURE_2D, t->id);
        if(hit && actionon && !shouldnopressed)
        {
            glColor4f(0, 0, 0, 0.75f);
            rect_(x+SHADOW, y+SHADOW, xs, ys, 0);
        }
        // RR: Apply gui style to colors
        /*const*/ vec color = colorfromhex(colour).lerp(overlaid ? vec(1, 1, 1) : light, 1.f);
        if (t->colorize)
        {
            color.x *= guiiconcolorr/512.0f;
            color.y *= guiiconcolorg/512.0f;
            color.z *= guiiconcolorb/512.0f;
        }
        if (hit)
        {
            color.x = min(color.x + 0.03f, 1.0f);
            color.y = min(color.y + 0.03f, 1.0f);;
            color.z = min(color.z + 0.03f, 1.0f);;
        }
        ///RR

        glColor3fv(color.v);

        // RR: Draw sprites
        if(name[0] == 's' && name[1] == ':')
        {
            game::drawSprite(atoi(name+2), x, y, xs, ys);
        }
        else
        {
        ///RR
            rect_(x, y, xs, ys, 0);
        }

        if(overlaid)
        {
            if(!overlaytex) overlaytex = textureload("data/gui/guioverlay.png", 3);
            glBindTexture(GL_TEXTURE_2D, overlaytex->id);
            glColor3fv(light.v);
            rect_(x, y, xs, ys, 0);
        }
    }

    void previewslot(VSlot &vslot, bool overlaid, int x, int y, int size, bool hit)
    {
        Slot &slot = *vslot.slot;
        if(slot.sts.empty()) return;
        VSlot *layer = NULL;
        Texture *t = NULL, *glowtex = NULL, *layertex = NULL;
        if(slot.loaded)
        {
            t = slot.sts[0].t;
            if(t == notexture) return;
            Slot &slot = *vslot.slot;
            if(slot.texmask&(1<<TEX_GLOW)) { loopvj(slot.sts) if(slot.sts[j].type==TEX_GLOW) { glowtex = slot.sts[j].t; break; } }
            if(vslot.layer)
            {
                layer = &lookupvslot(vslot.layer);
                if(!layer->slot->sts.empty()) layertex = layer->slot->sts[0].t;
            }
        }
        else if(slot.thumbnail && slot.thumbnail != notexture) t = slot.thumbnail;
        else return;
        float xt = min(1.0f, t->xs/(float)t->ys), yt = min(1.0f, t->ys/(float)t->xs), xs = size, ys = size;
        if(hit && actionon)
        {
            glDisable(GL_TEXTURE_2D);
            notextureshader->set();
            glColor4f(0, 0, 0, 0.75f);
            rect_(x+SHADOW, y+SHADOW, xs, ys);
            glEnable(GL_TEXTURE_2D);
            defaultshader->set();
        }
        SETSHADER(rgbonly);
        const vec &color = hit ? vec(1, 0.5f, 0.5f) : (overlaid ? vec(1, 1, 1) : light);
        float tc[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        int xoff = vslot.xoffset, yoff = vslot.yoffset;
        if(vslot.rotation)
        {
            if((vslot.rotation&5) == 1) { swap(xoff, yoff); loopk(4) swap(tc[k][0], tc[k][1]); }
            if(vslot.rotation >= 2 && vslot.rotation <= 4) { xoff *= -1; loopk(4) tc[k][0] *= -1; }
            if(vslot.rotation <= 2 || vslot.rotation == 5) { yoff *= -1; loopk(4) tc[k][1] *= -1; }
        }
        loopk(4) { tc[k][0] = tc[k][0]/xt - float(xoff)/t->xs; tc[k][1] = tc[k][1]/yt - float(yoff)/t->ys; }
        if(slot.loaded) glColor3f(color.x*vslot.colorscale.x, color.y*vslot.colorscale.y, color.z*vslot.colorscale.z);
        else glColor3fv(color.v);
        glBindTexture(GL_TEXTURE_2D, t->id);
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2fv(tc[0]); glVertex2f(x,    y);
        glTexCoord2fv(tc[1]); glVertex2f(x+xs, y);
        glTexCoord2fv(tc[3]); glVertex2f(x,    y+ys);
        glTexCoord2fv(tc[2]); glVertex2f(x+xs, y+ys);
        glEnd();
        if(glowtex)
        {
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            glBindTexture(GL_TEXTURE_2D, glowtex->id);
            if(hit || overlaid) glColor3f(color.x*vslot.glowcolor.x, color.y*vslot.glowcolor.y, color.z*vslot.glowcolor.z);
            else glColor3fv(vslot.glowcolor.v);
            glBegin(GL_TRIANGLE_STRIP);
            glTexCoord2fv(tc[0]); glVertex2f(x,    y);
            glTexCoord2fv(tc[1]); glVertex2f(x+xs, y);
            glTexCoord2fv(tc[3]); glVertex2f(x,    y+ys);
            glTexCoord2fv(tc[2]); glVertex2f(x+xs, y+ys);
            glEnd();
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        if(layertex)
        {
            glBindTexture(GL_TEXTURE_2D, layertex->id);
            glColor3f(color.x*layer->colorscale.x, color.y*layer->colorscale.y, color.z*layer->colorscale.z);
            glBegin(GL_TRIANGLE_STRIP);
            glTexCoord2fv(tc[0]); glVertex2f(x+xs/2, y+ys/2);
            glTexCoord2fv(tc[1]); glVertex2f(x+xs,   y+ys/2);
            glTexCoord2fv(tc[3]); glVertex2f(x+xs/2, y+ys);
            glTexCoord2fv(tc[2]); glVertex2f(x+xs,   y+ys);
            glEnd();
        }

        defaultshader->set();
        if(overlaid)
        {
            if(!overlaytex) overlaytex = textureload("data/gui/guioverlay.png", 3);
            glBindTexture(GL_TEXTURE_2D, overlaytex->id);
            glColor3fv(light.v);
            rect_(x, y, xs, ys, 0);
        }
    }

    void line_(int size, float percent = 1.0f)
    {		
        if(visible())
        {
            if(!slidertex) slidertex = textureload("data/gui/guislider.png", 3);
            glBindTexture(GL_TEXTURE_2D, slidertex->id);
            if(percent < 0.99f) 
            {
                glColor4f(light.x, light.y, light.z, 0.375f);
                if(ishorizontal()) 
                    rect_(curx + FONTH/2 - size/2, cury, size, ysize, 0);
                else
                    rect_(curx, cury + FONTH/2 - size/2, xsize, size, 1);
            }
            glColor3fv(light.v);
            if(ishorizontal()) 
                rect_(curx + FONTH/2 - size/2, cury + ysize*(1-percent), size, ysize*percent, 0);
            else 
                rect_(curx, cury + FONTH/2 - size/2, xsize*percent, size, 1);
        }
        layout(ishorizontal() ? FONTH : 0, ishorizontal() ? 0 : FONTH);
    }

    void textbox(const char *text, int width, int height, int color)
    {
        width *= FONTW;
        height *= FONTH;
        int w, h;
        text_bounds(text, w, h, width);
        if(h > height) height = h;
        if(visible()) draw_text(text, curx, cury, color>>16, (color>>8)&0xFF, color&0xFF, 0xFF, -1, width);
        layout(width, height);
    }

    // RR -> Minimum width
    int button_(const char *rawText, int color, const char *icon, bool clickable, bool center, float minwidth, bool framed = false, int fillcolor = 0, const char *subtext = NULL, int subcolor = 0, bool panel = false, bool centerlabel = true)
    {
        // RR: Try to find a translation
        const char *text = rawText[0] == 't' && rawText[1] == ':' ? getTranslation((rawText+2)) : rawText;
        if(text == noTranslation)
        {
            text = rawText;
        }
        ///RR

        const int padding = 10;
        int w = 0;
        if(icon) w += ICON_SIZE;
        if(icon && text) w += padding;
        if(text) w += text_width(text);
        // RR: Calculate minimum width
        if(minwidth)
        {
            w = max(w, int(minwidth * text_width(" ")));
        }
        ///RR

        // Framed button (v0.1.148-test, Ed Nov 25): action controls render
        // as visibly framed buttons, not bare text. The engine has no
        // framed button style (guibutton's 4th arg is minwidth, not a
        // style), so button_ draws the frame itself: dark fill + steel
        // border, the same flat-plate idiom as the RPG chat plates in
        // fps.cpp (rpg_fillrect). Padding is 1 FONTW each side; the layout
        // width includes it so frames never overlap neighbours.
        const int fpad = framed ? FONTW : 0;
        // Dec 11 WoW polish: two-line row button. Height 1.8 FONTH
        // (matches ui_frame solver), one framed box, subtext muted
        // on the second line indented under the name.
        const int bh = subtext ? int(FONTH * 1.8f) : FONTH;
        if(subtext) w = max(w, text_width(subtext) + FONTW/2);
        if(visible())
        {
            bool hit = ishit(w + 2*fpad, bh, panel ? curx : curx - fpad, cury);
            if(hit && clickable && !fillcolor) color = 0xFF0000;
            int x = panel ? curx + fpad : curx;
            // Panel buttons center their label in the frame (Dec 12,
            // Ed: menu buttons were not centered). w is the text box
            // width (minwidth may exceed the label), so offset by
            // half the slack; icon buttons keep left alignment.
            if(panel && centerlabel && text && !icon) x += max(0, (w - text_width(text))/2);
            if(isvertical() && center) x += (xsize-w)/2;

            if(framed)
            {
                // Frame: fill + 2-unit steel border, 1-unit inset top/bottom
                // (Dec 1 .157 playtest: the 1-unit border rasterized
                // unreliably at ~0.5 screen px and read as a white edge;
                // 2 units draws solid, inset inside the existing box,
                // so no layout changes.)
                // so stacked rows keep a hairline gap. Hover brightens the fill.
                // Untextured quads MUST run under notextureshader: with the
                // default shader active the quads sample the stale bound
                // texture (font atlas, mostly transparent) and render
                // invisible — the first version of this frame drew nothing.
                // Same wrap as background() elsewhere in this file.
                int fx = panel ? curx : x - fpad, fy = cury + 1, fw = w + 2*fpad, fh = bh - 2;
                glDisable(GL_TEXTURE_2D);
                notextureshader->set();
                if(fillcolor)
                {
                    // Custom fill (Nov 27, crafting buttons): the
                    // caller passes an RGB fill (0 = the default dark
                    // fill below). Hover brightens it; the steel border
                    // is unchanged, and the text keeps its normal color
                    // on hover (red text on orange would be unreadable)
                    // — the brighter fill is the hover cue.
                    float fr = ((fillcolor>>16)&0xFF)/255.0f, fg = ((fillcolor>>8)&0xFF)/255.0f, fb = (fillcolor&0xFF)/255.0f;
                    if(hit && clickable) { fr = min(fr*1.3f, 1.0f); fg = min(fg*1.3f, 1.0f); fb = min(fb*1.3f, 1.0f); glColor4f(fr, fg, fb, 0.95f); }
                    else glColor4f(fr, fg, fb, 0.92f);
                }
                else if(hit && clickable) glColor4f(0.14f, 0.14f, 0.19f, 0.95f);
                else glColor4f(0.10f, 0.10f, 0.14f, 0.92f);
                rect_(fx, fy, fw, fh);
                glColor4f(0.20f, 0.22f, 0.27f, 0.95f); // Dec 11 playtest: steel border read as white lines on shop menus; darkened to panel steel
                rect_(fx, fy, fw, 2);
                rect_(fx, fy + fh - 2, fw, 2);
                rect_(fx, fy, 2, fh);
                rect_(fx + fw - 2, fy, 2, fh);
                glEnable(GL_TEXTURE_2D);
                defaultshader->set();
            }

            if(icon)
            {
                if(icon[0] != ' ')
                {
                    Texture *tex = notexture;
                    // RR -> sprites
                    if(icon[0] != 's' || icon[1] != ':')
                    {
                        const char *ext = strrchr(icon, '.');
                        // RR: Try to find icons in the data/icons directory first, fall back to full path
                        defformatstring(tname)("data/icons/%s%s", icon, ext ? "" : ".png");
                        tex = textureload(tname, 3, true, false);
                        if(tex == notexture)
                        {
                            defformatstring(tname2)("%s%s", icon, ext ? "" : ".png");
                            Texture *tex2 = textureload(tname2, 3);
                            if(tex2 != notexture) tex = tex2;
                        }
                        ///RR
                    }
                    icon_(tex, false, x, cury, ICON_SIZE, clickable && hit, 0xFFFFFF, icon);
                }
                x += ICON_SIZE;
            }
            if(icon && text) x += padding;
            if(text) text_(text, x, cury, color, center || (hit && clickable && actionon), hit && clickable);
            if(subtext) text_(subtext, x + FONTW/2, cury + int(FONTH * 0.85f), subcolor ? subcolor : color, false, false);
        }
        return layout(w + 2*fpad, bh);
    }

    static Texture *skintex, *overlaytex, *slidertex;
    static const int skinx[], skiny[];
    static const struct patch { ushort left, right, top, bottom; uchar flags; } patches[];

    static void drawskin(int x, int y, int gapw, int gaph, int start, int n, int passes = 1, const vec &light = vec(1, 1, 1), float alpha = 0.80f)//int vleft, int vright, int vtop, int vbottom, int start, int n)
    {
        if(!skintex) skintex = textureload("data/gui/guiskin.png", 3);
        glBindTexture(GL_TEXTURE_2D, skintex->id);
        int gapx1 = INT_MAX, gapy1 = INT_MAX, gapx2 = INT_MAX, gapy2 = INT_MAX;
        float wscale = 1.0f/(SKIN_W*SKIN_SCALE), hscale = 1.0f/(SKIN_H*SKIN_SCALE);

        loopj(passes)
        {
            bool quads = false;
            if(passes>1) glDepthFunc(j ? GL_LEQUAL : GL_GREATER);
            glColor4f(j ? light.x : guimenucolorr/255.0f, j ? light.y : guimenucolorg/255.0f, j ? light.z : guimenucolorb/255.0f, passes<=1 || j ? alpha : alpha/2); //ghost when its behind something in depth // RR -> apply menu color
            loopi(n)
            {
                const patch &p = patches[start+i];
                int left = skinx[p.left]*SKIN_SCALE, right = skinx[p.right]*SKIN_SCALE,
                    top = skiny[p.top]*SKIN_SCALE, bottom = skiny[p.bottom]*SKIN_SCALE;
                float tleft = left*wscale, tright = right*wscale,
                      ttop = top*hscale, tbottom = bottom*hscale;
                if(p.flags&0x1)
                {
                    gapx1 = left;
                    gapx2 = right;
                }
                else if(left >= gapx2)
                {
                    left += gapw - (gapx2-gapx1);
                    right += gapw - (gapx2-gapx1);
                }
                if(p.flags&0x10)
                {
                    gapy1 = top;
                    gapy2 = bottom;
                }
                else if(top >= gapy2)
                {
                    top += gaph - (gapy2-gapy1);
                    bottom += gaph - (gapy2-gapy1);
                }

                //multiple tiled quads if necessary rather than a single stretched one
                int ystep = bottom-top;
                int yo = y+top;
                while(ystep > 0)
                {
                    if(p.flags&0x10 && yo+ystep-(y+top) > gaph)
                    {
                        ystep = gaph+y+top-yo;
                        tbottom = ttop+ystep*hscale;
                    }
                    int xstep = right-left;
                    int xo = x+left;
                    float tright2 = tright;
                    while(xstep > 0)
                    {
                        if(p.flags&0x01 && xo+xstep-(x+left) > gapw)
                        {
                            xstep = gapw+x+left-xo;
                            tright = tleft+xstep*wscale;
                        }
                        if(!quads) { quads = true; glBegin(GL_QUADS); }
                        glTexCoord2f(tleft,  ttop);    glVertex2f(xo,       yo);
                        glTexCoord2f(tright, ttop);    glVertex2f(xo+xstep, yo);
                        glTexCoord2f(tright, tbottom); glVertex2f(xo+xstep, yo+ystep);
                        glTexCoord2f(tleft,  tbottom); glVertex2f(xo,       yo+ystep);
                        xtraverts += 4;
                        if(!(p.flags&0x01)) break;
                        xo += xstep;
                    }
                    tright = tright2;
                    if(!(p.flags&0x10)) break;
                    yo += ystep;
                }
            }
            if(quads) glEnd();
            else break; //if it didn't happen on the first pass, it won't happen on the second..
        }
        if(passes>1) glDepthFunc(GL_ALWAYS);
    }

    vec origin, scale, *savedorigin;
    float dist;
    g3d_callback *cb;
    bool gui2d;

    static float basescale, maxscale;
    static bool passthrough;
    static float alpha;
    static vec light;
    // v0.1.8: opt-out for the pressed-state dark overlay in icon_() (set by
    // the guinopressed cfg command). The inventory grid wraps its cells in it
    // so clicking a cell doesn't flash/shift the dark pressed ghost.
    static bool shouldnopressed;

    // Phase 3: the Lua frame layer's HUD/modal guis are skinless. Their
    // backgrounds are drawn by the frame layer (the panel texture), and
    // the HUD gui is full-screen — an engine skin would frame the whole
    // screen and its margins would break the exact full-screen fit.
    // guimenuskindisabled() covers the CubeScript noskin menus; this is
    // the frame layer's equivalent, by callback.
    // Playtest cleanup (Dec 5): the PANEL gui belongs here too. Its
    // background is also drawn by the frame layer (window_dark.png via
    // backgroundtex in PanelCallback), but it was left out of this list,
    // so in-game -- where no CubeScript noskin menu is open to cover it
    // via guimenuskindisabled() -- adjustscale() treated the panel as
    // skinned and its asymmetric skin margins shifted the drawn panel
    // 5 px left and 8 px down of screen centre at 720p (origin
    // 0.49626,0.881978 instead of 0.5), failing the UI standards gate's
    // panel-centred rule. The main-menu Settings run was unaffected
    // (the main menu is noskin, origin 0.5 exactly). With the panel in
    // this list the origin is 0.5 and the panel centres exactly; the
    // visible border is the panel texture's own, not the engine skin
    // (the main-menu screenshots prove it -- same corners, no engine
    // skin drawn there).
    bool noskinframe() { return cb == ui_frame::hud_callback() || cb == ui_frame::modal_callback() || cb == ui_frame::panel_callback(); }

    void adjustscale()
    {
        // Skinless menus (guinoskin, e.g. all RPG windows) draw no engine
        // skin, so the skin margins must be zero here too. Previously
        // adjustscale() always added the skinx/skiny margins even for
        // noskin menus, so w/h (and the origin derived from them) were
        // computed for a larger box than the one actually drawn, shifting
        // the window left/up. (Nov 13, Gemini-verified UI fix.)
        bool noskin = guimenuskindisabled() || noskinframe();
        int skinw = noskin ? 0 : (skinx[2]-skinx[1])*SKIN_SCALE + (skinx[10]-skinx[9])*SKIN_SCALE;
        int skinh = noskin ? 0 : (skiny[9]-skiny[7])*SKIN_SCALE;
        int skinhead = noskin ? 0 : (skiny[6]-skiny[3])*SKIN_SCALE;
        int skintab = noskin ? 0 : ((skiny[5]-skiny[1])-(skiny[3]-skiny[2]))*SKIN_SCALE;
        int w = xsize + skinw, h = ysize + skinh;
        if(tcurrent) h += skintab + FONTH-2*INSERT;
        else h += skinhead;

        float aspect = forceaspect ? 1.0f/forceaspect : float(scr_h)/float(scr_w), fit = 1.0f;
        if(w*aspect*basescale>1.0f) fit = 1.0f/(w*aspect*basescale);
        if(h*basescale*fit>maxscale) fit *= maxscale/(h*basescale*fit);
        origin = vec(0.5f-((w-xsize)/2 - (noskin ? 0 : (skinx[2]-skinx[1])*SKIN_SCALE))*aspect*scale.x*fit, 0.5f + (0.5f*h-(noskin ? 0 : (skiny[9]-skiny[7])*SKIN_SCALE))*scale.y*fit, 0);
        // v0.1.25: per-menu vertical lift for 2D menus (guilift init command).
        // Normalized y grows downward (glOrtho 0,1,1,0), so subtracting moves
        // the menu UP. Only the dialogue uses it today (0.15 = 15% of screen).
        if(gui2d) origin.y -= guimenuyoff();
        // v0.1.103: per-menu horizontal shift for 2D menus (guishiftx init
        // command). Normalized x grows rightward, so adding moves the menu
        // RIGHT. The spells floating panel uses it to dock right of the
        // character sheet.
        // Phase 2 dock (Nov 13): if the menu docks (guidockright), its
        // center is computed from the real widths instead of a magic
        // fraction: the target is a centered window of dockw FONTW, so
        // this window's left content edge sits at the target's right
        // content edge plus a dockgap FONTW gap. The skin extends a few
        // pixels into the gap on both sides, which the gap absorbs.
        // Dock replaces guishiftx when set; otherwise the shift applies.
        if(gui2d)
        {
            float dockw = guimenudockw();
            if(dockw > 0)
                origin.x = 0.5f + ((dockw*FONTW)/2 + guimenudockgap()*FONTW + xsize/2) * aspect * scale.x * fit;
            else
                origin.x += guimenuxoff();
        }
        scale = vec(aspect*scale.x*fit, scale.y*fit, 1);
    }

    // RR: Gui background watermark
    void drawwatermark(int x, int y, int w, int h)
    {
        static Texture *wmtex = NULL;
        if(!wmtex) wmtex = textureload("data/gui/watermark.png", 3);
        glBindTexture(GL_TEXTURE_2D, wmtex->id);
        glColor4f(1.f, 1.f, 1.f, watermarkalpha);
        //glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0, 0); glVertex2f(x + w/2, y + h/2);
        glTexCoord2f(1, 0); glVertex2f(x + w/2 + wmtex->w, y + h/2);
        glTexCoord2f(0, 1); glVertex2f(x + w/2, y + h/2 + wmtex->h);
        glTexCoord2f(1, 1); glVertex2f(x + w/2 + wmtex->w, y + h/2 + wmtex->h);
        glEnd();
    }
    ///RR

    void start(int starttime, float initscale, int *tab, bool allowinput)
    {
        if(gui2d)
        {
            // Menu windows scale with the HUD Scale factor (the same factor
            // the HUD pass uses). start() runs in both passes every frame,
            // so a slider drag or resolution change rescales open windows
            // live, with no reopen needed. 2D only; 3D-attached world GUIs
            // keep their own scale. Everything downstream (adjustscale fit
            // and centering, draw matrix, hit test) derives from basescale,
            // so clicks stay consistent with visuals with no hit-test
            // logic changes.
            initscale *= 0.025f * game::hudscalefactor(scr_h);
            if(allowinput) hascursor = true;
        }
        basescale = initscale;
        if(layoutpass) scale.x = scale.y = scale.z = guifadein ? basescale*min((totalmillis-starttime)/300.0f, 1.0f) : basescale;
        alpha = allowinput ? 0.80f : 0.60f;
        passthrough = scale.x<basescale || !allowinput;
        curdepth = -1;
        curlist = -1;
        tpos = 0;
        tx = 0;
        ty = 0;
        tcurrent = tab;
        tcolor = 0xFFFFFF;
        pushlist();
        if(layoutpass) 
        {
            firstlist = nextlist = curlist;
            memset(columns, 0, sizeof(columns));
        }
        else
        {
            if(tcurrent && !*tcurrent) tcurrent = NULL;
            cury = -ysize; 
            curx = -xsize/2;
            
            glPushMatrix();
            if(gui2d)
            {
                glTranslatef(origin.x, origin.y, origin.z);
                glScalef(scale.x, scale.y, scale.z);
                light = vec(1, 1, 1);
            }
            else
            {
                float yaw = atan2f(origin.y-camera1->o.y, origin.x-camera1->o.x);
                glTranslatef(origin.x, origin.y, origin.z);
                glRotatef(yaw/RAD-90, 0, 0, 1);
                glRotatef(-90, 1, 0, 0);
                glScalef(-scale.x, scale.y, scale.z);

                vec dir;
                lightreaching(origin, light, dir, false, 0, 0.5f);
                float intensity = vec(yaw, 0.0f).dot(dir);
                light.mul(1.0f + max(intensity, 0.0f));
            }

            if(!guimenuskindisabled() && !noskinframe())
            {
                drawskin(curx-skinx[2]*SKIN_SCALE, cury-skiny[6]*SKIN_SCALE, xsize, ysize, 0, 9, gui2d ? 1 : 2, light, alpha);
                if(!tcurrent) drawskin(curx-skinx[5]*SKIN_SCALE, cury-skiny[6]*SKIN_SCALE, xsize, 0, 9, 1, gui2d ? 1 : 2, light, alpha);
                drawwatermark(curx-skinx[2]*SKIN_SCALE, cury-skiny[6]*SKIN_SCALE, xsize, ysize); // RR -> Draw watermark
            }
        }
    }

    void adjusthorizontalcolumn(int col, int i)
    {
        int h = columns[col], dh = 0;
        for(int d = 1; i >= 0; d ^= 1)
        {
            list &p = lists[i];
            if(d&1) { dh = h - p.h; if(dh <= 0) break; p.h = h; }
            else { p.h += dh; h = p.h; }
            i = p.parent;
        }
        ysize += max(dh, 0);
    }

    void adjustverticalcolumn(int col, int i)
    {
        int w = columns[col], dw = 0;
        for(int d = 0; i >= 0; d ^= 1)
        {
            list &p = lists[i];
            if(d&1) { p.w += dw; w = p.w; }
            else { dw = w - p.w; if(dw <= 0) break; p.w = w; }
            i = p.parent;
        }
        xsize = max(xsize, w);
    }
        
    void adjustcolumns()
    {
        if(lists.inrange(curlist))
        {
            list &l = lists[curlist];
            if(l.column >= 0) columns[l.column] = max(columns[l.column], ishorizontal() ? ysize : xsize);
        }
        int parent = -1, depth = 0;
        for(int i = firstlist; i < lists.length(); i++)
        {
            list &l = lists[i];
            if(l.parent > parent) { parent = l.parent; depth++; }
            else if(l.parent < parent) { parent = l.parent; depth--; }
            if(l.column >= 0)
            {
                if(depth&1) adjusthorizontalcolumn(l.column, i); 
                else adjustverticalcolumn(l.column, i);
            }
        }
    }

    void end()
    {
        if(layoutpass)
        {	
            adjustcolumns();
            xsize = max(tx, xsize);
            ysize = max(ty, ysize);
            ysize = max(ysize, (skiny[7]-skiny[6])*SKIN_SCALE);
            if(tcurrent) *tcurrent = max(1, min(*tcurrent, tpos));
            if(gui2d) adjustscale();
            if(!windowhit && !passthrough)
            {
                float dist = 0;
                if(gui2d)
                {
                    hitx = (cursorx - origin.x)/scale.x;
                    hity = (cursory - origin.y)/scale.y;
                }
                else
                {
                    plane p;
                    p.toplane(vec(origin).sub(camera1->o).set(2, 0).normalize(), origin);
                    if(p.rayintersect(camera1->o, camdir, dist) && dist>=0)
                    {
                        vec hitpos(camdir);
                        hitpos.mul(dist).add(camera1->o).sub(origin);
                        hitx = vec(-p.y, p.x, 0).dot(hitpos)/scale.x;
                        hity = -hitpos.z/scale.y;
                    }
                }
                if((mousebuttons & G3D_PRESSED) && (fabs(hitx-firstx) > 2 || fabs(hity - firsty) > 2)) mousebuttons |= G3D_DRAGGED;
                if(dist>=0 && hitx>=-xsize/2 && hitx<=xsize/2 && hity<=0)
                {
                    if(hity>=-ysize || (tcurrent && hity>=-ysize-(FONTH-2*INSERT)-((skiny[6]-skiny[1])-(skiny[3]-skiny[2]))*SKIN_SCALE && hitx<=tx-xsize/2))
                        windowhit = this;
                }
            }
        }
        else
        {
            if(tcurrent && tx<xsize && !guimenuskindisabled())
                drawskin(curx+tx-skinx[5]*SKIN_SCALE, -ysize-skiny[6]*SKIN_SCALE, xsize-tx, FONTH, 9, 1, gui2d ? 1 : 2, light, alpha);
            glPopMatrix();
        }
        poplist();
    }

    void draw()
    {
        cb->gui(*this, layoutpass);
    }
};

Texture *gui::skintex = NULL, *gui::overlaytex = NULL, *gui::slidertex = NULL;

//chop skin into a grid
const int gui::skiny[] = {0, 7, 21, 34, 43, 48, 56, 104, 111, 117, 128},
          gui::skinx[] = {0, 11, 23, 37, 105, 119, 137, 151, 215, 229, 246, 256};
//Note: skinx[3]-skinx[2] = skinx[7]-skinx[6]
//      skinx[5]-skinx[4] = skinx[9]-skinx[8]
const gui::patch gui::patches[] =
{ //arguably this data can be compressed - it depends on what else needs to be skinned in the future
    {1,2,3,6,  0},    // body
    {2,9,5,6,  0x01},
    {9,10,3,6, 0},

    {1,2,6,7,  0x10},
    {2,9,6,7,  0x11},
    {9,10,6,7, 0x10},

    {1,2,7,9,  0},
    {2,9,7,9,  0x01},
    {9,10,7,9, 0},

    {5,6,3,5, 0x01}, // top

    {2,3,1,2, 0},    // selected tab
    {3,4,1,2, 0x01},
    {4,5,1,2, 0},
    {2,3,2,3, 0x10},
    {3,4,2,3, 0x11},
    {4,5,2,3, 0x10},
    {2,3,3,5, 0},
    {3,4,3,5, 0x01},
    {4,5,3,5, 0},

    {6,7,1,2, 0},    // deselected tab
    {7,8,1,2, 0x01},
    {8,9,1,2, 0},
    {6,7,2,3, 0x10},
    {7,8,2,3, 0x11},
    {8,9,2,3, 0x10},
    {6,7,3,5, 0},
    {7,8,3,5, 0x01},
    {8,9,3,5, 0},
};

vector<gui::list> gui::lists;
float gui::basescale, gui::maxscale = 1, gui::hitx, gui::hity, gui::alpha;
bool gui::passthrough, gui::shouldmergehits = false, gui::shouldautotab = true, gui::shouldnopressed = false;
vec gui::light;
int gui::curdepth, gui::curlist, gui::xsize, gui::ysize, gui::curx, gui::cury;
int gui::ty, gui::tx, gui::tpos, *gui::tcurrent, gui::tcolor;
static vector<gui> guis2d, guis3d;

VARP(guipushdist, 1, 4, 64);

bool guitextediting() { return fieldmode != FIELDSHOW && currentfocus() != NULL; }

bool menukey(int code, bool isdown, int cooked)
{
    editor *e = currentfocus();
    if(fieldmode == FIELDKEY)
    {
        switch(code)
        {
            case SDLK_ESCAPE:
                if(isdown) fieldmode = FIELDCOMMIT;
                return true;
        }
        const char *keyname = getkeyname(code);
        if(keyname && isdown)
        {
            if(e->lines.length()!=1 || !e->lines[0].empty()) e->insert(" ");
            e->insert(keyname);
        }
        return true;
    }

    if(code==-6) // SDL_TEXTINPUT character, not a mouse button: feed the field being edited, otherwise let the console have it
    {
        if(e && fieldmode!=FIELDSHOW) { if(isdown) e->key(code, cooked); return true; }
        return false;
    }

    if(code==-1 && g3d_windowhit(isdown, true)) return true;
    else if(code==-3 && g3d_windowhit(isdown, false)) return true;

    if(fieldmode == FIELDSHOW || !e)
    {
        if(windowhit)
        {
            // Mouse wheel over a scrollable list scrolls it instead of
            // cycling the window stack (Nov 13, spells panel). Only when
            // the cursor is over a viewport whose content overflows; the
            // viewport rects are in GUI coords, same as hitx/hity from
            // the last render pass. Wheel up shows earlier content,
            // wheel down shows later content, two text lines per notch.
            if(isdown && (code==-4 || code==-5))
            {
                loopv(scrollstates)
                {
                    scrollstate &st = scrollstates[i];
                    if(st.contenth > st.viewh && gui::hitx>=st.viewx && gui::hitx<st.viewx+st.vieww && gui::hity>=st.viewy && gui::hity<st.viewy+st.viewh)
                    {
                        int maxscroll = st.contenth - st.viewh;
                        st.scroll += (code==-4 ? -1 : 1) * FONTH*2;
                        if(st.scroll < 0) st.scroll = 0;
                        if(st.scroll > maxscroll) st.scroll = maxscroll;
                        return true;
                    }
                }
            }
            switch(code)
            {
            case -4: // window "management"
                if(isdown)
                {
                    if(windowhit->gui2d)
                    {
                        vec origin = *guis2d.last().savedorigin;
                        int i = windowhit - &guis2d[0];
                        for(int j = guis2d.length()-1; j > i; j--) *guis2d[j].savedorigin = *guis2d[j-1].savedorigin;
                        *windowhit->savedorigin = origin;
                        if(guis2d.length() > 1)
                        {
                            if(camera1->o.dist(*windowhit->savedorigin) <= camera1->o.dist(*guis2d.last().savedorigin))
                                windowhit->savedorigin->add(camdir);
                        }
                    }
                    else windowhit->savedorigin->add(vec(camdir).mul(guipushdist));
                }
                return true;
            case -5:
                if(isdown)
                {
                    if(windowhit->gui2d)
                    {
                        vec origin = *guis2d[0].savedorigin;
                        loopj(guis2d.length()-1) *guis2d[j].savedorigin = *guis2d[j + 1].savedorigin;
                        *guis2d.last().savedorigin = origin;
                        if(guis2d.length() > 1)
                        {
                            if(camera1->o.dist(*guis2d.last().savedorigin) >= camera1->o.dist(*guis2d[0].savedorigin))
                                guis2d.last().savedorigin->sub(camdir);
                        }
                    }
                    else windowhit->savedorigin->sub(vec(camdir).mul(guipushdist));
                }
                return true;
            }
        }

        // Shattered Shield battlegrounds (v0.1.41): the queue Cancel
        // button is a raw HUD draw, not a GUI window, so GUI
        // hit-testing never sees it. Give the game first refusal on
        // left-clicks nothing else consumed: a click on the button
        // sends the cancel and returns true here, so the MOUSE1 attack
        // bind never fires for a button click. Menus, console, and
        // field editing all run before this point and still win.
        if(isdown && ui_frame::focus_key(code)) return true; // Godot 24
        if(code==-1 && isdown && game::bgscoreboardleaveclick()) return true;
        if(code==-1 && isdown && game::bgqueuecancelclick()) return true;

        return false;
    }
    switch(code)
    {
        case SDLK_ESCAPE: //cancel editing without commit
            if(isdown) fieldmode = FIELDABORT;
            return true;
        case SDLK_RETURN:
        case SDLK_TAB:
            if(cooked && (e->maxy != 1)) break;
        case SDLK_KP_ENTER:
            if(isdown) fieldmode = FIELDCOMMIT; //signal field commit (handled when drawing field)
            return true;
        case SDLK_HOME:
        case SDLK_END:
        case SDLK_PAGEUP:
        case SDLK_PAGEDOWN:
        case SDLK_DELETE:
        case SDLK_BACKSPACE:
        case SDLK_UP:
        case SDLK_DOWN:
        case SDLK_LEFT:
        case SDLK_RIGHT:
        case SDLK_LSHIFT:
        case SDLK_RSHIFT:
        case -4:
        case -5:
            break;
        default:
            // Keyboard capture while a text field is editing (Ed, Dec 11):
            // SDL_KEYDOWN arrives with cooked==0 (characters come via
            // SDL_TEXTINPUT/code -6 above), so returning false here let
            // every letter/digit/function key fall through to execbind
            // and fire shortcut binds while typing a clan/friend name.
            // Capture all keyboard codes; mouse buttons (negative) keep
            // their existing routing. Escape/Enter/Tab handled above.
            if(code >= 0) return true;
            if(!cooked || (code<32)) return false;
            break;
    }
    if(!isdown) return true;
    e->key(code, cooked);
    return true;
}

void g3d_cursorpos(float &x, float &y)
{
    if(guis2d.length()) { x = cursorx; y = cursory; }
    else x = y = 0.5f;
}

// Phase 3 — frame-layer input accessors (declared in ui_frame.h).
// g3d_gui_cursor: the cursor in the winning gui's coords (hitx/hity,
// set in that gui's layout pass) plus the winning gui's callback, so
// the frame layer knows which coordinate space the coords are in
// (panel / modal / HUD). False when no gui won windowhit. The winning
// gui's content size is the solver's rect for that gui's frame, so no
// size is returned here. g3d_gui_buttons: the mousebuttons bitmask
// (G3D_DOWN/G3D_UP/G3D_PRESSED). g3d_scroll_offset: a named
// scrollstate's scroll (gui px), -1 when there is none.
bool g3d_gui_cursor(float &hx, float &hy, void *&cb)
{
    if(!windowhit) return false;
    hx = windowhit->hitx; hy = windowhit->hity;
    cb = (void*)windowhit->cb;
    return true;
}

// g3d_gui_hud_frame: the HUD gui's adjustscale result (origin +
// scale) from guis2d, so the frame layer can convert the raw cursor
// fractions to HUD space. The naive fraction mapping (cursor*screen)
// is only exact when the HUD gui's fit is 1 — but its content is the
// whole screen (h*basescale = 1.0) while maxscale is capped by the
// gameplay HUD (0.833 at 720p), so the fit is 0.833 and the content
// renders scaled-down and centered, not filling the screen. Using the
// fraction mapping put the cursor ~160 gui px off in HUD space, so
// the HUD frame never hit-tested (hover stayed UIScreen, its click
// never fired). False when the HUD gui is not in guis2d.
bool g3d_gui_hud_frame(float &ox, float &oy, float &sx, float &sy)
{
    loopv(guis2d)
    {
        gui &g = guis2d[i];
        if(g.cb == ui_frame::hud_callback())
        {
            ox = g.origin.x; oy = g.origin.y; sx = g.scale.x; sy = g.scale.y;
            return true;
        }
    }
    return false;
}

int g3d_gui_buttons() { return mousebuttons; }

int g3d_gui_dragstate() { return guidragstate; }

int g3d_scroll_offset(const char *name)
{
    if(!name || !name[0]) return -1;
    // getscrollstate() creates the entry (scroll 0) when there is none
    // yet — a list that has never been laid out reads as offset 0.
    scrollstate *st = getscrollstate(name);
    return st ? st->scroll : -1;
}

void g3d_resetcursor()
{
    cursorx = cursory = 0.5f;
}

FVARP(guisens, 1e-3f, 1, 1e3f);

bool g3d_movecursor(int dx, int dy)
{
    if(!guis2d.length() || !hascursor) return false;
    const float CURSORSCALE = 500.0f;
    cursorx = max(0.0f, min(1.0f, cursorx+guisens*dx*(scr_h/(scr_w*CURSORSCALE))));
    cursory = max(0.0f, min(1.0f, cursory+guisens*dy/CURSORSCALE));
    return true;
}

// Phase 4 — freed-OS-cursor HUD: drive the virtual GUI cursor from
// the ABSOLUTE pointer position (fractions of the window), so the HUD
// gui's windowhit/hit-test see the real OS cursor while it is free.
// Called from the SDL motion handler while game::freezecursor() holds
// (BG queue overlay or a HUD frame with no panel open). Clamped like
// g3d_movecursor; unlike it, this works with no gui claiming the
// cursor, because the position is absolute, not a delta.
void g3d_setcursor(float x, float y)
{
    cursorx = max(0.0f, min(1.0f, x));
    cursory = max(0.0f, min(1.0f, y));
}

VARNP(guifollow, useguifollow, 0, 1, 1);
VARNP(gui2d, usegui2d, 0, 1, 1);

void g3d_addgui(g3d_callback *cb, vec &origin, int flags)
{
    bool gui2d = flags&GUI_FORCE_2D || (flags&GUI_2D && usegui2d) || mainmenu;
    if(!gui2d && flags&GUI_FOLLOW && useguifollow) origin.z = player->o.z-(player->eyeheight-1);
    gui &g = (gui2d ? guis2d : guis3d).add();
    g.cb = cb;
    g.origin = origin;
    g.savedorigin = &origin;
    g.dist = flags&GUI_BOTTOM && gui2d ? 1e16f : camera1->o.dist(g.origin);
    g.gui2d = gui2d;
}

void g3d_limitscale(float scale)
{
    gui::maxscale = scale;
}

static inline bool g3d_sort(const gui &a, const gui &b) { return a.dist < b.dist; }

// RPG: true while any 2D menu window is up (menus own the mouse then;
// the free world cursor hides). Read at draw time, after g3d_render().
bool g3d_gui2dopen() { return guis2d.length() > 0; }

bool g3d_windowhit(bool on, bool act)
{
    extern int cleargui(int n);
    if(act)
    {
        if(actionon || windowhit)
        {
            if(on) { firstx = gui::hitx; firsty = gui::hity; }
            mousebuttons |= (actionon=on) ? G3D_DOWN : G3D_UP;
        }
    } else if(!on && windowhit) cleargui(1);
    return (guis2d.length() && hascursor) || (windowhit && !windowhit->gui2d);
}

void g3d_render()   
{
    windowhit = NULL;
    if(actionon) mousebuttons |= G3D_PRESSED;

    // (step 7): fresh drag hover each frame, cleared here (not
    // inside the 2D draw block) so a release in a frame with no 2D gui
    // open (menu closed mid-drag) still finalizes with to = "" instead
    // of a stale hovered cell. The draw pass repopulates it below.
    guidraghover[0] = '\0';

    gui::reset();
    guis2d.shrink(0);
    guis3d.shrink(0);

    // call all places in the engine that may want to render a gui from here, they call g3d_addgui()
    extern void g3d_texturemenu();

    if(!mainmenu) g3d_texturemenu();
    g3d_mainmenu();
    if(!mainmenu) game::g3d_gamemenus();
    // Phase 1 Lua retained-mode UI framework (Ed, Dec 4): registers the
    // open test panel (if any) through the same g3d_addgui path as menus.
    // No-op when no panel is open; existing menus are untouched.
    ui_frame::addgui();

    guis2d.sort(g3d_sort);
    guis3d.sort(g3d_sort);

    readyeditors();
    bool wasfocused = (fieldmode!=FIELDSHOW);
    fieldsactive = false;

    hascursor = false;

    layoutpass = true;
    loopv(guis2d) guis2d[i].draw();
    loopv(guis3d) guis3d[i].draw();
    layoutpass = false;

    if(guis2d.length() || guis3d.length())
    {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }

    if(guis3d.length())
    {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        glDepthMask(GL_FALSE);

        loopvrev(guis3d) guis3d[i].draw();

        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);
        glDisable(GL_DEPTH_TEST);
    }

    if(guis2d.length())
    {
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glOrtho(0, 1, 1, 0, -1, 1);

        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();

        // (step 7): the live transition. Runs here, before the
        // widgets draw, so it fires even when the cursor is over no
        // widget, and so a drag that goes live this frame already masks
        // G3D_UP in the widgets drawn below. Distance is in real screen
        // px (cursor fractions x screen size), the same 12 px as the
        // hotbar. (guidraghover is cleared at the top of g3d_render().)
        if(guidragarmed && !guidraglive && (mousebuttons & G3D_PRESSED) &&
           (fabs(cursorx-guidragpressx)*scr_w > GUIDRAG_PX || fabs(cursory-guidragpressy)*scr_h > GUIDRAG_PX))
        {
            guidraglive = true; guidragstate = 2;
            conoutf("guidrag: live '%s' (moved past %g px)", guidragpressaction, GUIDRAG_PX);
        }

        loopvrev(guis2d) guis2d[i].draw();

        // (step 7): engine-drawn drag ghost. The menu script
        // cannot draw outside its own layout, so the engine draws the
        // dragged cell's texture as a translucent quad centred on the
        // cursor, in normalized screen space (the ortho above is
        // 0..1). Size comes from the press-time cell box x the
        // press-time gui scale, so the ghost matches the cell exactly.
        // defaultshader first: the last widget drawn may have left
        // notextureshader active, which would draw the quad untextured.
        if(guidraglive && guidragpresstex)
        {
            float halfw = guidragpresssize*guidragpressscalex*0.5f;
            float halfh = guidragpresssize*guidragpressscaley*0.5f;
            defaultshader->set();
            glBindTexture(GL_TEXTURE_2D, guidragpresstex->id);
            glColor4f(1, 1, 1, 0.75f);
            glBegin(GL_TRIANGLE_STRIP);
            glTexCoord2f(0, 0); glVertex2f(cursorx-halfw, cursory-halfh);
            glTexCoord2f(1, 0); glVertex2f(cursorx+halfw, cursory-halfh);
            glTexCoord2f(0, 1); glVertex2f(cursorx-halfw, cursory+halfh);
            glTexCoord2f(1, 1); glVertex2f(cursorx+halfw, cursory+halfh);
            glEnd();
        }

        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(GL_MODELVIEW);
        glPopMatrix();
    }

    if(guis2d.length() || guis3d.length())
    {
        glDisable(GL_BLEND);
    }

    flusheditors();
    if(!fieldsactive) fieldmode = FIELDSHOW; //didn't draw any fields, so loose focus - mainly for menu closed
    if((fieldmode!=FIELDSHOW) != wasfocused)
    {
        // SDL2: Unicode always enabled via SDL_TEXTINPUT; no API needed
        keyrepeat(fieldmode!=FIELDSHOW || editmode);
    }

    // (step 7): drop finalization. Runs after the draw pass,
    // so the release frame's hover (guidraghover, set by the widgets
    // drawn above) is final, and so a live drag's G3D_UP masking has
    // already kept the release from firing a click. The button is up
    // exactly when actionon cleared (g3d_windowhit on release); while
    // it is held, actionon stays true and nothing finalizes.
    //   - Live drag: record from = pressed action, to = hovered
    //     dragimage action ("" = released outside the grid: the drag
    //     cancels, nothing changes). State 3 until the script reads it
    //     and calls guidragclear. The engine itself moves nothing: the
    //     menu's drop handler sends the move (rpginvmove, deferred
    //     through guidefer so it runs inside a hardware event — the
    //     draw pass runs at hardware depth 0, see menus.cpp).
    //   - Armed but never live (Shift+click, no move): a plain click.
    //     The widget's own G3D_UP action already fired; nothing to
    //     record, back to idle.
    if(guidragarmed && !actionon)
    {
        if(guidraglive)
        {
            copystring(guidragdropfrom, guidragpressaction, sizeof(guidragdropfrom));
            copystring(guidragdropto, guidraghover, sizeof(guidragdropto));
            guidragstate = 3;
            if(guidragdropto[0]) conoutf("guidrag: drop '%s' -> '%s'", guidragdropfrom, guidragdropto);
            else conoutf("guidrag: drop '%s' -> (outside grid, cancelled)", guidragdropfrom);
        }
        else guidragstate = 0;
        guidragarmed = guidraglive = false;
        guidragpresstex = NULL;
    }

    // Scrollbar drag edge detection (Nov 13): record this frame's button
    // state so a drag only starts on a fresh press over the track.
    scrollwasdown = (mousebuttons & G3D_PRESSED) != 0;
    mousebuttons = 0;
}

void consolebox(int x1, int y1, int x2, int y2)
{
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glPushMatrix();
    glTranslatef(x1, y1, 0);
    float bw = x2 - x1, bh = y2 - y1, aspect = bw/bh, sh = bh, sw = sh*aspect;
    bw *= float(4*FONTH)/(SKIN_H*SKIN_SCALE);
    bh *= float(4*FONTH)/(SKIN_H*SKIN_SCALE);
    sw /= bw + (gui::skinx[2]-gui::skinx[1] + gui::skinx[10]-gui::skinx[9])*SKIN_SCALE;
    sh /= bh + (gui::skiny[9]-gui::skiny[7] + gui::skiny[6]-gui::skiny[4])*SKIN_SCALE;
    glScalef(sw, sh, 1);
    gui::drawskin(-gui::skinx[1]*SKIN_SCALE, -gui::skiny[4]*SKIN_SCALE, int(bw), int(bh), 0, 9, 1, vec(1, 1, 1), 0.60f);
    gui::drawskin((-gui::skinx[1] + gui::skinx[2] - gui::skinx[5])*SKIN_SCALE, -gui::skiny[4]*SKIN_SCALE, int(bw), 0, 9, 1, 1, vec(1, 1, 1), 0.60f);
    glPopMatrix();
}


// TEST-ONLY (harness): drive the engine's real mouse path headlessly.
// rpgtestguimove calls the same g3d_movecursor() the SDL event loop calls
// when a 2D menu is open; rpgtestclick calls the same keypress() entry the
// SDL handler uses for mouse button events (code -1 = left button), so a
// scripted click takes the identical menukey -> g3d_windowhit -> GUI hit
// test route as a physical click.
ICOMMAND(rpgtestguimove, "ii", (int *dx, int *dy), { g3d_movecursor(*dx, *dy); });
// Phase 4 — freed-OS-cursor HUD harness: warp the OS pointer to
// absolute window pixels (the same SDL_WarpMouseInWindow the window
// system uses). The warp generates a real SDL_MOUSEMOTION event,
// which the freed-cursor branch of the event loop turns into a
// g3d_setcursor absolute sync — so the gate can move the real OS
// cursor onto a HUD frame with no panel open and click it, exactly
// as a player would. Console-only, like rpgtestguimove.
ICOMMAND(rpgtestosmove, "ii", (int *x, int *y), { if(screen) SDL_WarpMouseInWindow(screen, *x, *y); });
ICOMMAND(rpgtestclick, "i", (int *down), { keypress(-1, *down != 0, 0); });
// Phase 3: the wheel harness. Wheel codes are -4 (up) / -5 (down);
// keypress() takes the identical menukey -> scroll route as a physical
// wheel notch. A value of 0 does nothing (the caller passes -1/+1
// notches, or any count — each notch is one menukey wheel event).
ICOMMAND(rpgtestwheel, "i", (int *notches), { int n = *notches; while(n > 0) { keypress(-5, true, 0); keypress(-5, false, 0); n--; } while(n < 0) { keypress(-4, true, 0); keypress(-4, false, 0); n++; } });
// rpgtestguiscale: TEST-ONLY dump of each 2D gui's actual adjustscale
// result (origin + scale) and the global maxscale. The clickplan needs
// the ENGINE's scale, not an analytic one: adjustscale()'s fit is
// capped by maxscale, which rendergl.cpp sets per frame from the
// gameplay-HUD layout via g3d_limitscale((2*limitgui-conh)/conh)
// (limitgui = the top of the hotbar strip), so the fit depends on
// runtime state (conscale, mainmenu, HUD) that the gate cannot derive
// statically. The panel's fit is ~0.87 at 720p, not the 0.939 the
// static formula (maxscale=1) gives — that 8% error is ~29 screen px
// at the panel bottom, enough to miss a 1-FONTH button. Run A writes
// this file; the clickplan reads the measured origin/scale per gui.
ICOMMAND(rpgtestguiscale, "s", (char *f),
{
    FILE *fp = fopen(f, "w");
    if(!fp) return;
    fprintf(fp, "maxscale=%.6f basescale=%.6f\n", gui::maxscale, gui::basescale);
    loopv(guis2d)
    {
        gui &g = guis2d[i];
        const char *who = "unknown";
        if(g.cb == ui_frame::panel_callback()) who = "panel";
        else if(g.cb == ui_frame::hud_callback()) who = "hud";
        else if(g.cb == ui_frame::modal_callback()) who = "modal";
        fprintf(fp, "%s origin=%.6f,%.6f scale=%.6f,%.6f\n", who, g.origin.x, g.origin.y, g.scale.x, g.scale.y);
    }
    fclose(fp);
});

ICOMMAND(rpgtestguistate, "s", (char *f),
{
    FILE *fp = fopen(f, "w");
    if(!fp) return;
    const char *ro = getalias("guirollovername");
    fprintf(fp, "guiopen=%d cursor=%.3f,%.3f windowhit=%d rollover=%s\n",
        g3d_gui2dopen() ? 1 : 0, cursorx, cursory, windowhit ? 1 : 0, ro ? ro : "(null)");
    fprintf(fp, "actionon=%d mousebuttons=%d layoutpass=%d guis2d=%d\n", actionon ? 1 : 0, mousebuttons, layoutpass ? 1 : 0, guis2d.length());
    fprintf(fp, "guidrag state=%d armed=%d live=%d press='%s' hover='%s' from='%s' to='%s'\n",
        guidragstate, guidragarmed ? 1 : 0, guidraglive ? 1 : 0,
        guidragpressaction, guidraghover, guidragdropfrom, guidragdropto);
    fclose(fp);
});

// (drag-and-drop step 7): the drag state API for menus.
// guidragstate: 0 idle, 1 armed (Shift+press, under threshold),
// 2 live (past 12 px), 3 dropped (drop recorded, read it via
// guidragfrom/guidragto, then guidragclear). guidragto is "" when the
// release landed outside every drag cell: the drag cancels.
// guidraghover: the dragimage action under the cursor right now
// ("" over no drag cell); the menu uses it for the hover highlight.
// guitestshift: TEST-ONLY Shift override (same pattern as the hotbar's
// rpgtestshift in client.cpp). Under Xvfb no real Shift key is ever
// down, so the harness sets this to 1 before a drag press and 0 after;
// production always reads the real SDL_GetModState().
ICOMMAND(guidragstate, "", (), intret(guidragstate));
ICOMMAND(guidragfrom, "", (), result(guidragdropfrom));
ICOMMAND(guidragto, "", (), result(guidragdropto));
// (drag-and-drop step 7, full): the pressed action while a drag is
// armed/live ("" when idle). The menu reads it to draw the source cell
// as an empty frame during the drag; guidragfrom only reports the drop
// source after the release (state 3).
ICOMMAND(guidragpress, "", (), result(guidragpressaction));
ICOMMAND(guidraghover, "", (), result(guidraghover));
ICOMMAND(guidragclear, "", (), { guidragstate = 0; guidragdropfrom[0] = guidragdropto[0] = '\0'; });
ICOMMAND(guitestshift, "i", (int *v), { guidragtestshift = *v != 0; conoutf("guitestshift: %d", guidragtestshift ? 1 : 0); });
