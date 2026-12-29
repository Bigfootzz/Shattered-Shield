// gathering.cpp - gathering node content (mining, Dec 29).
//
// Per-map data file data/rpg/gather_<map>.cfg in the flat ss_* setter
// syntax (same strict parser as items/npcs/quests: quoted strings, //
// comments, never executed). Loaded at map change on BOTH client and
// server via loadgather(); the tables are read-only afterwards. Live
// node state (active/charges) is server-owned and synced over
// N_RPG_GATHERNODE; the client cache below only mirrors it.
#include "gathering.h"
#include "items.h"
#include "cube.h"
#include <cstdlib>
#include <cstring>
#include <string>

namespace rpg
{
    const char *skillname(int skill)
    {
        static const char *names[SKILL_COUNT] = { "Mining" };
        if(skill < 0 || skill >= SKILL_COUNT) return "";
        return names[skill];
    }

    int skillxpforlevel(int level)
    {
        if(level <= 1) return 0;
        return 20 * level * (level - 1);
    }

    int skilllevelforxp(int xp)
    {
        int level = 1;
        while(skillxpforlevel(level + 1) <= xp) level++;
        return level;
    }

    static gatherkind kinds[MAXGATHERKINDS];
    static int nkinds = 0;
    static gathernode nodes[MAXGATHERNODES];
    static int nnodes = 0;
    static char loaded_map[128] = "";
    static bool have_map = false;

    // Client cache of server-synced node state + skill rows.
    static int cache_active[MAXGATHERNODES];
    static int cache_charges[MAXGATHERNODES];
    static bool cache_valid[MAXGATHERNODES];
    static int cache_skillxp[SKILL_COUNT];
    static int cache_skilllevel[SKILL_COUNT];
    static bool cache_skillvalid[SKILL_COUNT];

    static void clearcache()
    {
        loopi(MAXGATHERNODES) { cache_active[i] = 0; cache_charges[i] = 0; cache_valid[i] = false; }
        loopi(SKILL_COUNT) { cache_skillxp[i] = 0; cache_skilllevel[i] = 1; cache_skillvalid[i] = false; }
    }

    void gathersetnode(int id, int active, int charges)
    {
        if(id < 0 || id >= MAXGATHERNODES) return;
        cache_active[id] = active ? 1 : 0;
        cache_charges[id] = charges < 0 ? 0 : charges;
        cache_valid[id] = true;
    }

    bool gatherstate(int id, int &active, int &charges)
    {
        active = 0; charges = 0;
        if(id < 0 || id >= MAXGATHERNODES || !cache_valid[id]) return false;
        active = cache_active[id];
        charges = cache_charges[id];
        return true;
    }

    void gathersetskill(int skill, int xp, int level)
    {
        if(skill < 0 || skill >= SKILL_COUNT) return;
        cache_skillxp[skill] = xp < 0 ? 0 : xp;
        cache_skilllevel[skill] = level < 1 ? 1 : level;
        cache_skillvalid[skill] = true;
    }

    bool gathergetskill(int skill, int &xp, int &level)
    {
        xp = 0; level = 1;
        if(skill < 0 || skill >= SKILL_COUNT || !cache_skillvalid[skill]) return false;
        xp = cache_skillxp[skill];
        level = cache_skilllevel[skill];
        return true;
    }

    int gathernodecount() { return nnodes; }
    const gathernode *gathernodeat(int id) { return (id >= 0 && id < nnodes) ? &nodes[id] : NULL; }
    const gatherkind *gatherkindat(int kindidx) { return (kindidx >= 0 && kindidx < nkinds) ? &kinds[kindidx] : NULL; }
    const gatherkind *gatherkindof(const gathernode *node) { return node ? gatherkindat(node->kindidx) : NULL; }
    const char *gather_loaded_map() { return loaded_map; }

    static int kindindex(const char *kind)
    {
        loopi(nkinds) if(!strcmp(kinds[i].kind, kind)) return i;
        return -1;
    }

    static bool parseint(const char *cmd, const char *s, int &out, std::string &err)
    {
        char *end = NULL;
        long v = s ? std::strtol(s, &end, 10) : 0;
        if(!s || !s[0] || !end || *end)
        {
            err = std::string(cmd) + ": expected an integer, got '" + (s ? s : "") + "'";
            return false;
        }
        out = (int)v;
        return true;
    }

    static bool parsefloat(const char *cmd, const char *s, float &out, std::string &err)
    {
        char *end = NULL;
        double v = s ? std::strtod(s, &end) : 0;
        if(!s || !s[0] || !end || *end)
        {
            err = std::string(cmd) + ": expected a number, got '" + (s ? s : "") + "'";
            return false;
        }
        out = (float)v;
        return true;
    }

