#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include "navmesh.h"
#include "detour/Include/DetourNavMesh.h"
#include "detour/Include/DetourNavMeshQuery.h"

namespace rpg
{
    struct NavSet { dtNavMesh *mesh; dtNavMeshQuery *query; unsigned char *blob; };
    static NavSet navstd = { NULL, NULL, NULL }, navgiant = { NULL, NULL, NULL };
    static char navmap[128] = "";
    static bool navtried = false, navok = false;

    static uint32_t crc32file(const char *path, bool &ok)
    {
        ok = false;
        FILE *f = fopen(path, "rb");
        if(!f) return 0;
        static uint32_t table[256]; static bool built = false;
        if(!built) { for(int n = 0; n < 256; n++) { uint32_t c = n; for(int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; table[n] = c; } built = true; }
        uint32_t crc = 0xffffffffu; unsigned char buf[8192]; size_t n;
        while((n = fread(buf, 1, sizeof(buf), f)) > 0)
            for(size_t i = 0; i < n; i++) crc = table[(crc ^ buf[i]) & 0xff] ^ (crc >> 8);
        fclose(f); ok = true;
        return crc ^ 0xffffffffu;
    }
    static void navfree(NavSet &s)
    {
        if(s.query) dtFreeNavMeshQuery(s.query);
        if(s.mesh) dtFreeNavMesh(s.mesh); // blob owned via DT_TILE_FREE_DATA? no: we own it
        free(s.blob);
        s.mesh = NULL; s.query = NULL; s.blob = NULL;
    }
    // Try a few roots: cwd (install dir / repo root), packages relative.
    static FILE *openmapfile(const char *rel, char *used, int usedlen)
    {
        const char *roots[] = { "", "packages/base/", "../", "../../" };
        // rel already includes packages/base/ for first forms; try as-is then bare name roots
        FILE *f = fopen(rel, "rb");
        if(f) { snprintf(used, usedlen, "%s", rel); return f; }
        const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
        for(int i = 1; i < 4; i++)
        {
            char path[512]; snprintf(path, sizeof(path), "%s%s", roots[i], base);
            f = fopen(path, "rb");
            if(f) { snprintf(used, usedlen, "%s", path); return f; }
        }
        return NULL;
    }
    static bool loadone(const char *mapname, const char *suffix, uint32_t ogzcrc, bool ogzok, NavSet &out)
    {
        char rel[256], used[512];
        snprintf(rel, sizeof(rel), "packages/base/%s%s.nav", mapname, suffix);
        FILE *f = openmapfile(rel, used, sizeof(used));
        if(!f) { fprintf(stderr, "navmesh: %s not found, falling back\n", rel); return false; }
        struct { char magic[8]; uint32_t crc; float cs, ch, slope, wh, wc, wr; uint32_t blob; } hdr;
        if(fread(&hdr, sizeof(hdr), 1, f) != 1 || memcmp(hdr.magic, "SSNAV001", 8))
        { fclose(f); fprintf(stderr, "navmesh: %s bad header, falling back\n", used); return false; }
        if(ogzok && hdr.crc != ogzcrc)
        { fclose(f); fprintf(stderr, "navmesh: %s STALE (ogz crc %08x != nav %08x), rebake needed, falling back\n", used, ogzcrc, hdr.crc); return false; }
        out.blob = (unsigned char *)malloc(hdr.blob);
        if(fread(out.blob, 1, hdr.blob, f) != hdr.blob) { fclose(f); navfree(out); return false; }
        fclose(f);
        out.mesh = dtAllocNavMesh();
        if(dtStatusFailed(out.mesh->init(out.blob, hdr.blob, 0))) { navfree(out); return false; }
        out.query = dtAllocNavMeshQuery();
        if(dtStatusFailed(out.query->init(out.mesh, 8192))) { navfree(out); return false; }
        fprintf(stderr, "navmesh: loaded %s (radius %.0f, crc ok)\n", used, hdr.wr);
        return true;
    }
    bool navload(const char *mapname)
    {
        if(!mapname || !mapname[0]) return false;
        if(navtried && !strcmp(navmap, mapname)) return navok;
        navfree(navstd); navfree(navgiant);
        snprintf(navmap, sizeof(navmap), "%s", mapname);
        navtried = true; navok = false;
        char rel[256], used[512];
        snprintf(rel, sizeof(rel), "packages/base/%s.ogz", mapname);
        FILE *f = openmapfile(rel, used, sizeof(used));
        bool ogzok = false; uint32_t crc = 0;
        if(f) { fclose(f); crc = crc32file(used, ogzok); }
        navok = loadone(mapname, "", crc, ogzok, navstd);
        loadone(mapname, "_giant", crc, ogzok, navgiant); // optional
        return navok;
    }
    bool navavailable(bool giant) { return giant ? navgiant.query != NULL : navstd.query != NULL; }
    static NavSet *pick(bool giant) { return giant && navgiant.query ? &navgiant : &navstd; }
    bool navsnap(float x, float y, float z, float &ox, float &oy, float &oz, bool giant)
    {
        NavSet *s = pick(giant);
        if(!s->query) return false;
        float p[3] = { x, z, -y }, ext[3] = { 24, 48, 24 }, near[3];
        dtQueryFilter filter; filter.setIncludeFlags(1); filter.setExcludeFlags(0);
        dtPolyRef ref = 0;
        if(dtStatusFailed(s->query->findNearestPoly(p, ext, &filter, &ref, near)) || !ref) return false;
        ox = near[0]; oy = -near[2]; oz = near[1];
        return true;
    }
    int navpath(float x0, float y0, float z0, float x1, float y1, float z1,
                float (*points)[3], int maxpoints, bool giant)
    {
        NavSet *s = pick(giant);
        if(!s->query || maxpoints <= 0) return 0;
        float a[3] = { x0, z0, -y0 }, b[3] = { x1, z1, -y1 }, ext[3] = { 24, 64, 24 };
        dtQueryFilter filter; filter.setIncludeFlags(1); filter.setExcludeFlags(0);
        dtPolyRef ra = 0, rb = 0; float na[3], nb[3];
        if(dtStatusFailed(s->query->findNearestPoly(a, ext, &filter, &ra, na)) || !ra) return 0;
        if(dtStatusFailed(s->query->findNearestPoly(b, ext, &filter, &rb, nb)) || !rb) return 0;
        dtPolyRef polys[512]; int npolys = 0;
        dtStatus st = s->query->findPath(ra, rb, na, nb, &filter, polys, &npolys, 512);
        if(dtStatusFailed(st) || npolys == 0) return 0;
        if(st & DT_PARTIAL_RESULT) return 0; // unreachable: caller evades/falls back
        float straight[64 * 3]; unsigned char flags[64]; dtPolyRef refs[64]; int nstraight = 0;
        st = s->query->findStraightPath(na, nb, polys, npolys, straight, flags, refs, &nstraight, 64);
        if(dtStatusFailed(st) || nstraight == 0) return 0;
        int n = 0;
        for(int i = 0; i < nstraight && n < maxpoints; i++)
        {
            points[n][0] = straight[i*3]; points[n][1] = -straight[i*3+2]; points[n][2] = straight[i*3+1];
            n++;
        }
        return n;
    }
}
