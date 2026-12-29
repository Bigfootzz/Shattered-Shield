// menus.cpp: ingame menu system (also used for scores and serverlist)

#include "engine.h"
#include "lua_ui.h" // Phase 2 Lua retained-mode UI: drains deferred frame events in menuprocess()

VARP(guitextcolorr, 0, 180, 255);
VARP(guitextcolorg, 0, 110, 255);
VARP(guitextcolorb, 0, 110, 255);

#define MAKE_COLOR(red,green,blue) ((int)((red*256+green)*256+blue))
// 0xFFDD88 0xFFFFFF 0xDDFFDD
#define GUI_TITLE_COLOR  0xFF8855
#define GUI_BUTTON_COLOR (MAKE_COLOR(guitextcolorr,guitextcolorg,guitextcolorb))
#define GUI_TEXT_COLOR   (MAKE_COLOR(guitextcolorr,guitextcolorg,guitextcolorb))

static vec menupos;
static int menustart = 0;
static int menutab = 1;
static g3d_gui *cgui = NULL;
static struct menu *currentMenu = NULL;

struct menu : g3d_callback
{
    char *name, *header;
    uint *contents, *initscript, *onclear;
    bool showtab;
    // Shattered Shield RPG UI: when true, the engine menu skin (dark backdrop
    // rect, title-bar skin, watermark) is not drawn for this menu, so only the
    // menu's own art shows over the live world. Per-menu: other menus keep
    // their skin.
    bool noskin;
    // v0.1.25: vertical lift for 2D menus, in fractions of screen height
    // (0.15 = 15% higher). Set by the guilift init-script command; used by
    // the dialogue window, which Ed reports has never sat in the right
    // place (it overlapped the bottom HUD strip). 0 = default centering.
    float yoff;
    // v0.1.103: horizontal shift for 2D menus, in fractions of screen
    // width (0.30 = 30% right). Set by the guishiftx init-script command;
    // used by the spells floating panel, which docks right of the
    // character sheet. 0 = default centering.
    float xoff;
    // Panel slot (Nov 13, UI enhancement Phase 2, WoW UIPanel): menus
    // sharing a slot are mutually exclusive - opening one closes the
    // others in that slot, so only one main panel is open at a time.
    // Set by the guipanel init-script command (e.g. "main"). NULL =
    // no slot (floating companion panels like the spells panel).
    const char *panel;
    // Dock (Nov 13, UI enhancement Phase 2): dock this window's left
    // edge to the right edge of a centered window of dockw FONTW,
    // plus a dockgap FONTW gap. Set by the guidockright init-script
    // command. 0 = no dock (plain centering + guishiftx). Replaces the
    // guishiftx guess for the spells panel: the sheet is a fixed 34
    // FONTW (guiframe), the panel a fixed 20, so the dock is computed
    // from the real widths and the current scale, not a magic fraction.
    float dockw, dockgap;

    menu() : name(NULL), header(NULL), contents(NULL), initscript(NULL), onclear(NULL), showtab(true), noskin(false), yoff(0), xoff(0), panel(NULL), dockw(0), dockgap(0) {}

    void gui(g3d_gui &g, bool firstpass)
    {
        currentMenu = this;
        cgui = &g;
        cgui->start(menustart, 0.03f, showtab ? &menutab : NULL);
        if(showtab) cgui->tab(header ? header : name, GUI_TITLE_COLOR);
        execute(contents);
        cgui->end();
        cgui = NULL;
    }

    virtual void clear()
    {
        if(onclear) { freecode(onclear); onclear = NULL; }
    }
};

struct delayedupdate
{
    enum
    {
        INT,
        FLOAT,
        STRING,
        ACTION
    } type;
    ident *id;
    union
    {
        int i;
        float f;
        char *s;
    } val;
    delayedupdate() : type(ACTION), id(NULL) { val.s = NULL; }
    ~delayedupdate() { if(type == STRING || type == ACTION) DELETEA(val.s); }

    void schedule(const char *s) { type = ACTION; val.s = newstring(s); }
    void schedule(ident *var, int i) { type = INT; id = var; val.i = i; }
    void schedule(ident *var, float f) { type = FLOAT; id = var; val.f = f; }
    void schedule(ident *var, char *s) { type = STRING; id = var; val.s = newstring(s); }

    int getint() const
    {
        switch(type)
        {
            case INT: return val.i;
            case FLOAT: return int(val.f);
            case STRING: return int(strtol(val.s, NULL, 0));
            default: return 0;
        }
    }

    float getfloat() const
    {
        switch(type)
        {
            case INT: return float(val.i);
            case FLOAT: return val.f;
            case STRING: return float(parsefloat(val.s));
            default: return 0;
        }
    }

    const char *getstring() const
    {
        switch(type)
        {
            case INT: return intstr(val.i);
            case FLOAT: return intstr(int(floor(val.f)));
            case STRING: return val.s;
            default: return "";
        }
    }

