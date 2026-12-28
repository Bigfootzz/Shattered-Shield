#include "engine.h"
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

VAR(oqdynent, 0, 1, 1);
VAR(animationinterpolationtime, 0, 150, 1000);

model *loadingmodel = NULL;
int hiddenplayermeshes = 0; // armor swap: body-part meshes to hide this render

#include "ragdoll.h"
#include "animmodel.h"
#include "vertmodel.h"
#include "skelmodel.h"

static model *(__cdecl *modeltypes[NUMMODELTYPES])(const char *);

static int addmodeltype(int type, model *(__cdecl *loader)(const char *))
{
    modeltypes[type] = loader;
    return type;
}

#define MODELTYPE(modeltype, modelclass) \
static model *__loadmodel__##modelclass(const char *filename) \
{ \
    return new modelclass(filename); \
} \
UNUSED static int __dummy__##modelclass = addmodeltype((modeltype), __loadmodel__##modelclass);
 
#include "md2.h"
#include "md3.h"
#include "md5.h"
#include "obj.h"
#include "smd.h"
#include "iqm.h"
#include "gltf.h"

MODELTYPE(MDL_MD2, md2);
MODELTYPE(MDL_MD3, md3);
MODELTYPE(MDL_MD5, md5);
MODELTYPE(MDL_OBJ, obj);
MODELTYPE(MDL_SMD, smd);
MODELTYPE(MDL_IQM, iqm);
MODELTYPE(MDL_GLTF, gltf);

#define checkmdl if(!loadingmodel) { conoutf(CON_ERROR, "not loading a model"); return; }

void mdlcullface(int *cullface)
{
    checkmdl;
    loadingmodel->setcullface(*cullface!=0);
}

COMMAND(mdlcullface, "i");

void mdlcollide(int *collide)
{
    checkmdl;
    loadingmodel->collide = *collide!=0;
}

COMMAND(mdlcollide, "i");

void mdlellipsecollide(int *collide)
{
    checkmdl;
    loadingmodel->ellipsecollide = *collide!=0;
}

COMMAND(mdlellipsecollide, "i");

void mdlspec(int *percent)
{
    checkmdl;
    float spec = 1.0f;
    if(*percent>0) spec = *percent/100.0f;
    else if(*percent<0) spec = 0.0f;
    loadingmodel->setspec(spec);
}

COMMAND(mdlspec, "i");

void mdlambient(int *percent)
{
    checkmdl;
    float ambient = 0.3f;
    if(*percent>0) ambient = *percent/100.0f;
    else if(*percent<0) ambient = 0.0f;
    loadingmodel->setambient(ambient);
}

COMMAND(mdlambient, "i");

void mdlalphatest(float *cutoff)
{
    checkmdl;
    loadingmodel->setalphatest(max(0.0f, min(1.0f, *cutoff)));
}

COMMAND(mdlalphatest, "f");

void mdlalphablend(int *blend)
{
    checkmdl;
    loadingmodel->setalphablend(*blend!=0);
}

COMMAND(mdlalphablend, "i");

void mdlalphadepth(int *depth)
{
    checkmdl;
    loadingmodel->alphadepth = *depth!=0;
}

COMMAND(mdlalphadepth, "i");

void mdldepthoffset(int *offset)
{
    checkmdl;
    loadingmodel->depthoffset = *offset!=0;
}

COMMAND(mdldepthoffset, "i");

void mdlglow(int *percent, int *delta, float *pulse)
{
    checkmdl;
    float glow = 3.0f, glowdelta = *delta/100.0f, glowpulse = *pulse > 0 ? *pulse/1000.0f : 0;
    if(*percent>0) glow = *percent/100.0f;
    else if(*percent<0) glow = 0.0f;
    glowdelta -= glow;
    loadingmodel->setglow(glow, glowdelta, glowpulse);
}

COMMAND(mdlglow, "iif");

void mdlglare(float *specglare, float *glowglare)
{
    checkmdl;
    loadingmodel->setglare(*specglare, *glowglare);
}

COMMAND(mdlglare, "ff");

void mdlenvmap(float *envmapmax, float *envmapmin, char *envmap)
{
    checkmdl;
    loadingmodel->setenvmap(*envmapmin, *envmapmax, envmap[0] ? cubemapload(envmap) : NULL);
}

COMMAND(mdlenvmap, "ffs");

void mdlfullbright(float *fullbright)
{
    checkmdl;
    loadingmodel->setfullbright(*fullbright);
}

COMMAND(mdlfullbright, "f");

void mdlshader(char *shader)
{
    checkmdl;
    loadingmodel->setshader(lookupshaderbyname(shader));
}

COMMAND(mdlshader, "s");

void mdlspin(float *yaw, float *pitch)
{
    checkmdl;
    loadingmodel->spinyaw = *yaw;
    loadingmodel->spinpitch = *pitch;
}

COMMAND(mdlspin, "ff");

void mdlscale(int *percent)
{
    checkmdl;
    float scale = 1.0f;
    if(*percent>0) scale = *percent/100.0f;
    loadingmodel->scale = scale;
}

COMMAND(mdlscale, "i");

void mdltrans(float *x, float *y, float *z)
{
    checkmdl;
    loadingmodel->translate = vec(*x, *y, *z);
}

COMMAND(mdltrans, "fff");

void mdlyaw(float *angle)
{
    checkmdl;
    loadingmodel->offsetyaw = *angle;
}

COMMAND(mdlyaw, "f");

void mdlpitch(float *angle)
{
    checkmdl;
    loadingmodel->offsetpitch = *angle;
}

COMMAND(mdlpitch, "f");

void mdlshadow(int *shadow)
{
    checkmdl;
    loadingmodel->shadow = *shadow!=0;
}

COMMAND(mdlshadow, "i");

void mdlbb(float *rad, float *h, float *eyeheight)
{
    checkmdl;
    loadingmodel->collidexyradius = *rad;
    loadingmodel->collideheight = *h;
    loadingmodel->eyeheight = *eyeheight; 
}

COMMAND(mdlbb, "fff");

void mdlextendbb(float *x, float *y, float *z)
{
    checkmdl;
    loadingmodel->bbextend = vec(*x, *y, *z);
}

COMMAND(mdlextendbb, "fff");

void mdlname()
{
    checkmdl;
    result(loadingmodel->name());
}

COMMAND(mdlname, "");

#define checkragdoll \
    if(!loadingmodel->skeletal()) { conoutf(CON_ERROR, "not loading a skeletal model"); return; } \
    skelmodel *m = (skelmodel *)loadingmodel; \
    if(m->parts.empty()) return; \
    skelmodel::skelmeshgroup *meshes = (skelmodel::skelmeshgroup *)m->parts.last()->meshes; \
    if(!meshes) return; \
    skelmodel::skeleton *skel = meshes->skel; \
    if(!skel->ragdoll) skel->ragdoll = new ragdollskel; \
    ragdollskel *ragdoll = skel->ragdoll; \
    if(ragdoll->loaded) return;


void rdvert(float *x, float *y, float *z, float *radius)
{
    checkragdoll;
    ragdollskel::vert &v = ragdoll->verts.add();
    v.pos = vec(*x, *y, *z);
    v.radius = *radius > 0 ? *radius : 1;
}
COMMAND(rdvert, "ffff");

void rdeye(int *v)
{
    checkragdoll;
    ragdoll->eye = *v;
}
COMMAND(rdeye, "i");

void rdtri(int *v1, int *v2, int *v3)
{
    checkragdoll;
    ragdollskel::tri &t = ragdoll->tris.add();
    t.vert[0] = *v1;
    t.vert[1] = *v2;
    t.vert[2] = *v3;
}
COMMAND(rdtri, "iii");

void rdjoint(int *n, int *t, int *v1, int *v2, int *v3)
{
    checkragdoll;
    if(*n < 0 || *n >= skel->numbones) return;
    ragdollskel::joint &j = ragdoll->joints.add();
    j.bone = *n;
    j.tri = *t;
    j.vert[0] = *v1;
    j.vert[1] = *v2;
    j.vert[2] = *v3;
}
COMMAND(rdjoint, "iibbb");
   
void rdlimitdist(int *v1, int *v2, float *mindist, float *maxdist)
{
    checkragdoll;
    ragdollskel::distlimit &d = ragdoll->distlimits.add();
    d.vert[0] = *v1;
    d.vert[1] = *v2;
    d.mindist = *mindist;
    d.maxdist = max(*maxdist, *mindist);
}
COMMAND(rdlimitdist, "iiff");