    static bool gatherline(const char *cmd, int argc, const char *argv[], std::string &err)
    {
        if(!strcmp(cmd, "ss_gather_kind"))
        {
            if(argc != 8) { err = "ss_gather_kind: expected 8 arguments (kind, item, model, skillreq, xp, swingms, active, respawnsec)"; return false; }
            if(nkinds >= MAXGATHERKINDS) { err = "ss_gather_kind: too many kinds"; return false; }
            if(kindindex(argv[0]) >= 0) { err = std::string("ss_gather_kind: duplicate kind '") + argv[0] + "'"; return false; }
            gatherkind &k = kinds[nkinds];
            memset(&k, 0, sizeof(k));
            copystring(k.kind, argv[0], sizeof(k.kind));
            copystring(k.item, argv[1], sizeof(k.item));
            copystring(k.model, argv[2], sizeof(k.model));
            k.skill = SKILL_MINING;
            if(!parseint(cmd, argv[3], k.skillreq, err)) return false;
            if(!parseint(cmd, argv[4], k.xp, err)) return false;
            if(!parseint(cmd, argv[5], k.swingms, err)) return false;
            if(!parseint(cmd, argv[6], k.active, err)) return false;
            if(!parseint(cmd, argv[7], k.respawnsec, err)) return false;
            if(!k.kind[0] || !k.item[0] || !k.model[0]) { err = "ss_gather_kind: empty kind/item/model"; return false; }
            if(k.skillreq < 1 || k.xp < 0 || k.swingms < 250 || k.active < 1 || k.respawnsec < 0)
            { err = std::string("ss_gather_kind '") + k.kind + "': bad numbers (skillreq>=1, xp>=0, swingms>=250, active>=1, respawnsec>=0)"; return false; }
            nkinds++;
            return true;
        }
        if(!strcmp(cmd, "ss_gather_node"))
        {
            if(argc != 6) { err = "ss_gather_node: expected 6 arguments (kind, x, y, z, yaw, charges)"; return false; }
            int ki = kindindex(argv[0]);
            if(ki < 0) { err = std::string("ss_gather_node: unknown kind '") + argv[0] + "' (declare ss_gather_kind first)"; return false; }
            if(nnodes >= MAXGATHERNODES) { err = "ss_gather_node: too many nodes"; return false; }
            gathernode &n = nodes[nnodes];
            memset(&n, 0, sizeof(n));
            n.id = nnodes;
            n.kindidx = ki;
            if(!parsefloat(cmd, argv[1], n.x, err)) return false;
            if(!parsefloat(cmd, argv[2], n.y, err)) return false;
            if(!parsefloat(cmd, argv[3], n.z, err)) return false;
            if(!parsefloat(cmd, argv[4], n.yaw, err)) return false;
            if(!parseint(cmd, argv[5], n.charges, err)) return false;
            if(n.charges < 1) { err = "ss_gather_node: charges must be >= 1"; return false; }
            nnodes++;
            return true;
        }
        err = std::string("unknown gathering command '") + cmd + "'";
        return false;
    }

    bool loadgather(const char *mapname)
    {
        if(!mapname || !mapname[0])
        {
            // No map (menus): drop any stale table so markers/prompts
            // from the last map cannot linger.
            nkinds = 0; nnodes = 0;
            loaded_map[0] = '\0';
            have_map = false;
            clearcache();
            return false;
        }
        if(have_map && !strcmp(loaded_map, mapname)) return nnodes > 0;
        nkinds = 0; nnodes = 0;
        clearcache();
        copystring(loaded_map, mapname, sizeof(loaded_map));
        have_map = true;
        defformatstring(path)("data/rpg/gather_%s.cfg", mapname);
        if(!contentfileexists(path))
        {
            conoutf("rpg: gathering: %s missing - no gathering nodes on '%s'", path, mapname);
            return false;
        }
        std::string err;
        if(!parsecontentfile(path, gatherline, err))
        {
            conoutf(CON_ERROR, "rpg: gathering: %s rejected (%s) - no gathering nodes on '%s'", path, err.c_str(), mapname);
            nkinds = 0; nnodes = 0;
            return false;
        }
        // Cross-checks: yielded items must exist (a typo would make a
        // node that can never yield), and the active subset cannot
        // exceed the placed points for its kind.
        loopi(nkinds)
        {
            if(finditem(kinds[i].item) < 0)
            {
                conoutf(CON_ERROR, "rpg: gathering: kind '%s' yields unknown item '%s' - no gathering nodes on '%s'",
                        kinds[i].kind, kinds[i].item, mapname);
                nkinds = 0; nnodes = 0;
                return false;
            }
            int placed = 0;
            loopj(nnodes) if(nodes[j].kindidx == i) placed++;
            if(placed < 1)
            {
                conoutf(CON_ERROR, "rpg: gathering: kind '%s' has no placed nodes - no gathering nodes on '%s'",
                        kinds[i].kind, mapname);
                nkinds = 0; nnodes = 0;
                return false;
            }
            if(kinds[i].active > placed)
            {
                conoutf("rpg: gathering: kind '%s' active %d exceeds %d placed nodes, clamping",
                        kinds[i].kind, kinds[i].active, placed);
                kinds[i].active = placed;
            }
        }
        conoutf("rpg: gathering: loaded %d nodes (%d kinds) for '%s' from %s", nnodes, nkinds, mapname, path);
        return nnodes > 0;
    }
}