    void run()
    {
        if(type == ACTION) { if(val.s) execute(val.s); }
        else if(id) switch(id->type)
        {
            case ID_VAR: setvarchecked(id, getint()); break;
            case ID_FVAR: setfvarchecked(id, getfloat()); break;
            case ID_SVAR: setsvarchecked(id, getstring()); break;
            case ID_ALIAS: alias(id->name, getstring()); break;
        }
    }
};

static hashtable<const char *, menu> guis;
static vector<menu *> guistack;
static vector<delayedupdate> updatelater;
static bool shouldclearmenu = true, clearlater = false;

VARP(menudistance,  16, 40,  256);
VARP(menuautoclose, 32, 120, 4096);

vec menuinfrontofplayer()
{
    vec dir;
    vecfromyawpitch(camera1->yaw, 0, 1, 0, dir);
    dir.mul(menudistance).add(camera1->o);
    dir.z -= player->eyeheight-1;
    return dir;
}

void popgui()
{
    menu *m = guistack.pop();
    m->clear();
}

void removegui(menu *m)
{
    loopv(guistack) if(guistack[i]==m)
    {
        guistack.remove(i);
        m->clear();
        return;
    }
}

void pushgui(menu *m, int pos = -1)
{
    if(guistack.empty())
    {
        menupos = menuinfrontofplayer();
        g3d_resetcursor();
    }
    if(pos < 0) guistack.add(m);
    else guistack.insert(pos, m);
    if(pos < 0 || pos==guistack.length()-1)
    {
        menutab = 1;
        menustart = totalmillis;
    }
    if(m->initscript) execute(m->initscript);
    // Panel manager: opening a menu closes any other open menu in the
    // same slot (set by guipanel in the init script, above). Reverse
    // order so removals do not shift the indices still to visit.
    if(m->panel)
    {
        loopvrev(guistack)
        {
            menu *o = guistack[i];
            if(o != m && o->panel && !strcmp(o->panel, m->panel)) removegui(o);
        }
    }
}

void restoregui(int pos)
{
    int clear = guistack.length()-pos-1;
    loopi(clear) popgui();
    menutab = 1;
    menustart = totalmillis;
}

void showgui(const char *name)
{
    menu *m = guis.access(name);
    // v0.1.27 (item 5): the old silent return made a missing GUI
    // indistinguishable from a working key - F7 in edit mode produced
    // nothing at all, with no clue whether the bind fired, the GUI was
    // unregistered, or something else. Log the miss so the console
    // names it. (showgui is event-driven, not per-frame, so this cannot
    // spam.)
    if(!m) { conoutf("showgui: unknown menu '%s' (not registered)", name ? name : "?"); return; }
    int pos = guistack.find(m);
    if(pos<0) pushgui(m);
    else restoregui(pos);
}

void hidegui(const char *name)
{
    menu *m = guis.access(name);
    if(m) removegui(m);
}

// RR
void togglegui(const char *name)
{
    menu *m = guis.access(name);
    if(!m) return;
    int pos = guistack.find(m);
    if(pos<0) pushgui(m);
    else removegui(m);
}
///RR

// Is the named 2D GUI currently open? (Nov 3, Ed: vendor/dialogue
// auto-close gates on the window itself, never on a possibly stale
// open flag, so Esc/X closes can never make it close another window.)
bool guishowing(const char *name)
{
    if(!name) return false;
    loopv(guistack) if(guistack[i]->name && !strcmp(guistack[i]->name, name)) return true;
    return false;
}

// CubeScript stack half of cleargui(): pop up to n menus (n <= 0 pops
// the whole stack), never popping the main menu out from under the
// main-menu state. Returns how many actually popped; guarded is set
// when that main-menu rule held a menu back.
static int cleargui_stack(int n, bool &guarded)
{
    guarded = false;
    int clear = guistack.length();
    if(mainmenu && !isconnected(true) && clear > 0 && guistack[0]->name && !strcmp(guistack[0]->name, "main"))
    {
        clear--;
        guarded = true;
    }
    if(n>0) clear = min(clear, n);
    loopi(clear) popgui();
    if(!guistack.empty()) restoregui(guistack.length()-1);
    return clear;
}

int cleargui(int n)
{
    // Dec 29 defect lane: a retained Lua panel (journal, craft, ...)
    // is a GUI layer above the CubeScript stack, so cleargui must
    // close it too -- before this, Esc (togglemainmenu: cleargui 1,
    // pause only when it cleared nothing) left the journal/craft
    // panel up and opened the pause menu behind it. The panel is
    // the topmost layer, so it consumes one of the n clears:
    // cleargui 1 closes the panel and leaves any menu under it for
    // the next Esc, cleargui 0 / bare cleargui clears panel + stack.
    int budget = n > 0 ? n : 0; // 0 = clear everything
    int cleared = 0;
    if(lua_ui::close_open_frame_panel())
    {
        cleared++;
        if(n > 0 && --budget == 0) return cleared;
    }
    bool guarded = false;
    cleared += cleargui_stack(budget, guarded);
    // Legacy return: with only the guarded main menu up, cleargui
    // reported 1 (Esc must not stack the pause menu over main).
    if(!cleared && guarded) return 1;
    return cleared;
}

