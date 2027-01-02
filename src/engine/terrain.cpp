// Heightfield terrain layer: see terrain.h for the map-cfg format.
//
// Mesh: the height image is resampled onto a regular vertex grid
// (cell ~8 world units, capped) and drawn as indexed triangles with
// per-vertex normals; sun lighting is baked into vertex colour and
// multiplied by the diffuse texture via the existing rgbonly shader.
// Height sampling is bilinear over the source image, and the mesh
// vertices use the same sampler, so collision and render agree to
// within one mesh cell.

#include "engine.h"
#include "terrain.h"

namespace
{
    struct Terrain
    {
        bool active;
        int w, h;              // height image size
        float *heights;        // w*h, world Z
        float ox, oy, sx, sy;  // world XY placement
        float basez, heightrange;
        float uvscale;
        Texture *tex, *texdirt, *texrock;
        // splat control image (RGB: R dirt, G grass boost, B rock), 0..1
        int cw, ch;
        float *control;
        // Grass: terrain cells handed to the engine grass system
        // (grass.cpp generategrass) as grasstris, exactly like octree
        // autograss faces. No custom cards.
        vector<grasstri> grasstris;
        Texture *texgrass;
        // render mesh
        struct Vert { vec pos; vec normal; bvec4 color; float u, v, wu, wv; }; // wu/wv = dirt/rock splat weights
        vector<Vert> verts;
        vector<uint> indices;
        int gw, gh;            // mesh grid verts per side
        GLuint vbuf, ebuf;     // VBO/EBO mirror of verts/indices (run30)
        vector<uint> shadowindices; // step-2 grid, shadow caster LOD (run33)
        GLuint sebuf;

        Terrain() : active(false), heights(NULL), tex(NULL), texdirt(NULL), texrock(NULL), cw(0), ch(0), control(NULL), texgrass(NULL), vbuf(0), ebuf(0), sebuf(0) {}
    } terrain;

    // Water plane/volume over the terrain (river/lake). One per map.
    struct Water
    {
        bool active;
        float level, ox, oy, sx, sy;
        vec flow; // world units/sec surface current (river direction)
        float deepdepth, deepfactor, deepcurrent; // optional map rule, depth<=0 disables
        Texture *tex;
        struct Vert { vec pos; bvec4 color; float u, v, fu, fv; };
        vector<Vert> verts;
        vector<uint> indices;
        GLuint vbuf, ebuf;     // VBO/EBO mirror of verts/indices (run30)
        Water() : active(false), level(0), flow(0,0,0), deepdepth(0), deepfactor(1), deepcurrent(1), tex(NULL), vbuf(0), ebuf(0) {}
    } water;

    float smooth01(float t) { t = clamp(t, 0.0f, 1.0f); return t*t*(3-2*t); }

    // Splat weights at image uv: slope/height rules, overridden by
    // the painted control map when present. Grass = 1-dirt-rock.
    void splatweights(float u, float v, float wz, const vec &n, float &dirt, float &rock)
    {
        float t = terrain.heightrange > 0 ? (wz-terrain.basez)/terrain.heightrange : 0.5f;
        dirt = smooth01((0.46f-t)/0.22f);          // valley / stream bed
        rock = smooth01((0.94f-n.z)/0.12f);        // steep slope
        if(terrain.control)
        {
            float fx = clamp(u,0.0f,1.0f)*(terrain.cw-1), fy = clamp(v,0.0f,1.0f)*(terrain.ch-1);
            int x0=int(fx), y0=int(fy), x1=min(x0+1,terrain.cw-1), y1=min(y0+1,terrain.ch-1);
            float tx=fx-x0, ty=fy-y0;
            float c[3];
            loop(k,3)
            {
                const float *C = terrain.control+k;
                float s0=C[(y0*terrain.cw+x0)*3], s1=C[(y0*terrain.cw+x1)*3];
                float s2=C[(y1*terrain.cw+x0)*3], s3=C[(y1*terrain.cw+x1)*3];
                c[k] = (s0*(1-tx)+s1*tx)*(1-ty) + (s2*(1-tx)+s3*tx)*ty;
            }
            dirt = c[0] * (1.0f-c[1]);
            rock = c[2] * (1.0f-c[1]);
        }
        float sum = dirt+rock;
        if(sum > 1.0f) { dirt/=sum; rock/=sum; }
    }

    float sampleheight(float u, float v) // u/v 0..1 over the image
    {
        float fx = clamp(u, 0.0f, 1.0f)*(terrain.w-1);
        float fy = clamp(v, 0.0f, 1.0f)*(terrain.h-1);
        int x0 = int(fx), y0 = int(fy);
        int x1 = min(x0+1, terrain.w-1), y1 = min(y0+1, terrain.h-1);
        float tx = fx-x0, ty = fy-y0;
        const float *H = terrain.heights;
        float s0 = H[y0*terrain.w+x0], s1 = H[y0*terrain.w+x1];
        float s2 = H[y1*terrain.w+x0], s3 = H[y1*terrain.w+x1];
        return (s0*(1-tx) + s1*tx)*(1-ty) + (s2*(1-tx) + s3*tx)*ty;
    }

