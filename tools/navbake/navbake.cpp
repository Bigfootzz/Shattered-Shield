// navbake - Shattered Shield navmesh spike (Phase 2, standalone).
//
// Reads a Cube 2 .ogz map (READ ONLY), extracts world triangles from the
// octree leaf cubes, adds mapmodel collision boxes from the map .cfg,
// bakes a Recast navmesh, writes a .nav file (header + Detour blob),
// then runs Detour path queries between real spawn/NPC points and dumps
// overlay data (nav polys, paths, terrain height grid) for plotting.
//
// The .ogz reader and the cube-face extraction mirror the Cube 3 editor
// (~/workspace/cube-3/editor/src/main.cpp: OgzReader, faceFlags/faceVert,
// itself mirroring src/engine/worldio.cpp load_world/loadc and GENFACEVERTS
// in octa.h), reimplemented standalone here without Qt. This is the same
// octree->triangle walk a renderer (Cube 2 / Tesseract) does to build GPU
// geometry; Recast consumes those triangles as navigation input.
//
// Coordinates: Cube is Z-up (x, y, z). Recast/Detour are Y-up.
// Swizzle at bake and query: (x, y, z) -> (x, z, -y)  [proper rotation,
// preserves triangle winding / outward normals]. Inverse: (x, -z, y).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <zlib.h>

#include "Recast.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"
#include "DetourNavMeshQuery.h"

// ---------------------------------------------------------------- OGZ --

struct Entity {
    float x = 0, y = 0, z = 0;
    int16_t attr[5] = {};
    int type = 0;
};

struct Cube {
    int x = 0, y = 0, z = 0, size = 0;
    uint8_t edges[12] = {};
    int kind = 1; // OCTSAV_*: 1 empty, 2 solid, 3 normal, 4 lodcube
};

struct OgzMap {
    int version = 0, worldsize = 0;
    std::vector<Entity> entities;
    std::vector<Cube> cubes; // leaf cubes only
};

struct Reader {
    std::vector<uint8_t> data;
    size_t pos = 0;
    bool failed = false;
    int version = 0;
    bool need(size_t n) { if (pos + n > data.size()) failed = true; return !failed; }
    uint8_t u8() { return need(1) ? data[pos++] : 0; }
    uint16_t u16() { uint16_t v = 0; if (need(2)) { memcpy(&v, &data[pos], 2); pos += 2; } return v; }
    int32_t i32() { int32_t v = 0; if (need(4)) { memcpy(&v, &data[pos], 4); pos += 4; } return v; }
    float f32() { float v = 0; if (need(4)) { memcpy(&v, &data[pos], 4); pos += 4; } return v; }
    void skip(size_t n) { if (need(n)) pos += n; }

    void skipVslots(int numvslots) {
        while (numvslots > 0 && !failed) {
            const int changed = i32();
            if (changed < 0) { numvslots += changed; continue; }
            i32(); // prev
            numvslots--;
            if (changed & (1 << 0)) { const int n = u16(); for (int i = 0; i < n; ++i) { skip(u16()); skip(16); } }
            if (changed & (1 << 1)) f32();
            if (changed & (1 << 2)) i32();
            if (changed & (1 << 3)) { i32(); i32(); }
            if (changed & (1 << 4)) { f32(); f32(); }
            if (changed & (1 << 5)) i32();
            if (changed & (1 << 6)) { f32(); f32(); }
            if (changed & (1 << 7)) { f32(); f32(); f32(); }
        }
    }

    void loadCube(OgzMap &map, int ox, int oy, int oz, int size) {
        if (failed || size <= 0) { failed = true; return; }
        const int octsav = u8();
        const int kind = octsav & 0x7;
        if (kind == 0) { loadChildren(map, ox, oy, oz, size >> 1); return; }
        Cube c;
        c.x = ox; c.y = oy; c.z = oz; c.size = size; c.kind = kind;
        bool haschildren = false;
        if (kind == 4) haschildren = true;
        else if (kind == 1) memset(c.edges, 0, 12);
        else if (kind == 2) memset(c.edges, 0x80, 12);
        else if (kind == 3) { if (need(12)) { memcpy(c.edges, &data[pos], 12); pos += 12; } }
        else { failed = true; return; }
        for (int i = 0; i < 6; ++i) { if (version < 14) u8(); else u16(); }
        if (version < 7) skip(3);
        else if (version <= 32) {
            const int mask = u8();
            if (mask & 0x80) u8(); // old material byte
            if (mask & 0x3F) {
                int numsurfs = 6;
                for (int i = 0; i < numsurfs; ++i) {
                    if (i >= 6 || (mask & (1 << i))) {
                        uint8_t surf15 = 0;
                        if (need(16)) { surf15 = data[pos + 15]; pos += 16; }
                        if (i < 6) {
                            if (mask & 0x40) skip(12); // normalscompat
                            if (surf15 & 2) numsurfs++;
                        }
                    }
                }
            }
            if (version >= 20 && (octsav & 0x80)) {
                const int merged = u8();
                if (merged & 0x80) {
                    const int m = u8();
                    for (int j = 0; j < 6; ++j) if (m & (1 << j)) skip(8);
                }
            }
        } else { // v33 save format (same skipping as the Cube 3 editor)
            if (octsav & 0x40) u16();
            if (octsav & 0x80) u8();
            if (octsav & 0x20) {
                const int surfmask = u8();
                u8(); // totalverts
                for (int i = 0; i < 6; ++i) if (surfmask & (1 << i)) {
                    if (!need(4)) return;
                    const int vertmask = data[pos + 2];
                    const int numverts = data[pos + 3] & 15;
                    const bool dup = data[pos + 3] & 0x80;
                    pos += 4;
                    if (!numverts) continue;
                    bool hasxyz = vertmask & 0x04, hasuv = vertmask & 0x40, hasnorm = vertmask & 0x80;
                    if (numverts == 4 && hasxyz && (vertmask & 0x01)) { skip(8); hasxyz = false; }
                    if (numverts == 4 && hasuv && (vertmask & 0x02)) { skip(dup ? 16 : 8); hasuv = false; }
                    if (hasnorm && (vertmask & 0x08)) { skip(2); hasnorm = false; }
                    for (int k = 0; k < numverts; ++k) {
                        if (hasxyz) skip(4);
                        if (hasuv) skip(4);
                        if (hasnorm) skip(2);
                    }
                    if (dup && hasuv) skip(numverts * 4);
                }
            }
        }
        map.cubes.push_back(c);
        if (haschildren) loadChildren(map, ox, oy, oz, size >> 1);
    }