void clearguis(int level = -1)
{
    if(level < 0) level = guistack.length();
    loopvrev(guistack)
    {
       menu *m = guistack[i];
       if(m->onclear)
       {
           uint *action = m->onclear;
           m->onclear = NULL;
           execute(action);
           freecode(action);
       }
    }
    // Stack only, never the retained panel: clearguis is the
    // menuprocess auto-clear after a button action, and an action
    // that just opened a Lua panel (shop -> inventory, clan X ->
    // social) must not have that panel closed under it. Explicit
    // cleargui() above is the panel-closing path.
    bool guarded = false;
    cleargui_stack(level, guarded);
}

void guionclear(char *action)
{
    if(guistack.empty()) return;
    menu *m = guistack.last();
    if(m->onclear) { freecode(m->onclear); m->onclear = NULL; } 
    if(action[0]) m->onclear = compilecode(action);
}

// Shattered Shield RPG UI: marks the top menu as skinless (see menu::noskin).
// Intended for a menu's init script, which pushgui() runs right after the
// menu is pushed, so guistack.last() is the menu being opened.
void guinoskin()
{
    if(guistack.empty()) return;
    guistack.last()->noskin = true;
}

// 3dgui render path asks this per frame: true while the menu currently being
// rendered asked for its engine skin to be suppressed.
bool guimenuskindisabled()
{
    return currentMenu && currentMenu->noskin;
}

// v0.1.25: same pattern as guinoskin, for the per-menu vertical lift.
// Intended for a menu's init script (e.g. "guilift 0.15" lifts the menu by
// 15% of screen height). 3dgui's adjustscale() applies it to 2D menus.
void guilift(float *off)
{
    if(guistack.empty()) return;
    guistack.last()->yoff = *off;
}

// 3dgui render path asks this per frame: lift of the menu being rendered.
float guimenuyoff()
{
    return currentMenu ? currentMenu->yoff : 0;
}

// v0.1.103: same pattern as guilift, for the per-menu horizontal shift.
// Intended for a menu's init script (e.g. "guishiftx 0.30" shifts the
// menu 30% of screen width right). 3dgui's adjustscale() applies it
// to 2D menus.
void guishiftx(float *off)
{
    if(guistack.empty()) return;
    guistack.last()->xoff = *off;
}

// 3dgui render path asks this per frame: horizontal shift of the menu
// being rendered.
float guimenuxoff()
{
    return currentMenu ? currentMenu->xoff : 0;
}

// Panel slot (Nov 13, UI enhancement Phase 2): marks the menu being
// opened as occupying a named slot (e.g. "main"). pushgui closes any
// other open menu in the same slot after the init script runs, so only
// one main panel is open at a time. Companion panels (spells) use no
// slot and stay open alongside the main panel.
void guipanel(char *slot)
{
    if(guistack.empty()) return;
    guistack.last()->panel = slot;
}

// Dock (Nov 13, UI enhancement Phase 2): dock the menu being opened
// to the right of a centered window of <width> FONTW, with a <gap>
// FONTW gap. 3dgui's adjustscale() applies it to 2D menus.
void guidockright(float *width, float *gap)
{
    if(guistack.empty()) return;
    guistack.last()->dockw = *width;
    guistack.last()->dockgap = *gap;
}

// 3dgui render path asks this per frame: dock target of the menu being
// rendered (width in FONTW, 0 = no dock), and the gap in FONTW.
float guimenudockw()
{
    return currentMenu ? currentMenu->dockw : 0;
}

float guimenudockgap()
{
    return currentMenu ? currentMenu->dockgap : 0;
}

void guistayopen(uint *contents)
{
    bool oldclearmenu = shouldclearmenu;
    shouldclearmenu = false;
    execute(contents);
    shouldclearmenu = oldclearmenu;
}

// v0.1.8: scoped opt-out for the pressed-state dark overlay on clickable
// images (gui::icon_). The RPG inventory grid wraps its cells in this so a
// click doesn't flash the dark pressed ghost shifted by SHADOW (Ed: click
// flicker + "a millimeter" downward shift). Default off everywhere else.
void guinopressed(uint *contents)
{
    if(!cgui) { execute(contents); return; }
    bool oldval = cgui->nopressed(true);
    execute(contents);
    cgui->nopressed(oldval);
}

void guinoautotab(uint *contents)
{
    if(!cgui) return;
    bool oldval = cgui->allowautotab(false);
    execute(contents);
    cgui->allowautotab(oldval);
}

void guimerge(uint *contents)
{
    if(!cgui) return;
    bool oldval = cgui->mergehits(true);
    execute(contents);
    cgui->mergehits(oldval);
}

//@DOC name and icon are optional
void guibutton(char *name, char *action, char *icon, int *minwidth)
{
    if(!cgui) return;
    bool hideicon = !strcmp(icon, "0");
    int ret = cgui->button(name, GUI_BUTTON_COLOR, hideicon ? NULL : (icon[0] ? icon : (strstr(action, "showgui") ? "menu" : "action")), *minwidth);
    if(ret&G3D_UP)
    {
        updatelater.add().schedule(action[0] ? action : name);
        if(shouldclearmenu) clearlater = true;
    }
    else if(ret&G3D_ROLLOVER)
    {
        alias("guirollovername", name);
        alias("guirolloveraction", action);
        alias("guirolloveranyaction", action);
    }
}

