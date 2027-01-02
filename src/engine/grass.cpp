#include "engine.h"
#include "terrain.h"

VARP(grass, 0, 1, 1);
VAR(dbggrass, 0, 0, 1);
VARP(grassdist, 0, 256, 10000);
FVARP(grasstaper, 0, 0.2, 1);
FVARP(grassstep, 0.5, 1, 8); // run37: step 2 read sparse vs .230 farm (alpha-test vs blending); step 1 matched density, farm 64 FPS tier1 UHD630
VARP(grassheight, 1, 4, 64);
// Grass exclusion boxes (Dec 30, Ed: grass in windows/doorways).
// Map cfg declares building footprints; grass tris centred inside
// a box are skipped. grassexcludeclear first, then grassexclude
// x1 y1 x2 y2 per building. No boxes = stock behaviour.
static vector<vec4> grassexcludeboxes;
ICOMMAND(grassexcludeclear, "", (), grassexcludeboxes.setsize(0));
ICOMMAND(grassexclude, "ffff", (float *x1, float *y1, float *x2, float *y2), grassexcludeboxes.add(vec4(min(*x1,*x2), min(*y1,*y2), max(*x1,*x2), max(*y1,*y2))));
// .232: falloff instead of hard rectangle edge: 0 inside a box,
// ramping to 1 over 12u outside it.
static float grassExcludeFactor(const grasstri &g)
{
    float f = 1.0f;
    loopv(grassexcludeboxes)
    {
        const vec4 &b = grassexcludeboxes[i];
        float dx = max(max(b.x-g.center.x, g.center.x-b.z), 0.0f);
        float dy = max(max(b.y-g.center.y, g.center.y-b.w), 0.0f);
        float d = sqrtf(dx*dx+dy*dy);
        if(g.center.x>=b.x && g.center.y>=b.y && g.center.x<=b.z && g.center.y<=b.w) return 0.0f;
        f = min(f, clamp(d/12.0f, 0.0f, 1.0f));
    }
    return f;
}
static bool grassExcluded(const grasstri &g) { return grassExcludeFactor(g) <= 0.0f; }

#define NUMGRASSWEDGES 8
static float fract(float x) { return x - floorf(x); } // .232 grass jitter

static struct grasswedge
{
    vec dir, across, edge1, edge2;
    plane bound1, bound2;

    grasswedge(int i) :
      dir(2*M_PI*(i+0.5f)/float(NUMGRASSWEDGES), 0),
      across(2*M_PI*((i+0.5f)/float(NUMGRASSWEDGES) + 0.25f), 0),
      edge1(vec(2*M_PI*i/float(NUMGRASSWEDGES), 0).div(cos(M_PI/NUMGRASSWEDGES))),
      edge2(vec(2*M_PI*(i+1)/float(NUMGRASSWEDGES), 0).div(cos(M_PI/NUMGRASSWEDGES))),
      bound1(vec(2*M_PI*(i/float(NUMGRASSWEDGES) - 0.25f), 0), 0),
      bound2(vec(2*M_PI*((i+1)/float(NUMGRASSWEDGES) + 0.25f), 0), 0)
    {
        across.div(-across.dot(bound1));
    }
} grasswedges[NUMGRASSWEDGES] = { 0, 1, 2, 3, 4, 5, 6, 7 };

struct grassvert
{
    vec pos;
    bvec4 color;
    float u, v, lmu, lmv;
};

static vector<grassvert> grassverts;

struct grassgroup
{
    const grasstri *tri;
    float dist;
    int tex, lmtex, offset, numquads;
};

static vector<grassgroup> grassgroups;

#define NUMGRASSOFFSETS 32

static float grassoffsets[NUMGRASSOFFSETS] = { -1 }, grassanimoffsets[NUMGRASSOFFSETS];
static int lastgrassanim = -1;

VARR(grassanimmillis, 0, 3000, 60000);
FVARR(grassanimscale, 0, 0.03f, 1);