void rdlimitrot(int *t1, int *t2, float *maxangle, float *qx, float *qy, float *qz, float *qw)
{
    checkragdoll;
    ragdollskel::rotlimit &r = ragdoll->rotlimits.add();
    r.tri[0] = *t1;
    r.tri[1] = *t2;
    r.maxangle = *maxangle * RAD;
    r.middle = matrix3x3(quat(*qx, *qy, *qz, *qw));
}
COMMAND(rdlimitrot, "iifffff");

void rdanimjoints(int *on)
{
    checkragdoll;
    ragdoll->animjoints = *on!=0;
}
COMMAND(rdanimjoints, "i");

// mapmodels

vector<mapmodelinfo> mapmodels;

void mmodel(char *name)
{
    mapmodelinfo &mmi = mapmodels.add();
    copystring(mmi.name, name);
    mmi.m = NULL;
}

void mapmodelcompat(int *rad, int *h, int *tex, char *name, char *shadow)
{
    mmodel(name);
}

void mapmodelreset(int *n) 
{ 
    if(!(identflags&IDF_OVERRIDDEN) && !game::allowedittoggle()) return;
    mapmodels.shrink(clamp(*n, 0, mapmodels.length())); 
}

mapmodelinfo *getmminfo(int i) { return mapmodels.inrange(i) ? &mapmodels[i] : 0; }
const char *mapmodelname(int i) { return mapmodels.inrange(i) ? mapmodels[i].name : NULL; }

COMMAND(mmodel, "s");
COMMANDN(mapmodel, mapmodelcompat, "iiiss");
COMMAND(mapmodelreset, "i");
ICOMMAND(mapmodelname, "i", (int *index), { result(mapmodels.inrange(*index) ? mapmodels[*index].name : ""); });
ICOMMAND(nummapmodels, "", (), { intret(mapmodels.length()); });

// model registry

hashtable<const char *, model *> mdllookup;
vector<const char *> preloadmodels;

void preloadmodel(const char *name)
{
    if(!name || !name[0] || mdllookup.access(name)) return;
    // Dec 19 load fix: dedupe against the QUEUE too. Item tiers share
    // attach paths and every combo queues the same vweps, so the queue
    // held many duplicates; each one re-scanned its cfg for pre-decode
    // and re-ran loadmodel/preloadmeshes + diag printf/fflush in flush.
    loopv(preloadmodels) if(!strcmp(preloadmodels[i], name)) return;
    preloadmodels.add(newstring(name));
}

// Deferred preload (Dec 27, Ed 65s load; streaming Dec 28): models not
// needed to spawn queue here instead of blocking the loading screen.
// Dec 28: Scout timings showed the old pump loaded one whole model
// synchronously per slice (200-440ms, torso ~1030ms) - a frame hitch
// per model after spawn. Now a background worker pre-decodes the
// queued models' textures (CPU only, no GL, same scan as the flush
// pre-decode below) while the main thread merges staged pixels and
// loads models in priority order within a small per-frame budget.
// If a model is rendered before its slice runs, the normal
// synchronous loadmodel path still loads it on demand - correctness
// never depends on the queue having drained. The worker is a daemon
// for the process lifetime; it only ever touches its own job/result
// queues (mutex-guarded) plus predecodetexture, so quit cannot race
// GL or the texture cache. Staged pixels merged by the pump may be
// freed by a later flush's endstagedtextures(); the affected model
// then simply decodes normally when its slice runs.
namespace { void scancfgtextures(const char *modelname, std::vector<std::string> &keys); }

struct deferreditem
{
    const char *name;
    int prio;          // higher loads first (own kit > bodies/monsters > rest)
    bool decodequeued; // handed to the worker
    bool decoded;      // worker finished; staged pixels merged
    int queuedat;
};
static vector<deferreditem> deferredpreloadmodels;

void preloadmodeldeferred(const char *name, int prio)
{
    if(!name || !name[0] || mdllookup.access(name)) return;
    loopv(preloadmodels) if(!strcmp(preloadmodels[i], name)) return;
    loopv(deferredpreloadmodels) if(!strcmp(deferredpreloadmodels[i].name, name))
    {
        if(prio > deferredpreloadmodels[i].prio) deferredpreloadmodels[i].prio = prio;
        return;
    }
    deferreditem &it = deferredpreloadmodels.add();
    it.name = newstring(name);
    it.prio = prio;
    it.decodequeued = it.decoded = false;
    it.queuedat = SDL_GetTicks();
}

namespace
{
    struct decodejobitem { std::string model; };
    struct decoderesult { std::string key; ImageData *img; int compress; std::string model; bool modeldone; };
    SDL_mutex *deferredlock = NULL;
    SDL_cond *deferredcond = NULL;
    std::vector<decodejobitem> deferredjobs;
    std::vector<decoderesult> deferredresults;
    bool deferredworkerstarted = false;

    int deferredworker(void *)
    {
        for(;;)
        {
            std::string model;
            SDL_LockMutex(deferredlock);
            while(deferredjobs.empty()) SDL_CondWait(deferredcond, deferredlock);
            model = deferredjobs[0].model;
            deferredjobs.erase(deferredjobs.begin());
            SDL_UnlockMutex(deferredlock);

            std::vector<std::string> keys;
            scancfgtextures(model.c_str(), keys);
            // Dedupe within the model; cross-model duplicates decode
            // twice at worst and the second staged copy is freed by
            // addstagedtexture/endstagedtextures on the main thread.
            std::vector<decoderesult> out;
            for(size_t i = 0; i < keys.size(); i++)
            {
                bool dup = false;
                for(size_t j = 0; j < i; j++) if(keys[j] == keys[i]) { dup = true; break; }
                if(dup) continue;
                ImageData *img = new ImageData;
                int compress = 0;
                if(predecodetexture(*img, keys[i].c_str(), &compress) && img->data)
                {
                    decoderesult r;
                    r.key = keys[i]; r.img = img; r.compress = compress;
                    r.modeldone = false;
                    out.push_back(r);
                }
                else delete img;
            }
            decoderesult done;
            done.img = NULL; done.compress = 0; done.model = model; done.modeldone = true;
            out.push_back(done);

            SDL_LockMutex(deferredlock);
            deferredresults.insert(deferredresults.end(), out.begin(), out.end());
            SDL_UnlockMutex(deferredlock);
        }
        return 0;
    }

    void startdeferredworker()
    {
        if(deferredworkerstarted) return;
        deferredworkerstarted = true;
        deferredlock = SDL_CreateMutex();
        deferredcond = SDL_CreateCond();
        if(deferredlock && deferredcond)
            SDL_CreateThread(deferredworker, "deferred-decode", NULL);
    }
}