//@DOC name and icon are optional
// Framed button (v0.1.148-test, Ed Nov 25): same as guibutton, but the
// label renders inside a dark fill + steel border (gui::button framed
// path in 3dgui.cpp), so action controls read as buttons, not bare text.
// Optional 5th arg fillcolor (Nov 27, crafting buttons): an RGB fill
// (e.g. 0xB34700 burnt orange); 0 (default) keeps the dark fill, so
// every existing caller is unchanged.
void guibuttonframed(char *name, char *action, char *icon, int *minwidth, int *fillcolor)
{
    if(!cgui) return;
    bool hideicon = !strcmp(icon, "0");
    int ret = cgui->button(name, GUI_BUTTON_COLOR, hideicon ? NULL : (icon[0] ? icon : (strstr(action, "showgui") ? "menu" : "action")), *minwidth, true, *fillcolor);
    if(ret&G3D_UP)
    {
        updatelater.add().schedule(action[0] ? action : name);
        if(shouldclearmenu) clearlater = true;
    }
    else if(ret&G3D_ROLLOVER)
    {
        alias("guirollovername", name);
        alias("guirolloveraction", action);
        alias("guirolloveranyaction", action);
    }
}

void guiimage(char *path, char *action, float *scale, int *overlaid, char *alt, int *colour)
{
    if(!cgui) return;
    Texture *t = textureload(path, 0, true, false);
    if(t==notexture)
    {
        if(alt[0]) t = textureload(alt, 0, true, false);
        if(t==notexture)
        {
            // v0.1.8: missing art still reserves its layout box so grids
            // don't collapse (RPG quest-item cells have no cell_*.png yet).
            // Nothing is drawn and no click target is created.
            float s = *scale; if(s==0) s = 1;
            int size = int(s*2*FONTH)-4; // SHADOW, as in gui::image()
            cgui->layoutbox(size+4, size+4);
            return;
        }
    }
    int ret = cgui->image(t, *scale, *overlaid!=0, *colour);
    if(ret&G3D_UP)
    {
        if(*action)
        {
            updatelater.add().schedule(action);
            if(shouldclearmenu) clearlater = true;
        }
    }
    else if(ret&G3D_ROLLOVER)
    {
        alias("guirolloverimgpath", path);
        alias("guirolloverimgaction", action);
        alias("guirolloveranyaction", action);
    }
}
// (drag-and-drop step 7, Dec 1): drag-aware image. Same
// signature and missing-art behaviour as guiimage, but the widget
// runs through gui::dragimage() (src/engine/3dgui.cpp), which owns
// the Shift+drag state machine: Shift+press arms, 12 px of movement
// makes the drag live, release drops (from/to via guidrag*), and a
// live drag never fires the click action. Rollover aliases are set
// exactly as in guiimage, so the hover tracker keeps working.
void guidragimage(char *path, char *action, float *scale, int *overlaid, char *alt, int *colour)
{
    if(!cgui) return;
    Texture *t = textureload(path, 0, true, false);
    if(t==notexture)
    {
        if(alt[0]) t = textureload(alt, 0, true, false);
        if(t==notexture)
        {
            float s = *scale; if(s==0) s = 1;
            int size = int(s*2*FONTH)-4; // SHADOW, as in gui::image()
            cgui->layoutbox(size+4, size+4);
            return;
        }
    }
    int ret = cgui->dragimage(t, *scale, *overlaid!=0, *colour, action, path);
    if(ret&G3D_UP)
    {
        if(*action)
        {
            updatelater.add().schedule(action);
            if(shouldclearmenu) clearlater = true;
        }
    }
    else if(ret&G3D_ROLLOVER)
    {
        alias("guirolloverimgpath", path);
        alias("guirolloverimgaction", action);
        alias("guirolloveranyaction", action);
    }
}
// (drag-and-drop step 7, full): defer a script action to the next
// menuprocess() run. Menu script that runs during the draw pass (the
// inventory drop handler) executes at hardware-event depth 0, so a
// gameplay command called directly from it hits the add-on sandbox
// gate (require_hardware_event) and does nothing. Deferred actions
// run inside menuprocess()'s ScopedHardwareEvent -- the same path
// every GUI button click takes (updatelater) -- so the drop handler
// schedules its rpginvmove here instead of calling it directly.
void guidefer(char *action)
{
    if(action && action[0]) updatelater.add().schedule(action);
}
// v0.1.36 (WoW-style tight windows, Ed Oct 28): textured background for
// content-fitted windows. Draws the texture stretched over the current
// list's box; contributes no layout size (see gui::backgroundtex). A
// missing texture draws nothing and reserves nothing, unlike guiimage.
void guibackgroundtex(char *path)
{
    if(!cgui) return;
    Texture *t = textureload(path, 0, true, false);
    if(t==notexture) return;
    cgui->backgroundtex(t);
}

