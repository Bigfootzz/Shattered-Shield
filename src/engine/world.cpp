// world.cpp: core map management stuff

#include "engine.h"
#include "terrain.h"

VARR(mapversion, 1, MAPVERSION, 0);
VARNR(mapscale, worldscale, 1, 0, 0);
VARNR(mapsize, worldsize, 1, 0, 0);
SVARR(maptitle, "Untitled Map by Unknown");
SVARR(deathmessage, "fell to the unknown");

VAR(octaentsize, 0, 64, 1024);
VAR(entselradius, 0, 2, 10);

static inline void mmboundbox(const entity &e, model *m, vec &center, vec &radius)
{
    m->boundbox(center, radius);
    rotatebb(center, radius, e.attr1);
}

static inline void mmcollisionbox(const entity &e, model *m, vec &center, vec &radius)
{
    m->collisionbox(center, radius);
    rotatebb(center, radius, e.attr1);
}

bool getentboundingbox(const extentity &e, ivec &o, ivec &r)
{
    switch(e.type)
    {
        case ET_EMPTY:
            return false;
        case ET_MAPMODEL:
        {
            model *m = loadmapmodel(e.attr2);
            if(m)
            {
                vec center, radius;
                mmboundbox(e, m, center, radius);
                center.add(e.o);
                radius.max(entselradius);
                o = vec(center).sub(radius);
                r = vec(center).add(radius).add(1);
                break;
            }
        }
        // invisible mapmodels use entselradius
        default:
            o = vec(e.o).sub(entselradius);
            r = vec(e.o).add(entselradius+1);
            break;
    }
    return true;
}

enum
{
    MODOE_ADD      = 1<<0,
    MODOE_UPDATEBB = 1<<1,
    MODOE_LIGHTENT = 1<<2
};

void modifyoctaentity(int flags, int id, extentity &e, cube *c, const ivec &cor, int size, const ivec &bo, const ivec &br, int leafsize, vtxarray *lastva = NULL)
{
    loopoctabox(cor, size, bo, br)
    {
        ivec o(i, cor.x, cor.y, cor.z, size);
        vtxarray *va = c[i].ext && c[i].ext->va ? c[i].ext->va : lastva;
        if(c[i].children != NULL && size > leafsize)
            modifyoctaentity(flags, id, e, c[i].children, o, size>>1, bo, br, leafsize, va);
        else if(flags&MODOE_ADD)
        {
            if(!c[i].ext || !c[i].ext->ents) ext(c[i]).ents = new octaentities(o, size);
            octaentities &oe = *c[i].ext->ents;
            switch(e.type)
            {
                case ET_MAPMODEL:
                    if(loadmapmodel(e.attr2))
                    {
                        if(va)
                        {
                            va->bbmin.x = -1;
                            if(oe.mapmodels.empty()) va->mapmodels.add(&oe);
                        }
                        oe.mapmodels.add(id);
                        oe.bbmin.min(bo).max(oe.o);
                        oe.bbmax.max(br).min(ivec(oe.o).add(oe.size));
                        break;
                    }
                    // invisible mapmodel
                default:
                    oe.other.add(id);
                    break;
            }

        }
        else if(c[i].ext && c[i].ext->ents)
        {
            octaentities &oe = *c[i].ext->ents;
            switch(e.type)
            {
                case ET_MAPMODEL:
                    if(loadmapmodel(e.attr2))
                    {
                        oe.mapmodels.removeobj(id);
                        if(va)
                        {
                            va->bbmin.x = -1;
                            if(oe.mapmodels.empty()) va->mapmodels.removeobj(&oe);
                        }
                        oe.bbmin = oe.bbmax = oe.o;
                        oe.bbmin.add(oe.size);
                        loopvj(oe.mapmodels)
                        {
                            extentity &e = *entities::getents()[oe.mapmodels[j]];
                            ivec eo, er;
                            if(getentboundingbox(e, eo, er))
                            {
                                oe.bbmin.min(eo);
                                oe.bbmax.max(er);
                            }
                        }
                        oe.bbmin.max(oe.o);
                        oe.bbmax.min(ivec(oe.o).add(oe.size));
                        break;
                    }
                    // invisible mapmodel
                default:
                    oe.other.removeobj(id);
                    break;
            }
            if(oe.mapmodels.empty() && oe.other.empty()) 
                freeoctaentities(c[i]);
        }
        if(c[i].ext && c[i].ext->ents) c[i].ext->ents->query = NULL;
        if(va && va!=lastva)
        {
            if(lastva)
            {
                if(va->bbmin.x < 0) lastva->bbmin.x = -1;
            }
            else if(flags&MODOE_UPDATEBB) updatevabb(va);
        }
    }
}

vector<int> outsideents;

static bool modifyoctaent(int flags, int id, extentity &e)
{
    if(flags&MODOE_ADD ? e.inoctanode : !e.inoctanode) return false;

    ivec o, r;
    if(!getentboundingbox(e, o, r)) return false;

    if(!insideworld(e.o)) 
    {
        int idx = outsideents.find(id);
        if(flags&MODOE_ADD)
        {
            if(idx < 0) outsideents.add(id);
        }
        else if(idx >= 0) outsideents.removeunordered(idx);
    }
    else
    {
        int leafsize = octaentsize, limit = max(r.x - o.x, max(r.y - o.y, r.z - o.z));
        while(leafsize < limit) leafsize *= 2;
        int diff = ~(leafsize-1) & ((o.x^r.x)|(o.y^r.y)|(o.z^r.z));
        if(diff && (limit > octaentsize/2 || diff < leafsize*2)) leafsize *= 2;
        modifyoctaentity(flags, id, e, worldroot, ivec(0, 0, 0), worldsize>>1, o, r, leafsize);
    }
    e.inoctanode = flags&MODOE_ADD ? 1 : 0;
    if(e.type == ET_LIGHT) clearlightcache(id);
    else if(e.type == ET_PARTICLES) clearparticleemitters();
    else if(flags&MODOE_LIGHTENT) lightent(e);
    return true;
}

static inline bool modifyoctaent(int flags, int id)
{
    vector<extentity *> &ents = entities::getents();
    return ents.inrange(id) && modifyoctaent(flags, id, *ents[id]);
}

static inline void addentity(int id)    { modifyoctaent(MODOE_ADD|MODOE_UPDATEBB|MODOE_LIGHTENT, id); }
static inline void removeentity(int id) { modifyoctaent(MODOE_UPDATEBB, id); }

void freeoctaentities(cube &c)
{
    if(!c.ext) return;
    if(entities::getents().length())
    {
        while(c.ext->ents && !c.ext->ents->mapmodels.empty()) removeentity(c.ext->ents->mapmodels.pop());
        while(c.ext->ents && !c.ext->ents->other.empty())     removeentity(c.ext->ents->other.pop());
    }
    if(c.ext->ents)
    {
        delete c.ext->ents;
        c.ext->ents = NULL;
    }
}

void entitiesinoctanodes()
{
    vector<extentity *> &ents = entities::getents();
    loopv(ents) modifyoctaent(MODOE_ADD, i, *ents[i]);
}