    // Run30 (Blocker 3): terrain/water must draw from VBO/EBO with
    // generic gle attribs. The old client-array indexed draw ran
    // under gle's default VAO with a stale ELEMENT_ARRAY_BUFFER
    // binding, so glDrawElements read indices out of whatever EBO
    // was bound last and the heightfield rendered as giant striped
    // walls (run28 Riverbend, minimap included). Upload at build
    // time, delete on clear, unbind after every draw.
    template<class T>
    void uploadbuffers(GLuint &vbuf, GLuint &ebuf, const vector<T> &verts, const vector<uint> &indices)
    {
        if(!hasVBO || verts.empty() || indices.empty())
        {
            if(vbuf) { glDeleteBuffers_(1, &vbuf); vbuf = 0; }
            if(ebuf) { glDeleteBuffers_(1, &ebuf); ebuf = 0; }
            return;
        }
        if(!vbuf) glGenBuffers_(1, &vbuf);
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, vbuf);
        glBufferData_(GL_ARRAY_BUFFER_ARB, verts.length()*sizeof(T), verts.getbuf(), GL_STATIC_DRAW_ARB);
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
        if(!ebuf) glGenBuffers_(1, &ebuf);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, ebuf);
        glBufferData_(GL_ELEMENT_ARRAY_BUFFER_ARB, indices.length()*sizeof(uint), indices.getbuf(), GL_STATIC_DRAW_ARB);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0);
    }

    void deletebuffers(GLuint &vbuf, GLuint &ebuf)
    {
        if(vbuf) { glDeleteBuffers_(1, &vbuf); vbuf = 0; }
        if(ebuf) { glDeleteBuffers_(1, &ebuf); ebuf = 0; }
    }

    void buildmesh()
    {
        terrain.verts.shrink(0);
        terrain.indices.shrink(0);
        // ~8 world units per cell, capped so a huge map stays sane.
        int gw = clamp(int(terrain.sx/8)+1, 2, 257);
        int gh = clamp(int(terrain.sy/8)+1, 2, 257);
        terrain.gw = gw; terrain.gh = gh;
        // Sun direction: fixed warm key light for the proof; the
        // lightmap/sunlight vars are octree-only in this slice.
        vec sun(0.45f, 0.35f, 0.82f); sun.normalize();
        loop(y, gh) loop(x, gw)
        {
            float u = float(x)/(gw-1), v = float(y)/(gh-1);
            float wx = terrain.ox + u*terrain.sx;
            float wy = terrain.oy + v*terrain.sy;
            float wz = sampleheight(u, 1.0f-v);
            // Normal from height gradient (world units).
            float e = 4.0f;
            float hx = sampleheight((wx+e-terrain.ox)/terrain.sx, 1.0f-v)
                     - sampleheight((wx-e-terrain.ox)/terrain.sx, 1.0f-v);
            float hy = sampleheight(u, 1.0f-(wy+e-terrain.oy)/terrain.sy)
                     - sampleheight(u, 1.0f-(wy-e-terrain.oy)/terrain.sy);
            vec n(-hx/(2*e), -hy/(2*e), 1.0f); n.normalize();
            float diff = max(n.dot(sun), 0.0f);
            float light = 0.30f + 0.54f*diff; // natural exposure, was clipping bright (Dec 25)
            (void)light; // deferred build: baked sun unused, see vert.color below
            // Gentle height tint so relief reads even untextured.
            Terrain::Vert vert;
            vert.pos = vec(wx, wy, wz);
            vert.normal = n;
#ifdef SS_DEFERRED_RENDERER
            vert.color = bvec4(255, 255, 255, 255); // G-buffer albedo; sun applied once, deferred
#else
            vert.color = bvec4(uchar(clamp(light*255, 0.0f, 255.0f)),
                               uchar(clamp(light*250, 0.0f, 255.0f)),
                               uchar(clamp(light*235, 0.0f, 255.0f)), 255);
#endif
            vert.u = wx/terrain.uvscale;
            vert.v = wy/terrain.uvscale;
            splatweights(u, 1.0f-v, wz, n, vert.wu, vert.wv);
            terrain.verts.add(vert);
        }
        loop(y, gh-1) loop(x, gw-1)
        {
            uint a = y*gw+x, b = a+1, c = a+gw, d = c+1;
            terrain.indices.add(a); terrain.indices.add(b); terrain.indices.add(c);
            terrain.indices.add(b); terrain.indices.add(d); terrain.indices.add(c);
        }
        uploadbuffers(terrain.vbuf, terrain.ebuf, terrain.verts, terrain.indices);
        // Shadow caster LOD: every 2nd grid vertex (quarter tris).
        // Heightfield must cast into every CSM split or the hill
        // shadow ends at a straight cascade edge (run30 island).
        terrain.shadowindices.shrink(0);
        for(int y = 0; y+2 < gh; y += 2) for(int x = 0; x+2 < gw; x += 2)
        {
            uint a = y*gw+x, b = a+2, c = a+2*gw, d = c+2;
            terrain.shadowindices.add(a); terrain.shadowindices.add(b); terrain.shadowindices.add(c);
            terrain.shadowindices.add(b); terrain.shadowindices.add(d); terrain.shadowindices.add(c);
        }
        if(hasVBO && !terrain.shadowindices.empty())
        {
            if(!terrain.sebuf) glGenBuffers_(1, &terrain.sebuf);
            glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, terrain.sebuf);
            glBufferData_(GL_ELEMENT_ARRAY_BUFFER_ARB, terrain.shadowindices.length()*sizeof(uint), terrain.shadowindices.getbuf(), GL_STATIC_DRAW_ARB);
            glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0);
        }
    }
    // Build grasstris from mesh cells on grass-weight, flat ground.
    // generategrass() in grass.cpp slices these into the same quads,
    // with the same texture/colour/alpha/animation/vars, as octree
    // autograss. lmid LMID_BRIGHT = fullbrightlevel grey, the light
    // level unlit/fullbright octree grass gets; tcu/tcv unused (1x1).
    void buildgrasstris()
    {
        terrain.grasstris.shrink(0);
        if(!terrain.texgrass || terrain.verts.empty()) return;
        int gw = terrain.gw, gh = terrain.gh;
        // run45: density field first, blurred 3x3 twice, so splat
        // boundaries feather over ~3 cells instead of jumping
        // 0->1 between adjacent 8u cells (dark grass triangles).
        // NOTE: vector::setsize only shrinks (buf stays NULL on an empty
        // vector); add() to actually allocate. setsize here crashed
        // load_world on Riverbend, the only heightfield map (.232).
        vector<float> dens; loopi((gw-1)*(gh-1)) dens.add(0.0f);
        loop(y, gh-1) loop(x, gw-1)
        {
            const Terrain::Vert &a = terrain.verts[y*gw+x];
            const Terrain::Vert &b = terrain.verts[y*gw+x+1];
            const Terrain::Vert &c = terrain.verts[(y+1)*gw+x];
            const Terrain::Vert &d = terrain.verts[(y+1)*gw+x+1];
            float weight = 1.0f-(a.wu+b.wu+c.wu+d.wu)/4-(a.wv+b.wv+c.wv+d.wv)/4;
            vec n; n.cross(vec(b.pos).sub(a.pos), vec(c.pos).sub(a.pos));
            float slopef = n.magnitude() > 0 ? smooth01((n.z/n.magnitude()-0.7f)/0.24f) : 0;
            dens[y*(gw-1)+x] = smooth01((weight-0.2f)/0.65f) * slopef;
        }
        loop(pass, 2)
        {
            vector<float> src = dens;
            loop(y, gh-1) loop(x, gw-1)
            {
                float sum = 0; int cnt = 0;
                loop(dy, 3) loop(dx, 3)
                {
                    int nx = x+dx-1, ny = y+dy-1;
                    if(nx < 0 || ny < 0 || nx >= gw-1 || ny >= gh-1) continue;
                    sum += src[ny*(gw-1)+nx]; cnt++;
                }
                dens[y*(gw-1)+x] = sum/cnt;
            }
        }
        loop(y, gh-1) loop(x, gw-1)
        {
            const Terrain::Vert &a = terrain.verts[y*gw+x];
            const Terrain::Vert &b = terrain.verts[y*gw+x+1];
            const Terrain::Vert &c = terrain.verts[(y+1)*gw+x];
            const Terrain::Vert &d = terrain.verts[(y+1)*gw+x+1];
            float dirt = (a.wu+b.wu+c.wu+d.wu)/4;
            float rock = (a.wv+b.wv+c.wv+d.wv)/4;
            // .232 feather: was binary weight>=0.55 + slope>=0.86 per 8u
            // cell = hard rectangles at splat boundaries. Density now
            // ramps with grass weight and slope; grass.cpp thins/scales
            // quads by it with per-quad jitter.
            float weight = 1.0f-dirt-rock;
            if(weight < 0.2f) continue; // run45 wider ramp
            grasstri &g = terrain.grasstris.add();
            g.v[0] = a.pos; g.v[1] = b.pos; g.v[2] = d.pos; g.v[3] = c.pos;
            g.numv = 4;
            g.surface.toplane(g.v[0], g.v[1], g.v[2]);
            float slopef = smooth01((g.surface.z-0.7f)/0.24f); // run45 wider slope ramp
            g.density = dens[y*(gw-1)+x]; // run45 blurred field (slopef/weight above kept for cell skip)
            if(g.density < 0.03f) { terrain.grasstris.pop(); continue; }
            g.minz = min(min(a.pos.z, b.pos.z), min(c.pos.z, d.pos.z));
            g.maxz = max(max(a.pos.z, b.pos.z), max(c.pos.z, d.pos.z));
            g.center = vec(a.pos).add(b.pos).add(c.pos).add(d.pos).div(4);
            g.radius = 0;
            loopk(4) g.radius = max(g.radius, g.v[k].dist(g.center));
            g.tcu = vec4(0, 0, 0, 0);
            g.tcv = vec4(0, 0, 0, 0);
            g.texture = 0;
            g.lmid = LMID_BRIGHT;
        }
        // Same force octarender.cpp does for octree grasstris:
        // compiles the deferred "grass" shader SETSHADER needs.
        if(terrain.grasstris.length()) useshaderbyname("grass");
    }

    void buildwater()
    {
        water.verts.shrink(0);
        water.indices.shrink(0);
        if(!water.active) { deletebuffers(water.vbuf, water.ebuf); return; }
        int gw = clamp(int(water.sx/16)+1, 2, 161);
        int gh = clamp(int(water.sy/16)+1, 2, 161);
        loop(y, gh) loop(x, gw)
        {
            float wx = water.ox + water.sx*float(x)/(gw-1);
            float wy = water.oy + water.sy*float(y)/(gh-1);
            // Shore fade: alpha from depth below the surface.
            float depth = 8.0f, tz;
            float u = (wx-terrain.ox)/terrain.sx, v = (wy-terrain.oy)/terrain.sy;
            if(terrain.active && u>=0 && u<=1 && v>=0 && v<=1)
                depth = water.level - sampleheight(u, 1.0f-v);
            // Depth read: shore fades in over ~4 units, centre keeps
            // darkening/opaquing to ~18 (swim depth vs 16-tall player).
            float deep = smooth01((depth-2.0f)/16.0f);
            float a = smooth01(depth/4.0f)*(0.45f + 0.45f*deep);
            Water::Vert vert;
            vert.pos = vec(wx, wy, water.level);
            vert.color = bvec4(uchar(150-105*deep), uchar(195-105*deep),
                               uchar(210-85*deep), uchar(a*255));
            vert.u = wx/56.0f; vert.v = wy/56.0f;
            vert.fu = water.flow.x/56.0f; vert.fv = water.flow.y/56.0f;
            water.verts.add(vert);
        }
        loop(y, gh-1) loop(x, gw-1)
        {
            uint a = y*gw+x, b = a+1, c = a+gw, d = c+1;
            water.indices.add(a); water.indices.add(c); water.indices.add(b);
            water.indices.add(b); water.indices.add(c); water.indices.add(d);
        }
        uploadbuffers(water.vbuf, water.ebuf, water.verts, water.indices);
    }

}