void guicolor(int *color)
{
    if(cgui)
    {
        defformatstring(desc)("0x%06X", *color);
        cgui->text(desc, *color, NULL);
    }
}

void guitextbox(char *text, int *width, int *height, int *color)
{
    if(cgui && text[0]) cgui->textbox(text, *width ? *width : 12, *height ? *height : 1, *color ? *color : 0xFFFFFF);
}

void guitext(char *name, char *icon, int *minwidth)
{
    bool hideicon = icon[0] == '\0' || !strcmp(icon, "0");
    if(cgui) cgui->text(name, !hideicon && icon[0] ? GUI_BUTTON_COLOR : GUI_TEXT_COLOR, hideicon ? NULL : (icon[0] ? icon : "info"), *minwidth);
}

void guitextfit(char *text, float *maxw, float *scale)
{
    if(cgui) cgui->textfit(text, GUI_TEXT_COLOR, *maxw, *scale);
}

void guititle(char *name, int *minwidth)
{
    if(cgui) cgui->title(name, GUI_TITLE_COLOR, NULL, *minwidth);
}

void guitab(char *name)
{
    if(cgui) cgui->tab(name, GUI_TITLE_COLOR);
}

void guibar()
{
    if(cgui) cgui->separator();
}

void guistrut(float *strut, int *alt)
{
    if(cgui)
    {
        if(*alt) cgui->strut(*strut); else cgui->space(*strut);
    }
}

void guispring(int *weight)
{
    if(cgui) cgui->spring(max(*weight, 1));
}

void guicolumn(int *col)
{
    if(cgui) cgui->column(*col);
}

template<class T> static void updateval(char *var, T val, char *onchange)
{
    ident *id = writeident(var);
    updatelater.add().schedule(id, val);
    if(onchange[0]) updatelater.add().schedule(onchange);
}

static int getval(char *var)
{
    ident *id = readident(var);
    if(!id) return 0;
    switch(id->type)
    {
        case ID_VAR: return *id->storage.i;
        case ID_FVAR: return int(*id->storage.f);
        case ID_SVAR: return parseint(*id->storage.s);
        case ID_ALIAS: return id->getint();
        default: return 0;
    }
}

static float getfval(char *var)
{
    ident *id = readident(var);
    if(!id) return 0;
    switch(id->type)
    {
        case ID_VAR: return *id->storage.i;
        case ID_FVAR: return *id->storage.f;
        case ID_SVAR: return parsefloat(*id->storage.s);
        case ID_ALIAS: return id->getfloat();
        default: return 0;
    }
}

static const char *getsval(char *var)
{
    ident *id = readident(var);
    if(!id) return "";
    switch(id->type)
    {
        case ID_VAR: return intstr(*id->storage.i);
        case ID_FVAR: return floatstr(*id->storage.f);
        case ID_SVAR: return *id->storage.s;
        case ID_ALIAS: return id->getstr();
        default: return "";
    }
}

void guislider(char *var, int *min, int *max, char *onchange)
{
	if(!cgui) return;
    int oldval = getval(var), val = oldval, vmin = *max > INT_MIN ? *min : getvarmin(var), vmax = *max > INT_MIN ? *max : getvarmax(var);
    cgui->slider(val, vmin, vmax, GUI_TITLE_COLOR);
    if(val != oldval) updateval(var, val, onchange);
}

void guilistslider(char *var, char *list, char *onchange)
{
    if(!cgui) return;
    vector<int> vals;
    list += strspn(list, "\n\t ");
    while(*list)
    {
        vals.add(parseint(list));
        list += strcspn(list, "\n\t \0");
        list += strspn(list, "\n\t ");
    }
    if(vals.empty()) return;
    int val = getval(var), oldoffset = vals.length()-1, offset = oldoffset;
    loopv(vals) if(val <= vals[i]) { oldoffset = offset = i; break; }
    cgui->slider(offset, 0, vals.length()-1, GUI_TITLE_COLOR, intstr(val));
    if(offset != oldoffset) updateval(var, vals[offset], onchange);
}

void guinameslider(char *var, char *names, char *list, char *onchange)
{
    if(!cgui) return;
    vector<int> vals;
    list += strspn(list, "\n\t ");
    while(*list)
    {
        vals.add(parseint(list));
        list += strcspn(list, "\n\t \0");
        list += strspn(list, "\n\t ");
    }
    if(vals.empty()) return;
    int val = getval(var), oldoffset = vals.length()-1, offset = oldoffset;
    loopv(vals) if(val <= vals[i]) { oldoffset = offset = i; break; }
    char *label = indexlist(names, offset);
    cgui->slider(offset, 0, vals.length()-1, GUI_TITLE_COLOR, label);
    if(offset != oldoffset) updateval(var, vals[offset], onchange);
    delete[] label;
}