    void loadChildren(OgzMap &map, int ox, int oy, int oz, int size) {
        for (int i = 0; i < 8 && !failed; ++i)
            loadCube(map, ox + (i & 1) * size, oy + ((i >> 1) & 1) * size,
                     oz + ((i >> 2) & 1) * size, size);
    }
};

static bool readOgz(const char *path, OgzMap &map, uint32_t &fileCrc) {
    // CRC of the raw .ogz file bytes: the stale-nav check value.
    fileCrc = 0;
    if (FILE *f = fopen(path, "rb")) {
        uint8_t buf[65536]; size_t n;
        uLong crc = crc32(0L, Z_NULL, 0);
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) crc = crc32(crc, buf, (uInt)n);
        fclose(f);
        fileCrc = (uint32_t)crc;
    }
    gzFile f = gzopen(path, "rb");
    if (!f) return false;
    Reader r;
    uint8_t buf[65536]; int got;
    while ((got = gzread(f, buf, sizeof(buf))) > 0)
        r.data.insert(r.data.end(), buf, buf + got);
    gzclose(f);
    if (r.data.size() < 40 || memcmp(r.data.data(), "OCTA", 4) != 0) return false;
    r.pos = 4;
    map.version = r.version = r.i32();
    r.i32(); // headersize
    map.worldsize = r.i32();
    const int numents = r.i32();
    r.i32(); // numpvs
    r.i32(); // lightmaps
    int numvars = 0, numvslots = 0;
    if (r.version <= 28) r.skip(196 - 28);
    else {
        r.i32(); // blendmap
        numvars = r.i32();
        numvslots = r.version <= 29 ? 0 : r.i32();
        if (r.version <= 29) r.i32();
    }
    if (map.worldsize <= 0 || numents < 0) return false;
    for (int i = 0; i < numvars && !r.failed; ++i) {
        const int type = r.u8();
        r.skip(r.u16());
        if (type == 0) r.i32();
        else if (type == 1) r.f32();
        else if (type == 2) r.skip(r.u16());
    }
    int eif = 0;
    if (r.version >= 16) {
        const int len = r.u8();
        r.skip(len + 1); // gametype
        eif = r.u16();   // extra entity info size (64 on rpg_01)
        r.skip(r.u16()); // game extras
    }
    if (r.version < 14) r.skip(256);
    else r.skip(r.u16() * 2); // texmru
    for (int i = 0; i < numents && !r.failed; ++i) {
        Entity e;
        e.x = r.f32(); e.y = r.f32(); e.z = r.f32();
        for (int a = 0; a < 5; ++a) e.attr[a] = (int16_t)r.u16();
        e.type = r.u8();
        r.u8(); // reserved
        r.skip(eif);
        map.entities.push_back(e);
    }
    r.skipVslots(numvslots);
    r.loadChildren(map, 0, 0, 0, map.worldsize >> 1);
    return !r.failed && !map.cubes.empty();
}

// ------------------------------------------------------- triangulation --

// Face corner flags per orient, from GENFACEVERTS in octa.h (via editor).
static const int kFaceFlags[6][4][3] = {
    {{0,1,1},{0,1,0},{0,0,0},{0,0,1}}, // left   -x
    {{1,1,1},{1,0,1},{1,0,0},{1,1,0}}, // right  +x
    {{1,0,1},{0,0,1},{0,0,0},{1,0,0}}, // back   -y
    {{0,1,0},{0,1,1},{1,1,1},{1,1,0}}, // front  +y
    {{0,0,0},{0,1,0},{1,1,0},{1,0,0}}, // bottom -z
    {{0,0,1},{1,0,1},{1,1,1},{0,1,1}}, // top    +z
};

static void faceVert(const Cube &c, const int f[3], float out[3]) {
    auto edge = [&](int d, int a, int b, int coord) {
        const int e = c.edges[(d << 2) + (b << 1) + a];
        return coord ? (e >> 4) : (e & 0xF);
    };
    const float s = c.size / 8.0f;
    out[0] = c.x + edge(0, f[1], f[2], f[0]) * s;
    out[1] = c.y + edge(1, f[2], f[0], f[1]) * s;
    out[2] = c.z + edge(2, f[0], f[1], f[2]) * s;
}

struct TriSoup {
    std::vector<float> verts; // Y-up (x, z, -y)
    std::vector<int> tris;
    std::vector<unsigned char> triAreas; // 0 = unwalkable override, else 63 default later
    std::unordered_map<uint64_t, int> dedup;
    int addVert(float cx, float cy, float cz) { // cube coords in
        // Coordinates are multiples of 0.5 (size>=4 cubes, edge step size/8);
        // quantize to 1/8 for an exact dedup key.
        const int qx = (int)lroundf(cx * 8), qy = (int)lroundf(cy * 8), qz = (int)lroundf(cz * 8);
        const uint64_t key = ((uint64_t)(qx + 4096) << 42) |
                             ((uint64_t)(qy + 4096) << 21) |
                             (uint64_t)(qz + 4096);
        auto it = dedup.find(key);
        if (it != dedup.end()) return it->second;
        const int idx = (int)(verts.size() / 3);
        verts.push_back(cx); verts.push_back(cz); verts.push_back(-cy); // swizzle
        dedup[key] = idx;
        return idx;
    }
    void addTri(float a[3], float b[3], float c[3], unsigned char area = 63) {
        const int ia = addVert(a[0], a[1], a[2]);
        const int ib = addVert(b[0], b[1], b[2]);
        const int ic = addVert(c[0], c[1], c[2]);
        if (ia == ib || ib == ic || ia == ic) return;
        tris.push_back(ia); tris.push_back(ib); tris.push_back(ic);
        triAreas.push_back(area);
    }
    void addBox(float cx, float cy, float z0, float z1, float half) {
        float p[8][3];
        for (int i = 0; i < 8; ++i) {
            p[i][0] = cx + ((i & 1) ? half : -half);
            p[i][1] = cy + ((i & 2) ? half : -half);
            p[i][2] = (i & 4) ? z1 : z0;
        }
        static const int faces[6][4] = {
            {0,2,6,4}, {1,5,7,3}, {0,1,5,4}, {2,6,7,3}, {0,4,5,1}, {4,6,7,5}};
        // winding checked outward per face below via the same order the
        // cube faces use is overkill; Recast slope marking needs the top
        // face normal up and side faces horizontal - verify by construction:
        // top {4,6,7,5}: (6-4)=(-x,+y) x (7-4)=(0,+y) -> +z. good.
        for (auto &fc : faces) {
            addTri(p[fc[0]], p[fc[1]], p[fc[2]]);
            addTri(p[fc[0]], p[fc[2]], p[fc[3]]);
        }
    }
};

