// Navmesh (Recast/Detour, Dec 17): runtime Detour queries for mob and
// patrol movement. Baked offline by tools/navbake into
// packages/base/<map>.nav (standard radius) and <map>_giant.nav
// (giant radius). Header carries the .ogz CRC32: a stale nav (map
// edited since bake) is refused and callers fall back to beeline /
// contour steering. Linked into both client and server via the rpg lib.
#ifndef SS_RPG_NAVMESH_H
#define SS_RPG_NAVMESH_H
namespace rpg
{
    // Load (or reload) navmeshes for mapname. Returns true if the
    // standard mesh loaded and its CRC matches the .ogz on disk.
    bool navload(const char *mapname);
    bool navavailable(bool giant = false);
    // Path from (x0,y0,z0) to (x1,y1,z1) in cube coords (feet z).
    // Fills up to maxpoints waypoints (cube coords, feet z), returns
    // count, 0 = no path (caller falls back). giant selects the
    // large-radius mesh, falling back to standard if absent.
    int navpath(float x0, float y0, float z0, float x1, float y1, float z1,
                float (*points)[3], int maxpoints, bool giant = false);
    // Snap a point to the navmesh; returns false if none nearby.
    bool navsnap(float x, float y, float z, float &ox, float &oy, float &oz, bool giant = false);
}
#endif