void guicheckbox(char *name, char *var, float *on, float *off, char *onchange)
{
    bool enabled = getfval(var)!=*off;
    if(cgui && cgui->button(name, GUI_BUTTON_COLOR, enabled ? "checkbox_on" : "checkbox_off")&G3D_UP)
    {
        updateval(var, enabled ? *off : (*on || *off ? *on : 1.0f), onchange);
    }
}

void guiradio(char *name, char *var, float *n, char *onchange)
{
    bool enabled = getfval(var)==*n;
    if(cgui && cgui->button(name, GUI_BUTTON_COLOR, enabled ? "radio_on" : "radio_off")&G3D_UP)
    {
        if(!enabled) updateval(var, *n, onchange);
    }
}

void guibitfield(char *name, char *var, int *mask, char *onchange)
{
    int val = getval(var);
    bool enabled = (val & *mask) != 0;
    if(cgui && cgui->button(name, GUI_BUTTON_COLOR, enabled ? "checkbox_on" : "checkbox_off")&G3D_UP)
    {
        updateval(var, enabled ? val & ~*mask : val | *mask, onchange);
    }
}

//-ve length indicates a wrapped text field of any (approx 260 chars) length, |length| is the field width
void guifield(char *var, int *maxlength, char *onchange)
{
    if(!cgui) return;
    const char *initval = getsval(var);
    char *result = cgui->field(var, GUI_BUTTON_COLOR, *maxlength ? *maxlength : 12, 0, initval);
    if(result) updateval(var, result, onchange);
}

//-ve maxlength indicates a wrapped text field of any (approx 260 chars) length, |maxlength| is the field width
void guieditor(char *name, int *maxlength, int *height, int *mode)
{
    if(!cgui) return;
    cgui->field(name, GUI_BUTTON_COLOR, *maxlength ? *maxlength : 12, *height, NULL, *mode<=0 ? EDITORFOREVER : *mode);
    //returns a non-NULL pointer (the currentline) when the user commits, could then manipulate via text* commands
}

//-ve length indicates a wrapped text field of any (approx 260 chars) length, |length| is the field width
void guikeyfield(char *var, int *maxlength, char *onchange)
{
    if(!cgui) return;
    const char *initval = getsval(var);
    char *result = cgui->keyfield(var, GUI_BUTTON_COLOR, *maxlength ? *maxlength : -8, 0, initval);
    if(result) updateval(var, result, onchange);
}

// Field with display width (FONTW at current text scale) decoupled
// from maxlength, so a compact panel column does not cap the value.
void guifieldw(char *var, int *maxlength, float *width, char *onchange)
{
    if(!cgui) return;
    const char *initval = getsval(var);
    char *result = cgui->fieldw(var, GUI_BUTTON_COLOR, *maxlength ? *maxlength : 12, *width, initval);
    if(result) updateval(var, result, onchange);
}
// Masked password field: display dots, real value preserved in var.
void guipasswordfield(char *var, int *maxlength, float *width, char *onchange)
{
    if(!cgui) return;
    const char *initval = getsval(var);
    char *result = cgui->passwordfield(var, GUI_BUTTON_COLOR, *maxlength ? *maxlength : 12, *width, initval);
    if(result) updateval(var, result, onchange);
}
// Panel button: framed inside its layout box, fractional minwidth
// (see gui::buttonpanel). fillcolor 0 = dark secondary.
void guibuttonpanel(char *name, char *action, float *minwidth, int *fillcolor, int *color)
{
    if(!cgui) return;
    int ret = cgui->buttonpanel(name, *color ? *color : GUI_BUTTON_COLOR, *minwidth, *fillcolor);
    if(ret&G3D_UP)
    {
        updatelater.add().schedule(action[0] ? action : name);
        if(shouldclearmenu) clearlater = true;
    }
    else if(ret&G3D_ROLLOVER)
    {
        alias("guirollovername", name);
        alias("guirolloveraction", action);
        alias("guirolloveranyaction", action);
    }
}

//use text<action> to do more...


void guilist(uint *contents)
{
    if(!cgui) return;
    cgui->pushlist();
    execute(contents);
    cgui->poplist();
}

// Scrollable list (Nov 13, spells panel): wraps content in a
// fixed-height viewport that clips and scrolls on the mouse wheel.
// maxh is in FONTH units. The content must be a single vertical
// guilist (the scroll list takes the opposite direction from its
// parent, so callers wrap the rows in one). Header/bar stay
// outside the scroll region, fixed.
void guiscroll(char *name, float *maxh, uint *contents)
{
    if(!cgui) return;
    cgui->scrollbegin(name, *maxh);
    execute(contents);
    cgui->scrollend();
}