static inline void findents(octaentities &oe, int low, int high, bool notspawned, const vec &pos, const vec &radius, vector<int> &found)
{
    vector<extentity *> &ents = entities::getents();
    loopv(oe.other)
    {
        int id = oe.other[i];
        extentity &e = *ents[id];
        if(e.type >= low && e.type <= high && (e.spawned || notspawned) && vec(e.o).mul(radius).squaredlen() <= 1) found.add(id);
    }
}

static inline void findents(cube *c, const ivec &o, int size, const ivec &bo, const ivec &br, int low, int high, bool notspawned, const vec &pos, const vec &radius, vector<int> &found)
{
    loopoctabox(o, size, bo, br)
    {
        if(c[i].ext && c[i].ext->ents) findents(*c[i].ext->ents, low, high, notspawned, pos, radius, found);
        if(c[i].children && size > octaentsize) 
        {
            ivec co(i, o.x, o.y, o.z, size);
            findents(c[i].children, co, size>>1, bo, br, low, high, notspawned, pos, radius, found);
        }
    }
}

void findents(int low, int high, bool notspawned, const vec &pos, const vec &radius, vector<int> &found)
{
    vec invradius(1/radius.x, 1/radius.y, 1/radius.z);
    ivec bo = vec(pos).sub(radius).sub(1),
         br = vec(pos).add(radius).add(1);
    int diff = (bo.x^br.x) | (bo.y^br.y) | (bo.z^br.z) | octaentsize,
        scale = worldscale-1;
    if(diff&~((1<<scale)-1) || uint(bo.x|bo.y|bo.z|br.x|br.y|br.z) >= uint(worldsize))
    {
        findents(worldroot, ivec(0, 0, 0), 1<<scale, bo, br, low, high, notspawned, pos, invradius, found);
        return;
    }
    cube *c = &worldroot[octastep(bo.x, bo.y, bo.z, scale)];
    if(c->ext && c->ext->ents) findents(*c->ext->ents, low, high, notspawned, pos, invradius, found);
    scale--;
    while(c->children && !(diff&(1<<scale)))
    {
        c = &c->children[octastep(bo.x, bo.y, bo.z, scale)];
        if(c->ext && c->ext->ents) findents(*c->ext->ents, low, high, notspawned, pos, invradius, found);
        scale--;
    }
    if(c->children && 1<<scale >= octaentsize) findents(c->children, ivec(bo).mask(~((2<<scale)-1)), 1<<scale, bo, br, low, high, notspawned, pos, invradius, found);
}

char *entname(entity &e)
{
    static string fullentname;
    copystring(fullentname, entities::entname(e.type));
    const char *einfo = entities::entnameinfo(e);
    if(*einfo)
    {
        concatstring(fullentname, ": ");
        concatstring(fullentname, einfo);
    }
    return fullentname;
}

extern selinfo sel;
extern bool havesel;
int entlooplevel = 0;
int efocus = -1, enthover = -1, entorient = -1, oldhover = -1;
bool undonext = true;

VARF(entediting, 0, 0, 1, { if(!entediting) { entcancel(); efocus = enthover = -1; } });

bool noentedit()
{
    if(!editmode) { conoutf(CON_ERROR, "operation only allowed in edit mode"); return true; }
    return !entediting;
}

bool pointinsel(const selinfo &sel, const vec &o)
{
    return(o.x <= sel.o.x+sel.s.x*sel.grid
        && o.x >= sel.o.x
        && o.y <= sel.o.y+sel.s.y*sel.grid
        && o.y >= sel.o.y
        && o.z <= sel.o.z+sel.s.z*sel.grid
        && o.z >= sel.o.z);
}

vector<int> entgroup;

bool haveselent()
{
    return entgroup.length() > 0;
}

void entcancel()
{
    entgroup.shrink(0);
    game::editgizmoclear(); // Step 4: cancelsel also drops an NPC / mob gizmo target
}

void entadd(int id)
{
    undonext = true;
    entgroup.add(id);
    game::editgizmoclear(); // Step 4: an entity selection replaces an NPC / mob gizmo target
}

undoblock *newundoent()
{
    int numents = entgroup.length();
    if(numents <= 0) return NULL;
    undoblock *u = (undoblock *)new uchar[sizeof(undoblock) + numents*sizeof(undoent)];
    u->numents = numents;
    undoent *e = (undoent *)(u + 1);
    loopv(entgroup)
    {
        e->i = entgroup[i];
        e->e = *entities::getents()[entgroup[i]];
        e++;
    }
    return u;
}

void makeundoent()
{
    if(!undonext) return;
    undonext = false;
    oldhover = enthover;
    undoblock *u = newundoent();
    if(u) addundo(u);
}

void detachentity(extentity &e)
{
    if(!e.attached) return;
    e.attached->attached = NULL;
    e.attached = NULL;
}

VAR(attachradius, 1, 100, 1000);

void attachentity(extentity &e)
{
    switch(e.type)
    {
        case ET_SPOTLIGHT:
            break;

        default:
            if(e.type<ET_GAMESPECIFIC || !entities::mayattach(e)) return;
            break;
    }

    detachentity(e);

    vector<extentity *> &ents = entities::getents();
    int closest = -1;
    float closedist = 1e10f;
    loopv(ents)
    {
        extentity *a = ents[i];
        if(a->attached) continue;
        switch(e.type)
        {
            case ET_SPOTLIGHT: 
                if(a->type!=ET_LIGHT) continue; 
                break;

            default:
                if(e.type<ET_GAMESPECIFIC || !entities::attachent(e, *a)) continue;
                break;
        }
        float dist = e.o.dist(a->o);
        if(dist < closedist)
        {
            closest = i;
            closedist = dist;
        }
    }
    if(closedist>attachradius) return;
    e.attached = ents[closest];
    ents[closest]->attached = &e;
}

void attachentities()
{
    vector<extentity *> &ents = entities::getents();
    loopv(ents) attachentity(*ents[i]);
}

// convenience macros implicitly define:
// e         entity, currently edited ent
// n         int,    index to currently edited ent
#define addimplicit(f)    { if(entgroup.empty() && enthover>=0) { entadd(enthover); undonext = (enthover != oldhover); f; entgroup.drop(); } else f; }
#define entfocusv(i, f, v){ int n = efocus = (i); if(n>=0) { extentity &e = *v[n]; f; } }
#define entfocus(i, f)    entfocusv(i, f, entities::getents())
#define enteditv(i, f, v) \
{ \
    entfocusv(i, \
    { \
        int oldtype = e.type; \
        removeentity(n);  \
        f; \
        if(oldtype!=e.type) detachentity(e); \
        if(e.type!=ET_EMPTY) { addentity(n); if(oldtype!=e.type) attachentity(e); } \
        entities::editent(n, true); \
    }, v); \
}
#define entedit(i, f)   enteditv(i, f, entities::getents())
#define addgroup(exp)   { vector<extentity *> &ents = entities::getents(); loopv(ents) entfocusv(i, if(exp) entadd(n), ents); }
#define setgroup(exp)   { entcancel(); addgroup(exp); }
#define groupeditloop(f){ vector<extentity *> &ents = entities::getents(); entlooplevel++; int _ = efocus; loopv(entgroup) enteditv(entgroup[i], f, ents); efocus = _; entlooplevel--; }
#define groupeditpure(f){ if(entlooplevel>0) { entedit(efocus, f); } else groupeditloop(f); }
#define groupeditundo(f){ makeundoent(); groupeditpure(f); }
#define groupedit(f)    { addimplicit(groupeditundo(f)); }

