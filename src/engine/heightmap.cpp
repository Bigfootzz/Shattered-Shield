// Heightmap import -> octree terrain (Terrain3D mapping plan, phase 2).
//
// Editor command:
//
//   importheightmap <image> [grid] [basez] [height] [texture] [smooth]
//
// Loads a grayscale heightmap image (PNG/JPG/BMP, anything loadimage
// reads; colour images use luminance) and replaces the current map's
// geometry with heightfield terrain spanning the whole map in X/Y.
// The image is sampled bilinearly at the terrain vertices, so any
// image resolution works; the Java BG outline tool's rough output is
// a valid input, as are Gaea / World Machine / hand-painted exports.
// Image top row is +Y (north), image left column is -X (west), so the
// terrain matches the image as drawn when viewed from above.
//
//   grid     cube size of the terrain columns (power of two, 4..1024,
//            default 32). Smaller = finer terrain, more cubes. Corner
//            heights are stored in eighths of a cube, exactly like
//            hmapedit, so vertical resolution is grid/8.
//   basez    world Z of black (0) pixels (default worldsize/2, the
//            floor of a fresh empty map). Solid below the surface.
//   height   world units from black to white (default worldsize/8).
//            Negative inverts (white = low).
//   texture  texture slot for all terrain faces (default: the map's
//            default geometry texture). Repaint afterwards with the
//            normal texture / blend tools; they are untouched.
//   smooth   3x3 blur passes over the sampled heights before building
//            (default 0, max 8). Tames aliasing on steep slopes.
//
// This REPLACES all geometry in the map (entities are kept, the
// blendmap is reset): import into a new/empty map first, then build
// on top of the terrain. There is no undo for an import; save before
// importing over work you care about. Edit mode only; in coop edit
// it is blocked like other whole-map operations (the result is a
// normal octree, so saving/loading and the dedicated server need no
// changes and there is no protocol change).
//
// Steep slopes terrace at cube-layer boundaries (every `grid` world
// units of height): that is inherent to the Cube heightfield encoding,
// the same constraint hmapedit's pullhmap enforces. Without it, a cell
// whose corners straddle a layer boundary leaves a gap band showing
// dark interior faces. Smaller grid = finer columns and closer, less
// pronounced treads.
//
// Implementation: vertex heights on a (worldsize/grid + 1)^2 lattice,
// pulled into layer bands like hmapedit, then a recursive octree
// build that prunes nodes fully below the
// surface to solid leaves and fully above it to empty leaves, so flat
// plains and deep fill cost almost nothing. Surface cubes use the
// hmapedit encoding (solid cube, top Z edges set per corner), which
// keeps the result editable with hmapedit afterwards. A remip pass
// merges exactly-planar areas back into larger cubes.

#include "engine.h"

extern int nompedit;

namespace
{
    struct HeightmapImport
    {
        int grid;        // cube size
        int n;           // columns per side = worldsize / grid
        int texture;
        int *h;          // (n+1)*(n+1) vertex heights, in eighths of grid
        int cubes;       // surface cubes written (for the report)

        int heightat(int x, int y) const { return h[y*(n+1) + x]; }

        // Mirror of hmapedit's pushside for the top face (d = 2):
        // collapse a corner inward in X so a corner at/below the cube
        // base does not leave a degenerate sliver face.
        void pushside(cube &c, int x, int y, int z)
        {
            ivec a;
            getcubevector(c, 2, x, y, z, a);
            a[R[2]] = 8 - a[R[2]];
            setcubevector(c, 2, x, y, z, a);
        }