static void animategrass()
{
    loopi(NUMGRASSOFFSETS) grassanimoffsets[i] = grassanimscale*sinf(2*M_PI*(grassoffsets[i] + lastmillis/float(grassanimmillis)));
    lastgrassanim = lastmillis;
}

VARR(grassscale, 1, 2, 64);
bvec grasscolor(255, 255, 255);
HVARFR(grasscolour, 0, 0xFFFFFF, 0xFFFFFF,
{
    if(!grasscolour) grasscolour = 0xFFFFFF;
    grasscolor = bvec((grasscolour>>16)&0xFF, (grasscolour>>8)&0xFF, grasscolour&0xFF);
});
FVARR(grassalpha, 0, 1, 1);
#ifdef SS_DEFERRED_RENDERER
FVARR(grasstest, 0, 0.08f, 1); // run37: SS autograss is <agrad:0,0.2><premul> (mean alpha ~0.3); upstream 0.6 discards nearly every blade. Alpha-test threshold calibrated vs .230 farm/spawn (see REPORT-run37-gate.md)
#endif
 
static void gengrassquads(grassgroup *&group, const grasswedge &w, const grasstri &g, Texture *tex, float heightscale = 1.0f, float densityscale = 1.0f)
{
    float t = camera1->o.dot(w.dir);
    int tstep = int(ceil(t/grassstep));
    float tstart = tstep*grassstep,
          t0 = w.dir.dot(g.v[0]), t1 = w.dir.dot(g.v[1]), t2 = w.dir.dot(g.v[2]), t3 = w.dir.dot(g.v[3]),
          tmin = min(min(t0, t1), min(t2, t3)),
          tmax = max(max(t0, t1), max(t2, t3));
    if(tmax < tstart || tmin > t + grassdist) return;

    int minstep = max(int(ceil(tmin/grassstep)) - tstep, 1),
        maxstep = int(floor(min(tmax, t + grassdist)/grassstep)) - tstep,
        numsteps = maxstep - minstep + 1;
    
    float texscale = (grassscale*tex->ys)/float(grassheight*tex->xs), animscale = grassheight*texscale;
    vec tc;
    tc.cross(g.surface, w.dir).mul(texscale);

    int color = tstep + maxstep;
    if(color < 0) color = NUMGRASSOFFSETS - (-color)%NUMGRASSOFFSETS;
    color += numsteps + NUMGRASSOFFSETS - numsteps%NUMGRASSOFFSETS;

    float leftdist = t0;
    const vec *leftv = &g.v[0];
    if(t1 > leftdist) { leftv = &g.v[1]; leftdist = t1; }
    if(t2 > leftdist) { leftv = &g.v[2]; leftdist = t2; }
    if(t3 > leftdist) { leftv = &g.v[3]; leftdist = t3; }
    float rightdist = leftdist;
    const vec *rightv = leftv;

    vec across(w.across.x, w.across.y, g.surface.zdelta(w.across)), leftdir(0, 0, 0), rightdir(0, 0, 0), leftp = *leftv, rightp = *rightv;
    float taperdist = grassdist*grasstaper,
          taperscale = 1.0f / (grassdist - taperdist),
          dist = maxstep*grassstep + tstart,
          leftb = 0, rightb = 0, leftdb = 0, rightdb = 0;
    for(int i = maxstep; i >= minstep; i--, color--, leftp.add(leftdir), rightp.add(rightdir), leftb += leftdb, rightb += rightdb, dist -= grassstep)
    {
        if(dist <= leftdist)
        {
            const vec *prev = leftv;
            float prevdist = leftdist;
            if(--leftv < g.v) leftv += g.numv;
            leftdist = leftv->dot(w.dir);
            if(dist <= leftdist)
            {
                prev = leftv;
                prevdist = leftdist;
                if(--leftv < g.v) leftv += g.numv;
                leftdist = leftv->dot(w.dir);
            }
            leftdir = vec(*leftv).sub(*prev);
            leftdir.mul(grassstep/-w.dir.dot(leftdir));
            leftp = vec(leftdir).mul((prevdist - dist)/grassstep).add(*prev);
            leftb = w.bound1.dist(leftp);
            leftdb = w.bound1.dot(leftdir);
        }
        if(dist <= rightdist)
        {
            const vec *prev = rightv;
            float prevdist = rightdist;
            if(++rightv >= &g.v[g.numv]) rightv = g.v;
            rightdist = rightv->dot(w.dir);
            if(dist <= rightdist) 
            {
                prev = rightv;
                prevdist = rightdist;
                if(++rightv >= &g.v[g.numv]) rightv = g.v;
                rightdist = rightv->dot(w.dir);
            }
            rightdir = vec(*rightv).sub(*prev);
            rightdir.mul(grassstep/-w.dir.dot(rightdir));
            rightp = vec(rightdir).mul((prevdist - dist)/grassstep).add(*prev);
            rightb = w.bound2.dist(rightp);
            rightdb = w.bound2.dot(rightdir);
        }
        vec p1 = leftp, p2 = rightp;
        if(leftb > 0)
        {
            if(w.bound1.dist(p2) >= 0) continue;
            p1.add(vec(across).mul(leftb));
        } 
        if(rightb > 0)
        {
            if(w.bound2.dist(p1) >= 0) continue;
            p2.sub(vec(across).mul(rightb));
        }

        if(!group)
        {
            group = &grassgroups.add();
            group->tri = &g;
            group->tex = tex->id;
#ifdef SS_DEFERRED_RENDERER
            group->lmtex = notexture->id; // no baked lightmap; deferred pass lights grass from the G-buffer
#else
            extern bool brightengeom;
            extern int fullbright;
            int lmid = brightengeom && (g.lmid < LMID_RESERVED || (fullbright && editmode)) ? LMID_BRIGHT : g.lmid;
            group->lmtex = lightmaptexs.inrange(lmid) ? lightmaptexs[lmid].id : notexture->id;
#endif
            group->offset = grassverts.length();
            group->numquads = 0;
            if(lastgrassanim!=lastmillis) animategrass();
        }
  
        group->numquads++;
 
        float offset = grassoffsets[color%NUMGRASSOFFSETS],
              animoffset = animscale*grassanimoffsets[color%NUMGRASSOFFSETS],
              tc1 = tc.dot(p1) + offset, tc2 = tc.dot(p2) + offset,
              lm1u = g.tcu.dot(p1), lm1v = g.tcv.dot(p1),
              lm2u = g.tcu.dot(p2), lm2v = g.tcv.dot(p2),
              fade = dist - t > taperdist ? (grassdist - (dist - t))*taperscale : 1,
              density = clamp(g.density*densityscale, 0.0f, 1.0f),
              // .232 deterministic per-quad jitter (cell centre + step):
              // breaks the 8u rectangle read at splat/exclude boundaries.
              jitter = fract(sinf(g.center.x*12.9898f + g.center.y*78.233f + dist*0.913f)*43758.5453f),
              height = grassheight * heightscale * fade * (0.35f+0.65f*density) * (0.75f+0.5f*jitter);
        if(density < 1.0f && fract(jitter*7.31f) > density) { group->numquads--; continue; } // thin, don't just shrink
        bvec4 color(grasscolor, uchar(fade*grassalpha*density*255));

        #define GRASSVERT(n, tcv, modify) { \
            grassvert &gv = grassverts.add(); \
            gv.pos = p##n; \
            gv.color = color; \
            gv.u = tc##n; gv.v = tcv; \
            gv.lmu = lm##n##u; gv.lmv = lm##n##v; \
            modify; \
        }
    
        GRASSVERT(2, 0, { gv.pos.z += height; gv.u += animoffset; });
        GRASSVERT(1, 0, { gv.pos.z += height; gv.u += animoffset; });
        GRASSVERT(1, 1, );
        GRASSVERT(2, 1, );
    }
}             