void pumpdeferredpreloads(int budgetms)
{
    if(deferredpreloadmodels.empty()) return;
    startdeferredworker();
    int t0 = SDL_GetTicks();

    // Merge worker results on the main thread (staged map is
    // main-thread only by construction).
    if(deferredlock)
    {
        std::vector<decoderesult> results;
        SDL_LockMutex(deferredlock);
        results.swap(deferredresults);
        SDL_UnlockMutex(deferredlock);
        for(size_t i = 0; i < results.size(); i++)
        {
            decoderesult &r = results[i];
            if(r.modeldone)
            {
                loopv(deferredpreloadmodels)
                    if(!strcmp(deferredpreloadmodels[i].name, r.model.c_str()))
                        deferredpreloadmodels[i].decoded = true;
            }
            else addstagedtexture(r.key.c_str(), r.img, r.compress);
        }
    }

    // Keep the worker fed with the highest-priority undecoded models.
    if(deferredlock)
    {
        int inflight = 0;
        loopv(deferredpreloadmodels)
            if(deferredpreloadmodels[i].decodequeued && !deferredpreloadmodels[i].decoded) inflight++;
        while(inflight < 8)
        {
            int best = -1;
            loopv(deferredpreloadmodels)
            {
                deferreditem &it = deferredpreloadmodels[i];
                if(it.decodequeued) continue;
                if(best < 0 || it.prio > deferredpreloadmodels[best].prio) best = i;
            }
            if(best < 0) break;
            deferredpreloadmodels[best].decodequeued = true;
            decodejobitem job;
            job.model = deferredpreloadmodels[best].name;
            SDL_LockMutex(deferredlock);
            deferredjobs.push_back(job);
            SDL_CondSignal(deferredcond);
            SDL_UnlockMutex(deferredlock);
            inflight++;
        }
    }

    // Load decoded models, highest priority first, within budget.
    // Always load at least one decoded model so the queue drains even
    // if a single model exceeds the budget. If nothing is decoded yet
    // and the oldest item has waited >3s (worker unavailable), fall
    // back to the old synchronous load so warming never stalls.
    bool loadedany = false;
    while(!deferredpreloadmodels.empty())
    {
        int best = -1;
        loopv(deferredpreloadmodels)
        {
            deferreditem &it = deferredpreloadmodels[i];
            if(!it.decoded && deferredlock) continue;
            if(best < 0 || it.prio > deferredpreloadmodels[best].prio) best = i;
        }
        if(best < 0)
        {
            int oldest = -1;
            loopv(deferredpreloadmodels)
                if(oldest < 0 || deferredpreloadmodels[i].queuedat < deferredpreloadmodels[oldest].queuedat) oldest = i;
            if(loadedany || oldest < 0 || t0 - deferredpreloadmodels[oldest].queuedat < 3000) break;
            best = oldest;
        }
        deferreditem it = deferredpreloadmodels[best];
        deferredpreloadmodels.remove(best);
        int pt0 = SDL_GetTicks();
        model *m = loadmodel(it.name, -1, false);
        if(m) m->preloadmeshes();
        int took = SDL_GetTicks() - pt0;
        if(took >= 50) printf("Init: [load] deferred model '%s' took %dms (%d left)\n", it.name, took, deferredpreloadmodels.length());
        delete[] it.name;
        loadedany = true;
        if(SDL_GetTicks() - t0 >= budgetms) break;
    }
    if(deferredpreloadmodels.empty())
    {
        printf("Init: [load] deferred preloads drained\n");
        fflush(stdout);
    }
}

// Parallel texture pre-decode for model preload (option D, Nov 3 load-time work).
// Texture decode (PNG via SDL_image, DDS parse) is the dominant CPU cost
// of the load screen, and it needs no GL context. So the flush splits
// into two phases when more than one worker is available:
//   phase 1 (workers): scan each queued model's iqm.cfg for skin/bumpmap
//     texture paths and decode them into CPU-side ImageData. Workers
//     never call GL, never touch the texture cache, and never execute
//     cfg commands: the scan is a plain text read, and decoding goes
//     through predecodetexture (texturedata with msg=false, so no
//     progress draw and no console output from workers).
//   phase 2 (main thread, unchanged): the existing loadmodel +
//     preloadmeshes loop. textureload uploads staged pixels instead of
//     decoding again, and falls back to normal decode for anything the
//     scan missed (non-IQM models, cfgs without matches, decode
//     failures). Load order, model dedup by name, and texture caching
//     by path are exactly as before.
// Workers are spawned per flush and joined before phase 2 starts, so no
// thread outlives the flush and quit/shutdown can never race a worker.
// Staged leftovers (shared textures already cached, over-approximated
// scans) are freed at the end of the flush. Each phase has a strict
// lifecycle: mapmodels staging is freed at the end of
// preloadusedmapmodels, queue staging at the end of
// flushpreloadedmodels, so nothing persists across map loads.
// Single-threaded behavior is unchanged: preloadthreads 1, a
// single-core machine, or fewer than 2 decodable textures all skip
// phase 1 entirely.
VAR(preloadthreads, 0, 0, 16); // 0 = auto (all cores, capped at 8), 1 = force single-threaded

namespace
{
    bool isimagefile(const char *f)
    {
        const char *ext = strrchr(f, '.');
        if(!ext) return false;
        ++ext;
        return !strcasecmp(ext, "png") || !strcasecmp(ext, "dds") || !strcasecmp(ext, "jpg") || !strcasecmp(ext, "jpeg") || !strcasecmp(ext, "tga") || !strcasecmp(ext, "bmp");
    }

    // Append the normalized cache key for one cfg texture argument.
    // Mirrors makerelpath(dir, file) + path(): dir + "/" + file with any
    // leading <...> command segment stripped by path(), then normalized.
    // (makerelpath itself is not called: it returns a shared static
    // buffer, which is not safe to use from workers, and the scan runs
    // before workers spawn anyway.)
    void addcfgkey(std::vector<std::string> &keys, const char *dir, const char *file)
    {
        if(!file || !file[0] || file[0] == '<' || !isimagefile(file)) return;
        string buf;
        formatstring(buf)("%s/%s", dir, file);
        keys.push_back(path(buf));
    }

    // Plain-text scan of one model's iqm.cfg for skin/bumpmap textures.
    // Deliberately NOT cfg execution: no command interpreter, no globals,
    // no GL. Masks are skipped on purpose: setskin always passes
    // "<stub>", which texturedata answers without decoding, so there is
    // nothing to pre-decode for them.
    void scancfgtextures(const char *modelname, std::vector<std::string> &keys)
    {
        string cfgpath;
        formatstring(cfgpath)("packages/models/%s/iqm.cfg", modelname);
        string dir0; formatstring(dir0)("packages/models/%s", modelname);
        std::ifstream f(cfgpath);
        if(!f) return; // no cfg (non-IQM, default parts): main thread loads as today
        std::string line; std::string dir = dir0;
        while(std::getline(f, line))
        {
            size_t p = line.find_first_not_of(" \t\r");
            if(p == std::string::npos) continue;
            size_t e = line.find_first_of(" \t\r", p);
            std::string cmd = line.substr(p, e == std::string::npos ? std::string::npos : e - p);
            if(cmd != "iqmskin" && cmd != "iqmbumpmap" && cmd != "iqmdir") continue;
            std::vector<std::string> tok;
            size_t i = e;
            while(i != std::string::npos)
            {
                i = line.find_first_not_of(" \t\r", i);
                if(i == std::string::npos) break;
                size_t j = line.find_first_of(" \t\r", i);
                tok.push_back(line.substr(i, j == std::string::npos ? std::string::npos : j - i));
                i = j;
            }
            if(cmd == "iqmdir")
            {
                // Combo models point iqmdir at the race dir; their skins
                // resolve there, not in the combo dir (Dec 19 load fix:
                // without this the parallel pre-decode missed them and
                // the main thread decoded serially in phase 2).
                if(tok.size() >= 1)
                {
                    std::string d = tok[0];
                    if(d.size() >= 2 && d[0] == '"' && d[d.size()-1] == '"') d = d.substr(1, d.size()-2);
                    dir = std::string("packages/models/") + d;
                }
            }
            else if(cmd == "iqmskin")
            {
                if(tok.size() >= 2) addcfgkey(keys, dir.c_str(), tok[1].c_str());
            }
            else // iqmbumpmap: <mesh> <normal> <skin>
            {
                if(tok.size() >= 2) addcfgkey(keys, dir.c_str(), tok[1].c_str());
                if(tok.size() >= 3) addcfgkey(keys, dir.c_str(), tok[2].c_str());
            }
        }
    }

    struct decodedtex { ImageData *img; int compress; };

    struct decodejob
    {
        const std::vector<std::string> *keys;
        size_t begin, end;
        std::unordered_map<std::string, decodedtex> *out;
    };

    int decodeworker(void *data)
    {
        decodejob *job = (decodejob *)data;
        for(size_t i = job->begin; i < job->end; ++i)
        {
            const std::string &key = (*job->keys)[i];
            ImageData *img = new ImageData;
            int compress = 0;
            if(predecodetexture(*img, key.c_str(), &compress) && img->data)
            {
                decodedtex dt;
                dt.img = img;
                dt.compress = compress;
                (*job->out)[key] = dt;
            }
            else delete img; // decode failed: main thread retries normally
        }
        return 0;
    }