vec getselpos()
{
    vector<extentity *> &ents = entities::getents();
    if(entgroup.length() && ents.inrange(entgroup[0])) return ents[entgroup[0]]->o;
    if(ents.inrange(enthover)) return ents[enthover]->o;
    return sel.o.tovec();
}

undoblock *copyundoents(undoblock *u)
{
    entcancel();
    undoent *e = u->ents();
    loopi(u->numents)
        entadd(e[i].i);
    undoblock *c = newundoent();
    loopi(u->numents) if(e[i].e.type==ET_EMPTY)
    entgroup.removeobj(e[i].i);
    return c;
}

void pasteundoents(undoblock *u)
{
    undoent *ue = u->ents();
    loopi(u->numents)
        entedit(ue[i].i, (entity &)e = ue[i].e);
}

void entflip()
{
    if(noentedit()) return;
    int d = dimension(sel.orient);
    float mid = sel.s[d]*sel.grid/2+sel.o[d];
    groupeditundo(e.o[d] -= (e.o[d]-mid)*2);
}

void entrotate(int *cw)
{
    if(noentedit()) return;
    int d = dimension(sel.orient);
    int dd = (*cw<0) == dimcoord(sel.orient) ? R[d] : C[d];
    float mid = sel.s[dd]*sel.grid/2+sel.o[dd];
    vec s(sel.o.v);
    groupeditundo(
        e.o[dd] -= (e.o[dd]-mid)*2;
        e.o.sub(s);
        swap(e.o[R[d]], e.o[C[d]]);
        e.o.add(s);
    );
}

void entselectionbox(const entity &e, vec &eo, vec &es) 
{
    model *m = NULL;
    const char *mname = entities::entmodel(e);
    if(mname && (m = loadmodel(mname)))
    {   
        m->collisionbox(eo, es);
        if(es.x > es.y) es.y = es.x; else es.x = es.y; // square
        es.z = (es.z + eo.z + 1 + entselradius)/2; // enclose ent radius box and model box
        eo.x += e.o.x;
        eo.y += e.o.y;
        eo.z = e.o.z - entselradius + es.z;
    } 
    else if(e.type == ET_MAPMODEL && (m = loadmapmodel(e.attr2)))
    {
        mmcollisionbox(e, m, eo, es);
        es.max(entselradius);
        eo.add(e.o);
    }   
    else
    {
        es = vec(entselradius);
        eo = e.o;
    }    
    eo.sub(es);
    es.mul(2);
}

VAR(entselsnap, 0, 0, 1);
VAR(entmovingshadow, 0, 1, 1);

extern void boxs(int orient, vec o, const vec &s);
extern void boxs3D(const vec &o, vec s, int g);
extern bool editmoveplane(const vec &o, const vec &ray, int d, float off, vec &handle, vec &dest, bool first);

int entmoving = 0;
// --- MMO editor: 3D transform gizmo (Dec 3, 2026) ---
// Axes (X red, Y green, Z blue) + a yaw ring on the selected entity.
// Drawn in renderentselection, picked once per frame by gizmohover
// (called from rendereditcursor), dragged inside entdrag() where it
// takes precedence over the orient-plane drag while a gizmo part is
// hovered or latched. Toggle with the `gizmo` VAR (MMO tab).
VAR(gizmo, 0, 1, 1);
VAR(gizmosnapground, 0, 0, 1);
// MMO editor layer visibility (MMO tab). Spawners gates the NPC/mob
// edit-mode render (step 4); the rest gate here / in the renderers.
VAR(layerprops, 0, 1, 1);
VAR(layerwaypoints, 0, 1, 1);
VAR(layergeometry, 0, 1, 1);
VAR(layerspawners, 0, 1, 1);
// MMO editor scatter brush (MMO tab).
VAR(scattermodel, 0, 27, 1024); // default 27 = vegetation/tree00 (slots 0-26 reference models missing from this tree)
VAR(scattercount, 1, 12, 64);
VAR(scatterradius, 8, 64, 512);
VAR(scatterminspace, 0, 8, 64);
VAR(scatterslope, 0, 24, 256); // Terrain3D phase 5: max floor height delta over 8u, 0 = any slope
int gizmohit = -1;       // hovered gizmo part: -1 none, 0 X, 1 Y, 2 Z, 3 yaw ring
int gizmodragaxis = -1;  // latched axis for the current drag
static float gizmo_prev = 0;      // previous axis param / ring angle (incremental drag)
static vec gizmo_origin0;           // gizmo origin latched at drag start (FIXED: the axis is
                                    // measured from here, not the moving origin, or the drag
                                    // oscillates - the entity chasing its own axis param)
static float gizmo_accum = 0;     // fractional remainder for grid-snapped drags
static float gizmo_yawaccum = 0;  // fractional remainder for yaw drags

// Distance-scaled gizmo length: roughly constant on screen.
static float gizmolen(const vec &o, const vec &origin)
{
    return clamp(origin.dist(o)*0.18f, 24.0f, 128.0f);
}

static float gizmopicktol(float len)
{
    return clamp(len*0.2f, 4.0f, 12.0f);
}

// Closest approach between the camera ray (origin o, unit dir ray) and
// the axis line (origin, unit dir a). False if parallel. Sets t (axis
// param of the closest point), s (ray param) and dist (gap).
static bool gizmo_axis_closest(const vec &o, const vec &ray, const vec &origin, const vec &a, float &t, float &s, float &dist)
{
    vec w0 = vec(o).sub(origin);
    float b = ray.dot(a), d = ray.dot(w0), e = a.dot(w0);
    float denom = 1 - b*b;
    if(fabs(denom) < 1e-6f) return false;
    t = (e - b*d)/denom;
    s = b*t - d;
    vec pr = vec(ray).mul(s).add(o);
    vec pa = vec(a).mul(t).add(origin);
    dist = pr.dist(pa);
    return s > 0;
}

// Angle (degrees) of the camera ray's hit on the yaw-ring plane
// (z = origin.z), or -1e9f if the ray is (near-)parallel to the plane.
static float gizmo_ring_angle(const vec &o, const vec &ray, const vec &origin)
{
    if(fabs(ray.z) < 0.05f) return -1e9f;
    float s = (origin.z - o.z)/ray.z;
    if(s <= 0) return -1e9f;
    vec p = vec(ray).mul(s).add(o);
    return atan2(p.y - origin.y, p.x - origin.x)/RAD;
}