void parseGrassVars(const char *name, int &height, int &distance)
{
    // Optimization lane A: this ran per grass tri per frame, string-
    // parsing the same autograss name thousands of times. Cache the
    // parsed overrides per name (height/distance inputs are the
    // current var defaults, applied after the cache lookup).
    struct grassvarcache { const char *name; int height, distance; bool hasheight, hasdistance; };
    static grassvarcache cache[16];
    static int cacheused = 0;
    loopi(cacheused) if(cache[i].name == name || !strcmp(cache[i].name, name))
    {
        if(cache[i].hasheight) height = cache[i].height;
        if(cache[i].hasdistance) distance = cache[i].distance;
        return;
    }
    int inheight = height, indistance = distance;
    if(name[0] !='<' || !strrchr(name, '>')) 
    {
        return;
    }
    
    const char *cmds = name;
    
    for(const char *pcmds = cmds; pcmds;)
    {
        #define PARSETEXCOMMANDS(cmds) \
        const char *cmd = NULL, *end = NULL, *arg[4] = { NULL, NULL, NULL, NULL }; \
        cmd = &cmds[1]; \
        end = strchr(cmd, '>'); \
        if(!end) break; \
            cmds = strchr(cmd, '<'); \
            size_t len = strcspn(cmd, ":,><"); \
            loopi(4) \
            { \
                arg[i] = strchr(i ? arg[i-1] : cmd, i ? ',' : ':'); \
                if(!arg[i] || arg[i] >= end) arg[i] = ""; \
                    else arg[i]++; \
            }
        PARSETEXCOMMANDS(pcmds);
        if(!strncmp(cmd, "grassheight", len))
        {
            height = atoi(arg[0]);
        }
        else if(!strncmp(cmd, "grassdist", len))
        {
            distance = atoi(arg[0]);
        }
        #undef PARSETEXCOMMANDS
    }
    if(cacheused < 16)
    {
        grassvarcache &c = cache[cacheused++];
        c.name = name; c.height = height; c.distance = distance;
        c.hasheight = height != inheight; c.hasdistance = distance != indistance;
    }
}