void clearterrainheightfield()
{
    DELETEA(terrain.heights);
    DELETEA(terrain.control);
    terrain.cw = terrain.ch = 0;
    terrain.verts.shrink(0);
    terrain.indices.shrink(0);
    deletebuffers(terrain.vbuf, terrain.ebuf);
    if(terrain.sebuf) { glDeleteBuffers_(1, &terrain.sebuf); terrain.sebuf = 0; }
    terrain.shadowindices.shrink(0);
    terrain.grasstris.shrink(0);
    terrain.active = false;
    terrain.tex = terrain.texdirt = terrain.texrock = terrain.texgrass = NULL;
    water.active = false;
    water.deepdepth = 0;
    water.deepfactor = 1;
    water.deepcurrent = 1;
    water.verts.shrink(0);
    water.indices.shrink(0);
    deletebuffers(water.vbuf, water.ebuf);
    water.tex = NULL;
}

bool terrainheightat(float x, float y, float &z, vec *normal)
{
    if(!terrain.active) return false;
    float u = (x-terrain.ox)/terrain.sx;
    float v = (y-terrain.oy)/terrain.sy;
    if(u < 0 || u > 1 || v < 0 || v > 1) return false;
    z = sampleheight(u, 1.0f-v);
    if(normal)
    {
        float e = 2.0f;
        float hx = sampleheight((x+e-terrain.ox)/terrain.sx, 1.0f-v)
                 - sampleheight((x-e-terrain.ox)/terrain.sx, 1.0f-v);
        float hy = sampleheight(u, 1.0f-(y+e-terrain.oy)/terrain.sy)
                 - sampleheight(u, 1.0f-(y-e-terrain.oy)/terrain.sy);
        *normal = vec(-hx/(2*e), -hy/(2*e), 1.0f);
        normal->normalize();
    }
    return true;
}

