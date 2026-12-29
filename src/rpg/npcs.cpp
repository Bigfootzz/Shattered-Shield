// npcs.cpp - NPC content for the quest engine (editor Phase 1, Oct 24, 2026).
//
// NPCs are per-map data: data/rpg/npcs_<map>.cfg, in the flat ss_* setter
// syntax (same parser as the item/quest content files: quoted strings,
// // comments, strict, never executed). Loaded at map change on BOTH client
// and server (game layer calls loadnpcs); the tables are read-only afterwards
// except for editor mutations, which are in-memory until savenpcs.
//
// Fallback: when the data file is missing or fails validation, the hardcoded
// table below (the pre-Phase-1 NPCS[] contents, byte-identical positions)
// is used, so the game still works on maps without an NPC file. The fallback
// is transitional: once every shipped map has an NPC file, it can be removed.
#include "rpg.h"
#include "items.h"
#include "cube.h"
#include <vector>
#include <string>
#include <cstdio>

namespace rpg
{
    // ---- storage (static array, so npcat pointers stay stable across edits) ----
    static npcdef npcs[MAXNPCS];
    static int nnpcs = 0;
    static char loaded_map[128] = "";
    static bool from_file = false;

    // ---- fallback table: pre-Phase-1 NPCS[] contents, verbatim, PLUS the
    // Call to Arms board (Nov 1, NOT verbatim - deliberate). Quest giver
    // ids resolve at quest-parse time against this table when the map's
    // NPC file is missing/invalid; without a board entry here, a broken
    // rpg_01 NPC file would fail "board" resolution and disable ALL quest
    // content. The board row uses the live mount position (rpg_01 north
    // wall), so fallback behavior matches the file.
    static const npcdef FALLBACK_NPCS[] =
    {
        { "maren", "Elder Maren", "npcs/female_peasant_static", 2228.0f, 1980.0f, 2116.0f, 135.0f, "maren_main", "questgiver" },
        { "tomas", "Tomas", "npcs/male_peasant_static", 2220.0f, 1980.0f, 2116.0f, 115.0f, "tomas_main", "questgiver" },
        { "corvin", "Corvin", "npcs/male_peasant_static", 3062.0f, 2612.0f, 2116.0f, 270.0f, "corvin_main", "questgiver" },
        { "glimmer", "Glimmer", "npcs/imp_vendor", 3030.0f, 2590.0f, 2116.0f, 180.0f, "vendor_main", "vendor" },
        { "blasque", "Blasque", "npcs/goblin_blasque", 1800.0f, 2054.0f, 2144.0f, 83.0f, "vendor_pvp", "vendor" },
        { "board", "Call to Arms", "objects/notice_board", 1778.0f, 2052.0f, 2161.0f, 0.0f, "board_main", "questgiver" },
        // Knight patrol (Dec 16): fallback row so quest 13's giver id
        // resolves even if the NPC file is broken (same reason as the
        // board row). No patrol points in fallback: he stands at the
        // castle until the real file loads.
        { "knight", "Sir Edmund", "npcs/warrior_npc", 1778.0f, 2040.0f, 2146.0f, 180.0f, "knight_main", "questgiver" },
        // Castle guard (Dec 16): appended LAST so existing fallback indices
        // do not shift. Questgiver since Dec 29 (quest 14) + dialogue graph;
        // rpg_talk gates on dialogue presence, not type, except vendor).
        { "roland", "Ser Roland", "npcs/oga_knight", 1832.0f, 2088.0f, 2144.0f, 25.0f, "roland_main", "questgiver" },
        // Elf blacksmith (Dec 29): appended LAST so existing fallback
        // indices do not shift. Required here, not optional: quests
        // 15-18 resolve giver "blacksmith" against this table when the
        // NPC file is missing/invalid, and an unknown giver disables
        // ALL quest content (same reason as the board row). Name
        // "Faelar" is a PROPOSAL for Ed. No hammer in fallback (the
        // roland row likewise omits his sword/shield).
        { "blacksmith", "Faelar", "npcs/elf_blacksmith", 2472.0f, 2284.0f, 2084.0f, 90.0f, "blacksmith_main", "questgiver" },
    };
    static const int FALLBACK_COUNT = sizeof(FALLBACK_NPCS)/sizeof(FALLBACK_NPCS[0]);