    // Decode every key in parallel, then hand the results to the staging
    // map on the main thread. No shared state during the parallel phase:
    // each worker writes only its own map, and keys are deduped and
    // partitioned before spawning, so no two workers ever decode (or
    // store) the same texture.
    void predecodetextures(std::vector<std::string> &keys)
    {
        if(keys.empty()) return;
        std::unordered_map<std::string, char> seen;
        std::vector<std::string> uniq;
        for(size_t i = 0; i < keys.size(); ++i)
            if(seen.insert(std::make_pair(keys[i], (char)1)).second) uniq.push_back(keys[i]);
        keys.swap(uniq);
        int want = preloadthreads;
        if(want <= 0)
        {
            want = SDL_GetCPUCount();
            if(want > 8) want = 8;
        }
        if(want < 2 || keys.size() < 2) return;
        if((size_t)want > keys.size()) want = (int)keys.size();
        std::vector<decodejob> jobs(want);
        std::vector<std::unordered_map<std::string, decodedtex> > results(want);
        std::vector<SDL_Thread *> threads(want, NULL);
        size_t chunk = (keys.size() + want - 1) / want;
        for(int i = 0; i < want; ++i)
        {
            jobs[i].keys = &keys;
            jobs[i].begin = i * chunk;
            jobs[i].end = keys.size() < (i + 1) * chunk ? keys.size() : (i + 1) * chunk;
            jobs[i].out = &results[i];
            threads[i] = SDL_CreateThread(decodeworker, "preload-decode", &jobs[i]);
        }
        for(int i = 0; i < want; ++i) if(threads[i]) SDL_WaitThread(threads[i], NULL);
        for(int i = 0; i < want; ++i)
        {
            for(std::unordered_map<std::string, decodedtex>::iterator it = results[i].begin(); it != results[i].end(); ++it)
                addstagedtexture(it->first.c_str(), it->second.img, it->second.compress);
            results[i].clear(); // ownership moved to staging; clear drops pointers only
        }
    }
}

void flushpreloadedmodels(bool msg)
{
    int flush_t0 = SDL_GetTicks(), flush_n = preloadmodels.length();
    if(preloadthreads != 1)
    {
        std::vector<std::string> keys;
        loopv(preloadmodels) scancfgtextures(preloadmodels[i], keys);
        predecodetextures(keys);
    }
    loopv(preloadmodels)
    {
        // Fraction BEFORE model i loads, not after: the bar must not
        // claim a model is done while it is still loading.
        loadprogress = float(i)/preloadmodels.length();
        int pt0 = SDL_GetTicks(); // boot-perf instrumentation (Oct 21)
        // DIAG .85: flush each step so a crash during a model load or
        // mesh preload leaves the model name and stage in stdout.txt.
        model *m = loadmodel(preloadmodels[i], -1, msg);
        if(!m) { if(msg) conoutf(CON_WARN, "could not load model: %s", preloadmodels[i]); }
        else
        {
            m->preloadmeshes();
        }
        int took = SDL_GetTicks() - pt0;
        if(took >= 50) printf("Init: [model] '%s' took %dms\n", preloadmodels[i], took);
    }
    endstagedtextures();
    preloadmodels.deletearrays();
    loadprogress = 0;
    printf("Init: [load] flushpreloadedmodels %d models %dms\n", flush_n, SDL_GetTicks() - flush_t0); fflush(stdout);
}

void preloadusedmapmodels(bool msg, bool bih)
{
    vector<extentity *> &ents = entities::getents();
    vector<int> mapmodels;
    loopv(ents)
    {
        extentity &e = *ents[i];
        if(e.type==ET_MAPMODEL && e.attr2 >= 0 && mapmodels.find(e.attr2) < 0) mapmodels.add(e.attr2);
    }

    if(preloadthreads != 1)
    {
        std::vector<std::string> keys;
        loopv(mapmodels)
        {
            mapmodelinfo *mmi = getmminfo(mapmodels[i]);
            if(mmi && mmi->name[0]) scancfgtextures(mmi->name, keys);
        }
        predecodetextures(keys);
    }
    loopv(mapmodels)
    {
        loadprogress = float(i)/mapmodels.length();
        int mmindex = mapmodels[i];
        mapmodelinfo *mmi = getmminfo(mmindex);
        if(!mmi) { if(msg) conoutf(CON_WARN, "could not find map model: %d", mmindex); }
        else if(mmi->name[0] && !loadmodel(NULL, mmindex, msg)) { if(msg) conoutf(CON_WARN, "could not load model: %s", mmi->name); }
        else if(mmi->m)
        {
            if(bih) mmi->m->preloadBIH();
            mmi->m->preloadmeshes();
        }
    }
    endstagedtextures();
    loadprogress = 0;
}

#ifdef _DEBUG
VAR(mdldebug, 0 , 1, 1);
#else
VAR(mdldebug, 0 , 0, 1);
#endif

static hashtable<const char *, char *> warningsDisplayed;

model *loadmodel(const char *name, int i, bool msg)
{
    if(!name)
    {
        if(!mapmodels.inrange(i)) return NULL;
        mapmodelinfo &mmi = mapmodels[i];
        if(mmi.m) return mmi.m;
        name = mmi.name;
    }
    model **mm = mdllookup.access(name);
    model *m;
    if(mm) m = *mm;
    else
    { 
        if(!name[0] || loadingmodel || lightmapping > 1) return NULL;
        if(msg)
        {
            defformatstring(filename)("packages/models/%s", name);
            renderprogress(loadprogress, filename);
        }
        loopi(NUMMODELTYPES)
        {
            m = modeltypes[i](name);
            if(!m) continue;
            loadingmodel = m;
            if(m->load()) break;
            DELETEP(m);
        }
        loadingmodel = NULL;
        if(!m)
        {
            if(mdldebug)
            {
                char **warning = warningsDisplayed.access(name);
                if(warning == NULL)
                {
                    char *newWarning = newstring(name);
                    warningsDisplayed[newWarning] = newWarning;
                    conoutf(CON_ERROR, "\frFailed to load model: \fo%s", name);
                }
            }
            return NULL;
        }
        mdllookup.access(m->name(), m);
        m->preloadshaders();
    }
    if(mapmodels.inrange(i) && !mapmodels[i].m) mapmodels[i].m = m;
    return m;
}

void preloadmodelshaders()
{
    if(initing) return;
    enumerate(mdllookup, model *, m, m->preloadshaders());
}

void clear_mdls()
{
    enumerate(mdllookup, model *, m, delete m);
}

void cleanupmodels()
{
    enumerate(mdllookup, model *, m, m->cleanup());
}

void clearmodel(char *name)
{
    model **m = mdllookup.access(name);
    if(!m) { conoutf("model %s is not loaded", name); return; }
    loopv(mapmodels) if(mapmodels[i].m==*m) mapmodels[i].m = NULL;
    mdllookup.remove(name);
    (*m)->cleanup();
    delete *m;
    conoutf("cleared model %s", name);
}

COMMAND(clearmodel, "s");

bool modeloccluded(const vec &center, float radius)
{
    ivec bbmin = vec(center).sub(radius), bbmax = vec(center).add(radius+1);
    return pvsoccluded(bbmin, bbmax) || bboccluded(bbmin, bbmax);
}

VAR(showboundingbox, 0, 0, 2);

void render2dbox(vec &o, float x, float y, float z)
{
    glBegin(GL_LINE_LOOP);
    glVertex3f(o.x, o.y, o.z);
    glVertex3f(o.x, o.y, o.z+z);
    glVertex3f(o.x+x, o.y+y, o.z+z);
    glVertex3f(o.x+x, o.y+y, o.z);
    glEnd();
}

void render3dbox(vec &o, float tofloor, float toceil, float xradius, float yradius)
{
    if(yradius<=0) yradius = xradius;
    vec c = o;
    c.sub(vec(xradius, yradius, tofloor));
    float xsz = xradius*2, ysz = yradius*2;
    float h = tofloor+toceil;
    lineshader->set();
    glDisable(GL_TEXTURE_2D);
    glColor3f(1, 1, 1);
    render2dbox(c, xsz, 0, h);
    render2dbox(c, 0, ysz, h);
    c.add(vec(xsz, ysz, 0));
    render2dbox(c, -xsz, 0, h);
    render2dbox(c, 0, -ysz, h);
    xtraverts += 16;
    glEnable(GL_TEXTURE_2D);
}

void renderellipse(vec &o, float xradius, float yradius, float yaw)
{
    lineshader->set();
    glDisable(GL_TEXTURE_2D);
    glColor3f(0.5f, 0.5f, 0.5f);
    glBegin(GL_LINE_LOOP);
    loopi(15)
    {
        const vec2 &sc = sincos360[i*(360/15)];
        vec p(xradius*sc.x, yradius*sc.y, 0);
        p.rotate_around_z((yaw+90)*RAD);
        p.add(o);
        glVertex3fv(p.v);
    }
    glEnd();
    glEnable(GL_TEXTURE_2D);
}