static void gengrassquads(const grasstri &g, Texture *tex, float heightscale = 1.0f, int distcap = 0)
{
    if(isfoggedsphere(g.radius, g.center)) return;
    float dist = g.center.dist(camera1->o);
    if(dist - g.radius > (distcap > 0 ? min(grassdist, distcap) : grassdist)) return;
    float densityscale = grassExcludeFactor(g);
    if(densityscale <= 0.0f) return;

    grassgroup *group = NULL;
    loopi(NUMGRASSWEDGES)
    {
        grasswedge &w = grasswedges[i];
        if(w.bound1.dist(g.center) > g.radius || w.bound2.dist(g.center) > g.radius) continue;
        gengrassquads(group, w, g, tex, heightscale, densityscale);
    }
    if(group) group->dist = dist;
}

static void gengrassquads(vtxarray *va)
{
    loopv(va->grasstris)
    {
        grasstri &g = va->grasstris[i];
        if(grassExcluded(g)) continue;
            
        Slot &s = *lookupvslot(g.texture, false).slot;
        if(!s.grasstex) 
        {
            if(!s.autograss) continue;
            s.grasstex = textureload(s.autograss, 2);
        }
        
        int height = grassheight;
        int distance = grassdist;
        
        parseGrassVars(s.autograss, height, distance);        
        
        distance = min(grassdist, distance);
        // .232: parsed <grassheight>/<grassdist> were discarded; honour them.
        gengrassquads(g, s.grasstex, grassheight > 0 ? float(height)/float(grassheight) : 1.0f, distance);
    }
}

static inline bool comparegrassgroups(const grassgroup &x, const grassgroup &y)
{
    return x.dist > y.dist;
}