    void npcclearlive(); // defined with the live-position block below
    static void use_fallback(const char *mapname)
    {
        npcclearlive();
        nnpcs = 0;
        loopi(FALLBACK_COUNT)
        {
            if(nnpcs >= MAXNPCS) break;
            npcs[nnpcs++] = FALLBACK_NPCS[i];
        }
        copystring(loaded_map, mapname ? mapname : "");
        from_file = false;
    }

    // ---- accessors (declared in rpg.h) ----
    int npccount() { return nnpcs; }
    const npcdef *npcat(int i) { return (i >= 0 && i < nnpcs) ? &npcs[i] : NULL; }
    int npcindexbyid(const char *id)
    {
        if(!id || !id[0]) return -1;
        loopi(nnpcs) if(!strcmp(npcs[i].id, id)) return i;
        return -1;
    }
    // ---- live patrol positions (Dec 16) ----
    // Server writes immediate=true every tick; clients write the
    // N_RPG_NPCPOS packets with immediate=false and npcpos lerps
    // prev->target over the 200ms packet interval so motion is smooth
    // at any frame rate. totalmillis is the engine clock (cube.h).
    struct npclive { bool valid, moving; float px, py, pz, pyaw; float tx, ty, tz, tyaw; int t0; };
    static npclive live[MAXNPCS];
    void npcclearlive() { loopi(MAXNPCS) live[i].valid = false; }
    void npcsetlive(int i, float x, float y, float z, float yaw, bool moving, bool immediate)
    {
        if(i < 0 || i >= nnpcs) return;
        npclive &L = live[i];
        if(immediate || !L.valid)
        {
            L.px = L.tx = x; L.py = L.ty = y; L.pz = L.tz = z; L.pyaw = L.tyaw = yaw;
        }
        else
        {
            float cx, cy, cz, cyaw; bool cm;
            npcpos(i, cx, cy, cz, cyaw, cm);
            L.px = cx; L.py = cy; L.pz = cz; L.pyaw = cyaw;
            L.tx = x; L.ty = y; L.tz = z; L.tyaw = yaw;
        }
        L.moving = moving; L.valid = true; L.t0 = totalmillis;
    }
    bool npcpos(int i, float &x, float &y, float &z, float &yaw, bool &moving)
    {
        const npcdef *nd = npcat(i);
        if(!nd) { x = y = z = yaw = 0; moving = false; return false; }
        if(i < MAXNPCS && live[i].valid)
        {
            npclive &L = live[i];
            float t = (totalmillis - L.t0) / 200.0f;
            if(t < 0) t = 0; else if(t > 1) t = 1;
            x = L.px + (L.tx - L.px) * t;
            y = L.py + (L.ty - L.py) * t;
            z = L.pz + (L.tz - L.pz) * t;
            float dy = L.tyaw - L.pyaw;
            while(dy > 180) dy -= 360;
            while(dy < -180) dy += 360;
            yaw = L.pyaw + dy * t;
            moving = L.moving;
            return true;
        }
        x = nd->x; y = nd->y; z = nd->z; yaw = nd->yaw; moving = false;
        return true;
    }
    // ---- solid NPC bodies (Dec 17, Ed) ----
    // NPCs are data entries, not physents, so the engine's plcollide
    // never sees them and players walked straight through the models.
    // The client calls this after moveplayer() each frame and applies
    // the push to the local player only; remote players run the same
    // code on their own clients, so no protocol/server change. Body
    // radius 4.5 is ~the player radius (4.1): the 7u pick cylinder in
    // client.cpp is click generosity, not the body. Height 60 covers
    // the humanoid models (~62-65 tall; goblin/imp shorter but still
    // solid to head height) without blocking a player on a roof or
    // ledge above the NPC, or on a floor below one.
    bool npccollidepush(float px, float py, float pfeet, float phead, float pradius, float &outx, float &outy)
    {
        static const float BODY_RADIUS = 4.5f;
        static const float BODY_HEIGHT = 60.0f;
        outx = px; outy = py;
        bool pushed = false;
        // Two passes: resolving one body can move the circle into a
        // neighbour (patrolling Edmund passes right by static NPCs).
        loopk(2) loopi(nnpcs)
        {
            const npcdef *nd = &npcs[i];
            if(!strcmp(nd->id, "board")) continue; // wall-mounted board: not a body (see rpg.h)
            float nx, ny, nz, nyaw; bool nmoving;
            npcpos(i, nx, ny, nz, nyaw, nmoving); // patrol live pos (Dec 16)
            if(phead <= nz || pfeet >= nz + BODY_HEIGHT) continue;
            float dx = outx - nx, dy = outy - ny;
            float mind = pradius + BODY_RADIUS;
            float d2 = dx*dx + dy*dy;
            if(d2 >= mind*mind) continue;
            float d = sqrtf(d2);
            if(d < 0.001f) { dx = 1.0f; dy = 0.0f; d = 1.0f; } // dead centre: push +x; radial push takes over next frame
            outx = nx + dx/d*mind;
            outy = ny + dy/d*mind;
            pushed = true;
        }
        return pushed;
    }
    const char *npcs_loaded_map() { return loaded_map; }
    bool npcs_from_file() { return from_file; }