struct batchedmodel
{
    vec pos, color, dir;
    int anim;
    float yaw, pitch, transparent;
    int basetime, basetime2, flags;
    dynent *d;
    int attached;
    int hidden; // armor swap: body-part meshes to hide for this model (0 = none)
    occludequery *query;
};
struct modelbatch
{
    model *m;
    int flags;
    vector<batchedmodel> batched;
};
static vector<modelbatch *> batches;
static vector<modelattach> modelattached;
static int numbatches = -1;
static occludequery *modelquery = NULL;

void startmodelbatches()
{
    numbatches = 0;
    modelattached.setsize(0);
}

modelbatch &addbatchedmodel(model *m)
{
    modelbatch *b = NULL;
    if(m->batch>=0 && m->batch<numbatches && batches[m->batch]->m==m) b = batches[m->batch];
    else
    {
        if(numbatches<batches.length())
        {
            b = batches[numbatches];
            b->batched.setsize(0);
        }
        else b = batches.add(new modelbatch);
        b->m = m;
        b->flags = 0;
        m->batch = numbatches++;
    }
    return *b;
}

void renderbatchedmodel(model *m, batchedmodel &b)
{
    modelattach *a = NULL;
    if(b.attached>=0) a = &modelattached[b.attached];

    int anim = b.anim;
    if(shadowmapping)
    {
        anim |= ANIM_NOSKIN;
        if(renderpath!=R_FIXEDFUNCTION) setenvparamf("shadowintensity", SHPARAM_VERTEX, 1, b.transparent);
    }
    else
    {
        if(b.flags&MDL_FULLBRIGHT) anim |= ANIM_FULLBRIGHT;
        if(b.flags&MDL_GHOST) anim |= ANIM_GHOST;
    }

    // Armor swap (Nov 11): the hide bits live on the batched entry now,
    // because the batch renders later (endmodelbatches), after renderplayer
    // cleared the global. Set them for this model, clear after.
    hiddenplayermeshes = b.hidden;
    m->render(anim, b.basetime, b.basetime2, b.pos, b.yaw, b.pitch, b.d, a, b.color, b.dir, b.transparent);
    hiddenplayermeshes = 0;
}

struct transparentmodel
{
    model *m;
    batchedmodel *batched;
    float dist;
};

static inline bool sorttransparentmodels(const transparentmodel &x, const transparentmodel &y)
{
    return x.dist < y.dist;
}

void endmodelbatches()
{
    vector<transparentmodel> transparent;
    loopi(numbatches)
    {
        modelbatch &b = *batches[i];
        if(b.batched.empty()) continue;
        if(b.flags&(MDL_SHADOW|MDL_DYNSHADOW))
        {
            vec center, bbradius;
            b.m->boundbox(center, bbradius);
            loopvj(b.batched)
            {
                batchedmodel &bm = b.batched[j];
                if(bm.flags&(MDL_SHADOW|MDL_DYNSHADOW))
                    renderblob(bm.flags&MDL_DYNSHADOW ? BLOB_DYNAMIC : BLOB_STATIC, bm.d && bm.d->ragdoll ? bm.d->ragdoll->center : bm.pos, bm.d ? bm.d->radius : max(bbradius.x, bbradius.y), bm.transparent);
            }
            flushblobs();
        }
        bool rendered = false;
        occludequery *query = NULL;
        if(b.flags&MDL_GHOST)
        {
            loopvj(b.batched)
            {
                batchedmodel &bm = b.batched[j];
                if((bm.flags&(MDL_CULL_VFC|MDL_GHOST))!=MDL_GHOST || bm.query) continue;
                if(!rendered) { b.m->startrender(); rendered = true; }
                renderbatchedmodel(b.m, bm);
            }
            if(rendered) 
            {
                b.m->endrender();
                rendered = false;
            }
        }
        loopvj(b.batched) 
        {
            batchedmodel &bm = b.batched[j];
            if(bm.flags&(MDL_CULL_VFC|MDL_GHOST)) continue;
            if(bm.query!=query)
            {
                if(query) endquery(query);
                query = bm.query;
                if(query) startquery(query);
            }
            if(bm.transparent < 1 && (!query || query->owner==bm.d) && !shadowmapping)
            {
                transparentmodel &tm = transparent.add();
                tm.m = b.m;
                tm.batched = &bm;
                tm.dist = camera1->o.dist(bm.d && bm.d->ragdoll ? bm.d->ragdoll->center : bm.pos);
                continue;
            }
            if(!rendered) { b.m->startrender(); rendered = true; }
            renderbatchedmodel(b.m, bm);
        }
        if(query) endquery(query);
        if(rendered) b.m->endrender();
    }
    if(transparent.length())
    {
        transparent.sort(sorttransparentmodels);
        model *lastmodel = NULL;
        occludequery *query = NULL;
        loopv(transparent)
        {
            transparentmodel &tm = transparent[i];
            if(lastmodel!=tm.m)
            {
                if(lastmodel) lastmodel->endrender();
                (lastmodel = tm.m)->startrender();
            }
            if(query!=tm.batched->query)
            {
                if(query) endquery(query);
                query = tm.batched->query;
                if(query) startquery(query);
            }
            renderbatchedmodel(tm.m, *tm.batched);
        }
        if(query) endquery(query);
        if(lastmodel) lastmodel->endrender();
    }
    numbatches = -1;
}

void startmodelquery(occludequery *query)
{
    modelquery = query;
}

void endmodelquery()
{
    int querybatches = 0;
    loopi(numbatches)
    {
        modelbatch &b = *batches[i];
        if(b.batched.empty() || b.batched.last().query!=modelquery) continue;
        querybatches++;
    }
    if(querybatches<=1)
    {
        if(!querybatches) modelquery->fragments = 0;
        modelquery = NULL;
        return;
    }
    int minattached = modelattached.length();
    startquery(modelquery);
    loopi(numbatches)
    {
        modelbatch &b = *batches[i];
        if(b.batched.empty() || b.batched.last().query!=modelquery) continue;
        b.m->startrender();
        do
        {
            batchedmodel &bm = b.batched.pop();
            if(bm.attached>=0) minattached = min(minattached, bm.attached);
            renderbatchedmodel(b.m, bm);
        }
        while(b.batched.length() && b.batched.last().query==modelquery);
        b.m->endrender();
    }
    endquery(modelquery);
    modelquery = NULL;
    modelattached.setsize(minattached);
}

VARP(maxmodelradiusdistance, 10, 200, 1000);

void rendermodelquery(model *m, dynent *d, const vec &center, float radius)
{
    if(fabs(camera1->o.x-center.x) < radius+1 &&
       fabs(camera1->o.y-center.y) < radius+1 &&
       fabs(camera1->o.z-center.z) < radius+1)
    {
        d->query = NULL;
        return;
    }
    d->query = newquery(d);
    if(!d->query) return;
    nocolorshader->set();
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthMask(GL_FALSE);
    startquery(d->query);
    int br = int(radius*2)+1;
    drawbb(ivec(int(center.x-radius), int(center.y-radius), int(center.z-radius)), ivec(br, br, br));
    endquery(d->query);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, fading ? GL_FALSE : GL_TRUE);
    glDepthMask(GL_TRUE);
}

extern int oqfrags;