float rayterrain(const vec &o, const vec &ray, float maxdist,
                 vec *hitpos, vec *hitnormal)
{
    if(!terrain.active || maxdist <= 0) return -1;
    // March in small steps, then bisect the crossing. Terrain is
    // gentle by design in this slice; step 2 units cannot tunnel a
    // hill a player could stand on.
    float step = 2.0f;
    float prevt = 0;
    float prevz, pz;
    bool previn = terrainheightat(o.x, o.y, prevz);
    float prevdiff = previn ? o.z-prevz : 1e9f;
    for(float t = step; t <= maxdist+step; t += step)
    {
        float tt = min(t, maxdist);
        vec p = vec(ray).mul(tt).add(o);
        bool in = terrainheightat(p.x, p.y, pz);
        float diff = in ? p.z-pz : 1e9f;
        if(in && diff <= 0 && prevdiff > 0)
        {
            float lo = prevt, hi = tt;
            loopi(16)
            {
                float mid = (lo+hi)/2;
                vec mp = vec(ray).mul(mid).add(o);
                float mz;
                if(terrainheightat(mp.x, mp.y, mz) && mp.z-mz <= 0) hi = mid;
                else lo = mid;
            }
            if(hitpos) *hitpos = vec(ray).mul(hi).add(o);
            if(hitnormal)
            {
                vec hp = vec(ray).mul(hi).add(o);
                float hz; terrainheightat(hp.x, hp.y, hz, hitnormal);
            }
            return hi;
        }
        prevt = tt; prevdiff = diff;
        if(tt >= maxdist) break;
    }
    return -1;
}