// Fixed-size frame (Nov 13, UI enhancement): a fixed-width, fixed-height
// viewport. Same engine machinery as guiscroll (clip + wheel scroll +
// draggable scrollbar), but the parent reserves the fixed width too, so
// the region never grows with content. w is in FONTW units, h in FONTH.
// The content must be a single vertical guilist (the frame list takes
// the opposite direction from its parent, so callers wrap the rows in
// one), exactly as for guiscroll.
void guiframe(char *name, float *w, float *h, uint *contents)
{
    if(!cgui) return;
    cgui->scrollbegin(name, *h, *w);
    execute(contents);
    cgui->scrollend();
}
// Minimum-size box (Nov 13, Gemini-verified UI fix): enforces a minimum
// content size with NO scissor clipping and NO scroll. The parent
// reserves max(content, minimum), so a window holds one size across
// tabs and grows gracefully if content exceeds it. Replaces guiframe
// as the outer window wrapper; guiscroll stays for inner lists only.
// w in FONTW, h in FONTH.
void guiminbox(float *w, float *h, uint *contents)
{
    if(!cgui) return;
    cgui->minboxbegin(*w, *h);
    execute(contents);
    cgui->minboxend(*w, *h);
}

void guialign(int *align, uint *contents)
{
    if(!cgui) return;
    cgui->pushlist();
    if(*align >= 0) cgui->spring();
    execute(contents);
    if(*align == 0) cgui->spring(); 
    cgui->poplist();
}

void guiheader (char *header)
{
    if(!currentMenu) return;
    if(currentMenu->header) DELETEA(currentMenu->header);
    if(header) currentMenu->header = header && header[0] ? newstring(header) : NULL;
}

void newgui(char *name, char *contents, char *init, char *header)
{
    menu *m = guis.access(name);
    if(!m)
    {
        name = newstring(name);
        m = &guis[name];
        m->name = name;
    }
    else
    {
        DELETEA(m->header);
        DELETEA(m->contents);
        DELETEA(m->initscript);
    }
    if(header && header[0])
    {
        char *end = NULL;
        int val = strtol(header, &end, 0);
        if(end && !*end)
        {
            m->header = NULL;
            m->showtab = val != 0;
        }
        else
        {
            m->header = newstring(header);
            m->showtab = true;
        }
    }
    else
    {
        m->header = NULL;
        m->showtab = true;
    }
    m->contents = compilecode(contents);
    m->initscript = init && init[0] ? compilecode(init) : NULL;
}

void guitextscale(float *scale, uint *contents)
{
    float oldtscale = gtextscale;
    gtextscale = *scale;
    execute(contents);
    gtextscale = oldtscale;
}


COMMAND(newgui, "ssss");
COMMAND(guibutton, "sssi");
COMMAND(guibuttonframed, "sssii");
COMMAND(guitext, "ssi");
COMMAND(guitextfit, "sff");
COMMAND(guiheader, "s");
ICOMMAND(cleargui, "i", (int *n), intret(cleargui(*n)));
COMMAND(showgui, "s");
ICOMMAND(guishowing, "s", (char *name), intret(guishowing(name) ? 1 : 0));
COMMAND(hidegui, "s");
COMMAND(togglegui, "s"); // RR
COMMAND(guionclear, "s");
COMMAND(guinoskin, "");
COMMAND(guilift, "f");
COMMAND(guishiftx, "f");
COMMAND(guipanel, "s");
COMMAND(guidockright, "ff");
COMMAND(guistayopen, "e");
COMMAND(guinopressed, "e");
COMMAND(guinoautotab, "e");
COMMAND(guitextscale, "fe");
COMMAND(guimerge, "e");

COMMAND(guilist, "e");
COMMAND(guiscroll, "sfe");
COMMAND(guiframe, "sffe");
COMMAND(guiminbox, "ffe");
COMMAND(guialign, "ie");
COMMAND(guititle, "si");
COMMAND(guibar,"");
COMMAND(guistrut,"fi");
COMMAND(guispring, "i");
COMMAND(guicolumn, "i");
COMMAND(guiimage,"ssfisi");
COMMAND(guidragimage,"ssfisi");
COMMAND(guidefer, "s");
COMMAND(guibackgroundtex,"s");
COMMAND(guislider,"sbbs");
COMMAND(guilistslider, "sss");
COMMAND(guinameslider, "ssss");
COMMAND(guiradio,"ssfs");
COMMAND(guibitfield, "ssis");
COMMAND(guicheckbox, "ssffs");
COMMAND(guitab, "s");
COMMAND(guifield, "sis");
COMMAND(guifieldw, "sifs");
COMMAND(guipasswordfield, "sifs");
COMMAND(guibuttonpanel, "ssfii");
COMMAND(guikeyfield, "sis");
COMMAND(guieditor, "siii");
COMMAND(guicolor, "i");
COMMAND(guitextbox, "siii");

// RR
ICOMMAND(guifont, "se", (const char *font, uint *body), {
    pushfont();
    setfont(font);
    execute(body);
    popfont();
});
///RR

void guiplayerpreview(int *model, int *team, int *weap, char *action, float *scale, int *overlaid)
{
    if(!cgui) return;
    int ret = cgui->playerpreview(*model, *team, *weap, *scale, *overlaid!=0);
    if(ret&G3D_UP)
    {
        if(*action)
        {
            updatelater.add().schedule(action);
            if(shouldclearmenu) clearlater = true;
        }
    }
}
COMMAND(guiplayerpreview, "iiisfi");