// Pick the gizmo part under the camera ray. Called once per frame from
// rendereditcursor (edit mode, no drag in progress). Returns the part
// id (also stored in gizmohit for the draw + drag latch).
int gizmohover(const vec &o, const vec &ray)
{
    gizmohit = -1;
    if(!gizmo) return -1;
    if(!entmoving) gizmodragaxis = -1;
    vec origin;
    // Step 4 (Dec 3, 2026): the gizmo can sit on a game target (an NPC or
    // a mob spawn point) instead of the entity selection. The game owns
    // that target (npcpick); the engine asks for its origin first.
    bool gametarget = game::editgizmoorigin(origin);
    if(!gametarget && !haveselent()) return -1;
    if(!gametarget) entfocus(entgroup.last(), origin = e.o);
    float len = gizmolen(o, origin);
    float tol = gizmopicktol(len);
    float best = 1e16f;
    static const vec axes[3] = { vec(1, 0, 0), vec(0, 1, 0), vec(0, 0, 1) };
    loopi(3)
    {
        float t = 0, s = 0, dist = 0;
        if(gizmo_axis_closest(o, ray, origin, axes[i], t, s, dist) && t >= 0 && t <= len && dist < tol && s < best)
        {
            best = s;
            gizmohit = i;
        }
    }
    // Yaw ring: horizontal circle at origin.z, radius len*0.75.
    // Only mapmodels carry a yaw (attr1), so only they get a ring;
    // NPCs carry a yaw too (game target), mob spawn points do not.
    bool canyaw = gametarget ? game::editgizmocanyaw() : false;
    if(!gametarget) entfocus(entgroup.last(), canyaw = (e.type == ET_MAPMODEL));
    if(canyaw && fabs(ray.z) > 0.05f)
    {
        float ringr = len*0.75f;
        float s = (origin.z - o.z)/ray.z;
        if(s > 0 && s < best)
        {
            vec p = vec(ray).mul(s).add(o);
            float d = sqrtf((p.x-origin.x)*(p.x-origin.x) + (p.y-origin.y)*(p.y-origin.y));
            if(fabs(d - ringr) < tol)
            {
                best = s;
                gizmohit = 3;
            }
        }
    }
    return gizmohit;
}

void entdrag(const vec &ray)
{
    if(noentedit()) return;
    // Step 4: a game target (NPC / mob spawn) is a valid gizmo subject
    // with no entity selection at all.
    vec gameorigin;
    bool gametarget = gizmo && game::editgizmoorigin(gameorigin);
    if(!gametarget && !haveselent()) return;
    // --- MMO gizmo drag: takes precedence while a gizmo part is hovered/latched ---
    if(gizmo && (gizmodragaxis >= 0 || (entmoving == 1 && gizmohit >= 0)))
    {
        vec origin;
        if(gametarget) origin = gameorigin;
        else entfocus(entgroup.last(), origin = e.o);
        if(entmoving == 1)
        {
            if(gizmodragaxis < 0) gizmodragaxis = gizmohit;
            if(!gametarget) makeundoent();
            gizmo_origin0 = origin;
            if(gizmodragaxis < 3)
            {
                static const vec axes[3] = { vec(1, 0, 0), vec(0, 1, 0), vec(0, 0, 1) };
                float t = 0, s = 0, dist = 0;
                if(gizmo_axis_closest(player->o, ray, gizmo_origin0, axes[gizmodragaxis], t, s, dist)) gizmo_prev = t;
            }
            else
            {
                float ang = gizmo_ring_angle(player->o, ray, gizmo_origin0);
                if(ang > -1e8f) gizmo_prev = ang;
            }
            gizmo_accum = 0;
            gizmo_yawaccum = 0;
        }
        if(gizmodragaxis < 3)
        {
            static const vec axes[3] = { vec(1, 0, 0), vec(0, 1, 0), vec(0, 0, 1) };
            float t = 0, s = 0, dist = 0;
            if(gizmo_axis_closest(player->o, ray, gizmo_origin0, axes[gizmodragaxis], t, s, dist))
            {
                float dt = t - gizmo_prev;
                gizmo_prev = t;
                gizmo_accum += dt;
                float grid = entselsnap ? sel.grid : 0;
                float apply = 0;
                if(grid > 0) { apply = floorf(gizmo_accum/grid)*grid; gizmo_accum -= apply; }
                else { apply = gizmo_accum; gizmo_accum = 0; }
                if(apply != 0)
                {
                    int ax = gizmodragaxis;
                    if(gametarget) game::editgizmove(ax, apply);
                    else groupeditpure(e.o[ax] += apply; if(gizmosnapground && ax != 2) dropenttofloor(&e));
                }
            }
        }
        else
        {
            float ang = gizmo_ring_angle(player->o, ray, gizmo_origin0);
            if(ang > -1e8f)
            {
                float dang = ang - gizmo_prev;
                while(dang > 180) dang -= 360;
                while(dang < -180) dang += 360;
                gizmo_prev = ang;
                gizmo_yawaccum += dang;
                float step = entselsnap ? floorf(gizmo_yawaccum/15)*15 : gizmo_yawaccum;
                int istep = (int)floorf(step);
                if(istep != 0)
                {
                    gizmo_yawaccum -= istep;
                    if(gametarget) game::editgizmoyaw(istep);
                    else groupeditpure(if(e.type == ET_MAPMODEL) { e.attr1 += istep; if(e.attr1 >= 360) e.attr1 -= 360; if(e.attr1 < 0) e.attr1 += 360; });
                }
            }
        }
        entmoving = 2;
        return;
    }
    if(!haveselent()) return; // game target only: no orient-plane drag

    float r = 0, c = 0;
    static vec v, handle;
    vec eo, es;
    int d = dimension(entorient),
        dc= dimcoord(entorient);

    entfocus(entgroup.last(),        
        entselectionbox(e, eo, es);

        if(!editmoveplane(e.o, ray, d, eo[d] + (dc ? es[d] : 0), handle, v, entmoving==1))
            return;        

        ivec g(v);
        int z = g[d]&(~(sel.grid-1));
        g.add(sel.grid/2).mask(~(sel.grid-1));
        g[d] = z;
        
        r = (entselsnap ? g[R[d]] : v[R[d]]) - e.o[R[d]];
        c = (entselsnap ? g[C[d]] : v[C[d]]) - e.o[C[d]];       
    );

    if(entmoving==1) makeundoent();
    groupeditpure(e.o[R[d]] += r; e.o[C[d]] += c);
    entmoving = 2;
}

VAR(showentradius, 0, 1, 1);

void renderentring(const extentity &e, float radius, int axis)
{
    if(radius <= 0) return;
    glBegin(GL_LINE_LOOP);
    loopi(15)
    {
        vec p(e.o);
        const vec2 &sc = sincos360[i*(360/15)];
        p[axis>=2 ? 1 : 0] += radius*sc.x;
        p[axis>=1 ? 2 : 1] += radius*sc.y;
        glVertex3fv(p.v);
    }
    glEnd();
}

void renderentsphere(const extentity &e, float radius)
{
    if(radius <= 0) return;
    loopk(3) renderentring(e, radius, k);
}

void renderentattachment(const extentity &e)
{
    if(!e.attached) return;
    glBegin(GL_LINES);
    glVertex3fv(e.o.v);
    glVertex3fv(e.attached->o.v);
    glEnd();
}

void renderentarrow(const extentity &e, const vec &dir, float radius)
{
    if(radius <= 0) return;
    float arrowsize = min(radius/8, 0.5f);
    vec target = vec(dir).mul(radius).add(e.o), arrowbase = vec(dir).mul(radius - arrowsize).add(e.o), spoke;
    spoke.orthogonal(dir);
    spoke.normalize();
    spoke.mul(arrowsize);
    glBegin(GL_LINES);
    glVertex3fv(e.o.v);
    glVertex3fv(target.v);
    glEnd();
    glBegin(GL_TRIANGLE_FAN);
    glVertex3fv(target.v);
    loopi(5)
    {
        vec p(spoke);
        p.rotate(2*M_PI*i/4.0f, dir);
        p.add(arrowbase);
        glVertex3fv(p.v);
    }
    glEnd();
}