        void setcolumn(cube &c, int x, int y, int z)
        {
            // x, y, z are cube origins in world units; z is this cube's base.
            int gx = x/grid, gy = y/grid;
            int base8 = (z/grid)*8;
            int e[2][2];
            bool allempty = true, allsolid = true;
            loopi(2) loopj(2)
            {
                e[i][j] = heightat(gx+i, gy+j) - base8;
                if(e[i][j] > 0) allempty = false;
                if(e[i][j] < 8) allsolid = false;
            }
            loopi(6) c.texture[i] = texture;
            if(allempty) { emptyfaces(c); return; }
            solidfaces(c);
            if(allsolid) return;
            cubes++;
            loopi(2) loopj(2)
            {
                int f = e[i][j];
                if(f < 0 || (f == 0 && e[1-i][j] <= 0 && e[i][1-j] <= 0))
                {
                    pushside(c, i, j, 0);
                    pushside(c, i, j, 1);
                }
                edgeset(cubeedge(c, 2, i, j), 1, clamp(f, 0, 8));
            }
        }

        void build(cube &c, int x, int y, int z, int size)
        {
            if(size == grid) { setcolumn(c, x, y, z); return; }

            // Min/max vertex height over this node's XY footprint.
            int gx = x/grid, gy = y/grid, span = size/grid;
            int minh = heightat(gx, gy), maxh = minh;
            for(int j = gy; j <= gy+span; j++)
                for(int i = gx; i <= gx+span; i++)
                {
                    int v = heightat(i, j);
                    if(v < minh) minh = v;
                    if(v > maxh) maxh = v;
                }
            int base8 = (z/grid)*8, top8 = ((z+size)/grid)*8;
            if(top8 <= minh)
            {
                solidfaces(c);
                loopi(6) c.texture[i] = texture;
                return;
            }
            if(base8 >= maxh) { emptyfaces(c); return; }

            c.children = newcubes(F_EMPTY);
            int half = size/2;
            loopi(8)
            {
                ivec o(i, x, y, z, half);
                build(c.children[i], o.x, o.y, o.z, half);
            }
        }
    };

    float sampleimage(const ImageData &img, float u, float v)
    {
        // Bilinear sample, u/v in 0..1, returns luminance 0..1.
        float fx = clamp(u, 0.0f, 1.0f)*(img.w-1);
        float fy = clamp(v, 0.0f, 1.0f)*(img.h-1);
        int x0 = int(fx), y0 = int(fy);
        int x1 = min(x0+1, img.w-1), y1 = min(y0+1, img.h-1);
        float tx = fx-x0, ty = fy-y0;
        float s[4];
        const int xs[4] = {x0, x1, x0, x1};
        const int ys[4] = {y0, y0, y1, y1};
        loopi(4)
        {
            const uchar *p = img.data + ys[i]*img.pitch + xs[i]*img.bpp;
            s[i] = img.bpp >= 3 ? (p[0] + p[1] + p[2])/(3.0f*255.0f)
                                : p[0]/255.0f;
        }
        return (s[0]*(1-tx) + s[1]*tx)*(1-ty) + (s[2]*(1-tx) + s[3]*tx)*ty;
    }
}