void generategrass()
{
    if(!grass || !grassdist) return;

    grassgroups.setsize(0);
    grassverts.setsize(0);

    if(grassoffsets[0] < 0) loopi(NUMGRASSOFFSETS) grassoffsets[i] = rnd(0x1000000)/float(0x1000000);

    loopi(NUMGRASSWEDGES)
    {
        grasswedge &w = grasswedges[i];
        w.bound1.offset = -camera1->o.dot(w.bound1);
        w.bound2.offset = -camera1->o.dot(w.bound2);
    }

    extern vtxarray *visibleva;
    for(vtxarray *va = visibleva; va; va = va->next)
    {
        if(va->grasstris.empty() || va->occluded >= OCCLUDE_GEOM) continue;
        if(va->distance > grassdist) continue;
        if(reflecting || refracting>0 ? va->o.z+va->size<reflectz : va->o.z>=reflectz) continue;
        gengrassquads(va);
    }

    // Heightfield terrain grass: same quads/texture/vars as octree
    // autograss, fed from terrain cells (terrain.cpp). Skip cells
    // under terrain water so rivers stay clear.
    if(Texture *gtex = terraingrasstexture())
    {
        float waterlevel = terrainwaterlevel();
        const vector<grasstri> &tris = terraingrasstris();
        loopv(tris)
        {
            const grasstri &g = tris[i];
            if(g.maxz < waterlevel) continue;
            if(grassExcluded(g)) continue;
            gengrassquads(g, gtex, 1.25f); // .232 retune (was 1.5x eff. height 6): feather+jitter carry the read now, shorter blades
        }
    }

    grassgroups.sort(comparegrassgroups);
#ifdef SS_DEFERRED_RENDERER
    // Run37 upstream grass VBO: client-memory attribs + GL_QUADS
    // never rasterized in the deferred context; upload verts and
    // draw indexed triangles via gle::drawquads.
    static GLuint grassvbo = 0;
    static int grassvbosize = 0;
    if(!grassvbo) glGenBuffers_(1, &grassvbo);
    glBindBuffer_(GL_ARRAY_BUFFER_ARB, grassvbo);
    int size = grassverts.length()*sizeof(grassvert);
    grassvbosize = max(grassvbosize, size);
    glBufferData_(GL_ARRAY_BUFFER_ARB, grassvbosize, size == grassvbosize ? grassverts.getbuf() : NULL, GL_STREAM_DRAW_ARB);
    if(size != grassvbosize) glBufferSubData_(GL_ARRAY_BUFFER_ARB, 0, size, grassverts.getbuf());
    glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
    // stash for rendergrass via file-scope below
    extern GLuint ssgrassvbo; ssgrassvbo = grassvbo;
#endif
}

GLuint ssgrassvbo = 0;
static void grassdiag()
{
    int quads = 0;
    loopv(grassgroups) quads += grassgroups[i].numquads;
    conoutf("grassdiag: groups %d quads %d verts %d grass %d grassdist %d grassheight %d grasstest %.3f cam %.0f %.0f %.0f",
        grassgroups.length(), quads, grassverts.length(), grass, grassdist, grassheight, grasstest,
        camera1 ? camera1->o.x : 0, camera1 ? camera1->o.y : 0, camera1 ? camera1->o.z : 0);
    if(grassverts.length() >= 4) loopi(4) conoutf("grassdiag vert%d %.1f %.1f %.1f uv %.2f %.2f col %d %d %d %d", i,
        grassverts[i].pos.x, grassverts[i].pos.y, grassverts[i].pos.z, grassverts[i].u, grassverts[i].v,
        grassverts[i].color.x, grassverts[i].color.y, grassverts[i].color.z, grassverts[i].color.w);
    if(grassgroups.length()) conoutf("grassdiag group0 offset %d numquads %d tex %d", grassgroups[0].offset, grassgroups[0].numquads, grassgroups[0].tex);
    if(grassverts.length() && camera1)
    {
        int best = 0; float bd = 1e30f;
        loopv(grassverts) { float d = grassverts[i].pos.dist(camera1->o); if(d < bd) { bd = d; best = i; } }
        extern glmatrixf camprojmatrix;
        vec4 clip; camprojmatrix.transform(vec4(grassverts[best].pos, 1), clip);
        conoutf("grassdiag nearest vert%d dist %.1f pos %.1f %.1f %.1f clip %.2f %.2f %.2f %.2f", best, bd,
            grassverts[best].pos.x, grassverts[best].pos.y, grassverts[best].pos.z, clip.x, clip.y, clip.z, clip.w);
    }
}
COMMAND(grassdiag, "");