void renderentcone(const extentity &e, const vec &dir, float radius, float angle)
{
    if(radius <= 0) return;
    vec spot = vec(dir).mul(radius*cosf(angle*RAD)).add(e.o), spoke;
    spoke.orthogonal(dir);
    spoke.normalize();
    spoke.mul(radius*sinf(angle*RAD));
    glBegin(GL_LINES);
    loopi(8)
    {
        vec p(spoke);
        p.rotate(2*M_PI*i/8.0f, dir);
        p.add(spot);
        glVertex3fv(e.o.v);
        glVertex3fv(p.v);
    }
    glEnd();
    glBegin(GL_LINE_LOOP);
    loopi(8)
    {
        vec p(spoke);
        p.rotate(2*M_PI*i/8.0f, dir);
        p.add(spot);
        glVertex3fv(p.v);
    }
    glEnd();
}

void renderentradius(extentity &e, bool color)
{
    switch(e.type)
    {
        case ET_LIGHT:
            if(color) glColor3f(e.attr2/255.0f, e.attr3/255.0f, e.attr4/255.0f);
            renderentsphere(e, e.attr1);
            break;

        case ET_SPOTLIGHT:
            if(e.attached)
            {
                if(color) glColor3f(0, 1, 1);
                float radius = e.attached->attr1;
                if(!radius) radius = 2*e.o.dist(e.attached->o);
                vec dir = vec(e.o).sub(e.attached->o).normalize();
                float angle = clamp(int(e.attr1), 1, 89);
                renderentattachment(e);
                renderentcone(*e.attached, dir, radius, angle); 
            }
            break;

        case ET_SOUND:
            if(color) glColor3f(0, 1, 1);
            renderentsphere(e, e.attr2);
            break;

        case ET_ENVMAP:
        {
            extern int envmapradius;
            if(color) glColor3f(0, 1, 1);
            renderentsphere(e, e.attr1 ? max(0, min(10000, int(e.attr1))) : envmapradius);
            break;
        }

        case ET_MAPMODEL:
        case ET_PLAYERSTART:
        {
            if(color) glColor3f(0, 1, 1);
            entities::entradius(e, color);
            vec dir;
            vecfromyawpitch(e.attr1, 0, 1, 0, dir);
            renderentarrow(e, dir, 4);
            break;
        }
        case ET_PARTICLES:
        {
            if(e.attr1!=80) return;
            renderentsphere(e, e.attr2);
            break;
        }

        default:
            if(e.type>=ET_GAMESPECIFIC) 
            {
                if(color) glColor3f(0, 1, 1);
                entities::entradius(e, color);
            }
            break;
    }
}

void renderentselection(const vec &o, const vec &ray, bool entmoving)
{   
    if(noentedit()) return;
    vec eo, es;

    glColor3ub(0, 40, 0);
    loopv(entgroup) entfocus(entgroup[i],     
        entselectionbox(e, eo, es);
        boxs3D(eo, es, 1);
    );

    if(enthover >= 0)
    {
        entfocus(enthover, entselectionbox(e, eo, es)); // also ensures enthover is back in focus
        boxs3D(eo, es, 1);
        if(entmoving && entmovingshadow==1)
        {
            vec a, b;
            glColor3ub(20, 20, 20);
            (a = eo).x = eo.x - fmod(eo.x, worldsize); (b = es).x = a.x + worldsize; boxs3D(a, b, 1);  
            (a = eo).y = eo.y - fmod(eo.y, worldsize); (b = es).y = a.x + worldsize; boxs3D(a, b, 1);  
            (a = eo).z = eo.z - fmod(eo.z, worldsize); (b = es).z = a.x + worldsize; boxs3D(a, b, 1);
        }
        glColor3ub(150,0,0);
        glLineWidth(5);
        boxs(entorient, eo, es);
        glLineWidth(1);
    }

    if(showentradius && (entgroup.length() || enthover >= 0))
    {
        glDepthFunc(GL_GREATER);
        glColor3f(0.25f, 0.25f, 0.25f);
        loopv(entgroup) entfocus(entgroup[i], renderentradius(e, false));
        if(enthover>=0) entfocus(enthover, renderentradius(e, false));
        glDepthFunc(GL_LESS);
        loopv(entgroup) entfocus(entgroup[i], renderentradius(e, true));
        if(enthover>=0) entfocus(enthover, renderentradius(e, true));
    }
    // --- MMO gizmo: axes + yaw ring on the selection (drawn on top) ---
    // Step 4: also drawn on a game target (NPC / mob spawn) with no
    // entity selection. The game target's origin comes from the game.
    vec gizmoorigin;
    bool gametarget = gizmo && game::editgizmoorigin(gizmoorigin);
    if((gizmo && haveselent()) || gametarget)
    {
        vec origin;
        if(gametarget) origin = gizmoorigin;
        else entfocus(entgroup.last(), origin = e.o);
        float len = gizmolen(o, origin);
        float tip = len*0.08f;
        static const vec axes[3] = { vec(1, 0, 0), vec(0, 1, 0), vec(0, 0, 1) };
        static const vec colors[3] = { vec(1, 0.25f, 0.25f), vec(0.25f, 1, 0.25f), vec(0.35f, 0.55f, 1) };
        glDisable(GL_DEPTH_TEST);
        loopi(3)
        {
            bool hot = (gizmohit == i);
            glColor3f(colors[i].x, colors[i].y, colors[i].z);
            glLineWidth(hot ? 3 : 2);
            vec end = vec(axes[i]).mul(len).add(origin);
            glBegin(GL_LINES);
            glVertex3fv(origin.v);
            glVertex3fv(end.v);
            glEnd();
            vec bo = vec(end).sub(tip/2);
            boxs3D(bo, vec(tip), 1);
        }
        bool canyaw = gametarget ? game::editgizmocanyaw() : false;
        if(!gametarget) entfocus(entgroup.last(), canyaw = (e.type == ET_MAPMODEL));
        if(canyaw)
        {
            float ringr = len*0.75f;
            if(gizmohit == 3) { glColor3f(1, 1, 0.6f); glLineWidth(3); }
            else { glColor3f(1, 1, 0.2f); glLineWidth(2); }
            glBegin(GL_LINE_LOOP);
            loopj(24)
            {
                float a = j*(360.0f/24)*RAD;
                vec p(origin.x + ringr*cosf(a), origin.y + ringr*sinf(a), origin.z + 1);
                glVertex3fv(p.v);
            }
            glEnd();
        }
        glLineWidth(1);
        glEnable(GL_DEPTH_TEST);
    }
}

bool enttoggle(int id)
{
    undonext = true;
    int i = entgroup.find(id);
    if(i < 0)
        entadd(id);
    else
        entgroup.remove(i);
    return i < 0;
}

