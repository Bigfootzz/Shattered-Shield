#include "systems.h"
#include "events.h"
#include <string.h>
#include <vector>
#include <string>
#include <map>
#include <algorithm>

namespace rpg { namespace systems {

static int lasttick = -1, accumulator = 0, totalsteps = 0;

struct pending { void *ptr; deleter fn; };
static std::vector<pending> frees;
static std::map<std::string, std::vector<int> > groups;

struct trigger
{
    std::string name;
    float mn[3], mx[3];
    std::vector<int> inside; // occupant ids currently in box
};
static std::vector<trigger> triggers;

void reset()
{
    lasttick = -1; accumulator = 0;
    sweep_frees();
    groups.clear();
    triggers.clear();
}
int stepcount() { return totalsteps; }

bool queue_free(void *ptr, deleter fn)
{
    if(!ptr || !fn || frees.size() >= 1024) return false;
    for(size_t i = 0; i < frees.size(); i++) if(frees[i].ptr == ptr) return false;
    pending p; p.ptr = ptr; p.fn = fn; frees.push_back(p);
    return true;
}
int pending_frees() { return (int)frees.size(); }
int sweep_frees()
{
    // Swap out first: a deleter may queue more frees; those wait
    // for the next sweep, never run mid-iteration.
    std::vector<pending> run;
    run.swap(frees);
    for(size_t i = 0; i < run.size(); i++) run[i].fn(run[i].ptr);
    return (int)run.size();
}

bool group_add(const char *group, int id)
{
    if(!group || !group[0]) return false;
    std::vector<int> &v = groups[group];
    if(std::find(v.begin(), v.end(), id) != v.end()) return false;
    v.push_back(id);
    return true;
}
bool group_remove(const char *group, int id)
{
    std::map<std::string, std::vector<int> >::iterator it = groups.find(group ? group : "");
    if(it == groups.end()) return false;
    std::vector<int>::iterator i = std::find(it->second.begin(), it->second.end(), id);
    if(i == it->second.end()) return false;
    it->second.erase(i);
    return true;
}
void group_clear_id(int id)
{
    for(std::map<std::string, std::vector<int> >::iterator it = groups.begin(); it != groups.end(); ++it)
    {
        std::vector<int> &v = it->second;
        v.erase(std::remove(v.begin(), v.end(), id), v.end());
    }
    // Also drop trigger occupancy so a despawned id cannot linger.
    for(size_t t = 0; t < triggers.size(); t++)
    {
        std::vector<int> &v = triggers[t].inside;
        v.erase(std::remove(v.begin(), v.end(), id), v.end());
    }
}
bool group_has(const char *group, int id)
{
    std::map<std::string, std::vector<int> >::const_iterator it = groups.find(group ? group : "");
    return it != groups.end() && std::find(it->second.begin(), it->second.end(), id) != it->second.end();
}
int group_count(const char *group)
{
    std::map<std::string, std::vector<int> >::const_iterator it = groups.find(group ? group : "");
    return it == groups.end() ? 0 : (int)it->second.size();
}
int group_get(const char *group, int *out, int maxout)
{
    std::map<std::string, std::vector<int> >::const_iterator it = groups.find(group ? group : "");
    if(it == groups.end() || !out || maxout <= 0) return 0;
    int n = std::min(maxout, (int)it->second.size());
    for(int i = 0; i < n; i++) out[i] = it->second[i];
    return n;
}

bool trigger_add(const char *name, float minx, float miny, float minz,
                 float maxx, float maxy, float maxz)
{
    if(!name || !name[0] || triggers.size() >= 256) return false;
    for(size_t i = 0; i < triggers.size(); i++) if(triggers[i].name == name) return false;
    trigger t; t.name = name;
    t.mn[0] = std::min(minx, maxx); t.mx[0] = std::max(minx, maxx);
    t.mn[1] = std::min(miny, maxy); t.mx[1] = std::max(miny, maxy);
    t.mn[2] = std::min(minz, maxz); t.mx[2] = std::max(minz, maxz);
    triggers.push_back(t);
    return true;
}
bool trigger_remove(const char *name)
{
    for(size_t i = 0; i < triggers.size(); i++)
        if(triggers[i].name == (name ? name : "")) { triggers.erase(triggers.begin() + i); return true; }
    return false;
}
int trigger_count() { return (int)triggers.size(); }
int trigger_occupants(const char *name)
{
    for(size_t i = 0; i < triggers.size(); i++)
        if(triggers[i].name == (name ? name : "")) return (int)triggers[i].inside.size();
    return -1;
}

static void check_triggers(const occupant *occ, int nocc)
{
    for(size_t t = 0; t < triggers.size(); t++)
    {
        trigger &tr = triggers[t];
        std::vector<int> nowinside;
        for(int i = 0; i < nocc; i++)
        {
            const occupant &o = occ[i];
            if(o.x < tr.mn[0] || o.x > tr.mx[0] || o.y < tr.mn[1] || o.y > tr.mx[1] ||
               o.z < tr.mn[2] || o.z > tr.mx[2]) continue;
            nowinside.push_back(o.id);
            if(std::find(tr.inside.begin(), tr.inside.end(), o.id) == tr.inside.end())
                events::emit(events::EV_TRIGGER_ENTER, o.name, tr.name.c_str(), o.id, 0, o.x, o.y, o.z);
        }
        for(size_t i = 0; i < tr.inside.size(); i++)
        {
            int id = tr.inside[i];
            if(std::find(nowinside.begin(), nowinside.end(), id) != nowinside.end()) continue;
            const char *name = "";
            float x = 0, y = 0, z = 0;
            for(int j = 0; j < nocc; j++) if(occ[j].id == id) { name = occ[j].name; x = occ[j].x; y = occ[j].y; z = occ[j].z; break; }
            events::emit(events::EV_TRIGGER_EXIT, name, tr.name.c_str(), id, 0, x, y, z);
        }
        tr.inside.swap(nowinside);
    }
}

int tick(int now, const occupant *occ, int nocc)
{
    if(lasttick < 0) { lasttick = now; return 0; }
    int elapsed = now - lasttick;
    lasttick = now;
    if(elapsed < 0) elapsed = 0;
    accumulator += elapsed;
    int steps = 0;
    while(accumulator >= FIXED_STEP_MS && steps < MAX_CATCHUP_STEPS)
    {
        accumulator -= FIXED_STEP_MS;
        steps++; totalsteps++;
        check_triggers(occ, nocc);
        sweep_frees();
    }
    if(accumulator >= FIXED_STEP_MS) accumulator = 0; // drop backlog, no spiral
    return steps;
}

} }