static void renderterrainwater()
{
    if(!water.active || water.indices.empty()) return;
    static Shader *watershader = NULL;
    if(!watershader) watershader = useshaderbyname("terrainwater");
    if(watershader) watershader->set(); else SETSHADER(rgbonly);
    // Defensive unit0: cleanupTMUs used to leave TEXTURE7 active
    // (run30 Blocker 3); never bind the diffuse on a leaked unit.
    glActiveTexture_(GL_TEXTURE0_ARB);
    if(water.tex) glBindTexture(GL_TEXTURE_2D, water.tex->id);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    // Generic gle attribs from VBO/EBO (run30): vvertex 0, vcolor 1,
    // vtexcoord0 2 (uv), vtexcoord1 3 (flow). Water::Vert offsets:
    // pos 0, color 12, u 16, fu 24, stride 32.
    typedef char watervertstridecheck[sizeof(Water::Vert)==32 ? 1 : -1];
    const uchar *wbase = water.vbuf ? (const uchar *)0 : (const uchar *)water.verts.getbuf();
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, water.vbuf);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, water.ebuf);
    }
    gle::enablevertex();    gle::vertexpointer(sizeof(Water::Vert), wbase);
    gle::enablecolor();     gle::colorpointer(sizeof(Water::Vert), wbase+12);
    gle::enabletexcoord0(); gle::texcoord0pointer(sizeof(Water::Vert), wbase+16, GL_FLOAT, 4); // xy uv, zw flow (run36)
    // Legacy alias enables, same Intel compat-profile reason as terrain.
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, sizeof(Water::Vert), wbase);
    glEnableClientState(GL_COLOR_ARRAY);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(Water::Vert), wbase+12);
    glClientActiveTexture_(GL_TEXTURE0_ARB);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glTexCoordPointer(2, GL_FLOAT, sizeof(Water::Vert), wbase+16);
    glDrawElements(GL_TRIANGLES, water.indices.length(), GL_UNSIGNED_INT,
                   water.ebuf ? (const void *)0 : (const void *)water.indices.getbuf());
    gle::disablevertex(); gle::disablecolor();
    gle::disabletexcoord0();
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glClientActiveTexture_(GL_TEXTURE0_ARB);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0);
    }
    gle::disable(); // resync gle enabled-mask after direct disables
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    xtravertsva += water.indices.length();
}