bool hoveringonent(int ent, int orient)
{
    if(noentedit()) return false;
    entorient = orient;
    if((efocus = enthover = ent) >= 0)
        return true;
    efocus   = entgroup.empty() ? -1 : entgroup.last();
    enthover = -1;
    return false;
}

VAR(entitysurf, 0, 0, 1);

ICOMMAND(entadd, "", (),
{
    if(enthover >= 0 && !noentedit())
    {
        if(entgroup.find(enthover) < 0) entadd(enthover);
        if(entmoving > 1) entmoving = 1;
    }
});

ICOMMAND(enttoggle, "", (),
{
    if(enthover < 0 || noentedit() || !enttoggle(enthover)) { entmoving = 0; intret(0); }
    else { if(entmoving > 1) entmoving = 1; intret(1); }
});

ICOMMAND(entmoving, "b", (int *n),
{
    if(*n >= 0)
    {
        // Step 4: a gizmo drag on a game target (NPC / mob spawn) needs no
        // map entity under the cursor - the axis hover alone latches it.
        vec go;
        if(*n && gizmohit >= 0 && game::editgizmoorigin(go)) entmoving = 1;
        else if(!*n || enthover < 0 || noentedit()) entmoving = 0;
        else
        {
            if(entgroup.find(enthover) < 0) { entadd(enthover); entmoving = 1; }
            else if(!entmoving) entmoving = 1;
        }
    }
    intret(entmoving);
});

void entpush(int *dir)
{
    if(noentedit()) return;
    int d = dimension(entorient);
    int s = dimcoord(entorient) ? -*dir : *dir;
    if(entmoving) 
    {
        groupeditpure(e.o[d] += float(s*sel.grid)); // editdrag supplies the undo
    }
    else 
        groupedit(e.o[d] += float(s*sel.grid));
    if(entitysurf==1)
    {
        player->o[d] += float(s*sel.grid);
        player->resetinterp();
    }
}

VAR(entautoviewdist, 0, 25, 100);
void entautoview(int *dir) 
{
    if(!haveselent()) return;
    static int s = 0;
    vec v(player->o);
    v.sub(worldpos);
    v.normalize();
    v.mul(entautoviewdist);
    int t = s + *dir;
    s = abs(t) % entgroup.length();
    if(t<0 && s>0) s = entgroup.length() - s;
    entfocus(entgroup[s],
        v.add(e.o);
        player->o = v;
        player->resetinterp();
    );
}

COMMAND(entautoview, "i");
COMMAND(entflip, "");
COMMAND(entrotate, "i");
COMMAND(entpush, "i");

void delent()
{
    if(noentedit()) return;
    groupedit(e.type = ET_EMPTY;);
    entcancel();
}

int findtype(char *what)
{
    for(int i = 0; *entities::entname(i); i++) if(strcmp(what, entities::entname(i))==0) return i;
    conoutf(CON_ERROR, "unknown entity type \"%s\"", what);
    return ET_EMPTY;
}

VAR(entdrop, 0, 2, 3);

bool dropentity(entity &e, int drop = -1)
{
    vec radius(4.0f, 4.0f, 4.0f);
    if(drop<0) drop = entdrop;
    if(e.type == ET_MAPMODEL)
    {
        model *m = loadmapmodel(e.attr2);
        if(m)
        {
            vec center;
            mmboundbox(e, m, center, radius);
            radius.x += fabs(center.x);
            radius.y += fabs(center.y);
        }
        radius.z = 0.0f;
    }
    switch(drop)
    {
    case 1:
        if(e.type != ET_LIGHT && e.type != ET_SPOTLIGHT)
            dropenttofloor(&e);
        break;
    case 2:
    case 3:
        int cx = 0, cy = 0;
        if(sel.cxs == 1 && sel.cys == 1)
        {
            cx = (sel.cx ? 1 : -1) * sel.grid / 2;
            cy = (sel.cy ? 1 : -1) * sel.grid / 2;
        }
        e.o = sel.o.tovec();
        int d = dimension(sel.orient), dc = dimcoord(sel.orient);
        e.o[R[d]] += sel.grid / 2 + cx;
        e.o[C[d]] += sel.grid / 2 + cy;
        if(!dc)
            e.o[D[d]] -= radius[D[d]];
        else
            e.o[D[d]] += sel.grid + radius[D[d]];

        if(drop == 3)
            dropenttofloor(&e);
        break;
    }
    return true;
}

void dropent()
{
    if(noentedit()) return;
    groupedit(dropentity(e));
}

void attachent()
{
    if(noentedit()) return;
    groupedit(attachentity(e));
}

COMMAND(attachent, "");

static int keepents = 0;

extentity *newentity(bool local, const vec &o, int type, int v1, int v2, int v3, int v4, int v5, int &idx)
{
    vector<extentity *> &ents = entities::getents();
    if(local)
    {
        idx = -1;
        for(int i = keepents; i < ents.length(); i++) if(ents[i]->type == ET_EMPTY) { idx = i; break; }
        if(idx < 0 && ents.length() >= MAXENTS) { conoutf("too many entities"); return NULL; }
    }
    else while(ents.length() < idx) ents.add(entities::newentity())->type = ET_EMPTY;
    extentity &e = *entities::newentity();
    e.o = o;
    e.attr1 = v1;
    e.attr2 = v2;
    e.attr3 = v3;
    e.attr4 = v4;
    e.attr5 = v5;
    e.type = type;
    e.reserved = 0;
    e.spawned = false;
    e.inoctanode = false;
    e.light.color = vec(1, 1, 1);
    e.light.dir = vec(0, 0, 1);
    if(local)
    {
        switch(type)
        {
                case ET_MAPMODEL:
                case ET_PLAYERSTART:
                    e.attr5 = e.attr4;
                    e.attr4 = e.attr3;
                    e.attr3 = e.attr2;
                    e.attr2 = e.attr1;
                    e.attr1 = (int)camera1->yaw;
                    break;
        }
        entities::fixentity(e);
    }
    if(ents.inrange(idx)) { entities::deleteentity(ents[idx]); ents[idx] = &e; }
    else { idx = ents.length(); ents.add(&e); }
    return &e;
}

void newentity(int type, int a1, int a2, int a3, int a4, int a5)
{
    int idx;
    extentity *t = newentity(true, player->o, type, a1, a2, a3, a4, a5, idx);
    if(!t) return;
    dropentity(*t);
    t->type = ET_EMPTY;
    enttoggle(idx);
    makeundoent();
    entedit(idx, e.type = type);
}

void newent(char *what, int *a1, int *a2, int *a3, int *a4, int *a5)
{
    if(noentedit()) return;
    int type = findtype(what);
    if(type != ET_EMPTY)
        newentity(type, *a1, *a2, *a3, *a4, *a5);
}

int entcopygrid;
vector<entity> entcopybuf;

void entcopy()
{
    if(noentedit()) return;
    entcopygrid = sel.grid;
    entcopybuf.shrink(0);
    loopv(entgroup) 
        entfocus(entgroup[i], entcopybuf.add(e).o.sub(sel.o.tovec()));
}