void rendermodel(entitylight *light, const char *mdl, int anim, const vec &o, float yaw, float pitch, int flags, dynent *d, modelattach *a, int basetime, int basetime2, float trans)
{
    if(shadowmapping && !(flags&(MDL_SHADOW|MDL_DYNSHADOW))) return;
    model *m = loadmodel(mdl);
    if(!m) return;
    vec center(0, 0, 0), bbradius(0, 0, 0);
    float radius = 0;
    bool shadow = !shadowmap && !glaring && (flags&(MDL_SHADOW|MDL_DYNSHADOW)) && showblobs,
         doOQ = flags&MDL_CULL_QUERY && hasOQ && oqfrags && oqdynent;
    if(flags&(MDL_CULL_VFC|MDL_CULL_DIST|MDL_CULL_OCCLUDED|MDL_CULL_QUERY|MDL_SHADOW|MDL_DYNSHADOW))
    {
        m->boundbox(center, bbradius);
        radius = bbradius.magnitude();
        if(d && d->ragdoll)
        {
            radius = max(radius, d->ragdoll->radius);
            center = d->ragdoll->center;
        }
        else
        {
            center.rotate_around_z(yaw*RAD);
            center.add(o);
        }
        if(flags&MDL_CULL_DIST && center.dist(camera1->o)/radius>maxmodelradiusdistance) return;
        if(flags&MDL_CULL_VFC)
        {
            if(reflecting || refracting)
            {
                if(reflecting || refracting>0)
                {
                    if(center.z+radius<=reflectz) return;
                }
                else
                {
                    if(fogging && center.z+radius<reflectz-refractfog) return;
                    if(!shadow && center.z-radius>=reflectz) return;
                }
                if(center.dist(camera1->o)-radius>reflectdist) return;
            }
            if(isfoggedsphere(radius, center)) return;
            if(shadowmapping && !isshadowmapcaster(center, radius)) return;
        }
        if(shadowmapping)
        {
            if(d)
            {
                if(flags&MDL_CULL_OCCLUDED && d->occluded>=OCCLUDE_PARENT) return;
                if(doOQ && d->occluded+1>=OCCLUDE_BB && d->query && d->query->owner==d && checkquery(d->query)) return;
            }
            if(!addshadowmapcaster(center, radius, radius)) return;
        }
        else if(flags&MDL_CULL_OCCLUDED && modeloccluded(center, radius))
        {
            if(!reflecting && !refracting && d)
            {
                d->occluded = OCCLUDE_PARENT;
                if(doOQ) rendermodelquery(m, d, center, radius);
            }
            return;
        }
        else if(doOQ && d && d->query && d->query->owner==d && checkquery(d->query))
        {
            if(!reflecting && !refracting)
            {
                if(d->occluded<OCCLUDE_BB) d->occluded++;
                rendermodelquery(m, d, center, radius);
            }
            return;
        }
    }

    if(flags&MDL_NORENDER) anim |= ANIM_NORENDER;
    else if(showboundingbox && !shadowmapping && !reflecting && !refracting && editmode)
    {
        if(d && showboundingbox==1)
        {
            render3dbox(d->o, d->eyeheight, d->aboveeye, d->radius);
            renderellipse(d->o, d->xradius, d->yradius, d->yaw);
        }
        else
        {
            vec center, radius;
            if(showboundingbox==1) m->collisionbox(center, radius);
            else m->boundbox(center, radius);
            rotatebb(center, radius, int(yaw));
            center.add(o);
            render3dbox(center, radius.z, radius.z, radius.x, radius.y);
        }
    }

    vec lightcolor(1, 1, 1), lightdir(0, 0, 1);
    if(!shadowmapping)
    {
        vec pos = o;
        if(d)
        {
            if(!reflecting && !refracting) d->occluded = OCCLUDE_NOTHING;
            if(!light) light = &d->light;
            if(flags&MDL_LIGHT && light->millis!=lastmillis)
            {
                if(d->ragdoll)
                {
                    pos = d->ragdoll->center;
                    pos.z += radius/2;
                }
                else if(d->type < ENT_CAMERA) pos.z += 0.75f*(d->eyeheight + d->aboveeye);
                lightreaching(pos, light->color, light->dir, (flags&MDL_LIGHT_FAST)!=0);
                dynlightreaching(pos, light->color, light->dir, (flags&MDL_HUD)!=0);
                game::lighteffects(d, light->color, light->dir);
                light->millis = lastmillis;
            }
        }
        else if(flags&MDL_LIGHT)
        {
            if(!light)
            {
                lightreaching(pos, lightcolor, lightdir, (flags&MDL_LIGHT_FAST)!=0);
                dynlightreaching(pos, lightcolor, lightdir, (flags&MDL_HUD)!=0);
            }
            else if(light->millis!=lastmillis)
            {
                lightreaching(pos, light->color, light->dir, (flags&MDL_LIGHT_FAST)!=0);
                dynlightreaching(pos, light->color, light->dir, (flags&MDL_HUD)!=0);
                light->millis = lastmillis;
            }
        }
        if(light) { lightcolor = light->color; lightdir = light->dir; }
        if(flags&MDL_DYNLIGHT) dynlightreaching(pos, lightcolor, lightdir, (flags&MDL_HUD)!=0);
    }

    if(a) for(int i = 0; a[i].tag; i++)
    {
        if(a[i].name) a[i].m = loadmodel(a[i].name);
        //if(a[i].m && a[i].m->type()!=m->type()) a[i].m = NULL;
    }

    if(!d || reflecting || refracting || shadowmapping) doOQ = false;

    if(numbatches>=0)
    {
        modelbatch &mb = addbatchedmodel(m);
        batchedmodel &b = mb.batched.add();
        b.query = modelquery;
        b.hidden = hiddenplayermeshes; // armor swap: capture the hide bits at queue time (the batch renders later, after renderplayer clears the global)
        b.pos = o;
        b.color = lightcolor;
        b.dir = lightdir;
        b.anim = anim;
        b.yaw = yaw;
        b.pitch = pitch;
        b.basetime = basetime;
        b.basetime2 = basetime2;
        b.transparent = trans;
        b.flags = flags & ~(MDL_CULL_VFC | MDL_CULL_DIST | MDL_CULL_OCCLUDED);
        if(!shadow || reflecting || refracting>0)
        {
            b.flags &= ~(MDL_SHADOW|MDL_DYNSHADOW);
            if((flags&MDL_CULL_VFC) && refracting<0 && center.z-radius>=reflectz) b.flags |= MDL_CULL_VFC;
        }
        mb.flags |= b.flags;
        b.d = d;
        b.attached = a ? modelattached.length() : -1;
        if(a) for(int i = 0;; i++) { modelattached.add(a[i]); if(!a[i].tag) break; }
        if(doOQ) d->query = b.query = newquery(d);
        return;
    }

    if(shadow && !reflecting && refracting<=0)
    {
        renderblob(flags&MDL_DYNSHADOW ? BLOB_DYNAMIC : BLOB_STATIC, d && d->ragdoll ? center : o, d ? d->radius : max(bbradius.x, bbradius.y), trans);
        flushblobs();
        if((flags&MDL_CULL_VFC) && refracting<0 && center.z-radius>=reflectz) return;
    }

    m->startrender();

    if(shadowmapping)
    {
        anim |= ANIM_NOSKIN;
        if(renderpath!=R_FIXEDFUNCTION) setenvparamf("shadowintensity", SHPARAM_VERTEX, 1, trans);
    }
    else
    {
        if(flags&MDL_FULLBRIGHT) anim |= ANIM_FULLBRIGHT;
        if(flags&MDL_GHOST) anim |= ANIM_GHOST;
    }

    if(doOQ)
    {
        d->query = newquery(d);
        if(d->query) startquery(d->query);
    }

    m->render(anim, basetime, basetime2, o, yaw, pitch, d, a, lightcolor, lightdir, trans);

    if(doOQ && d->query) endquery(d->query);

    m->endrender();
}

void abovemodel(vec &o, const char *mdl)
{
    model *m = loadmodel(mdl);
    if(!m) return;
    o.z += m->above();
}

bool matchanim(const char *name, const char *pattern)
{
    for(;; pattern++)
    {
        const char *s = name;
        char c;
        for(;; pattern++)
        {
            c = *pattern;
            if(!c || c=='|') break;
            else if(c=='*')
            {
                if(!*s || isspace(*s)) break;
                do s++; while(*s && !isspace(*s));
            }
            else if(c!=*s) break;
            else s++;
        }
        if(!*s && (!c || c=='|')) return true;
        pattern = strchr(pattern, '|');
        if(!pattern) break;
    }
    return false;
}

void findanims(const char *pattern, vector<int> &anims)
{
    loopi(sizeof(animnames)/sizeof(animnames[0])) if(matchanim(animnames[i], pattern)) anims.add(i);
}

ICOMMAND(findanims, "s", (char *name),
{
    vector<int> anims;
    findanims(name, anims);
    vector<char> buf;
    string num;
    loopv(anims)
    {
        formatstring(num)("%d", anims[i]);
        if(i > 0) buf.add(' ');
        buf.put(num, strlen(num));
    }
    buf.add('\0');
    result(buf.getbuf());
});