    // ---- parser (same pattern as quests.cpp) ----
    struct nparse
    {
        int curnpc;
        int errors;
        nparse() : curnpc(-1), errors(0) {}
    };
    static nparse NP;

    static bool nline(const char *cmd, int argc, const char *argv[], std::string &err)
    {
        #define NERR(...) do { \
            char _b[256]; formatstring(_b)(__VA_ARGS__); \
            err = _b; NP.errors++; return false; } while(0)
        #define NEEDNPC() do { if(NP.curnpc < 0) NERR("'%s' outside any ss_npc", cmd); } while(0)

        if(!strcmp(cmd, "ss_npc"))
        {
            if(argc != 1) NERR("ss_npc takes 1 arg");
            if(nnpcs >= MAXNPCS) NERR("too many NPCs (max %d)", MAXNPCS);
            if(npcindexbyid(argv[0]) >= 0) NERR("duplicate npc id '%s'", argv[0]);
            npcdef &nd = npcs[nnpcs];
            memset(&nd, 0, sizeof(nd));
            copystring(nd.id, argv[0], sizeof(nd.id));
            // Defaults: ambient villager, no dialogue. Quest/vendor fields
            // are filled by later setters or by the Phase 2/3 editor.
            copystring(nd.type, "ambient", sizeof(nd.type));
            nd.x = nd.y = nd.z = 0.0f;
            nd.yaw = 0.0f;
            NP.curnpc = nnpcs;
            nnpcs++;
            return true;
        }
        if(!strcmp(cmd, "ss_npc_name"))     { NEEDNPC(); if(argc != 1) NERR("ss_npc_name takes 1 arg"); copystring(npcs[NP.curnpc].name, argv[0], sizeof(npcs[NP.curnpc].name)); return true; }
        if(!strcmp(cmd, "ss_npc_model"))    { NEEDNPC(); if(argc != 1) NERR("ss_npc_model takes 1 arg"); copystring(npcs[NP.curnpc].model, argv[0], sizeof(npcs[NP.curnpc].model)); return true; }
        if(!strcmp(cmd, "ss_npc_dialogue")) { NEEDNPC(); if(argc != 1) NERR("ss_npc_dialogue takes 1 arg"); copystring(npcs[NP.curnpc].dialogue, argv[0], sizeof(npcs[NP.curnpc].dialogue)); return true; }
        if(!strcmp(cmd, "ss_npc_type"))     { NEEDNPC(); if(argc != 1) NERR("ss_npc_type takes 1 arg"); copystring(npcs[NP.curnpc].type, argv[0], sizeof(npcs[NP.curnpc].type)); return true; }
        if(!strcmp(cmd, "ss_npc_weapon"))   { NEEDNPC(); if(argc != 1) NERR("ss_npc_weapon takes 1 arg"); copystring(npcs[NP.curnpc].weapon, argv[0], sizeof(npcs[NP.curnpc].weapon)); return true; }
        if(!strcmp(cmd, "ss_npc_shield"))   { NEEDNPC(); if(argc != 1) NERR("ss_npc_shield takes 1 arg"); copystring(npcs[NP.curnpc].shield, argv[0], sizeof(npcs[NP.curnpc].shield)); return true; }
        if(!strcmp(cmd, "ss_npc_pos"))
        {
            NEEDNPC();
            if(argc != 3) NERR("ss_npc_pos takes 3 args (x y z)");
            npcs[NP.curnpc].x = (float)atof(argv[0]);
            npcs[NP.curnpc].y = (float)atof(argv[1]);
            npcs[NP.curnpc].z = (float)atof(argv[2]);
            return true;
        }
        if(!strcmp(cmd, "ss_npc_yaw"))
        {
            NEEDNPC();
            if(argc != 1) NERR("ss_npc_yaw takes 1 arg");
            npcs[NP.curnpc].yaw = (float)atof(argv[0]);
            return true;
        }
        if(!strcmp(cmd, "ss_npc_patrol"))
        {
            NEEDNPC();
            // Optional 4th arg: pause seconds at this point (Dec 17 dense
            // patrols pause only at main stops). Omitted = patrolpause.
            if(argc != 3 && argc != 4) NERR("ss_npc_patrol takes 3 or 4 args (x y z [pause])");
            npcdef &nd = npcs[NP.curnpc];
            if(nd.npatrol >= npcdef::MAXPATROL) NERR("too many patrol points (max %d)", (int)npcdef::MAXPATROL);
            nd.patrol[nd.npatrol][0] = (float)atof(argv[0]);
            nd.patrol[nd.npatrol][1] = (float)atof(argv[1]);
            nd.patrol[nd.npatrol][2] = (float)atof(argv[2]);
            nd.patrolpauses[nd.npatrol] = argc == 4 ? (float)atof(argv[3]) : -1.0f;
            nd.npatrol++;
            return true;
        }
        if(!strcmp(cmd, "ss_npc_patrolspeed")) { NEEDNPC(); if(argc != 1) NERR("ss_npc_patrolspeed takes 1 arg"); npcs[NP.curnpc].patrolspeed = (float)atof(argv[0]); return true; }
        if(!strcmp(cmd, "ss_npc_patrolpause")) { NEEDNPC(); if(argc != 1) NERR("ss_npc_patrolpause takes 1 arg"); npcs[NP.curnpc].patrolpause = (float)atof(argv[0]); return true; }
        NERR("unknown npc directive '%s'", cmd);
        #undef NERR
        #undef NEEDNPC
    }

    bool loadnpcs(const char *mapname)
    {
        if(!mapname || !mapname[0])
        {
            // No map (menus, empty edit map): keep whatever is loaded, or
            // fall back so early npccount() calls don't return zero.
            if(nnpcs == 0) use_fallback("");
            return false;
        }
        // Already loaded for this map: no-op (map changes call this fresh).
        if(!strcmp(loaded_map, mapname) && (from_file || nnpcs > 0)) return from_file;
        // v0.1.47 notes fix 2: the fallback table is the RPG-world NPC
        // set (Maren/Tomas/Corvin/Glimmer/Blasque). It used to load for
        // ANY map whose npcs_<map>.cfg was missing, so Blasque's shop
        // opened in every battleground. Only rpg_01 falls back now;
        // every other map gets an empty table when its file is missing
        // or unparsable, and a failed parse NEVER restores the previous
        // map's table (that path could carry RPG NPCs into a BG map).
        bool isrpgworld = !strcmp(mapname, "rpg_01");

        defformatstring(path)("data/rpg/npcs_%s.cfg", mapname);
        if(!contentfileexists(path))
        {
            if(isrpgworld)
            {
                conoutf("rpg: npcs: %s missing - using hardcoded fallback NPCs", path);
                use_fallback(mapname);
            }
            else
            {
                conoutf("rpg: npcs: %s missing - no NPCs on this map", path);
                nnpcs = 0;
                from_file = false;
                copystring(loaded_map, mapname, sizeof(loaded_map));
            }
            return false;
        }
        npcclearlive();
        nnpcs = 0;
        NP = nparse();
        std::string err;
        if(!parsecontentfile(path, nline, err))
        {
            conoutf("rpg: npcs: %s parse failed (%s) - %s", path, err.c_str(), isrpgworld ? "using fallback NPCs" : "no NPCs on this map");
            if(isrpgworld) { use_fallback(mapname); return false; }
            nnpcs = 0;
            from_file = false;
            copystring(loaded_map, mapname, sizeof(loaded_map));
            return false;
        }
        // Validate: every NPC needs an id, name, and model. Position (0,0,0)
        // is allowed (editor may place then move), but warn on it.
        loopi(nnpcs)
        {
            if(!npcs[i].id[0] || !npcs[i].name[0] || !npcs[i].model[0])
            {
                conoutf("rpg: npcs: %s: entry %d missing id/name/model - %s", path, i, isrpgworld ? "using fallback NPCs" : "no NPCs on this map");
                if(isrpgworld) { use_fallback(mapname); return false; }
                nnpcs = 0;
                from_file = false;
                copystring(loaded_map, mapname, sizeof(loaded_map));
                return false;
            }
            if(npcs[i].x == 0 && npcs[i].y == 0 && npcs[i].z == 0)
                conoutf("rpg: npcs: warning: '%s' at (0,0,0) - move it in the editor", npcs[i].id);
        }
        copystring(loaded_map, mapname, sizeof(loaded_map));
        from_file = true;
        conoutf("rpg: npcs: loaded %d NPCs for '%s' from %s", nnpcs, mapname, path);
        return true;
    }

    bool savenpcs(const char *mapname)
    {
        if(!mapname || !mapname[0]) mapname = loaded_map;
        if(!mapname || !mapname[0]) { conoutf("rpg: npcs: savenpcs: no map name"); return false; }
        defformatstring(path)("data/rpg/npcs_%s.cfg", mapname);
        FILE *f = fopen(path, "wb");
        if(!f) { conoutf("rpg: npcs: cannot write %s", path); return false; }
        fprintf(f, "// Shattered Shield NPC content - written by the in-editor NPC tool (F7).\n");
        fprintf(f, "// NPCs for %s. Flat ss_* setter lines, // comments, quoted strings.\n", mapname);
        fprintf(f, "// Hand-editable: the game reloads this file on map change.\n\n");
        loopi(nnpcs)
        {
            const npcdef &nd = npcs[i];
            fprintf(f, "ss_npc          \"%s\"\n", nd.id);
            fprintf(f, "ss_npc_name     \"%s\"\n", nd.name);
            fprintf(f, "ss_npc_model    \"%s\"\n", nd.model);
            if(nd.weapon[0]) fprintf(f, "ss_npc_weapon   \"%s\"\n", nd.weapon);
            if(nd.shield[0]) fprintf(f, "ss_npc_shield   \"%s\"\n", nd.shield);
            fprintf(f, "ss_npc_pos      %.1f %.1f %.1f\n", nd.x, nd.y, nd.z);
            fprintf(f, "ss_npc_yaw      %.1f\n", nd.yaw);
            fprintf(f, "ss_npc_type     %s\n", nd.type[0] ? nd.type : "ambient");
            fprintf(f, "ss_npc_dialogue \"%s\"\n", nd.dialogue);
            loopj(nd.npatrol)
            {
                if(nd.patrolpauses[j] >= 0) fprintf(f, "ss_npc_patrol   %.1f %.1f %.1f %.1f\n", nd.patrol[j][0], nd.patrol[j][1], nd.patrol[j][2], nd.patrolpauses[j]);
                else fprintf(f, "ss_npc_patrol   %.1f %.1f %.1f\n", nd.patrol[j][0], nd.patrol[j][1], nd.patrol[j][2]);
            }
            if(nd.npatrol >= 2)
            {
                if(nd.patrolspeed > 0) fprintf(f, "ss_npc_patrolspeed %.1f\n", nd.patrolspeed);
                if(nd.patrolpause > 0) fprintf(f, "ss_npc_patrolpause %.1f\n", nd.patrolpause);
            }
            fprintf(f, "\n");
        }
        fclose(f);
        copystring(loaded_map, mapname, sizeof(loaded_map));
        from_file = true;
        conoutf("rpg: npcs: saved %d NPCs to %s", nnpcs, path);
        return true;
    }

    int npc_add(const char *id, const char *name, const char *model, float x, float y, float z, float yaw, const char *dialogue, const char *type)
    {
        if(!id || !id[0]) return -1;
        if(npcindexbyid(id) >= 0) return -1; // duplicate id
        if(nnpcs >= MAXNPCS) return -1;
        npcdef &nd = npcs[nnpcs];
        memset(&nd, 0, sizeof(nd));
        copystring(nd.id, id, sizeof(nd.id));
        copystring(nd.name, name ? name : id, sizeof(nd.name));
        copystring(nd.model, model && model[0] ? model : "npcs/male_peasant_static", sizeof(nd.model));
        nd.x = x; nd.y = y; nd.z = z; nd.yaw = yaw;
        copystring(nd.dialogue, dialogue ? dialogue : "", sizeof(nd.dialogue));
        copystring(nd.type, type && type[0] ? type : "ambient", sizeof(nd.type));
        return nnpcs++;
    }

    bool npc_move(int idx, float x, float y, float z, float yaw)
    {
        if(idx < 0 || idx >= nnpcs) return false;
        npcs[idx].x = x; npcs[idx].y = y; npcs[idx].z = z; npcs[idx].yaw = yaw;
        return true;
    }

    bool npc_remove(int idx)
    {
        if(idx < 0 || idx >= nnpcs) return false;
        for(int i = idx; i + 1 < nnpcs; i++) npcs[i] = npcs[i+1];
        nnpcs--;
        return true;
    }

    // Editor Phase 2 (Dec 3, 2026): set an NPC's type / dialogue in
    // memory (until savenpcs). Type is one of the three known kinds
    // ("questgiver", "vendor", "ambient"); anything else is rejected so
    // a typo cannot silently store a kind nothing recognises. Dialogue
    // is a dialogue-graph name; an unknown graph only warns (the graph
    // may be added next, or the quests file may load later) but the
    // value is still stored, so the editor never refuses a forward edit.
    bool npc_set_type(int idx, const char *type)
    {
        if(idx < 0 || idx >= nnpcs) return false;
        if(!type || !type[0]) return false;
        if(strcmp(type, "questgiver") && strcmp(type, "vendor") && strcmp(type, "ambient"))
        {
            conoutf("rpg: npcs: unknown type '%s' (questgiver, vendor, ambient)", type);
            return false;
        }
        copystring(npcs[idx].type, type, sizeof(npcs[idx].type));
        return true;
    }

    bool npc_set_dialogue(int idx, const char *dialogue)
    {
        if(idx < 0 || idx >= nnpcs) return false;
        copystring(npcs[idx].dialogue, dialogue ? dialogue : "", sizeof(npcs[idx].dialogue));
        if(dialogue && dialogue[0] && !questgraph(dialogue))
            conoutf("rpg: npcs: warning: dialogue '%s' has no graph loaded - quests for this NPC will fail validation until the graph exists", dialogue);
        return true;
    }
}