// Map cfg reading, following exec chains like the game/editor:
// Riverbend execs krpg.cfg for mapmodel slots 0-87 then appends its
// own, and declares its ground as a cfg heightfield (the .ogz holds
// almost no octree), so a navbake that only reads the top cfg and
// the octree bakes an empty soup there.
struct TerrainCfg {
    bool active = false;
    std::string image; // path as written in cfg (game-root relative)
    float ox = 0, oy = 0, sx = 0, sy = 0, basez = 0, height = 0;
    bool waterActive = false;
    float waterLevel = 0;
};
struct MapCfg {
    std::vector<std::pair<float, float>> models; // radius, height by slot
    TerrainCfg terrain;
};
static std::string dirOf(const std::string &path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}
static bool fileExists(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (f) (void)fclose(f);
    return f != nullptr;
}
// Resolve a cfg-written path ("packages/base/x.png") against the
// game root inferred from the map cfg location, then as written,
// then beside the cfg.
static std::string resolveCfgPath(const std::string &rel,
                                  const std::string &cfgPath) {
    if (fileExists(rel)) return rel;
    const std::string dir = dirOf(cfgPath);
    const std::string beside = dir + "/" + rel;
    if (fileExists(beside)) return beside;
    // cfg is <root>/packages/base/<map>.cfg: root is two dirs up.
    const std::string root = dirOf(dirOf(dir));
    const std::string fromRoot = root + "/" + rel;
    if (fileExists(fromRoot)) return fromRoot;
    const size_t slash = rel.find_last_of('/');
    const std::string base = slash == std::string::npos ? rel : rel.substr(slash + 1);
    const std::string local = dir + "/" + base;
    if (fileExists(local)) return local;
    return rel; // caller reports the missing file by this name
}
static void readCfgInto(const std::string &cfgPath, MapCfg &out, int depth) {
    if (depth > 8) return;
    FILE *f = fopen(cfgPath.c_str(), "r");
    if (!f) {
        fprintf(stderr, "navbake: cannot open cfg %s\n", cfgPath.c_str());
        return;
    }
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        // strip // comments (paths never contain //)
        if (char *c = strstr(line, "//")) *c = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        float radius, height;
        char word[512];
        if (sscanf(p, "exec \"%511[^\"]\"", word) == 1) {
            readCfgInto(resolveCfgPath(word, cfgPath), out, depth + 1);
        } else if (strncmp(p, "mapmodelreset", 13) == 0) {
            out.models.clear();
        } else if (sscanf(p, "mapmodel %f %f", &radius, &height) == 2) {
            out.models.push_back({radius, height});
        } else if (strncmp(p, "terrainheightfield", 18) == 0) {
            TerrainCfg t;
            char img[512] = {};
            if (sscanf(p, "terrainheightfield \"%511[^\"]\" %f %f %f %f %f %f",
                       img, &t.ox, &t.oy, &t.sx, &t.sy, &t.basez,
                       &t.height) == 7 && t.sx > 0 && t.sy > 0) {
                t.active = true;
                t.image = img;
                const bool water = out.terrain.waterActive;
                const float level = out.terrain.waterLevel;
                out.terrain = t;
                out.terrain.waterActive = water;
                out.terrain.waterLevel = level;
            }
        } else if (strncmp(p, "terrainwater ", 13) == 0 ||
                   strncmp(p, "terrainwater\t", 13) == 0) {
            float level;
            if (sscanf(p, "terrainwater %f", &level) == 1) {
                out.terrain.waterActive = true;
                out.terrain.waterLevel = level;
            }
        }
    }
    (void)fclose(f);
}

