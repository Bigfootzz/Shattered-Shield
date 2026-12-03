// worldio_server.cpp: dedicated-server octree loader (Option B, Fix B).
// Server-only (SERVER_SOURCES). Reads the same packages/<map>.ogz the client reads and builds
// the same worldroot via the SAME loadchildren/loadc compiled from worldio.cpp (shared section).
// It parses the header, skips vars / game extras / texmru / entities / vslots (the server already
// has entities from loadents), then loads and validates the octree. Nothing after the octree
// (lightmaps, PVS, blendmap, models, sounds, lights, startmap) is read or run.

#include "engine.h"

#ifdef STANDALONE

extern void getmapfilenames(const char *fname, const char *cname, char *pakname, char *mapname, char *cfgname); // worldio.cpp
extern cube *loadchildren(stream *f, const ivec &co, int size, bool &failed);                                   // worldio.cpp

// Globals that are VARNR/VARR console vars in the client (world.cpp:5-7); plain globals here.
int worldscale = 0, worldsize = 0, mapversion = 0;

// VSlot "changed" bit order, from the client's texture.h. UNVERIFIED from this package: check
// against texture.h (see NOTES.md). A wrong order desyncs the stream and the octree is garbage.
enum { SRV_VSLOT_SHPARAM = 0, SRV_VSLOT_SCALE, SRV_VSLOT_ROTATION, SRV_VSLOT_OFFSET, SRV_VSLOT_SCROLL, SRV_VSLOT_LAYER, SRV_VSLOT_ALPHA, SRV_VSLOT_COLOR };

static void skipvslots(stream *f, int numvslots)
{
    while(numvslots > 0)
    {
        int changed = f->getlil<int>();
        if(changed < 0) { numvslots += changed; continue; }
        f->getlil<int>(); // prev
        if(changed & (1<<SRV_VSLOT_SHPARAM))
        {
            int numparams = f->getlil<ushort>();
            loopi(numparams)
            {
                int nlen = f->getlil<ushort>();
                f->seek(nlen, SEEK_CUR);
                f->seek(4*sizeof(float), SEEK_CUR);
            }
        }
        if(changed & (1<<SRV_VSLOT_SCALE)) f->seek(sizeof(float), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_ROTATION)) f->seek(sizeof(int), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_OFFSET)) f->seek(2*sizeof(int), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_SCROLL)) f->seek(2*sizeof(float), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_LAYER)) f->seek(sizeof(int), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_ALPHA)) f->seek(2*sizeof(float), SEEK_CUR);
        if(changed & (1<<SRV_VSLOT_COLOR)) f->seek(3*sizeof(float), SEEK_CUR);
        numvslots--;
    }
}

bool haveworldoctree() { return worldroot != NULL && worldsize > 0; }

void freeworldoctree()
{
    if(worldroot) freeocta(worldroot);
    worldroot = NULL;
    worldsize = worldscale = 0;
    resetclipplanes(); // cache indexes/owns freed cubes: invalidate it
}

bool loadworldoctree(const char *mname)
{
    freeworldoctree(); // free the previous map's (or the static startup) octree first

    string pakname, mapname, mcfgname, ogzname;
    getmapfilenames(mname, NULL, pakname, mapname, mcfgname);
    formatstring(ogzname)("packages/%s.ogz", mapname);
    path(ogzname);
    stream *f = opengzfile(ogzname, "rb");
    if(!f) { conoutf(CON_ERROR, "octree: could not read map %s", ogzname); return false; }

    octaheader hdr;
    if(f->read(&hdr, 7*sizeof(int)) != 7*sizeof(int)) { conoutf(CON_ERROR, "octree: map %s has malformatted header", ogzname); delete f; return false; }
    lilswap(&hdr.version, 6);
    if(memcmp(hdr.magic, "OCTA", 4) || hdr.worldsize <= 0 || hdr.numents < 0) { conoutf(CON_ERROR, "octree: map %s has malformatted header", ogzname); delete f; return false; }
    if(hdr.version > MAPVERSION) { conoutf(CON_ERROR, "octree: map %s requires a newer version", ogzname); delete f; return false; }
    compatheader chdr;
    if(hdr.version <= 28)
    {
        if(f->read(&chdr.lightprecision, sizeof(chdr) - 7*sizeof(int)) != sizeof(chdr) - 7*sizeof(int)) { conoutf(CON_ERROR, "octree: map %s has malformatted header", ogzname); delete f; return false; }
    }
    else
    {
        int extra = 0;
        if(hdr.version <= 29) extra++;
        if(f->read(&hdr.blendmap, sizeof(hdr) - (7+extra)*sizeof(int)) != sizeof(hdr) - (7+extra)*sizeof(int)) { conoutf(CON_ERROR, "octree: map %s has malformatted header", ogzname); delete f; return false; }
    }
    if(hdr.version <= 28) { lilswap(&chdr.lightprecision, 3); hdr.numvars = 0; hdr.numvslots = 0; }
    else
    {
        lilswap(&hdr.blendmap, 2);
        if(hdr.version <= 29) hdr.numvslots = 0;
        else lilswap(&hdr.numvslots, 1);
    }

    // same derivation as load_world (worldio.cpp ~1070-1073)
    int scale = 0;
    while(1<<scale < hdr.worldsize) scale++;

    // skip map vars
    loopi(hdr.numvars)
    {
        int type = f->getchar(), ilen = f->getlil<ushort>();
        f->seek(ilen, SEEK_CUR);
        switch(type)
        {
            case ID_VAR: f->getlil<int>(); break;
            case ID_FVAR: f->getlil<float>(); break;
            case ID_SVAR: { int slen = f->getlil<ushort>(); f->seek(slen, SEEK_CUR); break; }
        }
    }

    // gametype + extras
    string gametype;
    copystring(gametype, "fps");
    int eif = 0;
    if(hdr.version >= 16)
    {
        int len = f->getchar();
        f->read(gametype, len+1);
        eif = f->getlil<ushort>();
        int extrasize = f->getlil<ushort>();
        f->seek(extrasize, SEEK_CUR);
    }

    // texmru
    if(hdr.version < 14) f->seek(256, SEEK_CUR);
    else { ushort nummru = f->getlil<ushort>(); f->seek(nummru*sizeof(ushort), SEEK_CUR); }

    // entities: every record is sizeof(entity)+eif bytes whether kept or dropped by the game filter
    f->seek((size_t)hdr.numents * (sizeof(entity) + eif), SEEK_CUR);

    skipvslots(f, hdr.numvslots);

    mapversion = hdr.version; // loadc reads this global
    bool failed = false;
    cube *root = loadchildren(f, ivec(0, 0, 0), hdr.worldsize>>1, failed);
    delete f;
    if(failed)
    {
        conoutf(CON_ERROR, "octree: garbage in map %s", ogzname);
        freeocta(root);
        return false;
    }
    worldroot = root;
    worldsize = hdr.worldsize;
    worldscale = scale;
    validatec(worldroot, hdr.worldsize>>1);
    resetclipplanes();
    conoutf("octree: loaded %s (worldsize %d, %d nodes)", ogzname, worldsize, allocnodes);
    return true;
}

#endif