void renderterrainheightfield()
{
    if(!terrain.active || terrain.indices.empty()) { renderterrainwater(); return; }
    static Shader *splatshader = NULL;
    if(!splatshader) splatshader = useshaderbyname("terrainsplat");
    bool splat = splatshader && terrain.texdirt && terrain.texrock;
    static bool splatwarned = false;
    if(!splatshader && !splatwarned) { splatwarned = true; conoutf(CON_ERROR, "terrain splat fallback: shader %s dirt %s rock %s", splatshader ? "ok" : "missing", terrain.texdirt ? "ok" : "missing", terrain.texrock ? "ok" : "missing"); }
    // Run34: minimap capture is forward albedo; splat albedo is
    // calibrated dark for deferred sun+sky+GI, so minimap read
    // brown. Boost only the minimap pass. Param must be set
    // before shader->set() or it uploads on the next bind and
    // the main pass reads the 0 default (black terrain, rb34d).
    extern bool minimapping;
    GLOBALPARAMF(terrainminimap, (minimapping ? 3.1f : 1.0f)); // run35: compensate darker splat albedo
    if(splat) splatshader->set(); else SETSHADER(rgbonly);
    // Defensive unit0 before any bind (run30 Blocker 3 TMU leak).
    glActiveTexture_(GL_TEXTURE0_ARB);
    if(terrain.tex) glBindTexture(GL_TEXTURE_2D, terrain.tex->id);
    if(splat)
    {
        glActiveTexture_(GL_TEXTURE1_ARB); glBindTexture(GL_TEXTURE_2D, terrain.texdirt->id);
        glActiveTexture_(GL_TEXTURE2_ARB); glBindTexture(GL_TEXTURE_2D, terrain.texrock->id);
        glActiveTexture_(GL_TEXTURE0_ARB);
    }
    // Generic gle attribs from VBO/EBO (run30): vvertex 0, vcolor 1,
    // vtexcoord0 2 (uv), vtexcoord1 3 (splat weights), vnormal 4.
    // Terrain::Vert offsets: pos 0, normal 12, color 24, u 28,
    // wu 36, stride 44.
    typedef char terrainvertstridecheck[sizeof(Terrain::Vert)==44 ? 1 : -1];
    const uchar *tbase = terrain.vbuf ? (const uchar *)0 : (const uchar *)terrain.verts.getbuf();
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, terrain.vbuf);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, terrain.ebuf);
    }
    gle::enablevertex();    gle::vertexpointer(sizeof(Terrain::Vert), tbase);
    gle::enablecolor();     gle::colorpointer(sizeof(Terrain::Vert), tbase+24);
    gle::enabletexcoord0(); gle::texcoord0pointer(sizeof(Terrain::Vert), tbase+28, GL_FLOAT, 4); // xy uv, zw splat weights (run36: vtexcoord1 read 0,0)
    gle::enablenormal();    gle::normalpointer(sizeof(Terrain::Vert), tbase+12);
    // Intel compat-profile aliasing: generic attribs 1-4 alias the
    // legacy color/texcoord/normal arrays; cleanupTMUs disabled the
    // legacy arrays, which starves the generic attribs on UHD 630
    // (run30 diag: VAO state correct, shader values zero). Enable
    // the legacy arrays with the same VBO offsets alongside.
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, sizeof(Terrain::Vert), tbase);
    glEnableClientState(GL_COLOR_ARRAY);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(Terrain::Vert), tbase+24);
    glEnableClientState(GL_NORMAL_ARRAY);
    glNormalPointer(GL_FLOAT, sizeof(Terrain::Vert), tbase+12);
    glClientActiveTexture_(GL_TEXTURE0_ARB);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glTexCoordPointer(2, GL_FLOAT, sizeof(Terrain::Vert), tbase+28);
    glDrawElements(GL_TRIANGLES, terrain.indices.length(), GL_UNSIGNED_INT,
                   terrain.ebuf ? (const void *)0 : (const void *)terrain.indices.getbuf());
    gle::disablevertex(); gle::disablecolor();
    gle::disabletexcoord0();
    gle::disablenormal();
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glClientActiveTexture_(GL_TEXTURE0_ARB);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0);
    }
    gle::disable(); // resync gle enabled-mask after direct disables
    xtravertsva += terrain.indices.length();
    // grass drawn by rendergrass() via generategrass() grasstris
    renderterrainwater();
}

VARF(ssterraincast, 0, 1, 1, clearshadowcache()); // run35: caster toggle must not reuse cached CSM depth
void renderterrainshadow()
{
    if(!ssterraincast || !terrain.active || terrain.shadowindices.empty()) return;
    const uchar *tbase = terrain.vbuf ? (const uchar *)0 : (const uchar *)terrain.verts.getbuf();
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, terrain.vbuf);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, terrain.sebuf);
    }
    gle::enablevertex(); gle::vertexpointer(sizeof(Terrain::Vert), tbase);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, sizeof(Terrain::Vert), tbase);
    // Single-sided heightfield: CSM pass culls GL_FRONT for closed
    // octree casters, which would cull the whole terrain surface.
    // Draw both sides, restore caller cull state after.
    GLint cullmode = GL_BACK; GLboolean cullenabled = glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CULL_FACE_MODE, &cullmode);
    glDisable(GL_CULL_FACE);
    glDrawElements(GL_TRIANGLES, terrain.shadowindices.length(), GL_UNSIGNED_INT,
                   terrain.sebuf ? (const void *)0 : (const void *)terrain.shadowindices.getbuf());
    glCullFace(cullmode);
    if(cullenabled) glEnable(GL_CULL_FACE);
    gle::disablevertex();
    glDisableClientState(GL_VERTEX_ARRAY);
    if(hasVBO)
    {
        glBindBuffer_(GL_ARRAY_BUFFER_ARB, 0);
        glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER_ARB, 0);
    }
    gle::disable();
    xtravertsva += terrain.shadowindices.length();
}

bool terrainbounds(vec &bbmin, vec &bbmax)
{
    if(!terrain.active) return false;
    bbmin = vec(terrain.ox, terrain.oy, terrain.basez);
    bbmax = vec(terrain.ox + terrain.sx, terrain.oy + terrain.sy,
                terrain.basez + max(terrain.heightrange, 0.0f));
    return true;
}