void rendergrass()
{
    if(!grass || !grassdist || grassgroups.empty() || dbggrass) return;

    glDisable(GL_CULL_FACE);
#ifdef SS_DEFERRED_RENDERER
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
    glDisable(GL_BLEND); glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_STENCIL_TEST); glDisable(GL_SCISSOR_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
#endif
#ifndef SS_DEFERRED_RENDERER
    glEnable(GL_BLEND);
    glBlendFunc(renderpath==R_FIXEDFUNCTION ? GL_SRC_ALPHA : GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
#endif
    // Deferred: grass writes the G-buffer (albedo/normal/glow) with alpha
    // test instead of blending lightmapped color; depth write stays on.
#ifdef SS_DEFERRED_RENDERER
    GLOBALPARAMF(grasstest, (grasstest)); // before set(): after-set global params never uploaded (rb37f black quads, A/B identical)
#endif
    SETSHADER(grass);
    // Run30 (Blocker 3) defensive: grass binds its texture bare
    // below; cleanupTMUs used to leak TEXTURE7 as the active unit,
    // so the bind missed tex0. Pin unit 0 first.
    glActiveTexture_(GL_TEXTURE0_ARB);
    glClientActiveTexture_(GL_TEXTURE0_ARB);
    // Run30: legacy client arrays must not read through gle's VBO/EBO
    // bindings in the default VAO (same corruption class as terrain).
    gle::disable();
#ifdef SS_DEFERRED_RENDERER
    if(hasVBO) { glBindBuffer_(GL_ARRAY_BUFFER_ARB, ssgrassvbo); glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0); }
#else
    if(hasVBO) { glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0); glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0); }
#endif
#ifdef SS_DEFERRED_RENDERER
    // Run37 proper deferred grass path (upstream Tesseract): generic
    // gle attribs vvertex 0 / vcolor 1 / vtexcoord0 2 feeding the
    // grass G-buffer shader, plus the legacy alias arrays at the same
    // offsets (Intel UHD 630 compat-profile aliasing, same lesson as
    // terrain run30: legacy-only arrays were starved by stale generic
    // attrib state and blades never reached the screen -- red diag
    // rb36c showed no red at farm/spawn, grassheight 10 included).
    // Client memory, no VBO: grassverts is rebuilt every frame.
    {
        const uchar *gbase = (const uchar *)0; // VBO offsets
        gle::enablevertex();    gle::vertexpointer(sizeof(grassvert), gbase);
        gle::enablecolor();     gle::colorpointer(sizeof(grassvert), gbase+12);
        gle::enabletexcoord0(); gle::texcoord0pointer(sizeof(grassvert), gbase+16);
    }
#endif
    glEnableClientState(GL_VERTEX_ARRAY);
#ifdef SS_DEFERRED_RENDERER
    glVertexPointer(3, GL_FLOAT, sizeof(grassvert), (const void *)0);
#else
    glVertexPointer(3, GL_FLOAT, sizeof(grassvert), grassverts[0].pos.v);
#endif
    glEnableClientState(GL_COLOR_ARRAY);
#ifdef SS_DEFERRED_RENDERER
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(grassvert), (const void *)12);
#else
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(grassvert), grassverts[0].color.v);
#endif
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
#ifdef SS_DEFERRED_RENDERER
    glTexCoordPointer(2, GL_FLOAT, sizeof(grassvert), (const void *)16);
#else
    glTexCoordPointer(2, GL_FLOAT, sizeof(grassvert), &grassverts[0].u);
#endif

#ifndef SS_DEFERRED_RENDERER
    if(renderpath!=R_FIXEDFUNCTION || maxtmus>=2)
    {
        glActiveTexture_(GL_TEXTURE1_ARB);
        glClientActiveTexture_(GL_TEXTURE1_ARB);
        glEnable(GL_TEXTURE_2D);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glTexCoordPointer(2, GL_FLOAT, sizeof(grassvert), &grassverts[0].lmu);
        if(renderpath==R_FIXEDFUNCTION) setuptmu(1, "P * T x 2");
        glClientActiveTexture_(GL_TEXTURE0_ARB);
        glActiveTexture_(GL_TEXTURE0_ARB);
    }