void loadskin(const char *dir, const char *altdir, Texture *&skin, Texture *&masks) // model skin sharing
{
#define ifnoload(tex, path) if((tex = textureload(path, 0, true, false))==notexture)
#define tryload(tex, prefix, cmd, name) \
    ifnoload(tex, makerelpath(mdir, name ".jpg", prefix, cmd)) \
    { \
        ifnoload(tex, makerelpath(mdir, name ".png", prefix, cmd)) \
        { \
            ifnoload(tex, makerelpath(maltdir, name ".jpg", prefix, cmd)) \
            { \
                ifnoload(tex, makerelpath(maltdir, name ".png", prefix, cmd)) return; \
            } \
        } \
    }

    defformatstring(mdir)("packages/models/%s", dir);
    defformatstring(maltdir)("packages/models/%s", altdir);
    masks = notexture;
    tryload(skin, NULL, NULL, "skin");
    tryload(masks, "<stub>", NULL, "masks");
}

// convenient function that covers the usual anims for players/monsters/npcs

VAR(animoverride, -1, 0, NUMANIMS-1);
// Godot item 8 proof hook: blend testanimblend (anim index) over the
// player's current clip at testanimblendweight 0..1. -1 = off.
VAR(testanimblend, -1, -1, NUMANIMS-1);
FVAR(testanimblendweight, 0, 0.5f, 1);
// Godot item 18 proof hook: additive-clip delta over the player's pose.
VAR(testanimadd, -1, -1, NUMANIMS-1);
FVAR(testanimaddweight, 0, 0.5f, 1);
// Godot item 15 BlendSpace1D: idle/walk/run nodes on ground speed
// (units/sec). Models without walk+run clips keep the old forward
// clip exactly. locostride: gait cycle length = speed*locostride
// units (clamped), so foot phase tracks ground speed.
VAR(locomotionblend, 0, 1, 1);
FVAR(locowalkspeed, 1, 35, 200);
FVAR(locorunspeed, 2, 95, 300);
FVAR(locostride, 0.1f, 0.62f, 2);
VAR(locodebug, 0, 0, 1);
VAR(testanims, 0, 0, 1);
VAR(testpitch, -90, 0, 90);
VAR(dumpanims, 0, 0, 1);

VARP(testp, -180, 0, 180);
VARP(testy, -180, 0, 180);

// Per-race held-item scale (Dec 18, Ed): weapons are authored at
// Human size (Human = 1.0 baseline, most NPCs are Human); Elves
// are a little bigger than Humans so held items scale up ever so
// slightly, Dwarves scale down. Factors are per race per item
// class, tuned from measured body heights (bind pose: Elf
// 66.8/63.9, Human 63.9/62.5, Dwarf 53.3/51.8 M/F units) and
// Ed's reads: sword tiny on Elf / normal on Dwarf (so sword
// moves least for Dwarf, most for Elf), bow gigantic on Dwarf
// (extra down), bow a little big on Human but works (kept at
// the 1.0 baseline). Applied as modelattach::scale about the
// tag origin, so the grip never drifts; armor/quiver/shoulder
// attaches are not held items and keep scale 1. Race comes from
// the model dir tokens (same rule as fpsgame render.cpp), plus
// wizard/sorceress = Elf Magi (no elf token in those dir names).
// Unknown item paths keep 1.0 (fail safe, never vanish/shrink).
static float helditemscale(const char *mdlname, const char *item)
{
    if(!mdlname || !item) return 1;
    const char *base = mdlname;
    for(const char *p = mdlname; *p; p++) if(*p == '/') base = p + 1;
    int race = 1; // 0 elf, 1 human, 2 dwarf
    if(!strncmp(base, "wizard", 6) || !strncmp(base, "sorceress", 9)) race = 0;
    else for(const char *tok = base; *tok; )
    {
        int len = 0;
        while(tok[len] && tok[len] != '_') len++;
        if(len == 3 && !strncmp(tok, "elf", 3)) race = 0;
        else if(len == 5 && !strncmp(tok, "dwarf", 5)) race = 2;
        tok += len + (tok[len] == '_' ? 1 : 0);
    }
    if(race == 1) return 1; // Human baseline
    //                         elf    dwarf
    if(strstr(item, "/bow/"))    return race == 0 ? 1.04f : 0.80f;
    if(strstr(item, "/sword/"))  return race == 0 ? 1.15f : 0.90f;
    if(strstr(item, "/mace/"))   return race == 0 ? 1.10f : 0.88f;
    if(strstr(item, "/shield/")) return race == 0 ? 1.08f : 0.85f;
    if(strstr(item, "/staff/"))  return race == 0 ? 1.04f : 0.80f;
    if(strstr(item, "/book"))    return race == 0 ? 1.04f : 0.85f;
    return 1;
}