bool terrainwaterat(float x, float y, float z, vec *flow)
{
    if(!water.active) return false;
    if(x < water.ox || x > water.ox+water.sx || y < water.oy || y > water.oy+water.sy) return false;
    if(z >= water.level) return false;
    if(flow) *flow = water.flow;
    return true;
}

float terrainwaterlevel() { return water.active ? water.level : -1e9f; }

float terraindeepwaterfactor(float x, float y, float feetz, vec *flow)
{
    if(flow) *flow = water.active ? water.flow : vec(0, 0, 0);
    if(!water.active || water.deepdepth <= 0) return 1.0f;
    if(x < water.ox || x > water.ox+water.sx || y < water.oy || y > water.oy+water.sy) return 1.0f;
    float groundz;
    if(!terrainheightat(x, y, groundz)) return 1.0f;
    // Use the lesser of channel depth and actual submergence: standing
    // on a bridge or bank above deep water is unaffected, and shallow
    // edges keep normal physics even beside a deep channel.
    float depth = min(water.level-groundz, water.level-feetz);
    if(depth <= water.deepdepth-2.0f) return 1.0f;
    float t = smooth01((depth-(water.deepdepth-2.0f))/4.0f);
    if(flow) flow->mul(1.0f + t*(water.deepcurrent-1.0f));
    return 1.0f - t*(1.0f-water.deepfactor);
}

const vector<grasstri> &terraingrasstris() { return terrain.grasstris; }
Texture *terraingrasstexture() { return terrain.active ? terrain.texgrass : NULL; }

// terrainwater level [ox oy sx sy flowx flowy texture]
// Bounds default to the terrain; flow is river current units/sec.
void terrainwater(float *level, float *ox, float *oy, float *sx, float *sy,
                  float *flowx, float *flowy, char *texname, int *numargs)
{
    water.active = false;
    water.verts.shrink(0);
    water.indices.shrink(0);
    water.level = *level;
    if(*numargs >= 5 && *sx > 0 && *sy > 0) { water.ox=*ox; water.oy=*oy; water.sx=*sx; water.sy=*sy; }
    else if(terrain.active) { water.ox=terrain.ox; water.oy=terrain.oy; water.sx=terrain.sx; water.sy=terrain.sy; }
    else { conoutf(CON_ERROR, "terrainwater: no terrain and no bounds given"); return; }
    water.flow = vec(*numargs >= 7 ? *flowx : 0, *numargs >= 7 ? *flowy : 0, 0);
    water.deepdepth = 0;
    water.deepfactor = 1;
    water.deepcurrent = 1;
    water.tex = textureload(*numargs >= 8 && texname[0] ? texname : "packages/golgotha/water2.jpg");
    water.active = true;
    buildwater();
    conoutf("terrainwater: level %.1f bounds (%.0f,%.0f) %.0fx%.0f flow %.1f %.1f, %d verts",
            water.level, water.ox, water.oy, water.sx, water.sy, water.flow.x, water.flow.y, water.verts.length());
}
COMMAND(terrainwater,"fffffffsN");

// terrainwaterdeep depth speedfactor currentmultiplier
// Map-scoped: deep channels become impractical to cross on foot, so
// bridges stay the route. Drowning/fall damage are server-side
// (fpsgame/server.cpp env tick), not added here.
void terrainwaterdeep(float *depth, float *factor, float *current)
{
    if(!water.active) { conoutf(CON_ERROR, "terrainwaterdeep: no terrainwater declared first"); return; }
    water.deepdepth = max(*depth, 0.0f);
    water.deepfactor = clamp(*factor, 0.0f, 1.0f);
    water.deepcurrent = max(*current, 0.0f);
    conoutf("terrainwaterdeep: depth %.1f speedfactor %.3f current x%.2f",
            water.deepdepth, water.deepfactor, water.deepcurrent);
}
COMMAND(terrainwaterdeep,"fff");