#endif

    int texid = -1, lmtexid = -1; (void)lmtexid;
    loopv(grassgroups)
    {
        grassgroup &g = grassgroups[i];

        if(reflecting || refracting)
        {
            if(refracting < 0 ? g.tri->minz > reflectz : g.tri->maxz + grassheight < reflectz) continue;
            if(isfoggedsphere(g.tri->radius, g.tri->center)) continue;
        }

        if(texid != g.tex)
        {
            glBindTexture(GL_TEXTURE_2D, g.tex);
            texid = g.tex;
        }
#ifndef SS_DEFERRED_RENDERER
        if(lmtexid != g.lmtex)
        {
            if(renderpath!=R_FIXEDFUNCTION || maxtmus>=2)
            {
                glActiveTexture_(GL_TEXTURE1_ARB);
                glBindTexture(GL_TEXTURE_2D, g.lmtex);
                glActiveTexture_(GL_TEXTURE0_ARB);
            }
            lmtexid = g.lmtex;
        }
#endif

#ifdef SS_DEFERRED_RENDERER
        // Run37 root cause: GL_QUADS is invalid in the deferred
        // core-profile context (glerror 0x500 every draw, blades
        // never rasterized). Upstream Tesseract draws grass as
        // indexed triangles via gle::drawquads.
        gle::enablequads();
        gle::drawquads(g.offset, g.numquads);
        gle::disablequads();
#else
        glDrawArrays(GL_QUADS, g.offset, 4*g.numquads);
#endif
        xtravertsva += 4*g.numquads;
#ifdef SS_DEFERRED_RENDERER
        static int grasslog = 0;
        if(grasslog < 6)
        {
            grasslog++;
            GLint fbo = -1, vp[4] = {0,0,0,0}, df = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
            glGetIntegerv(GL_VIEWPORT, vp);
            glGetIntegerv(GL_DEPTH_FUNC, &df);
            GLint db[4] = {0,0,0,0}, prog = 0, cmask[4] = {0,0,0,0};
            loopi(4) glGetIntegerv(GL_DRAW_BUFFER0+i, &db[i]);
            glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
            glGetIntegerv(GL_COLOR_WRITEMASK, cmask);
            conoutf("grassdraw: fbo %d vp %d %d %d %d depthfunc 0x%x glerror 0x%x offset %d quads %d tex %d stencil %d scissor %d drawbufs 0x%x 0x%x 0x%x 0x%x prog %d cmask %d%d%d%d depthmask %d blend %d",
                fbo, vp[0], vp[1], vp[2], vp[3], df, glGetError(), g.offset, g.numquads, g.tex, glIsEnabled(GL_STENCIL_TEST), glIsEnabled(GL_SCISSOR_TEST),
                db[0], db[1], db[2], db[3], prog, cmask[0], cmask[1], cmask[2], cmask[3], glIsEnabled(GL_DEPTH_WRITEMASK), glIsEnabled(GL_BLEND));
        }
#endif
    }

#ifdef SS_DEFERRED_RENDERER
    gle::disablevertex(); gle::disablecolor(); gle::disabletexcoord0();
    if(hasVBO) glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
    gle::disable(); // resync gle enabled-mask after direct disables
#endif
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);

#ifndef SS_DEFERRED_RENDERER
    if(renderpath!=R_FIXEDFUNCTION || maxtmus>=2)
    {
        glActiveTexture_(GL_TEXTURE1_ARB);
        glClientActiveTexture_(GL_TEXTURE1_ARB);
        if(renderpath==R_FIXEDFUNCTION) resettmu(1);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_2D);
        glClientActiveTexture_(GL_TEXTURE0_ARB);
        glActiveTexture_(GL_TEXTURE0_ARB);
    }

    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
#endif
    glEnable(GL_CULL_FACE);
}