void guimodelpreview(char *model, char *animspec, char *action, float *scale, int *overlaid)
{
    if(!cgui) return;
    int anim = ANIM_ALL;
    if(animspec[0])
    {
        if(isdigit(animspec[0])) 
        {
            anim = parseint(animspec);
            if(anim >= 0) anim %= ANIM_INDEX;
            else anim = ANIM_ALL;
        }
        else
        {
            vector<int> anims;
            findanims(animspec, anims);
            if(anims.length()) anim = anims[0];
        }
    }
    int ret = cgui->modelpreview(model, anim|ANIM_LOOP, *scale, *overlaid!=0);
    if(ret&G3D_UP)
    {
        if(*action)
        {
            updatelater.add().schedule(action);
            if(shouldclearmenu) clearlater = true;
        }
    }
}
COMMAND(guimodelpreview, "sssfi");

struct change
{
    int type;
    const char *desc;

    change() {}
    change(int type, const char *desc) : type(type), desc(desc) {}
};
static vector<change> needsapply;

static struct applymenu : menu
{
    void gui(g3d_gui &g, bool firstpass)
    {
        if(guistack.empty()) return;
        g.start(menustart, 0.03f);
        g.text("the following settings have changed:", GUI_TEXT_COLOR, "info");
        loopv(needsapply) g.text(needsapply[i].desc, GUI_TEXT_COLOR, "info");
        g.separator();
        g.text("apply changes now?", GUI_TEXT_COLOR, "info");
        if(g.button("yes", GUI_BUTTON_COLOR, "action")&G3D_UP)
        {
            int changetypes = 0;
            loopv(needsapply) changetypes |= needsapply[i].type;
            if(changetypes&CHANGE_GFX) updatelater.add().schedule("resetgl");
            if(changetypes&CHANGE_SOUND) updatelater.add().schedule("resetsound");
            clearlater = true;
        }
        if(g.button("no", GUI_BUTTON_COLOR, "action")&G3D_UP)
            clearlater = true;
        g.end();
    }

    void clear()
    {
        menu::clear();
        needsapply.shrink(0);
    }
} applymenu;

VARP(applydialog, 0, 1, 1);

static bool processingmenu = false;

void addchange(const char *desc, int type)
{
    if(!applydialog) return;
    loopv(needsapply) if(!strcmp(needsapply[i].desc, desc)) return;
    needsapply.add(change(type, desc));
    if(needsapply.length() && guistack.find(&applymenu) < 0)
        pushgui(&applymenu, processingmenu ? max(guistack.length()-1, 0) : -1);
}

void clearchanges(int type)
{
    loopv(needsapply)
    {
        if(needsapply[i].type&type)
        {
            needsapply[i].type &= ~type;
            if(!needsapply[i].type) needsapply.remove(i--);
        }
    }
    if(needsapply.empty()) removegui(&applymenu);
}

void menuprocess()
{
    processingmenu = true;
    int wasmain = mainmenu, level = guistack.length();
    // v0.1.47 notes fix 1(a): the ESC Leave button ([cleargui; bgleave])
    // opened the confirm dialog and the auto-clear below immediately
    // closed it again: cleargui dropped the stack to 0, showgui pushed
    // the dialog back to depth 1, so level==length held and clearguis(1)
    // popped the dialog in the same frame ("nothing happened"). The
    // auto-clear must only fire when the scheduled action left the SAME
    // menu on top (a plain button that did not navigate anywhere); a
    // different menu on top means the action navigated, and closing it
    // would undo the navigation.
    menu *topbefore = guistack.empty() ? NULL : guistack.last();
    {
        // Add-on sandbox (Nov 14): deferred GUI actions (button clicks,
        // slider/field changes) run inside a hardware-event scope, so
        // gameplay commands called from them are allowed. Load-time and
        // timer-driven code runs at depth 0 and is blocked.
        ScopedHardwareEvent hardware_event;
        loopv(updatelater) updatelater[i].run();
        lua_ui::process_frame_events(); // Phase 2: deferred Lua widget callbacks, same scope
    }
    updatelater.shrink(0);
    if(wasmain > mainmenu || clearlater)
    {
        if(wasmain > mainmenu || (level==guistack.length() && !guistack.empty() && guistack.last()==topbefore)) clearguis(level); 
        clearlater = false;
    }
    if(mainmenu && !isconnected(true) && guistack.empty()) showgui("main");
    processingmenu = false;
}

VAR(mainmenu, 0, 1, 1); // Phase 3: was (1, 1, 0) - min 1, max 0, so setvar clamped every write back to 1 and "mainmenu 0" was a no-op (the retained panel hid the main menu behind it).

void clearmainmenu()
{
    if(mainmenu && isconnected())
    {
        mainmenu = 0;
        if(!processingmenu) cleargui();
    }
}

void g3d_mainmenu()
{
    if(!guistack.empty()) 
    {   
        extern int usegui2d;
        if(!mainmenu && !usegui2d && camera1->o.dist(menupos) > menuautoclose) cleargui();
        else g3d_addgui(guistack.last(), menupos, GUI_2D | GUI_FOLLOW);
    }
}

