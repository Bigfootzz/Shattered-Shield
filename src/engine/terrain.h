// Heightfield terrain layer (Terrain3D-style, prototype Dec 24 2026).
//
// A smooth triangle-mesh terrain that lives alongside the octree in a
// map: octree keeps buildings/ruins/bridges, this layer is the ground.
// Declared from the map cfg, e.g.:
//
//   terrainheightfield "packages/base/mymap_height.png" \
//       256 256 1536 1024 2100 120 "packages/texturebase/kenney/loopix-grass.jpg" 64
//
//   image   grayscale heightmap (PNG/JPG/BMP via loadimage; colour
//           images use luminance). Image top row is +Y (north), left
//           column is -X (west), matching importheightmap. This is
//           the shape a Terrain3D height export takes; no Godot
//           runtime is involved.
//   ox oy   world XY of the terrain's south-west corner
//   sx sy   world XY extent
//   basez   world Z of black (0) pixels
//   height  world units from black to white
//   texture diffuse texture path (textureload, packages/... form), tiled every
//           uvscale world units
//   uvscale world units per texture repeat (default 64)
//
//   terrainsplat dirttexture rocktexture [controlimage]
// (after terrainheightfield). Control RGB = dirt/grass-boost/rock;
// slope (rock) and low-height (dirt) rules apply underneath.
// Grass: grass-weight cells feed the engine autograss system
// (grass.cpp), same quads/texture/vars as octree grass.
//   terrainwater level [ox oy sx sy flowx flowy texture]
// Water plane/volume (river/lake): transparent animated surface,
// shore fade by depth, swim/slow/splash via existing liquid
// physics, flow = river current in units/sec. Drowning is
// server-side (fpsgame/server.cpp env tick reads this plane
// from the map cfg); nothing here damages the player.
//   terrainwaterdeep depth speedfactor currentmultiplier
// Optional map-scoped deep-water rule (after terrainwater): once the
// submerged depth reaches depth, horizontal movement is scaled toward
// speedfactor and the river current is multiplied, so deep channels
// force bridge routes while shallow edges keep normal water physics.
// One terrain per map in this slice; a second command replaces it.
// Cleared by resetmap() on map load/newmap, so maps without the
// command are untouched. Collision (physics.cpp collide/raycube)
// samples the same height function the renderer meshes, so what you
// see is what you walk on. Editor brushes, splat/control maps,
// navmesh, grass scatter and dedicated-server validation are NOT in
// this slice.
#ifndef TERRAIN_H
#define TERRAIN_H

struct vec;
struct grasstri;
struct Texture;
template<class T> struct vector;

void clearterrainheightfield();
void renderterrainheightfield();
// Depth-only heightfield draw for shadow caster passes (CSM/RSM/
// point/spot via rendershadowmapworld). Caller sets the shadow
// shader (shadowmapworld) and shadowmatrix; this only emits verts.
void renderterrainshadow();

// True if a heightfield terrain is active; fills its world bounds
// (XY placement + basez..basez+height). The minimap generator uses
// this so heightfield ground is inside the minimap texture bounds,
// not just the octree geometry.
bool terrainbounds(vec &bbmin, vec &bbmax);

// True if (x,y) is over the terrain; fills surface Z and, when
// normal is non-NULL, the surface normal there.
bool terrainheightat(float x, float y, float &z, vec *normal = NULL);

// Ray vs heightfield: o + t*ray (ray normalized), t in [0, maxdist].
// Returns t of first hit, or -1. Fills hitpos/hitnormal when given.
float rayterrain(const vec &o, const vec &ray, float maxdist,
                 vec *hitpos = NULL, vec *hitnormal = NULL);

// True if point is inside the terrain water volume; fills flow.
bool terrainwaterat(float x, float y, float z, vec *flow = NULL);
float terrainwaterlevel();

// Deep-water movement scale at (x,y) for an entity whose feet are at
// feetz. Returns 1 outside configured deep water; fills the effective
// current (already multiplied in deep water) when flow is non-NULL.
float terraindeepwaterfactor(float x, float y, float feetz, vec *flow = NULL);

// Engine-grass feed (grass.cpp generategrass): terrain cells on
// grass-weight flat ground, plus the autograss texture to slice.
const vector<grasstri> &terraingrasstris();
Texture *terraingrasstexture();

#endif