// Minimal PNG heightmap reader (zlib inflate + unfilter), same
// luminance semantics as game terrain.cpp loadimage path: colour
// images use channel mean, image top row is +Y (north).
struct HeightImage {
    int w = 0, h = 0;
    std::vector<float> lum; // 0..1, row-major top row first
};
static bool readPngHeight(const std::string &path, HeightImage &img) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> d;
    uint8_t buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) d.insert(d.end(), buf, buf + n);
    (void)fclose(f);
    static const uint8_t magic[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (d.size() < 8 || memcmp(d.data(), magic, 8) != 0) return false;
    int w = 0, h = 0, depth = 0, color = 0, interlace = 0;
    std::vector<uint8_t> idat, palette;
    size_t pos = 8;
    auto be32 = [&](size_t o) -> uint32_t {
        return (uint32_t(d[o]) << 24) | (uint32_t(d[o + 1]) << 16) |
               (uint32_t(d[o + 2]) << 8) | uint32_t(d[o + 3]);
    };
    while (pos + 12 <= d.size()) {
        const uint32_t len = be32(pos);
        if (pos + 12 + len > d.size()) return false;
        const uint8_t *type = &d[pos + 4];
        const uint8_t *data = &d[pos + 8];
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = (int)be32(pos + 8); h = (int)be32(pos + 12);
            depth = data[8]; color = data[9]; interlace = data[12];
        } else if (!memcmp(type, "PLTE", 4)) {
            palette.assign(data, data + len);
        } else if (!memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), data, data + len);
        } else if (!memcmp(type, "IEND", 4)) {
            break;
        }
        pos += 12 + len;
    }
    if (w < 2 || h < 2 || interlace != 0) return false;
    int channels = 0;
    switch (color) {
        case 0: channels = 1; break; // gray
        case 2: channels = 3; break; // rgb
        case 3: channels = 1; break; // palette
        case 4: channels = 2; break; // gray+alpha
        case 6: channels = 4; break; // rgba
        default: return false;
    }
    if (depth != 8 && depth != 16) return false;
    const int bpp = channels * (depth / 8); // bytes per pixel
    const size_t stride = (size_t)w * bpp;
    std::vector<uint8_t> raw((stride + 1) * h);
    uLongf rawLen = (uLongf)raw.size();
    if (uncompress(raw.data(), &rawLen, idat.data(), (uLong)idat.size()) != Z_OK)
        return false;
    std::vector<uint8_t> px(stride * h);
    for (int y = 0; y < h; ++y) {
        const uint8_t filter = raw[y * (stride + 1)];
        const uint8_t *src = &raw[y * (stride + 1) + 1];
        uint8_t *dst = &px[y * stride];
        const uint8_t *up = y ? &px[(y - 1) * stride] : nullptr;
        for (size_t x = 0; x < stride; ++x) {
            const int a = x >= (size_t)bpp ? dst[x - bpp] : 0;
            const int b = up ? up[x] : 0;
            const int c = (up && x >= (size_t)bpp) ? up[x - bpp] : 0;
            int v = src[x];
            switch (filter) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: {
                    const int pp = a + b - c;
                    const int pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
                    v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                    break;
                }
                default: return false;
            }
            dst[x] = (uint8_t)(v & 0xff);
        }
    }
    img.w = w; img.h = h;
    img.lum.resize((size_t)w * h);
    const float scale = depth == 16 ? 1.0f / 65535.0f : 1.0f / 255.0f;
    for (int i = 0; i < w * h; ++i) {
        const uint8_t *p = &px[(size_t)i * bpp];
        auto chan = [&](int k) -> float {
            return depth == 16 ? ((p[k * 2] << 8) | p[k * 2 + 1]) * scale
                               : p[k] * scale;
        };
        float t;
        if (color == 3) {
            const int idx = depth == 16 ? ((p[0] << 8) | p[1]) : p[0];
            if (idx * 3 + 2 < (int)palette.size())
                t = (palette[idx * 3] + palette[idx * 3 + 1] +
                     palette[idx * 3 + 2]) / (3.0f * 255.0f);
            else t = 0;
        } else if (channels >= 3) {
            t = (chan(0) + chan(1) + chan(2)) / 3.0f;
        } else {
            t = chan(0);
        }
        img.lum[i] = t;
    }
    return true;
}

// ---------------------------------------------------------------- main --

struct TestPoint { const char *label; float x, y, z; }; // cube coords, feet-ish