void entpaste()
{
    if(noentedit()) return;
    if(entcopybuf.length()==0) return;
    entcancel();
    float m = float(sel.grid)/float(entcopygrid);
    loopv(entcopybuf)
    {
        entity &c = entcopybuf[i];
        vec o(c.o);
        o.mul(m).add(sel.o.tovec());
        int idx;
        extentity *e = newentity(true, o, ET_EMPTY, c.attr1, c.attr2, c.attr3, c.attr4, c.attr5, idx);
        if(!e) continue;
        entadd(idx);
        keepents = max(keepents, idx+1);
    }
    keepents = 0;
    int j = 0;
    groupeditundo(e.type = entcopybuf[j++].type;);
}


// Read the gizmo pick result (for testing / debugging): -1 none,
// 0 X, 1 Y, 2 Z, 3 yaw ring.
ICOMMAND(gizmopick, "", (), { intret(gizmohit); });

// Print the focused entity position (for testing / debugging).
ICOMMAND(entpos, "", (), { entfocus(efocus, conoutf("entpos: %.1f %.1f %.1f", e.o.x, e.o.y, e.o.z)); });

// MMO editor: prop scatter / foliage brush (Dec 3, 2026). Places
// scattercount mapmodels (slot scattermodel) at random positions in a
// disc of radius scatterradius around the player, random yaw, min
// spacing scatterminspace, dropped to the floor. One undo undoes the
// whole scatter. Scale variance is NOT applied: rendermodel has no
// per-instance scale (model->scale is per-model), so a 0.85-1.15x
// variance needs a render-path change first.
ICOMMAND(scatter, "", (),
{
    if(noentedit()) return;
    if(!loadmapmodel(scattermodel)) { conoutf(CON_ERROR, "scatter: no mapmodel in slot %d", scattermodel); return; }
    entcancel();
    vec center = player->o;
    vector<vec> placed;
    int done = 0;
    loopi(scattercount)
    {
        vec pos;
        bool ok = false;
        loopj(8)
        {
            float ang = rnd(360)*RAD;
            float r = sqrtf(rnd(1000)/1000.0f)*scatterradius;
            pos = vec(center.x + cosf(ang)*r, center.y + sinf(ang)*r, center.z);
            ok = true;
            loopv(placed) if(placed[i].dist(pos) < scatterminspace) { ok = false; break; }
            if(ok && scatterslope > 0) // reject steep ground: floor height delta over 8u
            {
                vec top(pos.x, pos.y, pos.z + 512);
                float h0 = 512 - raycube(top, vec(0,0,-1), 1024);
                float hx = 512 - raycube(vec(pos.x+8, pos.y, pos.z+512), vec(0,0,-1), 1024);
                float hy = 512 - raycube(vec(pos.x, pos.y+8, pos.z+512), vec(0,0,-1), 1024);
                if(fabsf(hx-h0) > scatterslope || fabsf(hy-h0) > scatterslope) ok = false;
            }
            if(ok) break;
        }
        if(!ok) continue;
        int idx = -1;
        extentity *e = newentity(true, pos, ET_MAPMODEL, scattermodel, 0, 0, 0, 0, idx);
        if(!e) continue;
        e->attr1 = rnd(360);
        dropenttofloor(e);
        e->type = ET_EMPTY; // undo snapshot sees an empty slot (see newentity)
        entadd(idx);
        placed.add(pos);
        done++;
    }
    if(done > 0)
    {
        makeundoent();
        groupeditpure(e.type = ET_MAPMODEL;);
        conoutf("scattered %d mapmodels (slot %d)", done, scattermodel);
    }
    else conoutf(CON_WARN, "scatter: no placement fit (radius %d, spacing %d)", scatterradius, scatterminspace);
});

COMMAND(newent, "siiiii");
COMMAND(delent, "");
COMMAND(dropent, "");
COMMAND(entcopy, "");
COMMAND(entpaste, "");

void entset(char *what, int *a1, int *a2, int *a3, int *a4, int *a5)
{
    if(noentedit()) return;
    int type = findtype(what);
    if(type != ET_EMPTY)
        groupedit(e.type=type;
                  e.attr1=*a1;
                  e.attr2=*a2;
                  e.attr3=*a3;
                  e.attr4=*a4;
                  e.attr5=*a5);
}

void printent(extentity &e, char *buf)
{
    switch(e.type)
    {
        case ET_PARTICLES:
            if(printparticles(e, buf)) return; 
            break;
 
        default:
            if(e.type >= ET_GAMESPECIFIC && entities::printent(e, buf)) return;
            break;
    }
    formatstring(buf)("%s %d %d %d %d %d", entities::entname(e.type), e.attr1, e.attr2, e.attr3, e.attr4, e.attr5);
}

void nearestent()
{
    if(noentedit()) return;
    int closest = -1;
    float closedist = 1e16f;
    vector<extentity *> &ents = entities::getents();
    loopv(ents)
    {
        extentity &e = *ents[i];
        if(e.type == ET_EMPTY) continue;
        float dist = e.o.dist(player->o);
        if(dist < closedist)
        {
            closest = i;
            closedist = dist;
        }
    }
    if(closest >= 0) entadd(closest);
}    
            
ICOMMAND(enthavesel,"",  (), addimplicit(intret(entgroup.length())));
ICOMMAND(entselect, "e", (uint *body), if(!noentedit()) addgroup(e.type != ET_EMPTY && entgroup.find(n)<0 && executebool(body)));
ICOMMAND(entloop,   "e", (uint *body), if(!noentedit()) addimplicit(groupeditloop(((void)e, execute(body)))));
ICOMMAND(insel,     "",  (), entfocus(efocus, intret(pointinsel(sel, e.o))));
ICOMMAND(entget,    "",  (), entfocus(efocus, string s; printent(e, s); result(s)));
ICOMMAND(entindex,  "",  (), intret(efocus));
COMMAND(entset, "siiiii");
COMMAND(nearestent, "");

void enttype(char *type, int *numargs)
{
    if(*numargs >= 1)
    {
        int typeidx = findtype(type);        
        if(typeidx != ET_EMPTY) groupedit(e.type = typeidx);
    }    
    else entfocus(efocus,
    {
        result(entities::entname(e.type));
    })
}

void entattr(int *attr, int *val, int *numargs)
{
    if(*numargs >= 2)
    {
        if(*attr >= 0 && *attr <= 4)
            groupedit(
                switch(*attr)
                {
                    case 0: e.attr1 = *val; break;
                    case 1: e.attr2 = *val; break;
                    case 2: e.attr3 = *val; break;
                    case 3: e.attr4 = *val; break;
                    case 4: e.attr5 = *val; break;
                }
            );        
    }
    else entfocus(efocus,
    {
        switch(*attr)
        {
            case 0: intret(e.attr1); break;
            case 1: intret(e.attr2); break;
            case 2: intret(e.attr3); break;
            case 3: intret(e.attr4); break;
            case 4: intret(e.attr5); break;
        }
    });
}

COMMAND(enttype, "sN");
COMMAND(entattr, "iiN");

int findentity(int type, int index, int attr1, int attr2)
{
    const vector<extentity *> &ents = entities::getents();
    if(index > ents.length()) index = ents.length();
    else for(int i = index; i<ents.length(); i++) 
    {
        extentity &e = *ents[i];
        if(e.type==type && (attr1<0 || e.attr1==attr1) && (attr2<0 || e.attr2==attr2))
            return i;
    }
    loopj(index)
    {
        extentity &e = *ents[j];
        if(e.type==type && (attr1<0 || e.attr1==attr1) && (attr2<0 || e.attr2==attr2))
            return j;
    }
    return -1;
}