void terrainheightfield(char *file, float *ox, float *oy, float *sx, float *sy,
                        float *basez, float *height, char *texname,
                        float *uvscale, int *numargs)
{
    clearterrainheightfield();
    if(!file[0]) return;
    if(*sx <= 0 || *sy <= 0)
    {
        conoutf(CON_ERROR, "terrainheightfield: extent must be positive");
        return;
    }
    ImageData img;
    if(!loadimage(file, img) || img.w < 2 || img.h < 2)
    {
        conoutf(CON_ERROR, "terrainheightfield: could not load height image %s", file);
        return;
    }
    terrain.w = img.w; terrain.h = img.h;
    terrain.heights = new float[img.w*img.h];
    loop(y, img.h) loop(x, img.w)
    {
        const uchar *p = img.data + y*img.pitch + x*img.bpp;
        float t = img.bpp >= 3 ? (p[0]+p[1]+p[2])/(3.0f*255.0f) : p[0]/255.0f;
        terrain.heights[y*img.w+x] = *basez + t**height;
    }
    terrain.ox = *ox; terrain.oy = *oy;
    terrain.sx = *sx; terrain.sy = *sy;
    terrain.basez = *basez; terrain.heightrange = *height;
    terrain.uvscale = *numargs >= 9 && *uvscale > 0 ? *uvscale : 64.0f;
    terrain.tex = texname[0] ? textureload(texname) : NULL;
    if(texname[0]) conoutf("terrainheightfield: texture %s -> id %u %dx%d", texname, terrain.tex ? terrain.tex->id : 0, terrain.tex ? terrain.tex->w : 0, terrain.tex ? terrain.tex->h : 0);
    // Exact autograss texture string from krpg.cfg via texture.cpp
    // autograss(): agrad alpha gradient + premultiply. Plain load
    // was why prototype cards read as solid dark quads.
    terrain.texgrass = textureload("<agrad:0,0.2><ffskip><premul>packages/textures/grass_kurt2.png", 2);
    terrain.active = true;
    buildmesh();
    buildgrasstris();
    conoutf("terrainheightfield: %d grass tris (engine grass), splat %s", terrain.grasstris.length(),
            terrain.texdirt && terrain.texrock ? "on" : "off");
    conoutf("terrainheightfield: %s (%dx%d) at (%.0f,%.0f) size %.0fx%.0f basez %.0f height %.0f, %d verts",
            file, img.w, img.h, *ox, *oy, *sx, *sy, *basez, *height,
            terrain.verts.length());
}
COMMAND(terrainheightfield, "sffffffsfN");

// terrainsplat dirttexture rocktexture [controlimage]
// Call after terrainheightfield; rebuilds mesh weights + grass.
void terrainsplat(char *dirttex, char *rocktex, char *controlfile, int *numargs)
{
    if(!terrain.active) { conoutf(CON_ERROR, "terrainsplat: no terrain"); return; }
    if(dirttex[0]) terrain.texdirt = textureload(dirttex);
    if(rocktex[0]) terrain.texrock = textureload(rocktex);
    if(*numargs >= 3 && controlfile[0])
    {
        ImageData cimg;
        if(loadimage(controlfile, cimg) && cimg.w >= 2 && cimg.h >= 2 && cimg.bpp >= 3)
        {
            DELETEA(terrain.control);
            terrain.cw = cimg.w; terrain.ch = cimg.h;
            terrain.control = new float[cimg.w*cimg.h*3];
            loop(y, cimg.h) loop(x, cimg.w)
            {
                const uchar *cp = cimg.data + y*cimg.pitch + x*cimg.bpp;
                loop(k, 3) terrain.control[(y*cimg.w+x)*3+k] = cp[k]/255.0f;
            }
            conoutf("terrainsplat: control map %s %dx%d", controlfile, cimg.w, cimg.h);
        }
        else conoutf(CON_ERROR, "terrainsplat: could not load control image %s", controlfile);
    }
    buildmesh();
    buildgrasstris();
    conoutf("terrainsplat: dirt %s rock %s, %d grass tris (engine grass)", dirttex, rocktex, terrain.grasstris.length());
}
COMMAND(terrainsplat, "sssN");

// Debug/proof: report terrain height under a point.
void terrainheight(char *xs, char *ys)
{
    float z; vec n;
    if(terrainheightat(atof(xs), atof(ys), z, &n))
        conoutf("terrainheight %.0f %.0f -> z %.2f normal %.3f %.3f %.3f",
                atof(xs), atof(ys), z, n.x, n.y, n.z);
    else conoutf("terrainheight %.0f %.0f -> no terrain", atof(xs), atof(ys));
}
COMMAND(terrainheight, "ss");

// Proof harness: drop a fake player physent from (x,y,z) in 1-unit
// steps through the real collide() path and report where it lands.
// Lets headless runs prove terrain collision without a login session.
void terraincollidetest(float *x, float *y, float *z)
{
    physent d;
    d.o = vec(*x, *y, *z);
    d.radius = d.xradius = d.yradius = 3.0f;
    d.eyeheight = 15; d.aboveeye = 1;
    float tz; bool over = terrainheightat(*x, *y, tz);
    int steps = 0;
    while(steps < 2000 && !collide(&d, vec(0, 0, -1), 0.5f, false))
    {
        d.o.z -= 1.0f; steps++;
    }
    conoutf("terraincollidetest %.0f %.0f from %.0f -> landed eye z %.2f feet %.2f terrain z %s%.2f steps %d wall %.3f %.3f %.3f",
            *x, *y, *z, d.o.z, d.o.z-d.eyeheight, over ? "" : "none/", over ? tz : 0,
            steps, collidewall.x, collidewall.y, collidewall.z);
}
COMMAND(terraincollidetest, "fff");