int main(int argc, char **argv) {
    const char *ogzPath = argc > 1 ? argv[1] : "rpg_01.ogz";
    const char *cfgPath = argc > 2 ? argv[2] : "rpg_01.cfg";
    const char *outNav  = argc > 3 ? argv[3] : "rpg_01.nav";
    const char *outDir  = argc > 4 ? argv[4] : ".";
    // Bake bounds (cube x0 y0 x1 y1, argv 9-12): restrict navmesh to the
    // intended play area so mobs cannot path across south fill/map edges.
    // rpg_01 play-area bounds are the default for that map (editor button
    // passes no bounds); explicit argv bounds override.
    const bool rpg01 = strstr(ogzPath, "rpg_01") != NULL;
    const bool hasBounds = argc > 12 || rpg01;
    const float bx0 = argc > 12 ? atof(argv[9]) : (rpg01 ? 800.0f : -1e9f);
    const float by0 = argc > 12 ? atof(argv[10]) : (rpg01 ? 1600.0f : -1e9f);
    const float bx1 = argc > 12 ? atof(argv[11]) : (rpg01 ? 3400.0f : 1e9f);
    const float by1 = argc > 12 ? atof(argv[12]) : (rpg01 ? 3950.0f : 1e9f);
    auto inBounds = [&](float x, float y){ return x>=bx0 && x<=bx1 && y>=by0 && y<=by1; };

    const auto t0 = std::chrono::steady_clock::now();
    OgzMap map; uint32_t ogzCrc = 0;
    if (!readOgz(ogzPath, map, ogzCrc)) { fprintf(stderr, "failed to parse %s\n", ogzPath); return 1; }
    int kinds[5] = {};
    for (auto &c : map.cubes) if (c.kind >= 0 && c.kind < 5) kinds[c.kind]++;
    printf("ogz: version=%d worldsize=%d entities=%zu leafCubes=%zu "
           "(empty=%d solid=%d normal=%d lod=%d) crc32=%08x\n",
           map.version, map.worldsize, map.entities.size(), map.cubes.size(),
           kinds[1], kinds[2], kinds[3], kinds[4], ogzCrc);

    // --- extract triangles ---
    TriSoup soup;
    soup.dedup.reserve(1 << 20);
    long cubesUsed = 0, cubesSkippedBig = 0;
    for (const Cube &c : map.cubes) {
        if (c.kind == 1) continue;              // empty
        if (c.size > 256) { cubesSkippedBig++; continue; } // border/sky mass
        if (!inBounds(c.x + c.size*0.5f, c.y + c.size*0.5f)) continue;
        cubesUsed++;
        for (int orient = 0; orient < 6; ++orient) {
            float v[4][3];
            for (int k = 0; k < 4; ++k) faceVert(c, kFaceFlags[orient][k], v[k]);
            soup.addTri(v[0], v[1], v[2]);
            soup.addTri(v[0], v[2], v[3]);
        }
    }
    const long octreeTris = (long)soup.tris.size() / 3;

    // --- map cfg (exec chains, mapmodel slots, heightfield) ---
    MapCfg mapCfg;
    readCfgInto(cfgPath, mapCfg, 0);
    const auto &models = mapCfg.models;

    // --- heightfield terrain triangles (cfg ground, first-class:
    // Riverbend's octree is nearly empty and the heightfield IS the
    // map). Same mesh the game builds: ~8u cells capped 257/side,
    // bilinear height, image top row = +Y. Deep water is marked
    // unwalkable so bots use the bridges; shallow shore stays
    // walkable. ---
    long terrainTris = 0;
    if (mapCfg.terrain.active) {
        const TerrainCfg &t = mapCfg.terrain;
        HeightImage img;
        const std::string imgPath = resolveCfgPath(t.image, cfgPath);
        if (!readPngHeight(imgPath, img)) {
            fprintf(stderr, "navbake: terrainheightfield image unreadable: %s\n",
                    imgPath.c_str());
            return 1;
        }
        auto sample = [&](float u, float v) -> float {
            // u/v 0..1 over image, v measured from image top
            const float fx = fminf(fmaxf(u, 0.0f), 1.0f) * (img.w - 1);
            const float fy = fminf(fmaxf(v, 0.0f), 1.0f) * (img.h - 1);
            const int x0 = (int)fx, y0 = (int)fy;
            const int x1 = x0 + 1 < img.w ? x0 + 1 : img.w - 1;
            const int y1 = y0 + 1 < img.h ? y0 + 1 : img.h - 1;
            const float tx = fx - x0, ty = fy - y0;
            const float s0 = img.lum[y0 * img.w + x0], s1 = img.lum[y0 * img.w + x1];
            const float s2 = img.lum[y1 * img.w + x0], s3 = img.lum[y1 * img.w + x1];
            return t.basez + ((s0 * (1 - tx) + s1 * tx) * (1 - ty) +
                              (s2 * (1 - tx) + s3 * tx) * ty) * t.height;
        };
        int gw = (int)(t.sx / 8) + 1; if (gw < 2) gw = 2; if (gw > 257) gw = 257;
        int gh = (int)(t.sy / 8) + 1; if (gh < 2) gh = 2; if (gh > 257) gh = 257;
        std::vector<float> grid((size_t)gw * gh * 3);
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x) {
                const float u = (float)x / (gw - 1), v = (float)y / (gh - 1);
                float *g = &grid[((size_t)y * gw + x) * 3];
                g[0] = t.ox + u * t.sx;
                g[1] = t.oy + v * t.sy;
                g[2] = sample(u, 1.0f - v);
            }
        for (int y = 0; y + 1 < gh; ++y)
            for (int x = 0; x + 1 < gw; ++x) {
                float *a = &grid[((size_t)y * gw + x) * 3];
                float *b = &grid[((size_t)y * gw + x + 1) * 3];
                float *c = &grid[((size_t)(y + 1) * gw + x) * 3];
                float *dd = &grid[((size_t)(y + 1) * gw + x + 1) * 3];
                if (!inBounds((a[0] + dd[0]) * 0.5f, (a[1] + dd[1]) * 0.5f))
                    continue;
                // Deep channel (>=12u submerged is impractical on
                // foot in game rules): centroid deeper than 8u
                // under the water plane does not walk.
                unsigned char area = 63;
                if (t.waterActive) {
                    const float cz = (a[2] + b[2] + c[2] + dd[2]) * 0.25f;
                    if (t.waterLevel - cz > 8.0f) area = 0;
                }
                soup.addTri(a, b, c, area);
                soup.addTri(b, dd, c, area);
                terrainTris += 2;
            }
        printf("terrain: %s %dx%d at (%.0f,%.0f) size %.0fx%.0f basez %.0f "
               "height %.0f grid %dx%d tris=%ld water=%s\n",
               imgPath.c_str(), img.w, img.h, t.ox, t.oy, t.sx, t.sy,
               t.basez, t.height, gw, gh, terrainTris,
               t.waterActive ? "yes" : "no");
    }

    // --- mapmodel collision boxes (ET_MAPMODEL=2, attr2 = model index) ---
    int mmEnts = 0, mmBoxes = 0;
    for (const Entity &e : map.entities) {
        if (e.type != 2) continue;
        mmEnts++;
        const int idx = e.attr[1];
        if (idx < 0 || idx >= (int)models.size()) continue;
        const float radius = models[idx].first, height = models[idx].second;
        if (radius <= 0 || height <= 0) continue; // non-colliding prop
        if (!inBounds(e.x, e.y)) continue;
        soup.addBox(e.x, e.y, e.z - 4, e.z + height, radius);
        mmBoxes++;
    }
    const int nverts = (int)soup.verts.size() / 3;
    const int ntris = (int)soup.tris.size() / 3;
    printf("triangles: cubesUsed=%ld skippedBig=%ld octreeTris=%ld terrainTris=%ld "
           "mapmodelEnts=%d boxes=%d (cfg models=%zu) totalVerts=%d totalTris=%d\n",
           cubesUsed, cubesSkippedBig, octreeTris, terrainTris, mmEnts, mmBoxes,
           models.size(), nverts, ntris);
    if (nverts == 0 || ntris == 0) {
        // Empty soup used to segfault in rcCalcBounds (Riverbend:
        // heightfield ground navbake did not read). Fail by name.
        fprintf(stderr, "navbake: no walkable geometry extracted from %s "
                        "(octree empty and no terrainheightfield?)\n", ogzPath);
        return 1;
    }

    // --- Recast bake (mob params from the plan) ---
    rcContext ctx;
    rcConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cs = 2.0f;                    // cell size (world units)
    cfg.ch = 2.0f;                    // cell height
    // Optional experiment overrides: argv[5]=slope argv[6]=climb argv[7]=radius
    const float slopeDeg = argc > 5 ? atof(argv[5]) : 55.0f;  // plan: 45-60
    const float climbU   = argc > 6 ? atof(argv[6]) : 10.0f;  // step-up ~10
    const float radiusU  = argc > 7 ? atof(argv[7]) : 4.0f;   // mob radius ~4
    cfg.walkableSlopeAngle = slopeDeg;
    cfg.walkableHeight = (int)ceilf((argc > 13 ? atof(argv[13]) : 16.0f) / cfg.ch);
    cfg.walkableClimb  = (int)floorf(climbU / cfg.ch);
    cfg.walkableRadius = (int)ceilf(radiusU / cfg.cs);
    cfg.maxEdgeLen = (int)(64.0f / cfg.cs);
    cfg.maxSimplificationError = 1.3f;
    // 1024 cells = 64x64u: drops rooftops/ledges/under-terrain junk regions
    // (spike finding: 8*8 left 7667 singleton polys and 2 spawn pockets
    // isolated; 1024 halves the file and puts all 19 test points on the
    // main component). Trade-off: legit areas <64x64u are dropped too.
    cfg.minRegionArea = argc > 8 ? atoi(argv[8]) : 1024;
    cfg.mergeRegionArea = 20 * 20;
    cfg.maxVertsPerPoly = 6;
    cfg.detailSampleDist = cfg.cs * 6;
    cfg.detailSampleMaxError = cfg.ch;
    rcCalcBounds(soup.verts.data(), nverts, cfg.bmin, cfg.bmax);
    rcCalcGridSize(cfg.bmin, cfg.bmax, cfg.cs, &cfg.width, &cfg.height);
    cfg.borderSize = cfg.walkableRadius + 3;
    cfg.tileSize = cfg.width; // single tile
    printf("bake: grid=%dx%d cs=%.1f ch=%.1f slope=%.0f height=%d climb=%d radius=%d cells\n",
           cfg.width, cfg.height, cfg.cs, cfg.ch, cfg.walkableSlopeAngle,
           cfg.walkableHeight, cfg.walkableClimb, cfg.walkableRadius);
    printf("bounds Y-up: (%.0f,%.0f,%.0f)-(%.0f,%.0f,%.0f)\n",
           cfg.bmin[0], cfg.bmin[1], cfg.bmin[2], cfg.bmax[0], cfg.bmax[1], cfg.bmax[2]);

    const auto tb0 = std::chrono::steady_clock::now();
    rcHeightfield *hf = rcAllocHeightfield();
    if (!rcCreateHeightfield(&ctx, *hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch)) {
        fprintf(stderr, "rcCreateHeightfield failed\n"); return 1;
    }
    std::vector<unsigned char> areas(ntris, 0);
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, soup.verts.data(), nverts,
                            soup.tris.data(), ntris, areas.data());
    // Explicit unwalkable overrides (deep water) win over slope marking.
    for (int i = 0; i < ntris && i < (int)soup.triAreas.size(); ++i)
        if (soup.triAreas[i] == 0) areas[i] = 0;
    long walkableTris = 0;
    for (auto a : areas) if (a == RC_WALKABLE_AREA) walkableTris++;
    if (!rcRasterizeTriangles(&ctx, soup.verts.data(), nverts, soup.tris.data(),
                              areas.data(), ntris, *hf, cfg.walkableClimb)) {
        fprintf(stderr, "rcRasterizeTriangles failed\n"); return 1;
    }
    printf("rasterized: walkableTris=%ld spans=%d\n", walkableTris,
           rcGetHeightFieldSpanCount(&ctx, *hf));
    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *hf);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *hf);

    rcCompactHeightfield *chf = rcAllocCompactHeightfield();
    if (!rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf, *chf)) {
        fprintf(stderr, "rcBuildCompactHeightfield failed\n"); return 1;
    }
    rcFreeHeightField(hf);
    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf)) {
        fprintf(stderr, "rcErodeWalkableArea failed\n"); return 1;
    }
    if (!rcBuildDistanceField(&ctx, *chf) ||
        !rcBuildRegions(&ctx, *chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea)) {
        fprintf(stderr, "region build failed\n"); return 1;
    }
    printf("compact: spans=%d regions=%d\n", chf->spanCount, chf->maxRegions);

    rcContourSet *cset = rcAllocContourSet();
    if (!rcBuildContours(&ctx, *chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset)) {
        fprintf(stderr, "rcBuildContours failed\n"); return 1;
    }
    rcPolyMesh *pmesh = rcAllocPolyMesh();
    if (!rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh)) {
        fprintf(stderr, "rcBuildPolyMesh failed\n"); return 1;
    }
    rcPolyMeshDetail *dmesh = rcAllocPolyMeshDetail();
    if (!rcBuildPolyMeshDetail(&ctx, *pmesh, *chf, cfg.detailSampleDist,
                               cfg.detailSampleMaxError, *dmesh)) {
        fprintf(stderr, "rcBuildPolyMeshDetail failed\n"); return 1;
    }
    const double bakeSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - tb0).count();
    printf("polymesh: polys=%d verts=%d detailTris=%d bakeTime=%.2fs\n",
           pmesh->npolys, pmesh->nverts, dmesh->ntris, bakeSec);

    // --- Detour navmesh data ---
    std::vector<unsigned short> polyFlags(pmesh->npolys, 1);
    for (int i = 0; i < pmesh->npolys; ++i)
        if (pmesh->areas[i] == RC_WALKABLE_AREA) pmesh->areas[i] = 0;
    dtNavMeshCreateParams params;
    memset(&params, 0, sizeof(params));
    params.verts = pmesh->verts;
    params.vertCount = pmesh->nverts;
    params.polys = pmesh->polys;
    params.polyFlags = polyFlags.data();
    params.polyAreas = pmesh->areas;
    params.polyCount = pmesh->npolys;
    params.nvp = pmesh->nvp;
    params.detailMeshes = dmesh->meshes;
    params.detailVerts = dmesh->verts;
    params.detailVertsCount = dmesh->nverts;
    params.detailTris = dmesh->tris;
    params.detailTriCount = dmesh->ntris;
    params.walkableHeight = cfg.walkableHeight * cfg.ch;
    params.walkableRadius = cfg.walkableRadius * cfg.cs;
    params.walkableClimb = cfg.walkableClimb * cfg.ch;
    rcVcopy(params.bmin, pmesh->bmin);
    rcVcopy(params.bmax, pmesh->bmax);
    params.cs = cfg.cs;
    params.ch = cfg.ch;
    params.buildBvTree = true;
    unsigned char *navData = nullptr;
    int navDataSize = 0;
    if (!dtCreateNavMeshData(&params, &navData, &navDataSize)) {
        fprintf(stderr, "dtCreateNavMeshData failed\n"); return 1;
    }

    // .nav file: small header (magic, ogz crc32 for stale check, params)
    // + Detour blob.
    struct NavHeader {
        char magic[8];      // "SSNAV001"
        uint32_t ogzCrc32;
        float cs, ch, slope, walkHeight, walkClimb, walkRadius;
        uint32_t blobSize;
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "SSNAV001", 8);
    hdr.ogzCrc32 = ogzCrc;
    hdr.cs = cfg.cs; hdr.ch = cfg.ch; hdr.slope = cfg.walkableSlopeAngle;
    hdr.walkHeight = params.walkableHeight;
    hdr.walkClimb = params.walkableClimb;
    hdr.walkRadius = params.walkableRadius;
    hdr.blobSize = (uint32_t)navDataSize;
    if (FILE *f = fopen(outNav, "wb")) {
        fwrite(&hdr, sizeof(hdr), 1, f);
        fwrite(navData, 1, navDataSize, f);
        fclose(f);
    }
    printf("nav: %s header=%zu blob=%d total=%zu bytes\n", outNav,
           sizeof(hdr), navDataSize, sizeof(hdr) + (size_t)navDataSize);

    // --- Detour queries ---
    dtNavMesh *nav = dtAllocNavMesh();
    if (dtStatusFailed(nav->init(navData, navDataSize, DT_TILE_FREE_DATA))) {
        fprintf(stderr, "dtNavMesh init failed\n"); return 1;
    }
    dtNavMeshQuery *query = dtAllocNavMeshQuery();
    query->init(nav, 8192);
    dtQueryFilter filter;
    filter.setIncludeFlags(1);
    filter.setExcludeFlags(0);

    // Real points: playerstart entity + data/rpg/spawns_rpg_01.cfg +
    // data/rpg/npcs_rpg_01.cfg (z converted to feet where the cfg notes
    // give ground; query extents absorb the rest).
    // Town points only make sense on rpg_01; other maps test their
    // own playerstart entities (ET_PLAYERSTART=3) instead of
    // reporting a page of NO POLY for another map's coordinates.
    static const TestPoint townPoints[] = {
        {"playerstart (village)", 2220, 1972, 2109},
        {"Elder Maren (village)", 2228, 1980, 2101},
        {"Lady Abbott",           1756, 2054, 2133},
        {"Corvin merchant",       2117, 2286, 2095},
        {"Tomas",                 1960, 2480, 2160},
        {"Glimmer vendor",        1227, 2589, 2185},
        {"imp east field",        2800, 2400, 2051},
        {"imp west forest edge",  1300, 2050, 2180},
        {"puglin west forest",    1120, 2420, 2179},
        {"imp west forest north", 1480, 2520, 2180},
        {"imp east clearing",     3080, 2280, 2112},
        {"imp east homesteads",   3050, 2600, 2116},
        {"imp north road",        2200, 3350, 2116},
        {"puglin NW treeline",    1800, 3600, 2179},
        {"imp NW field",          2000, 3000, 2112},
        {"giant clearing 1",      1419, 3554, 2176},
        {"giant clearing 2",      1568, 3764, 2176},
        {"giant clearing 3",      1715, 3765, 2176},
        {"giant clearing 4",      1719, 3634, 2176},
    };
    std::vector<TestPoint> dynPoints;
    std::vector<std::string> dynLabels;
    dynLabels.reserve(32); dynPoints.reserve(32);
    if (!rpg01) {
        for (const Entity &e : map.entities) {
            if (e.type != 3) continue;
            dynLabels.push_back("playerstart team " + std::to_string(e.attr[1]));
            dynPoints.push_back({nullptr, e.x, e.y, e.z});
            if (dynPoints.size() >= 32) break;
        }
        for (size_t i = 0; i < dynPoints.size(); ++i)
            dynPoints[i].label = dynLabels[i].c_str();
    }
    const TestPoint *points = rpg01 ? townPoints : dynPoints.data();
    const int npoints = rpg01 ? (int)(sizeof(townPoints) / sizeof(townPoints[0]))
                              : (int)dynPoints.size();
    auto toYUp = [](const TestPoint &p, float out[3]) {
        out[0] = p.x; out[1] = p.z; out[2] = -p.y;
    };
    const float extents[3] = {32, 96, 32};
    dtPolyRef refs[64];
    float nearest[64][3];
    printf("\nnearest-poly check (horizontal snap distance, cube units):\n");
    for (int i = 0; i < npoints; ++i) {
        float p[3]; toYUp(points[i], p);
        refs[i] = 0;
        query->findNearestPoly(p, extents, &filter, &refs[i], nearest[i]);
        if (refs[i]) {
            const float dx = nearest[i][0] - p[0], dz = nearest[i][2] - p[2];
            printf("  %-24s (%4.0f,%4.0f) snap=%.1f heightDelta=%.1f\n",
                   points[i].label, points[i].x, points[i].y,
                   sqrtf(dx * dx + dz * dz), nearest[i][1] - p[1]);
        } else {
            printf("  %-24s (%4.0f,%4.0f) NO POLY within extents\n",
                   points[i].label, points[i].x, points[i].y);
        }
    }

    struct PathTest { int from, to; const char *label; };
    const PathTest tests[] = {
        {0, 15, "village playerstart -> giant clearing 1"},
        {15, 0, "giant clearing 1 -> village playerstart"},
        {8, 9,  "puglin west forest -> imp west forest north (field hump)"},
        {8, 13, "puglin west forest -> puglin NW treeline"},
        {0, 6,  "village playerstart -> imp east field"},
        {0, 10, "village playerstart -> imp east clearing"},
    };
    // overlay dump
    std::string overlayPath = std::string(outDir) + "/overlay-data.txt";
    FILE *ov = fopen(overlayPath.c_str(), "w");
    // terrain height grid: highest cube top per 8u cell (cubes <=128)
    const int HG = 512;
    std::vector<float> hgrid(HG * HG, -1e9f);
    for (const Cube &c : map.cubes) {
        if (c.kind == 1 || c.size > 256) continue;
        const float top = (float)(c.z + c.size);
        const int x0 = c.x / 8, x1 = (c.x + c.size - 1) / 8;
        const int y0 = c.y / 8, y1 = (c.y + c.size - 1) / 8;
        for (int gy = y0; gy <= y1 && gy < HG; ++gy)
            for (int gx = x0; gx <= x1 && gx < HG; ++gx)
                if (top > hgrid[gy * HG + gx]) hgrid[gy * HG + gx] = top;
    }
    if (ov) {
        fprintf(ov, "worldsize %d\n", map.worldsize);
        fprintf(ov, "hgrid %d 8\n", HG);
        for (int gy = 0; gy < HG; ++gy) {
            for (int gx = 0; gx < HG; ++gx)
                fprintf(ov, "%.0f ", hgrid[gy * HG + gx] < -1e8f ? 0 : hgrid[gy * HG + gx]);
            fprintf(ov, "\n");
        }
        // nav polys in cube coords (x, y=-z_yup, height=y_yup)
        const dtMeshTile *tile = const_cast<const dtNavMesh *>(nav)->getTile(0);
        fprintf(ov, "polys %d\n", tile->header->polyCount);
        for (int i = 0; i < tile->header->polyCount; ++i) {
            const dtPoly &poly = tile->polys[i];
            fprintf(ov, "poly");
            for (int j = 0; j < poly.vertCount; ++j) {
                const float *v = &tile->verts[poly.verts[j] * 3];
                fprintf(ov, " %.1f %.1f %.1f", v[0], -v[2], v[1]);
            }
            fprintf(ov, "\n");
        }
        for (int i = 0; i < npoints; ++i)
            fprintf(ov, "point %s|%.0f %.0f\n", points[i].label, points[i].x, points[i].y);
    }

    // Connectivity: BFS over tile poly neighbours.
    {
        const dtMeshTile *tile = const_cast<const dtNavMesh *>(nav)->getTile(0);
        const int np = tile->header->polyCount;
        std::vector<int> comp(np, -1);
        std::vector<int> compSize;
        std::vector<int> stack;
        for (int i = 0; i < np; ++i) {
            if (comp[i] >= 0 || tile->polys[i].getType() != DT_POLYTYPE_GROUND) continue;
            const int cid = (int)compSize.size();
            int sz = 0; stack.clear(); stack.push_back(i); comp[i] = cid;
            while (!stack.empty()) {
                const int cur = stack.back(); stack.pop_back(); sz++;
                const dtPoly &poly = tile->polys[cur];
                for (int j = 0; j < poly.vertCount; ++j) {
                    const unsigned short nei = poly.neis[j];
                    if (!nei || (nei & DT_EXT_LINK)) continue;
                    const int nb = nei - 1;
                    if (nb < np && comp[nb] < 0) { comp[nb] = cid; stack.push_back(nb); }
                }
            }
            compSize.push_back(sz);
        }
        int largest = 0, largestId = -1, singletons = 0;
        for (size_t i = 0; i < compSize.size(); ++i) {
            if (compSize[i] > largest) { largest = compSize[i]; largestId = (int)i; }
            if (compSize[i] == 1) singletons++;
        }
        printf("\nconnectivity: components=%zu largest=%d polys (%.1f%%) singletons=%d\n",
               compSize.size(), largest, 100.0 * largest / np, singletons);
        for (int i = 0; i < npoints; ++i) {
            if (!refs[i]) continue;
            const dtMeshTile *t2; const dtPoly *p2;
            nav->getTileAndPolyByRefUnsafe(refs[i], &t2, &p2);
            const int idx = (int)(p2 - t2->polys);
            printf("  %-24s component=%d size=%d %s\n", points[i].label,
                   comp[idx], comp[idx] >= 0 ? compSize[comp[idx]] : 0,
                   comp[idx] == largestId ? "(main)" : "(ISOLATED from main)");
        }
    }

    printf("\npath queries:\n");
    for (const PathTest &t : tests) {
        if (!rpg01) break; // town endpoint indices
        float sp[3], ep[3];
        toYUp(points[t.from], sp); toYUp(points[t.to], ep);
        if (!refs[t.from] || !refs[t.to]) {
            printf("  %s: FAIL (endpoint has no poly)\n", t.label);
            continue;
        }
        dtPolyRef path[4096];
        int npath = 0;
        dtStatus st = query->findPath(refs[t.from], refs[t.to], nearest[t.from],
                                      nearest[t.to], &filter, path, &npath, 4096);
        const bool complete = dtStatusSucceed(st) && !(st & DT_PARTIAL_RESULT) &&
                              npath > 0 && path[npath - 1] == refs[t.to];
        float straight[4096 * 3];
        unsigned char sflags[4096];
        dtPolyRef spoly[4096];
        int nstraight = 0;
        if (npath > 0)
            query->findStraightPath(nearest[t.from], nearest[t.to], path, npath,
                                    straight, sflags, spoly, &nstraight, 4096);
        double len = 0;
        for (int i = 1; i < nstraight; ++i) {
            const double dx = straight[i * 3] - straight[(i - 1) * 3];
            const double dy = straight[i * 3 + 1] - straight[(i - 1) * 3 + 1];
            const double dz = straight[i * 3 + 2] - straight[(i - 1) * 3 + 2];
            len += sqrt(dx * dx + dy * dy + dz * dz);
        }
        const double dx = ep[0] - sp[0], dz = ep[2] - sp[2];
        printf("  %s: %s polys=%d waypoints=%d length=%.0f (straight-line %.0f)\n",
               t.label, complete ? "OK" : "PARTIAL/FAIL", npath, nstraight,
               len, sqrt(dx * dx + dz * dz));
        if (ov && nstraight > 0) {
            fprintf(ov, "path %s|", t.label);
            for (int i = 0; i < nstraight; ++i)
                fprintf(ov, " %.1f %.1f", straight[i * 3], -straight[i * 3 + 2]);
            fprintf(ov, "\n");
        }
    }
    if (!rpg01 && npoints >= 2 && refs[0] && refs[npoints - 1]) {
        dtPolyRef path[4096];
        int npath = 0;
        dtStatus st = query->findPath(refs[0], refs[npoints - 1], nearest[0],
                                      nearest[npoints - 1], &filter, path,
                                      &npath, 4096);
        const bool complete = dtStatusSucceed(st) && !(st & DT_PARTIAL_RESULT) &&
                              npath > 0 && path[npath - 1] == refs[npoints - 1];
        printf("  playerstart[0] -> playerstart[%d]: %s polys=%d\n",
               npoints - 1, complete ? "OK" : "PARTIAL/FAIL", npath);
    }
    if (ov) fclose(ov);

    const double totalSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    printf("\ntotal %.2fs (bake %.2fs)\n", totalSec, bakeSec);
    return 0;
}