struct AvailableSpot
{
    vec o;
    float yaw;
    float closestPlayer;
    AvailableSpot(vec o, float yaw) : o(o), yaw(yaw), closestPlayer(999999)
    {
    }
    AvailableSpot(const AvailableSpot &other) : o(other.o), yaw(other.yaw), closestPlayer(other.closestPlayer)
    {
    }
    AvailableSpot() : o(), yaw(), closestPlayer(~0)
    {
    }
};

static bool availableSpotCmp(const AvailableSpot &a, const AvailableSpot &b)
{
    return a.closestPlayer < b.closestPlayer;
}

void findplayerspawn(dynent *d, int forceent, int tag)   // place at random spawn. also used by monsters!
{
    static vector<AvailableSpot> spots;
    spots.shrink(0);

    {
        const vector<extentity *> &ents = entities::getents();
        loopv(ents)
        {
            if(ents[i]->type == ET_PLAYERSTART && (tag < 0 || ents[i]->attr2 == tag))
            {
                spots.add(AvailableSpot(ents[i]->o, ents[i]->attr1));
            }
        }
    }

    if(!spots.length())
    {
        d->o.x = d->o.y = d->o.z = 0.5f*worldsize;
        d->o.z += 1;
        entinmap(d);
        return;
    }

    int i = -1;
    dynent *player = NULL;
    while((player = game::iterdynents(++i)) != NULL)
    {
        if(player == d) continue;
        if(player->type == ENT_PLAYER || player->type == ENT_AI)
        {
            loopvj(spots)
            {
                float dist = player->o.dist(spots[j].o);
                if(spots[j].closestPlayer > dist)
                {
                    spots[j].closestPlayer = dist;
                }
            }
        }
        else
        {
            break;
        }
    }

    spots.sort(&availableSpotCmp);

    int amount = spots.length();
    int offset = floor(float(amount)/float(4));
    offset = offset > 0 ? offset : 1;
    offset += rnd(offset*2);

    while(!spots.inrange(offset)) offset--;
    d->o = spots[offset].o;
    d->yaw = spots[offset].yaw;
    entinmap(d);
    return;
}

void splitocta(cube *c, int size)
{
    if(size <= 0x1000) return;
    loopi(8)
    {
        if(!c[i].children) c[i].children = newcubes(isempty(c[i]) ? F_EMPTY : F_SOLID);
        splitocta(c[i].children, size>>1);
    }
}

void resetmap()
{
    clearoverrides();
    clearmapsounds();
    cleanreflections();
    resetblendmap();
    clearterrainheightfield();
    resetlightmaps();
    clearpvs();
    clearslots();
    clearparticles();
    cleardecals();
    clearsleep();
    cancelsel();
    pruneundos();
    clearmapcrc();

    entities::clearents();
    outsideents.setsize(0);
}

void startmap(const char *name)
{
    game::startmap(name);
}

bool emptymap(int scale, bool force, const char *mname, bool usecfg)    // main empty world creation routine
{
    if(!force && !editmode) 
    {
        conoutf(CON_ERROR, "newmap only allowed in edit mode");
        return false;
    }

    resetmap();

    setvar("mapscale", scale<10 ? 10 : (scale>16 ? 16 : scale), true, false);
    setvar("mapsize", 1<<worldscale, true, false);
    
    texmru.shrink(0);
    freeocta(worldroot);
    worldroot = newcubes(F_EMPTY);
    loopi(4) solidfaces(worldroot[i]);

    if(worldsize > 0x1000) splitocta(worldroot, worldsize>>1);

    clearmainmenu();

    if(usecfg)
    {
        identflags |= IDF_OVERRIDDEN;
        execfile("data/default_map_settings.cfg", false);
        identflags &= ~IDF_OVERRIDDEN;
    }

    initlights();
    allchanged(true);

    startmap(mname);

    return true;
}

bool enlargemap(bool force)
{
    if(!force && !editmode)
    {
        conoutf(CON_ERROR, "mapenlarge only allowed in edit mode");
        return false;
    }
    if(worldsize >= 1<<16) return false;

    while(outsideents.length()) removeentity(outsideents.pop());

    worldscale++;
    worldsize *= 2;
    cube *c = newcubes(F_EMPTY);
    c[0].children = worldroot;
    loopi(3) solidfaces(c[i+1]);
    worldroot = c;

    if(worldsize > 0x1000) splitocta(worldroot, worldsize>>1);

    enlargeblendmap();

    allchanged();

    return true;
}

static bool isallempty(cube &c)
{
    if(!c.children) return isempty(c);
    loopi(8) if(!isallempty(c.children[i])) return false;
    return true;
}

void shrinkmap()
{
    extern int nompedit;
    if(noedit(true) || (nompedit && multiplayer())) return;
    if(worldsize <= 1<<10) return;

    int octant = -1;
    loopi(8) if(!isallempty(worldroot[i]))
    {
        if(octant >= 0) return;
        octant = i;
    }
    if(octant < 0) return;

    while(outsideents.length()) removeentity(outsideents.pop());

    if(!worldroot[octant].children) subdividecube(worldroot[octant], false, false);
    cube *root = worldroot[octant].children;
    worldroot[octant].children = NULL;
    freeocta(worldroot);
    worldroot = root; 
    worldscale--;
    worldsize /= 2; 

    ivec offset(octant, 0, 0, 0, worldsize);
    vector<extentity *> &ents = entities::getents();
    loopv(ents) ents[i]->o.sub(offset.tovec());

    shrinkblendmap(octant);
 
    allchanged();

    conoutf("shrunk map to size %d", worldscale);
}

void newmap(int *i) { bool force = !isconnected(); if(force) game::forceedit(""); if(emptymap(*i, force, NULL)) game::newmap(max(*i, 0)); }
void mapenlarge() { if(enlargemap(false)) game::newmap(-1); }
COMMAND(newmap, "i");
COMMAND(mapenlarge, "");
COMMAND(shrinkmap, "");

void mapname()
{
    result(game::getclientmap());
}

COMMAND(mapname, "");

void mpeditent(int i, const vec &o, int type, int attr1, int attr2, int attr3, int attr4, int attr5, bool local)
{
    if(i < 0 || i >= MAXENTS) return;
    vector<extentity *> &ents = entities::getents();
    if(ents.length()<=i)
    {
        extentity *e = newentity(local, o, type, attr1, attr2, attr3, attr4, attr5, i);
        if(!e) return;
        addentity(i);
        attachentity(*e);
    }
    else
    {
        extentity &e = *ents[i];
        removeentity(i);
        int oldtype = e.type;
        if(oldtype!=type) detachentity(e);
        e.type = type;
        e.o = o;
        e.attr1 = attr1; e.attr2 = attr2; e.attr3 = attr3; e.attr4 = attr4; e.attr5 = attr5;
        addentity(i);
        if(oldtype!=type) attachentity(e);
    }
    entities::editent(i, local);
}

int getworldsize() { return worldsize; }
int getmapversion() { return mapversion; }