void renderclient(dynent *d, const char *mdlname, modelattach *attachments, int hold, int attack, int attackdelay, int lastaction, int lastpain, float fade, bool ragdoll, bool py)
{
    int anim = hold ? hold : ANIM_IDLE|ANIM_LOOP;
    float yaw = testanims && d==player ? 0 : d->yaw+90,
          pitch = testpitch && d==player ? testpitch : d->pitch;
    if (py && (testp || testy)) { yaw = d->yaw+testy; pitch = testp; }
    vec o = d->feetpos();
    int basetime = 0;
    bool loco = false;
    float locospeed = 0, locoweight = 0;
    int locobase = ANIM_IDLE, locoblend = ANIM_WALK;
    if(animoverride) anim = (animoverride<0 ? ANIM_ALL : animoverride)|ANIM_LOOP;
    else if(d->state==CS_DEAD)
    {
        anim = ANIM_DYING|ANIM_NOPITCH;
        basetime = lastpain;
        if(ragdoll)
        {
            if(!d->ragdoll || d->ragdoll->millis < basetime) 
            {
                DELETEP(d->ragdoll);
                anim |= ANIM_RAGDOLL;
            }
        }
        else if(lastmillis-basetime>1000) anim = ANIM_DEAD|ANIM_LOOP|ANIM_NOPITCH;
    }
    else if(d->state==CS_EDITING || d->state==CS_SPECTATOR) anim = ANIM_EDIT|ANIM_LOOP;
    else if(d->state==CS_LAGGED)                            anim = ANIM_LAG|ANIM_LOOP;
    else
    {
        // v0.1.26 (item 6, Ed's test): NO pain animation override.
        // Was: hurt within 300ms forced ANIM_PAIN, and the attack
        // branch ALSO required lastaction > lastpain, so a hit
        // mid-swing cut the attack off and it never resumed
        // (Ed's female-warrior mid-swing stops). Per Ed's call,
        // getting hit now plays NO animation: attacks run
        // uninterrupted, trading hit visuals for smoothness.
        // If mid-swing stops persist, the cause is elsewhere.
        if(attack < 0 || (d->type != ENT_AI && lastmillis-lastaction < attackdelay))
        {
            anim = attack < 0 ? -attack : attack;
            basetime = lastaction;
        }

        // Godot item 15: BlendSpace1D locomotion. Forward ground
        // movement only (strafe/back/jump/swim/attack keep their old
        // clips), only on models defining walk+run. Base = lower node,
        // blend slot = upper node; gait phase is shared and advanced
        // by ground speed below, so the nodes stay cyclically synced.
        bool attacking = attack < 0 || (d->type != ENT_AI && lastmillis-lastaction < attackdelay);
        if(locomotionblend && !attacking && !d->inwater && d->timeinair<=100 && game::allowmove(d))
        {
            float hspeed = sqrtf(d->vel.x*d->vel.x + d->vel.y*d->vel.y);
            vec fwd; vecfromyawpitch(d->yaw, 0, 1, 0, fwd);
            float fspeed = d->vel.x*fwd.x + d->vel.y*fwd.y;
            bool fwdinput = d->move>0 && !d->strafe;
            bool decelerating = !d->move && !d->strafe && hspeed>8;
            if(locodebug && d->move>0)
            {
                static int lastlocodbg = 0;
                if(lastmillis-lastlocodbg>=1000) { lastlocodbg = lastmillis; model *m2 = loadmodel(mdlname); conoutf("locodbg: mdl %s walk %d run %d hspeed %.1f fspeed %.1f strafe %d water %d air %d allow %d", mdlname, m2 ? m2->hasanim(ANIM_WALK) : -1, m2 ? m2->hasanim(ANIM_RUN) : -1, hspeed, fspeed, d->strafe, d->inwater, d->timeinair, game::allowmove(d) ? 1 : 0); }
            }
            if(fwdinput || (decelerating && fspeed > 0.5f*hspeed))
            {
                model *mdl = loadmodel(mdlname);
                if(mdl && mdl->hasanim(ANIM_WALK) && mdl->hasanim(ANIM_RUN))
                {
                    loco = true;
                    locospeed = hspeed;
                    if(hspeed < locowalkspeed) { locobase = ANIM_IDLE; locoblend = ANIM_WALK; locoweight = hspeed/locowalkspeed; }
                    else { locobase = ANIM_WALK; locoblend = ANIM_RUN; locoweight = clamp((hspeed-locowalkspeed)/max(locorunspeed-locowalkspeed, 1.0f), 0.0f, 1.0f); }
                }
            }
        }

        // Godot item 30 (Dec 11): secondary (lower-body) state
        // selection as one explicit transition table, evaluated in
        // priority order; first match wins. Pure function of
        // replicated entity state + loco inputs, so clients cannot
        // diverge. Semantics identical to the old if/else chain
        // (forward beats strafe beats backward; swim beats jump
        // beats locomotion). Primary attack/hold/dead selection
        // above is unchanged.
        {
            enum { AS_SWIM, AS_JUMP, AS_LOCO, AS_FORWARD, AS_STRAFE, AS_BACKWARD };
            static const struct { const char *name; int cond; } animstates[] =
            {
                { "swim/sink", AS_SWIM },
                { "jump",      AS_JUMP },
                { "loco",      AS_LOCO },
                { "forward",   AS_FORWARD },
                { "strafe",    AS_STRAFE },
                { "backward",  AS_BACKWARD },
            };
            loopi(sizeof(animstates)/sizeof(animstates[0]))
            {
                int secondary = 0;
                switch(animstates[i].cond)
                {
                    case AS_SWIM:
                        if(d->inwater && d->physstate<=PHYS_FALL)
                            secondary = (((game::allowmove(d) && (d->move || d->strafe)) || d->vel.z+d->falling.z>0 ? ANIM_SWIM : ANIM_SINK)|ANIM_LOOP);
                        break;
                    case AS_JUMP:
                        if(d->timeinair>100) secondary = (ANIM_JUMP|ANIM_END);
                        break;
                    case AS_LOCO:
                        if(loco) secondary = (locobase|ANIM_LOOP);
                        break;
                    case AS_FORWARD:
                        if(game::allowmove(d) && d->move>0) secondary = (ANIM_FORWARD|ANIM_LOOP);
                        break;
                    case AS_STRAFE:
                        if(game::allowmove(d) && d->move<=0 && d->strafe)
                            secondary = ((d->strafe>0 ? ANIM_LEFT : ANIM_RIGHT)|ANIM_LOOP);
                        break;
                    case AS_BACKWARD:
                        if(game::allowmove(d) && !d->strafe && d->move<0) secondary = (ANIM_BACKWARD|ANIM_LOOP);
                        break;
                }
                if(secondary) { anim |= secondary<<ANIM_SECONDARY; break; }
            }
        }

        if((anim&ANIM_INDEX)==ANIM_IDLE && (anim>>ANIM_SECONDARY)&ANIM_INDEX) anim >>= ANIM_SECONDARY;
    }
    if(d->ragdoll && (!ragdoll || (anim&ANIM_INDEX)!=ANIM_DYING)) DELETEP(d->ragdoll);
    if(!((anim>>ANIM_SECONDARY)&ANIM_INDEX)) anim |= (ANIM_IDLE|ANIM_LOOP)<<ANIM_SECONDARY;
    int flags = MDL_LIGHT;
    if(d!=player && !(anim&ANIM_RAGDOLL)) flags |= MDL_CULL_VFC | MDL_CULL_OCCLUDED | MDL_CULL_QUERY;
    if(d->type==ENT_PLAYER) flags |= MDL_FULLBRIGHT;
    else flags |= MDL_CULL_DIST;
    if(d->state==CS_LAGGED) fade = min(fade, 0.3f);
    else flags |= MDL_DYNSHADOW;
    if(modelpreviewing) flags &= ~(MDL_LIGHT | MDL_FULLBRIGHT | MDL_CULL_VFC | MDL_CULL_OCCLUDED | MDL_CULL_QUERY | MDL_CULL_DIST | MDL_DYNSHADOW);
    if(loco)
    {
        // Advance the shared gait phase once per millis (renderclient
        // can run several times a frame: shadow/ghost passes).
        if(d->animphase<0) { d->animphase = 0; d->animphasemillis = lastmillis; }
        else if(d->animphasemillis!=lastmillis)
        {
            int dt = clamp(lastmillis-d->animphasemillis, 0, 100);
            d->animphasemillis = lastmillis;
            float stride = clamp(locospeed*locostride, 30.0f, 78.0f);
            d->animphase += locospeed*dt/1000.0f/stride;
            d->animphase -= floorf(d->animphase);
        }
        d->setanimblend(locoblend|ANIM_LOOP, 0, locoweight);
        if(locodebug && d==player)
        {
            static int lastlocolog = 0;
            if(lastmillis-lastlocolog>=500) { lastlocolog = lastmillis; conoutf("loco: speed %.1f base %s blend %s w %.2f phase %.2f", locospeed, animnames[locobase], animnames[locoblend], locoweight, d->animphase); }
        }
    }
    static bool testblendactive = false;
    if(testanimblend>=0 && d==player) { d->setanimblend(testanimblend|ANIM_LOOP, 0, testanimblendweight); testblendactive = true; }
    // Blend slot is owned by locomotion/test hook here; clear it when
    // neither drives it so it never leaks over attack/death poses.
    else if(!loco && d->animblendweight>0) { d->setanimblend(0, 0, 0); testblendactive = false; }
    static bool testaddactive = false;
    if(testanimadd>=0 && d==player) { d->setanimadd(testanimadd|ANIM_LOOP, 0, testanimaddweight); testaddactive = true; }
    else if(testaddactive && d==player) { d->setanimadd(0, 0, 0); testaddactive = false; }
    if(attachments) for(int i = 0; attachments[i].tag; i++)
        if(attachments[i].name) attachments[i].scale = helditemscale(mdlname, attachments[i].name);
    rendermodel(NULL, mdlname, anim, o, yaw, pitch, flags, d, attachments, basetime, 0, fade);
    if (player->irsm) rendermodel(NULL, mdlname, anim, o, yaw, pitch, MDL_GHOST | MDL_CULL_VFC | MDL_LIGHT, d, attachments, basetime, 0, fade <= 1.f ? fade*0.6f*min((float)player->irsm/800.f, 1.f) : 1.f);

    if (d->onfire && (lastmillis == d->burnmillis || (lastmillis-d->burnmillis)%120 < rnd(25)+25))
    {
        regular_particle_flame(PART_FLAME, (d->state!=CS_ALIVE)? d->feetpos(): d->o, 5, 5, 0xD06020, 2, 1, 10, 600, -30);
        regular_particle_flame(PART_SMOKE, (d->state!=CS_ALIVE)? d->feetpos(): d->o, 5, 5, 0x707070, 1, 1, 10, 800, -30);
    }
}

VARDBG(dbgsetbbfrommodel, 1);

void setbbfrommodel(dynent *d, const char *mdl)
{
    model *m = loadmodel(mdl);
    if(dbgsetbbfrommodel) conoutf(CON_DEBUG, "Setting bb from model (ent:%p model:%p name:%s)", d, m, mdl);
    if(!m) return;
    vec center, radius;
    m->collisionbox(center, radius);
    if(d->type==ENT_INANIMATE && !m->ellipsecollide)
        d->collidetype = COLLIDE_OBB;
    d->xradius   = radius.x + fabs(center.x);
    d->yradius   = radius.y + fabs(center.y);
    d->radius    = d->collidetype==COLLIDE_OBB ? sqrtf(d->xradius*d->xradius + d->yradius*d->yradius) : max(d->xradius, d->yradius);
    d->eyeheight = (center.z-radius.z) + radius.z*2*m->eyeheight;
    d->aboveeye  = radius.z*2*(1.0f-m->eyeheight);
    if(dbgsetbbfrommodel) conoutf(CON_DEBUG, "(xradius:%f yradius:%f radius:%f eyeheight:%f aboveeye:%f)", d->xradius, d->yradius, d->radius, d->eyeheight, d->aboveeye);
}