void importheightmap(char *file, int *gridarg, int *basezarg, int *heightarg,
                     int *texturearg, int *smootharg, int *numargs)
{
    if(!file[0] || noedit() || (nompedit && multiplayer())) return;

    int grid = *numargs >= 2 ? *gridarg : 32;
    int basez = *numargs >= 3 ? *basezarg : worldsize/2;
    int height = *numargs >= 4 ? *heightarg : worldsize/8;
    int texture = *numargs >= 5 ? *texturearg : DEFAULT_GEOM;
    int smooth = *numargs >= 6 ? clamp(*smootharg, 0, 8) : 0;

    if(grid < 4 || grid > 1024 || (grid & (grid-1)) || grid > worldsize/2)
    {
        conoutf(CON_ERROR, "importheightmap: grid must be a power of two, 4..%d", min(1024, worldsize/2));
        return;
    }
    if(basez < 0 || basez >= worldsize ||
       basez + height < 0 || basez + height >= worldsize)
    {
        conoutf(CON_ERROR, "importheightmap: basez %d + height %d must stay inside the map (0..%d)",
                basez, height, worldsize);
        return;
    }
    if(texture < 0 || texture > 0xFFFF)
    {
        conoutf(CON_ERROR, "importheightmap: bad texture slot %d", texture);
        return;
    }

    ImageData img;
    if(!loadimage(file, img))
    {
        conoutf(CON_ERROR, "importheightmap: could not load image %s", file);
        return;
    }
    if(img.w < 2 || img.h < 2 || img.bpp < 1)
    {
        conoutf(CON_ERROR, "importheightmap: image too small (%dx%d)", img.w, img.h);
        return;
    }

    HeightmapImport imp;
    imp.grid = grid;
    imp.n = worldsize/grid;
    imp.texture = texture;
    imp.cubes = 0;
    imp.h = new int[(imp.n+1)*(imp.n+1)];

    // Vertex heights in eighths of a grid cube. Image top = +Y.
    loop(y, imp.n+1) loop(x, imp.n+1)
    {
        float t = sampleimage(img, float(x)/imp.n, 1.0f - float(y)/imp.n);
        float wz = basez + t*height;
        imp.h[y*(imp.n+1) + x] = int(floor(wz*8.0f/grid + 0.5f));
    }

    loop(pass, smooth)
    {
        int *src = new int[(imp.n+1)*(imp.n+1)];
        memcpy(src, imp.h, sizeof(int)*(imp.n+1)*(imp.n+1));
        loop(y, imp.n+1) loop(x, imp.n+1)
        {
            int sum = 0, div = 0;
            for(int j = max(y-1, 0); j <= min(y+1, imp.n); j++)
                for(int i = max(x-1, 0); i <= min(x+1, imp.n); i++)
                {
                    sum += src[j*(imp.n+1) + i];
                    div++;
                }
            imp.h[y*(imp.n+1) + x] = sum/div;
        }
        delete[] src;
    }

    // Pull vertex heights into cube-layer bands, mirroring hmapedit's
    // pullhmap (biasup = false): within a cell, corners may not
    // straddle a layer boundary, or the clamped top edge leaves a
    // gap band against the neighbouring column. The dual-layer case
    // (diagonal ridge crossing the boundary) is kept, as in hmap.
    // Clamping only lowers heights, so iterating to a fixed point
    // terminates; the cap is a safety net, not an expected path.
    loop(pass, 256)
    {
        bool changed = false;
        loop(y, imp.n) loop(x, imp.n)
        {
            int *o[4] = { &imp.h[y*(imp.n+1) + x],     &imp.h[y*(imp.n+1) + x+1],
                          &imp.h[(y+1)*(imp.n+1) + x], &imp.h[(y+1)*(imp.n+1) + x+1] };
            int q = 0;
            loopi(4) if(*o[i] < *o[q]) q = i;
            int par = (*o[q] & ~7) + 8;
            if(*o[q^3] > par && !(*o[q^1] < par || *o[q^2] < par))
            {
                if(*o[q^3] > par+8 || *o[q^1] != par || *o[q^2] != par)
                {
                    if(*o[q^3] > par+8) *o[q^3] = par+8;
                    *o[q^1] = *o[q^2] = par;
                    changed = true;
                }
            }
            else loopi(4) if(*o[i] > par) { *o[i] = par; changed = true; }
        }
        if(!changed) break;
    }

    // Replace the world geometry. Entities stay; the blendmap painted
    // on the old geometry is meaningless on the new terrain.
    freeocta(worldroot);
    worldroot = newcubes(F_EMPTY);
    int half = worldsize/2;
    loopi(8)
    {
        ivec o(i, 0, 0, 0, half);
        imp.build(worldroot[i], o.x, o.y, o.z, half);
    }
    delete[] imp.h;

    resetblendmap();
    mpremip(false); // merge exactly-planar areas, rebuild render data

    conoutf("importheightmap: %s (%dx%d) -> %dx%d columns of %d, basez %d height %d, %d surface cubes",
            file, img.w, img.h, imp.n, imp.n, grid, basez, height, imp.cubes);
}

COMMAND(importheightmap, "siiiiiN");
