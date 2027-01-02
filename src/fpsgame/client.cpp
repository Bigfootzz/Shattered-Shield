#include "game.h"
#include "diaglog.h"
#include "engine.h"
#ifdef WITH_EFFEKSEER
#include "effekseer_hook.h"
#endif
#include <vector>
#include "rpg/rpg.h"
#include "rpg/abilities.h"
#include "rpg/stats.h"
#include "rpg/items.h"
#include "rpg/crafting.h"
#include "auth.h"
#include "bgmapsync.h" // BG map auto-sync bundle (protocol 289, Dec 29)
// Mining/gathering (Dec 29, protocol 291): node table + loadgather
// from the server lane's gathering.h (data/rpg/gather_<map>.cfg,
// same pattern as loadnpcs). fps.cpp/render.cpp talk to the
// rpg_gather_* helpers in this file instead of including it.
#include "rpg/gathering.h"

// rendergl.cpp ground-truth camera basis (global scope)
extern vec camdir, camright, camup;
extern void inputcommand(char *init, char *action, char *prompt, char *flags); // console.cpp: close the console/chat input
extern int gizmohit;        // engine (world.cpp): gizmo part under the cursor (-1 none, 0 X, 1 Y, 2 Z, 3 yaw ring)
extern int gizmosnapground; // engine VAR (world.cpp): snap gizmo X/Y drags to the floor

namespace game
{
    #include "gamemode/capture.h"
    #include "gamemode/ctf.h"
    #include "gamemode/infection.h"
    #include "gamemode/dmsp.h"
    #include "gamemode/bgpoints.h"

    clientmode *cmode = NULL;
    captureclientmode capturemode;
    // TEST-ONLY (harness): bypass the RPG-map gate for turning/steering tests
    VARP(rpg_testforce, 0, 0, 1);
    // Load-time profiling (Oct 22, fix-list item 1): set to 1 to log
    // millisecond stage timings for the enter-world load path
    // (changemapserv / load_world / rpg::onconnect). Default 0 = silent.
    VARP(rpg_loadprofile, 0, 0, 1);
    ctfclientmode ctfmode;
    infectionclientmode infectionmode;
    dmspclientmode dmspmode;
    bgpointclientmode bgpointmode;

    void setclientmode()
    {
        if(m_capture) cmode = &capturemode;
        else if(m_ctf) cmode = &ctfmode;
        else if(m_infection) cmode = &infectionmode;
        else if(m_dmsp) cmode = &dmspmode;
        else if(m_koth || m_tff) cmode = &bgpointmode;
        else cmode = NULL;
    }

    struct ServerCommand
    {
        int req;
        const char *callback;
    };
    vector<ServerCommand> commands;
    static int reqid = 0;

    bool senditemstoserver = false, sendcrc = false; // after a map change, since server doesn't have map data
    // BG map auto-sync (protocol 289, Dec 29): after loading a
    // battleground map, report the local map bundle hash next to
    // N_MAPCRC; the server pushes the correct bundle on mismatch.
    bool sendbgsync = false;
    string bgsyncmap = "";
    // Last bundle applied this session: a duplicate push of the same
    // hash for the same map is ignored (no reload loop).
    string bgsync_appliedmap = "";
    uint bgsync_appliedhash = 0;
    // Set right before the post-sync changemapserv() so its same-map
    // restart shortcut does not skip reloading the corrected files.
    bool bgsync_forcereload = false;
    int lastping = 0;

    bool remote = false, demoplayback = false, gamepaused = false;
    int sessionid = 0, mastermode = MM_OPEN, connectionState = CONNECTION_STATE_NONE, gamespeed = 100;
    string servinfo = "", connectpass = ""; ustring randomData = "";

    VARP(deadpush, 1, 2, 20);

    int otherclients(bool ai = false, bool nospec = true)
    {
        int n = 0; // ai don't count
        loopv(players) if(players[i] && (ai || players[i]->ai.type == ai::AI_TYPE_NONE) && (!nospec || players[i]->state != CS_SPECTATOR)) n++;
        return n;
    }
    ICOMMAND(otherclients, "", (), otherclients());

    // --- RPG: Shattered Shield ability layer (milestone step 3, additive) ---
    // The client only ASKS to cast: the server validates cooldown, mana and
    // target and applies damage. Yaw is client-advisory, used by the server
    // for the melee front-cone check only. Bindable, e.g. bind Q ability1.
    // Targeting v1: casts carry the client-selected target as ADVISORY data.
    // The server validates it (monster, alive, in range) and falls back to the
    // old nearest-target behavior when no selection is set (-1).
    static void rpg_facetarget(int ability); // defined with the targeting helpers below
    static bool rpg_aoeplace(int ability); // Magi AoE (Nov 29): ground placing / target shortcut; defined with the AoE helpers below
    static void rpg_castability(int ability)
    {
        if(!player1) return;
        if(rpg_aoeplace(ability)) return; // ground AoE: placing mode or target shortcut
        rpg_facetarget(ability); // face the selected target; yaw is client-advisory
        addmsg(N_RPG_CAST, "ri3", ability, int(player1->yaw), rpg::selectedtarget());
    }
    // v0.1.8: hotbar slots 1-5 cast the nth ability in the character's class
    // list (rpg::classabilities), so each class sees and casts its own kit.
    // Slot with no ability for the class does nothing.
    // Nov 27 (assign-to-bar): the slot resolves through
    // rpg::hotbarability, so an assigned ability takes its chosen slot and
    // unassigned slots keep the class auto-fill; nothing assigned = the old
    // fixed order exactly, so keys 1-5 behave as before.
    static void rpg_castslot(int slot)
    {
        if(!player1 || slot < 1) return;
        int aid = rpg::hotbarability(player1->name, slot);
        if(aid >= 0) rpg_castability(aid);
    }
    ICOMMAND(ability1, "", (), { if(!require_hardware_event("ability1")) return; rpg_castslot(1); });
    ICOMMAND(ability2, "", (), { if(!require_hardware_event("ability2")) return; rpg_castslot(2); });
    // Projectile spells (Oct 21): wizard/sorceress-only, server-gated.
    ICOMMAND(ability3, "", (), { if(!require_hardware_event("ability3")) return; rpg_castslot(3); });
    ICOMMAND(ability4, "", (), { if(!require_hardware_event("ability4")) return; rpg_castslot(4); });
    // Arrow Shot (v0.1.8): ranger's ranged attack, ability index 5.
    ICOMMAND(ability5, "", (), { if(!require_hardware_event("ability5")) return; rpg_castslot(5); });
    // Slots 6-10 (Nov 27, assign-to-bar): no class ability auto-fills
    // here today, but an assigned ability needs a key/click path, so the
    // commands exist and keys 6-0 bind to them on RPG maps. An empty slot
    // does nothing, same as an empty slot 1-5.
    ICOMMAND(ability6, "", (), { if(!require_hardware_event("ability6")) return; rpg_castslot(6); });
    ICOMMAND(ability7, "", (), { if(!require_hardware_event("ability7")) return; rpg_castslot(7); });
    ICOMMAND(ability8, "", (), { if(!require_hardware_event("ability8")) return; rpg_castslot(8); });
    ICOMMAND(ability9, "", (), { if(!require_hardware_event("ability9")) return; rpg_castslot(9); });
    ICOMMAND(ability10, "", (), { if(!require_hardware_event("ability10")) return; rpg_castslot(10); });
    // TEST-ONLY (harness): cast an ability through the same path as
    // ability1 (rpg_castslot -> rpg_castability -> N_RPG_CAST; the server
    // still validates cooldown, mana, target, range and class), without
    // the hardware-event gate (Nov 14 sandbox blocks ability1 from -x
    // scripts, so headless checks cannot cast otherwise). Takes an
    // ability id, not a hotbar slot: fresh harness characters have no
    // class list, so slot resolution is a no-op for them, while an
    // explicit id tests the cast path directly. No arg defaults to 0
    // (Power Strike). Console-only, like the rest of the rpgtest* family.
    void rpgtestcast_cmd(tagval *args, int numargs)
    {
        int id = numargs >= 1 ? args[0].getint() : 0;
        if(!rpg::validability(id)) { conoutf("rpgtestcast: bad ability id %d", id); return; }
        rpg_castability(id);
        conoutf("rpgtestcast: %s (id %d)", rpg::ability(id).name, id);
    }
    COMMANDN(rpgtestcast, rpgtestcast_cmd, "iV");

    // Filler auto-attack (v0.1.146): the class's slot-1 ability from
    // rpg::classabilities IS the auto-attack (Quick Shot for Ranger at
    // range 120, Quick Slash for Warrior at 15). Falls back to Basic
    // Attack (2) when the character has no class list (e.g. no archetype
    // row yet) so right-click still does something.
    static int rpg_autoattackability()
    {
        if(!player1) return 2;
        char arch[32]; arch[0] = '\0';
        rpg::chararchetype(player1->name, arch, sizeof(arch));
        int ids[6]; int n = rpg::classabilities(arch, ids, 6);
        return n > 0 ? ids[0] : 2;
    }

    // --- RPG: Shattered Shield inventory (milestone step 4, additive) ---
    // The client only ASKS (item id / slot); the server validates and pushes
    // fresh state (N_RPG_INV) after every mutation. The GUIs in
    // data/menus/rpg.cfg read the client cache live (re-executed every frame).
    ICOMMAND(isrpgmap, "", (), intret(rpg::mapactive(getclientmap()) ? 1 : 0));

    // --- RPG: Shattered Shield mouse & targeting v1 (additive) ---
    // Free cursor + click intent on RPG maps. Picking is a real raycast: the
    // cursor pixel is unprojected through the inverse MVP matrix into a world
    // ray from the camera, tested against monster bounding cylinders (the same
    // intersect() the weapon code uses), loot-drop interaction cylinders, and
    // the world itself (raycubepos) for occlusion. NPCs have no system yet:
    // the monster loop is the single place an NPC entity check slots in later.
    // Pick volume matches the RENDERED model, not the physics body. The engine's
    // intersect() cylinder (eyeheight/aboveeye, ~18 tall) is the FPS shooting
    // volume; the zombie models render ~65 tall, so a click on the visible body
    // must test a visual-size cylinder or real clicks miss (proven in testing).
    // Height comes from the model's own bounding box - the same data the
    // renderer culls with - with a humanoid fallback if the box is degenerate.
    static float rpg_visualheight(fpsent *d)
    {
        const playermodelinfo &mdl = getplayermodelinfo(d);
        if(mdl.ffa && mdl.ffa[0])
        {
            model *m = loadmodel(mdl.ffa);
            if(m)
            {
                vec center, br;
                m->boundbox(center, br);
                float h = (center.z + br.z) - (center.z - br.z);
                if(h > 8.0f) return h + 4.0f; // small margin
            }
        }
        return 70.0f; // fallback: humanoid zombie visual
    }
    static bool rpg_pickintersect(fpsent *d, const vec &from, const vec &to, float &dist)
    {
        vec feet = d->feetpos();
        vec bottom(feet.x, feet.y, feet.z), top(feet.x, feet.y, feet.z + rpg_visualheight(d));
        if(!linecylinderintersect(from, to, bottom, top, max(d->radius, 7.0f), dist)) return false;
        dist *= from.dist(to); // linecylinderintersect returns a fraction; we need world units // linecylinderintersect returns a fraction; we need world units
        return true;
    }
    struct rpgpickresult { int kind; fpsent *mon; int lootidx; int npci; }; // kind: 0 none, 1 loot, 2 monster, 3 npc
    static rpgpickresult rpg_pick(float cx, float cy, int w, int h)
    {
        rpgpickresult r; r.kind = 0; r.mon = NULL; r.lootidx = -1; r.npci = -1;
        if(!camera1 || !player1 || w <= 0 || h <= 0) return r;
        vec4 scr;
        scr.x = 2.0f*cx/w - 1.0f;
        scr.y = 1.0f - 2.0f*cy/h;
        scr.z = 0.0f; scr.w = 1.0f;
        vec wp = invmvpmatrix.perspectivetransform(scr);
        vec dir = vec(wp).sub(camera1->o);
        if(dir.magnitude() < 1e-6f) return r;
        dir.normalize();
        vec from = camera1->o;
        vec to = vec(dir).mul(1024.0f).add(from);
        vec hitpos;
        float worldd = raycubepos(from, dir, hitpos, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
        if(worldd < 0) worldd = 1e16f;
        fpsent *best = NULL; float bestd = 1e16f;
        // Battlegrounds (v0.1.47 notes fix 5): enemy players/bots are
        // clickable targets too (same cylinder test as monsters). The
        // RPG world stays monsters-only: players/bots can never be
        // attacked there (Ed's ruling).
        bool bgpick = rpg::mapactive(getclientmap()) && (m_ctf || m_koth || m_tff);
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(!d || d == player1) continue;
            if(d->ai.type == ai::AI_TYPE_MONSTER) { /* candidate */ }
            else if(!(bgpick && !isteam(d->team, player1->team))) continue;
            if(d->state != CS_ALIVE) continue;
            float dist;
            if(!rpg_pickintersect(d, from, to, dist)) continue;
            if(dist < bestd) { best = d; bestd = dist; }
        }
        // NPC quest givers (quest chain v1): static cylinders from the shared
        // NPC table; nearest pick wins against monsters/loot below.
        int bestnpc = -1;
        for(int ni = 0; ni < rpg::npccount(); ni++)
        {
            const rpg::npcdef *nd = rpg::npcat(ni);
            if(!nd) continue;
            float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
            rpg::npcpos(ni, nx, ny, nz, nyaw, nmoving); // patrol live pos (Dec 16)
            vec bottom(nx, ny, nz), top(nx, ny, nz + 70.0f);
            float dist;
            if(!linecylinderintersect(from, to, bottom, top, 7.0f, dist)) continue;
            dist *= from.dist(to);
            if(dist < bestd) { best = NULL; bestnpc = ni; bestd = dist; }
        }
        rpg::lootdrop drops[64]; int nd = 0;
        int bestloot = -1; float bestld = 1e16f;
        if(rpg::getclientloot(drops, 64, nd)) loopi(nd)
        {
            vec bottom(drops[i].x, drops[i].y, drops[i].z), top(drops[i].x, drops[i].y, drops[i].z + 4.0f);
            float dist;
            if(!linecylinderintersect(from, to, bottom, top, 2.5f, dist)) continue;
            if(dist < bestld) { bestld = dist; bestloot = drops[i].idx; }
        }
        // nearest of monster/npc/loot wins; the world occludes everything behind it
        if(bestnpc >= 0 && bestd < worldd && bestd <= bestld) { r.kind = 3; r.npci = bestnpc; }
        else if(best && bestd < worldd && bestd <= bestld) { r.kind = 2; r.mon = best; }
        else if(bestloot >= 0 && bestld < worldd) { r.kind = 1; r.lootidx = bestloot; }
        return r;
    }

    // Resolve the selected clientnum to a live target, NULL when gone/dead.
    // Monsters everywhere; in battleground modes (v0.1.47 notes fix 5)
    // enemy players/bots too. The RPG world can never select a player
    // (pick/tabcycle only produce monsters there), and the BG branch
    // requires an enemy team, so the world stays non-hostile toward
    // players and bots (Ed's ruling).
    static fpsent *rpg_selmon()
    {
        int cn = rpg::selectedtarget();
        if(cn < 0) return NULL;
        bool bg = rpg::mapactive(getclientmap()) && (m_ctf || m_koth || m_tff);
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(!d || d->clientnum != cn || d->state != CS_ALIVE) continue;
            if(d->ai.type == ai::AI_TYPE_MONSTER) return d;
            if(bg && d != player1 && !isteam(d->team, player1->team)) return d;
        }
        return NULL;
    }

    // --- RPG: projectile spell visuals (Oct 21, additive) ---
    // The server is authoritative for movement + hit (N_RPG_PROJ / HIT /
    // FIZZLE); the client renders a tracking bolt with a particle trail and
    // a dynamic light riding it. The visual tracks the target's live
    // position like the server does; the hit/fizzle message ends it.
    // Purely cosmetic: nothing here affects damage, cooldowns or targeting.
    struct rpg_projfx
    {
        int id;
        int targetcn;
        int ability; // 3 = arcane (violet), 4 = ice (pale blue), 5 = arrow (model)
        vec pos;
        vec prev;    // last-frame pos, for the trail segment
    };
    static vector<rpg_projfx> rpg_projfxs;
    // .232: arrows queue here at update time; the deferred FX stage
    // submits them (rendermodel at update time drew outside any batch
    // into a stale FBO -- invisible in .231).
    struct rpg_arrowfx { vec pos; float yaw, pitch; };
    static vector<rpg_arrowfx> rpg_arrowqueue;
    void rpg_drawprojectilearrows()
    {
        loopv(rpg_arrowqueue)
            rendermodel(NULL, "playermodels/projectiles", ANIM_IDLE, rpg_arrowqueue[i].pos,
                        rpg_arrowqueue[i].yaw, rpg_arrowqueue[i].pitch, 0, NULL, NULL, 0, 0, 1.0f);
        rpg_arrowqueue.setsize(0);
    }
    static const float RPG_PROJFX_SPEED = 130.0f; // matches the server

    static fpsent *rpg_projmon(int cn)
    {
        if(cn < 0) return NULL;
        // v0.1.47 notes fix 5: projectile visuals track BG enemy players
        // too (same gate as rpg_selmon above); monsters-only elsewhere.
        bool bg = rpg::mapactive(getclientmap()) && (m_ctf || m_koth || m_tff);
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(!d || d->clientnum != cn || d->state != CS_ALIVE) continue;
            if(d->ai.type == ai::AI_TYPE_MONSTER) return d;
            if(bg && d != player1 && !isteam(d->team, player1->team)) return d;
        }
        return NULL;
    }

    // Spell visual style: violet for arcane, pale blue/white for ice.
    static void rpg_projfxstyle(int ability, vec &col, int &part)
    {
        if(ability == 4) { col = vec(0.62f, 0.85f, 1.0f); part = 0xBFE8FF; }
        else { col = vec(0.62f, 0.30f, 1.0f); part = 0x9D4DFF; }
    }

    static void updateprojectilefx()
    {
        rpg_arrowqueue.setsize(0);
        if(rpg_projfxs.empty()) return;
        float dt = curtime/1000.0f;
        if(dt <= 0) return;
        loopvrev(rpg_projfxs)
        {
            rpg_projfx &fx = rpg_projfxs[i];
            fpsent *t = rpg_projmon(fx.targetcn);
            if(!t) { rpg_projfxs.remove(i); continue; } // server fizzles; drop silently
            vec top(t->o); top.z += 4; // torso height, matches the server
            vec d(top); d.sub(fx.pos);
            float dist = d.magnitude();
            if(dist > 0.5f)
            {
                d.normalize();
                d.mul(min(dist, RPG_PROJFX_SPEED*dt));
                fx.prev = fx.pos;
                fx.pos.add(d);
            }
            // Arrow Shot (ability 5) / Venom Shot (ability 6) / Quick Shot
            // (ability 8, v0.1.146) / Heartseeker (ability 15, Ranger trio,
            // Nov 29): render the physical arrow model, oriented along
            // travel direction. No trail/light (plain arrow).
            if(fx.ability == 5 || fx.ability == 6 || fx.ability == 8 || fx.ability == 15)
            {
                vec dir(fx.pos); dir.sub(fx.prev);
                float yaw = 0, pitch = 0;
                if(dir.magnitude() > 0.01f)
                {
                    yaw = atan2f(-dir.x, dir.y)*180/PI;
                    pitch = asinf(dir.z/dir.magnitude())*180/PI;
                }
                rpg_arrowfx &aq = rpg_arrowqueue.add(); aq.pos = fx.pos; aq.yaw = yaw; aq.pitch = pitch; // .232 queue for FX stage
            }
            else
            {
                vec col; int part;
                rpg_projfxstyle(fx.ability, col, part);
                particle_trail(PART_STREAK, 120, fx.prev, fx.pos, part, 1.2f, 0);
                particle_splash(PART_GLOW, 2, 80, fx.pos, part, 2.0f, 30, 0);
                adddynlight(fx.pos, 90, col);
            }
        }
    }

    static int rpg_facetill = 0; // face the target until this time (manual casts)
    // RPG follow camera (user design, Oct 19): when casting at a selected
    // target, the character faces the target so the strike visibly plays out
    // toward the mob on screen. Sets a 1s face window; the per-frame update
    // below keeps facing the target while auto-attacking. Bow shots get the
    // hold extended to 2000ms in the N_RPG_CD handler (Note 264).
    // Face-hold length for a cast (Dec 11, .177 playtest): manual casts
    // hold 1s (bow shots extended to 2s by the N_RPG_CD handler). An
    // auto-attack swing holds through its swing interval (cooldown + a
    // beat, capped) so the character does not flip back to camera-facing
    // between swings and snap again on the next one. Selection alone
    // never sets this; only an actual cast does.
    static int rpg_faceholdms(int ability)
    {
        if(!rpg::autoattacking() || !rpg::validability(ability)) return 1000;
        int hold = rpg::ability(ability).cooldownms + 250;
        return hold < 1000 ? 1000 : (hold > 2250 ? 2250 : hold);
    }
    static void rpg_facetarget(int ability)
    {
        if(!player1 || !rpg::mapactive(getclientmap())) return;
        fpsent *sel = rpg_selmon();
        if(!sel)
        {
            // Nov 18 (.142, Note 238): no target selected. The old code
            // snapped the character to the camera yaw, but the server hits
            // the NEAREST mob when the advisory target is -1, so the
            // character faced the camera direction while the arrow went to
            // a mob off to the side ('not facing who he is attacking').
            // Face the nearest live monster within the CAST ability's range,
            // matching what the server will hit; fall back to the camera yaw
            // only when no mob is near.
            // Nov 18 (.143, Note 264): was a fixed 60u, but Arrow Shot /
            // Venom Shot reach 120u (abilities.cpp) and the server picks its
            // target within ab.range — so at 60-120u the client faced the
            // camera while the arrow went to a mob. Falls back to 60u for an
            // invalid ability id.
            float searchrange = rpg::validability(ability) ? rpg::ability(ability).range : 60.0f;
            fpsent *nearmob = NULL;
            float best = searchrange;
            // Battlegrounds (Dec 27): the no-selection face pick must
            // include enemy players/bots, not monsters only. Without
            // it a Warrior casting melee with no selection kept the
            // camera yaw and the server front-cone check missed
            // enemies standing beside him.
            bool bgface = (m_ctf || m_koth || m_tff);
            loopv(clients)
            {
                fpsent *d = clients[i];
                if(!d || d == player1 || d->state != CS_ALIVE) continue;
                if(d->ai.type != ai::AI_TYPE_MONSTER && !(bgface && !isteam(d->team, player1->team))) continue;
                float dist = d->o.dist(player1->o);
                if(dist < best) { best = dist; nearmob = d; }
            }
            if(nearmob)
            {
                vec delta(nearmob->o); delta.sub(player1->o); delta.z = 0;
                if(delta.magnitude() >= 0.01f)
                {
                    float yaw, pitch;
                    vectoyawpitch(delta, yaw, pitch);
                    player1->yaw = yaw;
                }
            }
            else player1->yaw = camera1->yaw;
            rpg_facetill = totalmillis + rpg_faceholdms(ability);
            return;
        }
        vec delta(sel->o); delta.sub(player1->o); delta.z = 0;
        if(delta.magnitude() < 0.01f) return;
        float yaw, pitch;
        vectoyawpitch(delta, yaw, pitch);
        player1->yaw = yaw;
        rpg_facetill = totalmillis + rpg_faceholdms(ability);
    }

    // --- RPG: Magi AoE (Nov 29, additive) ---
    // Ground targeting + AoE visuals. The server is authoritative for
    // damage; the client only places the point (ground AoE) and renders
    // visuals from N_RPG_AOE / AOELAND / AOEEND. Purely cosmetic except
    // the placing state machine (which point the client sends).
    static void rpg_screenwh(int &w, int &h); // defined below; the AoE cursor ray needs it before its definition

    // Placing state: -1 = not placing; else the ability id being placed.
    static int rpg_placing = -1;
    static vec rpg_placepos;
    static bool rpg_placevalid = false;

    // Ground point under the cursor (Nov 29, Magi AoE placing): unproject
    // the cursor pixel through the inverse MVP matrix into a world ray,
    // then raycubepos for the first world hit. Returns false when the ray
    // misses the world (sky). Mirrors rpg_pick's ray computation.
    static bool rpg_groundpoint(vec &out)
    {
        int w = 0, h = 0; rpg_screenwh(w, h);
        if(!camera1 || !player1 || w <= 0 || h <= 0) return false;
        float cx = 0, cy = 0;
        rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
        vec4 scr;
        scr.x = 2.0f*cx/w - 1.0f;
        scr.y = 1.0f - 2.0f*cy/h;
        scr.z = 0.0f; scr.w = 1.0f;
        vec wp = invmvpmatrix.perspectivetransform(scr);
        vec dir = vec(wp).sub(camera1->o);
        if(dir.magnitude() < 1e-6f) return false;
        dir.normalize();
        vec hitpos;
        float d = raycubepos(camera1->o, dir, hitpos, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
        if(d < 0) return false;
        out = hitpos;
        return true;
    }

    // Face a ground point (Nov 29, Magi AoE): mirrors rpg_facetarget but
    // turns toward a point instead of the selected target. Used when a
    // ground AoE is placed so the cast visibly plays toward the ring.
    static void rpg_facepoint(const vec &pos)
    {
        if(!player1 || !rpg::mapactive(getclientmap())) return;
        vec delta(pos); delta.sub(player1->o); delta.z = 0;
        if(delta.magnitude() < 0.01f) return;
        float yaw, pitch;
        vectoyawpitch(delta, yaw, pitch);
        player1->yaw = yaw;
        rpg_facetill = totalmillis + 1000;
    }

    // --- RPG: mining/gathering client state (Dec 29, protocol 291) ---
    // Node table, active/charges cache and skill cache live in
    // src/rpg/gathering.h (loadgather / gathersetnode / gatherstate /
    // gathersetskill); this block is the client presentation glue the
    // header does not cover: who is swinging (N_RPG_GATHERACT), the
    // F-key nearest decision, node collision, and name/model lookup
    // for render.cpp + fps.cpp, which never include gathering.h
    // themselves. Display only: the server validates range, pickaxe,
    // skill and charges on every N_RPG_GATHER and answers refusals
    // with an N_RPG_NOTICE toast.
    struct rpg_gatherminer { int cn; int nodeid; int nodeidx; int start; int duration; };
    static vector<rpg_gatherminer> rpg_gatherminers;

    void rpg_gather_reset() // map change: swings are per-map (loadgather clears node/skill caches itself)
    {
        rpg_gatherminers.shrink(0);
    }
    void rpg_gather_nodesync(int id, int active, int charges) { rpg::gathersetnode(id, active, charges); }
    int rpg_gather_nodecount() { return rpg::gathernodecount(); }
    bool rpg_gather_nodeinfo(int idx, int &id, float &x, float &y, float &z, float &yaw)
    {
        const rpg::gathernode *nd = rpg::gathernodeat(idx);
        if(!nd) return false;
        id = nd->id; x = nd->x; y = nd->y; z = nd->z; yaw = nd->yaw;
        return true;
    }
    // Unsynced = inactive (gathering.h): the full sync on world entry
    // includes inactive nodes, so nothing renders/prompts/blocks
    // until the server has spoken for it.
    bool rpg_gather_nodeactive(int idx)
    {
        int active, charges;
        return rpg::gatherstate(idx, active, charges) && active != 0;
    }
    int rpg_gather_nodecharges(int idx) // -1 = not synced yet
    {
        int active, charges;
        return rpg::gatherstate(idx, active, charges) ? charges : -1;
    }
    const char *rpg_gather_nodename(int idx)
    {
        // Kind id capitalised + " Vein" ("copper" -> "Copper Vein").
        // Static buffer: callers use it immediately (prompt/label/log).
        static string name;
        const rpg::gathernode *nd = rpg::gathernodeat(idx);
        const rpg::gatherkind *kd = nd ? rpg::gatherkindof(nd) : NULL;
        if(!kd || !kd->kind[0]) return "Vein";
        formatstring(name)("%s Vein", kd->kind);
        if(name[0] >= 'a' && name[0] <= 'z') name[0] -= 'a' - 'A';
        return name;
    }
    const char *rpg_gather_nodemodel(int idx) // content model path, e.g. "mining/node_copper"
    {
        const rpg::gathernode *nd = rpg::gathernodeat(idx);
        const rpg::gatherkind *kd = nd ? rpg::gatherkindof(nd) : NULL;
        return kd && kd->model[0] ? kd->model : "mining/node_copper";
    }
    // Nearest talkable NPC (36u, the rpg_dtalk range) and nearest
    // active node (rpg::GATHER_RANGE, the shared client/server
    // tuning) from the local player, horizontal distance. One source
    // of truth for the F key (rpg_dtalk) and the prompt (fps.cpp
    // drawrpgtarget) so the prompt never promises the other action.
    // Node wins only when strictly nearer than the NPC.
    void rpg_gather_nearestboth(int &npcidx, float &npcdist, int &nodeidx, float &nodedist)
    {
        npcidx = -1; npcdist = 36.0f;
        nodeidx = -1; nodedist = rpg::GATHER_RANGE;
        if(!player1 || player1->state != CS_ALIVE || !rpg::mapactive(getclientmap())) return;
        loopi(rpg::npccount())
        {
            float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
            rpg::npcpos(i, nx, ny, nz, nyaw, nmoving);
            float d = vec(nx - player1->o.x, ny - player1->o.y, 0).magnitude();
            if(d <= npcdist) { npcdist = d; npcidx = i; }
        }
        loopi(rpg_gather_nodecount())
        {
            if(!rpg_gather_nodeactive(i) || rpg_gather_nodecharges(i) <= 0) continue; // same eligibility as radar markers
            int id; float x, y, z, yaw;
            if(!rpg_gather_nodeinfo(i, id, x, y, z, yaw)) continue;
            if(fabsf(player1->o.z - z) > rpg::GATHER_RANGE_Z) continue; // shared eye-z allowance
            float d = vec(x - player1->o.x, y - player1->o.y, 0).magnitude();
            if(d <= nodedist) { nodedist = d; nodeidx = i; }
        }
    }
    // Solid veins, NPC-body style (rpg::npccollidepush): push the
    // player circle out of every ACTIVE node cylinder. Inactive
    // (rotated-out/depleted) nodes are hidden, so they must not
    // block invisibly. Radius/height are first-pass against the
    // node models; Scout grip/feel proof tunes them. Client-side
    // only, same as NPC bodies.
    bool rpg_gather_collidepush(float px, float py, float pfeet, float phead, float pradius, float &outx, float &outy)
    {
        static const float NODE_RADIUS = 9.0f; // node model ~25u visible above ground (iqm.cfg)
        static const float NODE_HEIGHT = 26.0f;
        outx = px; outy = py;
        bool pushed = false;
        loopk(2) loopi(rpg_gather_nodecount())
        {
            if(!rpg_gather_nodeactive(i)) continue;
            int id; float x, y, z, yaw;
            if(!rpg_gather_nodeinfo(i, id, x, y, z, yaw)) continue;
            if(phead <= z || pfeet >= z + NODE_HEIGHT) continue;
            float dx = outx - x, dy = outy - y;
            float mind = pradius + NODE_RADIUS;
            float d2 = dx*dx + dy*dy;
            if(d2 >= mind*mind) continue;
            float d = sqrtf(d2);
            if(d < 0.001f) { dx = 1.0f; dy = 0.0f; d = 1.0f; }
            outx = x + dx/d*mind;
            outy = y + dy/d*mind;
            pushed = true;
        }
        return pushed;
    }
    bool rpg_gather_mining(int cn, int &startms, int &durationms, int &nodeidx)
    {
        loopvrev(rpg_gatherminers)
        {
            rpg_gatherminer &m = rpg_gatherminers[i];
            // +750ms grace past the swing: the yield act carrying the
            // next swing lands on the server's clock, and expiring on
            // the exact ms would flicker swing/pickaxe between swings.
            // Real channel ends arrive as explicit acts and clear at once.
            if(m.duration > 0 && lastmillis - m.start >= m.duration + 750) { rpg_gatherminers.remove(i); continue; }
            if(m.cn == cn) { startms = m.start; durationms = m.duration; nodeidx = m.nodeidx; return true; }
        }
        return false;
    }
    static void rpg_gather_faceminer(int cn, int nodeidx, int duration)
    {
        int id; float x, y, z, yaw;
        if(nodeidx < 0 || !rpg_gather_nodeinfo(nodeidx, id, x, y, z, yaw)) return;
        fpsent *d = player1 && cn == player1->clientnum ? player1 : getclient(cn);
        if(!d) return;
        vec delta(x - d->o.x, y - d->o.y, 0);
        if(delta.magnitude() >= 0.01f)
        {
            float fyaw, fpitch;
            vectoyawpitch(delta, fyaw, fpitch);
            d->yaw = fyaw;
        }
        if(d == player1 && duration > 0) rpg_facetill = totalmillis + duration;
    }
    // N_RPG_GATHERACT (cn, nodeid, state, durationms, result), exact
    // states from gathering.h: 0 stop/interrupt, 1 swing started,
    // 2 yield (result = item | count<<16; duration = next swing, 0 =
    // channel ended, -1 = bonus, unchanged), 3 swing failed (duration
    // = next swing or 0). The pickaxe itself rides the server's
    // N_RPG_VWEP broadcast; render.cpp also overrides from this state
    // so swing and tool can never disagree, and both restore at
    // channel end. Yield/skill lines arrive as their own syncs, so
    // no duplicate toast here -- console log only.
    void rpg_gather_act(int cn, int nodeid, int state, int duration, int result)
    {
        if(state == 0 || ((state == 2 || state == 3) && duration == 0))
        {
            loopvrev(rpg_gatherminers) if(rpg_gatherminers[i].cn == cn) rpg_gatherminers.remove(i);
            if(state != 0) conoutf("rpg: gather: cn %d node %d channel ended state %d result %d", cn, nodeid, state, result);
            return;
        }
        if(state == 2 && duration < 0) return; // bonus yield: channel state unchanged
        if(duration <= 0) return;
        int nodeidx = nodeid; // node identity is the file-order index (gathering.h)
        bool found = false;
        loopv(rpg_gatherminers) if(rpg_gatherminers[i].cn == cn)
        {
            rpg_gatherminers[i].nodeid = nodeid;
            rpg_gatherminers[i].nodeidx = nodeidx;
            rpg_gatherminers[i].start = lastmillis;
            rpg_gatherminers[i].duration = duration;
            found = true;
            break;
        }
        if(!found)
        {
            rpg_gatherminer m; m.cn = cn; m.nodeid = nodeid; m.nodeidx = nodeidx;
            m.start = lastmillis; m.duration = duration;
            rpg_gatherminers.add(m);
        }
        if(state == 2) conoutf("rpg: gather: cn %d yielded item %d x%d", cn, result & 0xFFFF, int(uint(result) >> 16));
        else if(state == 3) conoutf("rpg: gather: cn %d swing failed (skill gate)", cn);
        rpg_gather_faceminer(cn, nodeidx, duration);
    }
    void rpg_gather_skill(int skill, int xp, int level)
    {
        int oldxp, oldlevel;
        bool known = rpg::gathergetskill(skill, oldxp, oldlevel);
        rpg::gathersetskill(skill, xp, level);
        conoutf("rpg: skill %s level %d xp %d", rpg::skillname(skill), level, xp);
        if(known && level > oldlevel)
        {
            defformatstring(msg)("\f2%s level %d!", rpg::skillname(skill), level);
            rpg_shownotice(msg);
        }
    }
    bool rpg_gather_skillget(int skill, int &xp, int &level) { return rpg::gathergetskill(skill, xp, level); }

    // Enter ground placing for a ground AoE, or drop it on the selected
    // target as a shortcut (Ed, Nov 29). Called from rpg_castability.
    // Returns true when the ability was handled here (placing entered or
    // shortcut sent) so the caller skips the normal N_RPG_CAST path.
    static bool rpg_aoeplace(int ability)
    {
        if(!rpg::validability(ability)) return false;
        const rpg::abilitydef &ab = rpg::ability(ability);
        if(ab.delivery != rpg::DELIVERY_AOE_GROUND) return false;
        fpsent *sel = rpg_selmon();
        if(sel)
        {
            vec pos(sel->feetpos());
            rpg_facepoint(pos);
            addmsg(N_RPG_CASTGROUND, "ri4", ability, int(pos.x*DMF), int(pos.y*DMF), int(pos.z*DMF));
            conoutf("rpg: %s on '%s'", ab.name, sel->name);
            return true;
        }
        rpg_placing = ability;
        rpg_placevalid = false;
        conoutf("rpg: placing %s — left-click to drop, right-click to cancel", ab.name);
        return true;
    }

    // Per-frame placing update (called from updatetargeting next to
    // updateprojectilefx): refresh the clamped ground point under the
    // cursor, and cancel placing on death, map change, a GUI opening
    // (Esc / dialogue / inventory), or the ability going on cooldown.
    static void rpg_updateplacing()
    {
        if(rpg_placing < 0) return;
        if(!player1 || player1->state != CS_ALIVE || !rpg::mapactive(getclientmap()) || g3d_gui2dopen() || rpg::cooldownleft(rpg_placing, totalmillis) > 0)
        {
            // Diagnostic (Nov 29, Magi AoE): placing cancelled by the
            // per-frame gate (death / map change / GUI / cooldown).
            conoutf("rpg: placing cancelled (gate: alive=%d map=%d gui=%d cd=%d)", player1 && player1->state == CS_ALIVE, rpg::mapactive(getclientmap()), g3d_gui2dopen(), rpg::cooldownleft(rpg_placing, totalmillis));
            fflush(stdout);
            rpg_placing = -1;
            rpg_placevalid = false;
            return;
        }
        const rpg::abilitydef &ab = rpg::ability(rpg_placing);
        vec gp;
        if(!rpg_groundpoint(gp))
        {
            // Diagnostic (Nov 29, Magi AoE): the cursor ray missed the
            // world (sky), so there is no ground point to place on.
            if(rpg_placevalid) { conoutf("rpg: placing: ground point lost (ray missed)"); fflush(stdout); }
            rpg_placevalid = false;
            return;
        }
        // Clamp horizontally to the spell's range from the caster (the
        // server clamps again; this keeps the ring honest on screen).
        vec delta(gp); delta.sub(player1->o); delta.z = 0;
        float dist = delta.magnitude();
        if(dist > ab.range && dist > 0.01f)
        {
            delta.mul(ab.range / dist);
            gp.x = player1->o.x + delta.x;
            gp.y = player1->o.y + delta.y;
        }
        rpg_placepos = gp;
        rpg_placevalid = true;
    }

    // Click routing while placing (called from rpg_doclick before the
    // normal pick logic): left-click drops the ring (sends
    // N_RPG_CASTGROUND at the clamped point), right-click cancels.
    // Returns true when the click was consumed by placing.
    static bool rpg_placingclick(int button)
    {
        if(rpg_placing < 0) return false;
        // Diagnostic (Nov 29, Magi AoE): log the click + validity so a
        // headless placing test shows whether the drop was attempted.
        conoutf("rpg: placingclick button=%d valid=%d pos=(%.0f,%.0f,%.0f)", button, rpg_placevalid, rpg_placepos.x, rpg_placepos.y, rpg_placepos.z);
        fflush(stdout);
        if(button == 0)
        {
            if(rpg_placevalid)
            {
                rpg_facepoint(rpg_placepos);
                addmsg(N_RPG_CASTGROUND, "ri4", rpg_placing, int(rpg_placepos.x*DMF), int(rpg_placepos.y*DMF), int(rpg_placepos.z*DMF));
                conoutf("rpg: %s placed", rpg::ability(rpg_placing).name);
            }
            rpg_placing = -1;
            rpg_placevalid = false;
            return true;
        }
        if(button == 1)
        {
            rpg_placing = -1;
            rpg_placevalid = false;
            conoutf("rpg: placing cancelled");
            return true;
        }
        return false;
    }

    // Live AoE visuals, one entry per N_RPG_AOE not yet ended. The
    // server broadcasts AOELAND when a delayed burst lands and AOEEND
    // when a burst/zone is done; endat is a fallback so a lost message
    // cannot leave a ring on screen forever.
    struct rpg_aoefx
    {
        int id;
        int castercn;
        int ability;
        vec pos;
        int delayms;
        int created;
        bool landed;
        int landat;
        int endat;
        int nextemit; // next zone particle emission (lastmillis)
        int efkhandle; // Effekseer handle, Flamestrike proof (Dec 8): -1 = none.
                       // Stored as int on purpose so this file never needs an
                       // Effekseer type; see effekseer_play_zup/stop.
    };
    static vector<rpg_aoefx> rpg_aoefxs;

    // Effekseer handles whose AoE entry ended but whose effect must play
    // to its natural end (Flamestrike proof, Dec 8): for a one-shot burst
    // the server sends AOELAND and AOEEND in the same tick, so stopping
    // the handle at AOEEND kills the burst in the instant it spawns
    // (effect frame 72). The handle is parked here with a hard fallback
    // stop time; updateaoefx stops it the moment the manager reports it
    // finished, or at the fallback, whichever comes first. The ground
    // disc / AoE entry is still dropped at AOEEND — only the handle's
    // stop is deferred. Only abilities with an efk path ever have a
    // handle (Flamestrike 11, Arcane Nova 10).
    struct rpg_efkparked { int handle; int stopat; };
    static vector<rpg_efkparked> rpg_efkpending;

    // Effekseer (Flamestrike proof, Dec 8): stop every live effect handle
    // and drop the entries. Called on map change (changemapserv) and on
    // disconnect (gamedisconnect) so a map change cannot leave an effect
    // playing. The manager/renderer stay alive (per-process, not per-map).
    static void rpg_clear_aoefxs()
    {
#ifdef WITH_EFFEKSEER
        loopv(rpg_aoefxs) if(rpg_aoefxs[i].efkhandle >= 0) effekseer_stop(rpg_aoefxs[i].efkhandle);
        // Flamestrike proof (Dec 8): also stop parked handles — a map
        // change mid-burst must not leave fire drawing on the new map.
        loopv(rpg_efkpending) effekseer_stop(rpg_efkpending[i].handle);
        rpg_efkpending.setsize(0);
#endif
        rpg_aoefxs.setsize(0);
    }

    // AoE visual theme per ability (Nov 29): arcane violet, fire orange,
    // ice pale blue. The texture is the circle PNG built for the theme.
    // Ranger trio (Nov 29): rope tan for the Crippling Shot net, gold
    // for the Volley ring.
    static void rpg_aoetheme(int ability, vec &col, int &part, const char *&tex)
    {
        switch(ability)
        {
            case 10: col = vec(0.62f, 0.30f, 1.0f); part = 0x9D4DFF; tex = "packages/models/playermodels/aoe_circles/arcane/circle_arcane.png"; break;
            case 11: col = vec(1.0f, 0.45f, 0.10f); part = 0xFF7A1A; tex = "packages/models/playermodels/aoe_circles/fire/circle_fire.png"; break;
            case 12: col = vec(0.62f, 0.85f, 1.0f); part = 0xBFE8FF; tex = "packages/models/playermodels/aoe_circles/ice/circle_ice.png"; break;
            case 13: col = vec(0.76f, 0.60f, 0.35f); part = 0xC49A58; tex = "packages/models/playermodels/aoe_circles/rope/circle_rope.png"; break;
            case 14: col = vec(1.0f, 0.84f, 0.30f); part = 0xFFD64D; tex = "packages/models/playermodels/aoe_circles/volley/ring_volley.png"; break;
            default: col = vec(1.0f, 1.0f, 1.0f); part = 0xFFFFFF; tex = "packages/models/playermodels/aoe_circles/arcane/circle_arcane.png"; break;
        }
    }

    // Terrain-conforming disc (Nov 29): a radial disc (32 segments x 5
    // rings) whose every vertex is displaced to the ground height at its
    // (x, y) via a downward raycubepos, so the full circle hugs uneven
    // terrain instead of clipping through it like the flat target ring
    // (render.cpp:664, one z). Drawn in three passes (Dec 1, Option 2):
    // a flat translucent fill + a bold rim line loop at exactly radius
    // 1.0, both in the theme colour (normal blending, so the area reads
    // on bright grass), with the additive rune texture on top so the
    // runes still glow. The fill and rim pulse (~2 Hz landed, ~3 Hz
    // placing). Called from render.cpp's RPG block (main pass only).
    struct rpg_aoevert { vec pos; float u, v; uchar r, g, b, a; };
    static float rpg_groundz(float x, float y, float refz)
    {
        // Downward ray for the ground height under (x, y). Start just
        // above the reference ground (refz + 12): high enough for gentle
        // slopes, low enough to stay below a ceiling/roof — a ray from
        // refz + 32 hits the roof indoors and the disc renders at ceiling
        // height (the vertical-beam artifact in the Nov 29 headless shot).
        // Steep ground above refz + 12 falls back to refz (flat).
        vec from(x, y, refz + 12.0f);
        vec hit;
        float d = raycubepos(from, vec(0, 0, -1), hit, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
        return d >= 0 ? hit.z : refz;
    }
    // AoE disc grid: centre + 5 rings x 32 segments. Ring fractions
    // 1/4, 1/2, 3/4, 0.95, 1 — the 0.95 ring subdivides the fill's outer
    // part, and the 1.0 ring is the rim line loop (exactly the effect
    // radius). The rim is a line loop, not a triangle band: the r
    // 0.95-1.0 band never rasterizes (see the rim comment in
    // rpg_drawaodisc).
    static const int RPG_AOE_SEG = 32, RPG_AOE_RINGS = 5;
    static const float RPG_AOE_RINGF[RPG_AOE_RINGS] = { 0.25f, 0.5f, 0.75f, 0.95f, 1.0f };
    static void rpg_aoeemit(rpg_aoevert *verts, int &n, const vec &pos, float u, float v, uchar r, uchar g, uchar b, uchar a)
    {
        verts[n].pos = pos; verts[n].u = u; verts[n].v = v;
        verts[n].r = r; verts[n].g = g; verts[n].b = b; verts[n].a = a;
        n++;
    }
    // Emit the centre fan + bands [bandlo..bandhi] (1-based; band 1 is
    // the centre fan, band RINGS is the outer 0.95-1.0 ring) of the disc
    // grid with one flat colour. Full disc = 1..RPG_AOE_RINGS.
    static void rpg_aoeemitgrid(rpg_aoevert *verts, int &n, vec grid[RPG_AOE_RINGS + 1][RPG_AOE_SEG], float uv[RPG_AOE_RINGS + 1][RPG_AOE_SEG][2], uchar r, uchar g, uchar b, uchar a, int bandlo, int bandhi)
    {
        if(bandlo <= 1 && bandhi >= 1)
        {
            loopj(RPG_AOE_SEG)
            {
                int j2 = (j + 1) % RPG_AOE_SEG;
                rpg_aoeemit(verts, n, grid[0][0], uv[0][0][0], uv[0][0][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[1][j], uv[1][j][0], uv[1][j][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[1][j2], uv[1][j2][0], uv[1][j2][1], r, g, b, a);
            }
        }
        for(int i = 2; i <= bandhi; i++)
        {
            if(i < bandlo) continue;
            loopj(RPG_AOE_SEG)
            {
                int j2 = (j + 1) % RPG_AOE_SEG;
                rpg_aoeemit(verts, n, grid[i - 1][j], uv[i - 1][j][0], uv[i - 1][j][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[i - 1][j2], uv[i - 1][j2][0], uv[i - 1][j2][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[i][j2], uv[i][j2][0], uv[i][j2][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[i - 1][j], uv[i - 1][j][0], uv[i - 1][j][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[i][j2], uv[i][j2][0], uv[i][j2][1], r, g, b, a);
                rpg_aoeemit(verts, n, grid[i][j], uv[i][j][0], uv[i][j][1], r, g, b, a);
            }
        }
    }
    // Pulse factor for the AoE fill/rim (Option 2, Dec 1): sine at hz,
    // swinging 0.70-1.00 so the disc breathes without ever dropping out.
    // Tuned modest on purpose: it must read in a screenshot without
    // annoying over a long fight. Fill alpha ~56-80, rim alpha ~178-255.
    static float rpg_aoepulse(float hz)
    {
        return 0.85f + 0.15f * sinf(lastmillis * hz * 2.0f * PI / 1000.0f);
    }
    static void rpg_drawaodisc(const vec &center, float radius, const vec &col, const char *texname, uchar alpha, float pulsehz, float zheight = 40.0f)
    {
        // .232: radius exact (was 0.8x Dec 11); the ring IS the damage edge
        Texture *tex = textureload(texname, 0, true, false);
        if(!tex) return;
        // Ring grid: centre + 5 rings x 32 segments, each vertex at the
        // ground height under it. Radius fractions 1/4, 1/2, 3/4, 0.95, 1.
        vec grid[RPG_AOE_RINGS + 1][RPG_AOE_SEG];
        float uv[RPG_AOE_RINGS + 1][RPG_AOE_SEG][2];
        grid[0][0] = center; grid[0][0].z = rpg_groundz(center.x, center.y, center.z) + 0.5f;
        uv[0][0][0] = 0.5f; uv[0][0][1] = 0.5f;
        loopi(RPG_AOE_RINGS)
        {
            float f = RPG_AOE_RINGF[i];
            loopj(RPG_AOE_SEG)
            {
                float ang = float(j) / RPG_AOE_SEG * 2.0f * PI;
                float cx = cosf(ang), sy = sinf(ang);
                float x = center.x + radius * f * cx;
                float y = center.y + radius * f * sy;
                grid[i + 1][j] = vec(x, y, rpg_groundz(x, y, center.z) + 0.5f);
                uv[i + 1][j][0] = 0.5f + 0.5f * f * cx;
                uv[i + 1][j][1] = 0.5f + 0.5f * f * sy;
            }
        }
        // Flat theme colour, 0-255 (theme vecs are all in [0,1]).
        uchar cr = (uchar)(col.x * 255.0f);
        uchar cg = (uchar)(col.y * 255.0f);
        uchar cb = (uchar)(col.z * 255.0f);
        float pulse = rpg_aoepulse(pulsehz);
        uchar fillalpha = (uchar)(80.0f * pulse);
        uchar rimalpha = (uchar)(255.0f * pulse);
        // Triangle list: centre fan (32 tris) + 4 quad bands (64 tris each).
        static rpg_aoevert verts[1024];
        int n = 0;
        // Shared state for all three passes: polygon offset + a 0.5 lift
        // so the disc never z-fights the ground, depth write off.
        float oldfogc[4];
        glGetFloatv(GL_FOG_COLOR, oldfogc);
        enablepolygonoffset(GL_POLYGON_OFFSET_FILL);
        glDepthMask(GL_FALSE);
        glEnable(GL_BLEND);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, sizeof(rpg_aoevert), &verts[0].pos);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(rpg_aoevert), &verts[0].r);
        // (a) Flat translucent fill, theme colour, NORMAL blending (it
        // can darken as well as lighten, so it reads on bright grass
        // where the additive rune pass alone is invisible). Fog stays
        // normal here so the fill shades like the ground under it.
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        foggednotextureshader->set();
        n = 0;
        rpg_aoeemitgrid(verts, n, grid, uv, cr, cg, cb, fillalpha, 1, RPG_AOE_RINGS);
        glDrawArrays(GL_TRIANGLES, 0, n);
        // (b) Bold rim at exactly radius 1.0, theme colour, full alpha:
        // the edge the player reads the radius from. Drawn as a thick
        // LINE LOOP on the outer ring (grid[RINGS]) instead of a triangle
        // band: the r 0.95-1.0 band never rasterizes in this engine (its
        // verts are verified correct, the draw executes with no GL error,
        // yet it produces no fragments alone, merged into the fill draw,
        // or with the depth test off — while a line loop and points on the
        // same verts render). The loop pulses with rimalpha.
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glLineWidth(3.0f);
        glColor4ub(cr, cg, cb, rimalpha);
        glBegin(GL_LINE_LOOP);
        loopj(RPG_AOE_SEG) glVertex3f(grid[RPG_AOE_RINGS][j].x, grid[RPG_AOE_RINGS][j].y, grid[RPG_AOE_RINGS][j].z);
        glEnd();
        glLineWidth(1.0f);
        // (c) Additive rune texture on top, unchanged from before: the
        // runes still glow. Fog to black so distance fog cannot wash the
        // glow out (like the decal DF_ADD path).
        static float zerofog[4] = { 0, 0, 0, 1 };
        glFogfv(GL_FOG_COLOR, zerofog);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        foggedshader->set();
        glBindTexture(GL_TEXTURE_2D, tex->id);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, sizeof(rpg_aoevert), &verts[0].pos);
        glTexCoordPointer(2, GL_FLOAT, sizeof(rpg_aoevert), &verts[0].u);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(rpg_aoevert), &verts[0].r);
        n = 0;
        rpg_aoeemitgrid(verts, n, grid, uv, 255, 255, 255, alpha, 1, RPG_AOE_RINGS);
        glDrawArrays(GL_TRIANGLES, 0, n);
        // (d) .232 true 3D volume (Ed spell rule: reads from side camera,
        // fills its ring, stays inside it): cylinder shell at exactly
        // radius + top cap, height = aoedef.zheight, alpha fading with
        // height, fresnel-ish rim brightening (view-angle), animated
        // noise bands rising. Additive, depth-write off (already), no
        // culling so the far shell reads through the near one.
        {
            float height = max(zheight, 4.0f);
            glDisable(GL_CULL_FACE);
            foggednotextureshader->set();
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            glBegin(GL_QUADS);
            loopj(RPG_AOE_SEG)
            {
                int j2 = (j + 1) % RPG_AOE_SEG;
                const vec &b1 = grid[RPG_AOE_RINGS][j];
                const vec &b2 = grid[RPG_AOE_RINGS][j2];
                float ang = float(j) / RPG_AOE_SEG * 2.0f * PI;
                vec out(cosf(ang), sinf(ang), 0);
                vec tocam(camera1->o); tocam.sub(b1); tocam.z = 0;
                float fres = tocam.magnitude() > 0.01f ? 1.0f - fabsf(out.dot(vec(tocam).normalize())) : 0.5f;
                float noise = 0.75f + 0.25f * sinf(ang * 6.0f - lastmillis * 0.004f);
                uchar a0 = (uchar)(90.0f * pulse * noise * (0.35f + 0.65f * fres));
                uchar a1 = 0; // fade to nothing at zheight
                glColor4ub(cr, cg, cb, a0); glVertex3f(b1.x, b1.y, b1.z);
                glColor4ub(cr, cg, cb, a0); glVertex3f(b2.x, b2.y, b2.z);
                glColor4ub(cr, cg, cb, a1); glVertex3f(b2.x, b2.y, b2.z + height);
                glColor4ub(cr, cg, cb, a1); glVertex3f(b1.x, b1.y, b1.z + height);
            }
            glEnd();
            // Top cap at zheight, very faint, same radius.
            glBegin(GL_TRIANGLE_FAN);
            glColor4ub(cr, cg, cb, (uchar)(26.0f * pulse));
            glVertex3f(grid[0][0].x, grid[0][0].y, grid[0][0].z + height);
            loopj(RPG_AOE_SEG + 1)
            {
                const vec &b = grid[RPG_AOE_RINGS][j % RPG_AOE_SEG];
                glVertex3f(b.x, b.y, b.z + height);
            }
            glEnd();
            glEnable(GL_CULL_FACE);
        }
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        disablepolygonoffset(GL_POLYGON_OFFSET_FILL);
        glFogfv(GL_FOG_COLOR, oldfogc);
    }

    // Volley falling arrows (Ranger trio, Nov 29): 10 arrows rain into
    // the ring over the 1s telegraph, then stick until the fx ends.
    // Landing points are deterministic from (fx id, arrow index) so
    // every client renders the same rain without extra network traffic.
    // Each arrow staggers ~90ms after the last, falls 70 units in 350ms
    // (pointing down), then sticks at ground height. Called from
    // rpg_drawaoe for Volley fx entries only.
    static unsigned rpg_volleyhash(int id, int i)
    {
        unsigned h = (unsigned)(id * 2654435761u) ^ (unsigned)(i * 40503u) ^ 0x9E3779B9u;
        h ^= h >> 13; h *= 0x5BD1E995u; h ^= h >> 15;
        return h;
    }
    static void rpg_drawvolleyarrows(const rpg_aoefx &fx)
    {
        const rpg::aoedef *ae = rpg::abilityaoe(fx.ability);
        if(!ae) return;
        static const int NARROWS = 10;
        static const int STAGGERMS = 90;
        static const int FALLMS = 350;
        static const float DROPHEIGHT = 70.0f;
        loopi(NARROWS)
        {
            int start = fx.created + i * STAGGERMS;
            if(lastmillis < start) continue; // not falling yet
            unsigned h = rpg_volleyhash(fx.id, i);
            float ang = float(h % 360) * PI / 180.0f;
            float frac = 0.15f + 0.8f * float((h >> 9) % 100) / 100.0f;
            float x = fx.pos.x + ae->radius * frac * cosf(ang);
            float y = fx.pos.y + ae->radius * frac * sinf(ang);
            float gz = rpg_groundz(x, y, fx.pos.z) + 0.5f;
            float t = min(1.0f, float(lastmillis - start) / float(FALLMS));
            float z = gz + DROPHEIGHT * (1.0f - t);
            // Straight down (pitch -90); yaw spins the fletching so the
            // arrows do not all face the same way.
            float yaw = float(h % 360);
            rendermodel(NULL, "playermodels/projectiles", ANIM_IDLE, vec(x, y, z), yaw, -90.0f, 0, NULL, NULL, 0, 0, 1.0f);
        }
    }

    // Draw every live AoE disc + the placing ring. Non-static: render.cpp
    // calls it from the RPG block (main pass only). The placing ring is
    // near-opaque (220, pulsing ~3 Hz) so the telegraph reads almost as
    // clearly as a landed disc; a delayed telegraph is dimmer than a
    // live zone. Fill/rim pulse ~2 Hz on landed discs and telegraphs.
    void rpg_drawaoe()
    {
        if(!rpg::mapactive(getclientmap())) return;
        if(rpg_placing >= 0 && rpg_placevalid)
        {
            const rpg::abilitydef &ab = rpg::ability(rpg_placing);
            const rpg::aoedef *ae = rpg::abilityaoe(rpg_placing);
            vec col; int part; const char *tex;
            rpg_aoetheme(rpg_placing, col, part, tex);
            rpg_drawaodisc(rpg_placepos, ae ? ae->radius : ab.range, col, tex, 220, 3.0f, ae ? ae->zheight : 40.0f);
        }
        loopv(rpg_aoefxs)
        {
            const rpg_aoefx &fx = rpg_aoefxs[i];
            const rpg::aoedef *ae = rpg::abilityaoe(fx.ability);
            if(!ae) continue;
            vec col; int part; const char *tex;
            rpg_aoetheme(fx.ability, col, part, tex);
            rpg_drawaodisc(fx.pos, ae->radius, col, tex, fx.landed ? 255 : 200, 2.0f, ae->zheight);
            if(fx.ability == 14) rpg_drawvolleyarrows(fx); // Volley: arrows rain into the ring
        }
    }

    // Per-frame AoE fx update (called from updatetargeting next to
    // updateprojectilefx): drop expired entries (fallback timeout), and
    // emit zone particles + a dynamic light for landed lingering zones.
    // Zone dressing (Option 2, Dec 1): 3 glow motes per 100ms from the
    // RIM edge rising upward (gravity -20, the established rising
    // pattern from weapon.cpp flames), size 2.5, so the zone edge reads
    // in 3D, not just as paint on the ground; zone light radius 160.
    static void updateaoefx()
    {
#ifdef WITH_EFFEKSEER
        // Flamestrike proof (Dec 8): stop parked Effekseer handles once
        // the effect has played to its natural end, or at the fallback
        // time. The manager garbage-collects finished instances, so
        // Exists goes false at natural end; the fallback covers a handle
        // that never reports finished. Runs before the empty check: a
        // parked handle can outlive its AoE entry.
        loopvrev(rpg_efkpending)
        {
            rpg_efkparked &pend = rpg_efkpending[i];
            if(!effekseer_is_playing(pend.handle) || lastmillis > pend.stopat)
            {
                effekseer_stop(pend.handle);
                rpg_efkpending.remove(i);
            }
        }
#endif
        if(rpg_aoefxs.empty()) return;
        loopvrev(rpg_aoefxs)
        {
            rpg_aoefx &fx = rpg_aoefxs[i];
            if(lastmillis > fx.endat) { rpg_aoefxs.remove(i); continue; }
            const rpg::aoedef *ae = rpg::abilityaoe(fx.ability);
            if(!ae || !fx.landed || ae->durationms <= 0) continue;
            vec col; int part; const char *tex;
            rpg_aoetheme(fx.ability, col, part, tex);
            adddynlight(fx.pos, 160, col);
            if(lastmillis >= fx.nextemit)
            {
                fx.nextemit = lastmillis + 100;
                float ang = float(rand()%360) * PI / 180.0f;
                float rx = fx.pos.x + ae->radius*cosf(ang);
                float ry = fx.pos.y + ae->radius*sinf(ang);
                vec p(rx, ry, rpg_groundz(rx, ry, fx.pos.z) + 2.0f);
                particle_splash(PART_GLOW, 3, 60, p, part, 2.5f, 4, -20);
                // .232: motes rising through the disc interior (volume read)
                float ia = float(rand()%360) * PI / 180.0f;
                float ir = ae->radius * sqrtf(float(rand()%100)/100.0f);
                vec ip(fx.pos.x + ir*cosf(ia), fx.pos.y + ir*sinf(ia), 0);
                ip.z = rpg_groundz(ip.x, ip.y, fx.pos.z) + 2.0f;
                particle_splash(PART_GLOW, 2, 60, ip, part, 2.0f, 4, -20);
            }
        }
    }

    static void rpg_screenwh(int &w, int &h)
    {
        w = h = 0;
        if(screen) SDL_GetWindowSize(screen, &w, &h);
    }

    // Click intent: button 0 = left (select / deselect), 1 = right (select + auto-attack).
    // Plain function (not inline in the ICOMMAND): the macro parser splits on bare
    // commas, so multi-declaration bodies live here instead.
    bool rpg_chattabclick(float vx, float vy); // fps.cpp: chat box tab clicks
    bool rpg_chatboxclick(float vx, float vy); // fps.cpp: chat box rect click (Phase 2 click-to-open)
    void rpg_chatopeninput(); // fps.cpp: open the chat input prompt (Phase 2 click-to-open)
    void rpg_chatsettab(int tab); // fps.cpp: set the active chat tab (Phase 3 slash aliases)
    void rpg_chatdump(int tab); // fps.cpp: print a chat tab's lines (Phase 3 harness)
    float hudvirtualheight(int h); // fps.cpp: shared HUD virtual height (HUD scale)
    bool rpg_radariconclick(float vx, float vy); // fps.cpp: v0.1.25 radar buttons
    bool rpg_hotbarclick(float vx, float vy); // fps.cpp: v0.1.42 action bar slots
    bool rpg_questcollapseclick(float vx, float vy); // fps.cpp: quest tracker collapse button (ported from .43)
    bool rpg_partyclick(float vx, float vy); // fps.cpp: party invite Accept/Decline buttons
    bool rpg_partyframeclick(float vx, float vy); // fps.cpp: right-click party frame -> player menu
    bool rpg_targeticonclick(float vx, float vy); // fps.cpp: target-frame group icon -> player menu
    void rpg_playermenuopen(const char *name, float vx, float vy); // fps.cpp: right-click player menu
    static bool rpg_isdlgo(); // defined below (dialogue-open gate, mirrors the key binds)
    int rpg_hotbarslotat(float vx, float vy); // fps.cpp: hotbar slot at virtual coords, or -1
    static int rpg_npchover(int npci); // defined below (quest ! / ? hover state, for click-to-talk)

    // Chat tabs stay clickable while the chat input is open (Nov 29): hit-test
    // the free cursor against the recorded tab rects and switch if it lands
    // on one. Called from the engine's keypress() while a chatbox input is
    // open, so the click reaches the game instead of being swallowed by
    // consolekey. The input stays open and the typed text is kept (unlike
    // click-to-open, which re-executes rpgchat and clears the buffer).
    // Returns true when a tab was hit (click consumed).
    bool chattabclick()
    {
        int w = 0; int h = 0; rpg_screenwh(w, h);
        if(h <= 0) return false;
        float cx = 0; float cy = 0;
        rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
        return rpg_chattabclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h);
    }

    static void rpg_doclick(int button)
    {
        // TEST-ONLY: rpg_testforce bypasses the mapactive gate (same idiom as
        // rpg_rmbpress) so the harness can drive the real click path on stock
        // maps; production behavior unchanged (rpg_testforce defaults 0).
        if((!rpg_testforce && !rpg::mapactive(getclientmap()))) return;
        if(!player1 || player1->state != CS_ALIVE) return;
        // Magi AoE (Nov 29): while placing a ground AoE, clicks drop or
        // cancel the ring — before the chat/radar/hotbar pick logic.
        if(rpg_placingclick(button)) return;
        int w = 0; int h = 0; rpg_screenwh(w, h);
        float cx = 0; float cy = 0;
        rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
        // WoW chat Phase 2 (Nov 23): click-to-open. A LEFT click on a tab
        // switches to it AND opens the chat input; a LEFT click anywhere
        // else on the chat box opens the input. Right-click stays
        // attack/select, same pattern as the radar/hotbar widgets below.
        // (The rest of the box used to be click-through.)
        if(button == 0 && rpg_chattabclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) { rpg_chatopeninput(); return; }
        if(button == 0 && rpg_chatboxclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) { rpg_chatopeninput(); return; }
        // v0.1.25: radar buttons eat LEFT clicks only (right-click stays attack;
        // same tab-click pattern as the chat tabs, but left-gated)
        if(button == 0 && rpg_radariconclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        // v0.1.42: action bar slots eat LEFT clicks only, same pattern. The
        // dialogue gate mirrors the number-key binds (rpgdlgo -> rpgrespond):
        // while a dialogue panel is open, keys answer it instead of casting,
        // so clicks must not cast either. In practice the dialogue GUI owns
        // the mouse while open, so this gate is defensive; without it a
        // bar click during dialogue would cast where key 1-5 would answer.
        if(!rpg_isdlgo() && button == 0 && rpg_hotbarclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        // Quest tracker collapse button eats LEFT clicks only, same
        // pattern as the radar/hotbar widgets, converted to hudV space
        // like the rest of the click dispatch (ported from .43).
        // Display-only toggle, so no dialogue gate (mirrors the radar
        // icons, not the hotbar cast path): collapsing the tracker
        // during dialogue is harmless, and in practice the dialogue
        // GUI owns the mouse while open.
        if(button == 0 && rpg_questcollapseclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        // Party invite prompt Accept/Decline (Dec 16): left clicks only.
        if(button == 0 && rpg_partyclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        // Target-frame group icon (Dec 16): left click opens the
        // Whisper / Group Invite / Clan Invite menu for the target.
        if(button == 0 && rpg_targeticonclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        // Right-click a party frame: player menu (WoW portrait menu).
        if(button == 1 && rpg_partyframeclick(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h)) return;
        rpgpickresult pk = rpg_pick(cx, cy, w, h);
        if(button == 1)
        {
            // Right-click a friendly player in the world: select +
            // player menu instead of auto-attack (world PvP is off;
            // battleground enemies keep the attack path below).
            if(pk.kind == 2 && pk.mon && pk.mon->ai.type == ai::AI_TYPE_NONE && pk.mon != player1 &&
               !(m_ctf || m_koth || m_tff))
            {
                rpg::selecttarget(pk.mon->clientnum);
                rpg::setautoattack(false);
                rpg_playermenuopen(pk.mon->name, cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h);
            }
            else if(pk.kind == 2 && pk.mon)
            {
                // v0.1.146: right-click engages only within the AUTO-ATTACK
                // ability's range (the class's slot-1 filler: Quick Shot
                // 120 for Ranger, Quick Slash 15 for Warrior). Out of range
                // the click just selects - no auto-attack loop, no repeated
                // 'no target' server spam.
                rpg::selecttarget(pk.mon->clientnum);
                vec delta(pk.mon->o); delta.sub(player1->o);
                if(delta.magnitude() <= rpg::ability(rpg_autoattackability()).range)
                {
                    rpg::setautoattack(true);
                    conoutf("rpg: auto-attacking '%s'", pk.mon->name);
                }
                else conoutf("rpg: '%s' is too far away to attack", pk.mon->name);
            }
            else
            {
                if(rpg::autoattacking() || rpg::selectedtarget() >= 0 || rpg::selectednpc() >= 0) conoutf("rpg: auto-attack stopped");
                rpg::selecttarget(-1); rpg::selectnpc(-1); rpg::setautoattack(false);
            }
        }
        else
        {
            if(pk.kind == 2 && pk.mon)
            {
                rpg::selecttarget(pk.mon->clientnum);
                conoutf("rpg: selected '%s' (%d/%d hp)", pk.mon->name, pk.mon->health, pk.mon->maxhealth);
            }
            else if(pk.kind == 3 && pk.npci >= 0)
            {
                const rpg::npcdef *nd = rpg::npcat(pk.npci);
                rpg::selectnpc(pk.npci);
                rpg::setautoattack(false);
                // Click-to-talk (Nov 13, Ed): a quest giver showing ! (new
                // quest) or ? (turn-in) opens their dialogue on a left click
                // within talk range (16u, same as the server-side gate in
                // rpg_talk); the ring marker goes on the NPC via the select
                // above. Any other NPC just selects, as before.
                if(nd && (rpg_npchover(pk.npci) == rpg::RPG_HOVER_QUEST || rpg_npchover(pk.npci) == rpg::RPG_HOVER_TURNIN))
                {
                    float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
                    rpg::npcpos(pk.npci, nx, ny, nz, nyaw, nmoving);
                    vec delta(nx - player1->o.x, ny - player1->o.y, 0);
                    if(delta.magnitude() <= 36.0f) addmsg(N_RPG_TALK, "ri", pk.npci);
                }
                conoutf("rpg: selected '%s'", nd ? nd->name : "npc");
            }
            else if(pk.kind == 1)
            {
                conoutf("rpg: loot here - walk over it to pick it up");
            }
            else
            {
                if(rpg::selectedtarget() >= 0 || rpg::selectednpc() >= 0) conoutf("rpg: deselected");
                rpg::selecttarget(-1); rpg::selectnpc(-1); rpg::setautoattack(false);
            }
        }
    }
    // --- Tab cycling (Issue #11, Oct 21): RPG maps ONLY. Each Tab press
    // selects the next nearest targetable NPC or mob by distance from the
    // player, wrapping around at the end. Feeds the SAME selection system
    // as click-select (rpg::selecttarget / selectnpc), so the target display,
    // F-to-talk, auto-attack etc. all behave identically.
    // Tab is the stock scoreboard key; the rpg.cfg bind routes Tab here on
    // RPG maps only (battlegrounds keep the scoreboard), so per Ed's call
    // cycling takes precedence over the scoreboard on RPG maps. The chat box
    // World|Clan|System tabs are mouse-driven (rpg_chattabclick in fps.cpp),
    // so the Tab key has no chat function to conflict with.
    static const float RPG_TABCYCLE_RANGE = 60.0f; // "nearby", engine units; tune freely
    // Battlegrounds (v0.1.47 notes fix 5): Tab range on BG maps. Ability
    // range caps at 120u, so 300u finds the enemies you are about to
    // fight without grabbing targets across the map; the server still
    // validates cast range, so an out-of-range pick just fails to cast.
    static const float RPG_BG_TABCYCLE_RANGE = 300.0f;
    struct rpg_tabcand { bool npc; int idx; int clientnum; float dist; };
    static bool rpg_tabcmp(const rpg_tabcand &a, const rpg_tabcand &b) { return a.dist < b.dist; }
    static void rpg_tabcycle()
    {
        if(!rpg::mapactive(getclientmap())) return;
        if(!player1 || player1->state != CS_ALIVE) return;
        vector<rpg_tabcand> cands;
        // Battlegrounds (v0.1.47 notes fix 5): Tab cycles enemy players
        // and bots only (no NPCs on BG maps). The RPG world is unchanged:
        // NPCs + monsters within 60u, never players or bots.
        bool bg = rpg::mapactive(getclientmap()) && (m_ctf || m_koth || m_tff);
        if(!bg)
        {
            int nn = rpg::npccount();
            loopi(nn)
            {
                const rpg::npcdef *nd = rpg::npcat(i);
                if(!nd) continue;
                float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
                rpg::npcpos(i, nx, ny, nz, nyaw, nmoving);
                float d = vec(nx, ny, nz).dist(player1->o);
                if(d <= RPG_TABCYCLE_RANGE) { rpg_tabcand c = { true, i, -1, d }; cands.add(c); }
            }
        }
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(!d || d == player1 || d->state != CS_ALIVE) continue;
            float range = bg ? RPG_BG_TABCYCLE_RANGE : RPG_TABCYCLE_RANGE;
            if(d->ai.type == ai::AI_TYPE_MONSTER)
            {
                float dist = d->o.dist(player1->o);
                if(dist <= range) { rpg_tabcand c = { false, -1, d->clientnum, dist }; cands.add(c); }
            }
            else if(bg && !isteam(d->team, player1->team))
            {
                float dist = d->o.dist(player1->o);
                if(dist <= range) { rpg_tabcand c = { false, -1, d->clientnum, dist }; cands.add(c); }
            }
        }
        if(cands.empty())
        {
            if(rpg::selectedtarget() >= 0 || rpg::selectednpc() >= 0) conoutf("rpg: deselected");
            rpg::selecttarget(-1); rpg::selectnpc(-1); rpg::setautoattack(false);
            return;
        }
        cands.sort(rpg_tabcmp);
        int cur = -1, selc = rpg::selectedtarget(), seln = rpg::selectednpc();
        loopv(cands) if((cands[i].npc && cands[i].idx == seln) || (!cands[i].npc && cands[i].clientnum == selc)) { cur = i; break; }
        rpg_tabcand &c = cands[(cur + 1) % cands.length()];
        if(c.npc)
        {
            const rpg::npcdef *nd = rpg::npcat(c.idx);
            rpg::selectnpc(c.idx);
            rpg::setautoattack(false);
            conoutf("rpg: selected '%s'", nd ? nd->name : "npc");
        }
        else
        {
            fpsent *m = NULL;
            loopv(clients) if(clients[i] && clients[i]->clientnum == c.clientnum) { m = clients[i]; break; }
            rpg::selecttarget(c.clientnum);
            if(m) conoutf("rpg: selected '%s' (%d/%d hp)", m->name, m->health, m->maxhealth);
        }
    }
    // "D" signature like rpgclick: act on press only, release is a no-op.
    ICOMMAND(rpgtabcycle, "D", (int *down), { if(*down) rpg_tabcycle(); });
    // "D" signature: press arms / release fires (see below).
    // --- Playtest fix (Oct 19): character/camera turning on world maps ---
    // A/D (the strafe keys) ROTATE the character and the follow camera at a
    // smooth turn rate instead of strafing; W then walks the new heading.
    // Right-mouse: press arms a pending click; motion beyond RPG_RMB_DRAGPX
    // while held becomes camera pitch (cursor pinned+hidden); release
    // without a drag fires the classic right-click (select + auto-attack),
    // release after a drag just ends steering and NEVER attacks.
    static float rpg_turnrate = 150.0f; // deg/sec, MMO-standard smooth turn
    // Playtest fix (Nov 17, Note 161): the combat facing turn was an instant
    // snap - the character flipped to the target yaw in one frame and snapped
    // back when the attack ended, which read as the camera flipping around.
    // Steer the yaw toward the desired heading at a fast but finite rate
    // (720 deg/sec: a full 180 in 250ms) so the turn is a quick turn, not a
    // flip. Wraps the short way around 0/360.
    static float rpg_faceturn = 720.0f; // deg/sec, combat facing turn
    static float rpg_steeryaw(float cur, float target, float maxstep)
    {
        float diff = target - cur;
        while(diff > 180.0f) diff -= 360.0f;
        while(diff < -180.0f) diff += 360.0f;
        if(diff > maxstep) diff = maxstep;
        else if(diff < -maxstep) diff = -maxstep;
        float nyaw = cur + diff;
        while(nyaw < 0.0f) nyaw += 360.0f;
        while(nyaw >= 360.0f) nyaw -= 360.0f;
        return nyaw;
    }
    static bool rpg_rmbheld = false, rpg_rmbdrag = false;
    static float rpg_rmbpx = 0, rpg_rmbpy = 0; // press point, screen px
    static float rpg_rmblx = 0, rpg_rmbly = 0; // last steered sample, screen px
    #define RPG_RMB_DRAGPX 12.0f
    #define RPG_RMB_STEERSENS 0.15f // deg per px of drag, near stock mouse feel
    // Mouse-look pitch (user request, Oct 20): the same right-drag also tilts
    // the follow camera up/down. The pitch lives in this static, NOT in the
    // camera entity, and is re-applied to camera1 every frame in
    // updatetargeting() - so transient camera copies (map loads, edit-mode
    // trips) can never leak a tilt into play, and the character itself never
    // pitches (view only). Clamps keep the camera off the floor when looking
    // up and short of fully overhead when looking down.
    static float rpg_campitch = 0.0f; // deg, 0 = level follow view
    #define RPG_CAM_PITCH_MIN -60.0f // looking down: camera high above, not top-down
    #define RPG_CAM_PITCH_MAX 35.0f  // looking up: camera low, not under the floor
    // Camera Following Style (Ed, Dec 7, Note 5): how the follow camera
    // recentres behind the player. 0 = Never, 1 = Only when moving
    // (default, the WoW default), 2 = Always. Persistent VARP so it
    // survives restarts and is settable from the console and the
    // Settings panel (data/lua/ui/settings_frame.lua).
    VARP(rpg_camfollow, 0, 1, 2);
    bool rpg_rmbsteering() { return rpg_rmbdrag; } // fps.cpp hides the cursor while steering
    static void rpg_rmbpress()
    {
        if((!rpg_testforce && !rpg::mapactive(getclientmap())) || !player1 || player1->state != CS_ALIVE || g3d_gui2dopen()) return;
        float cx = 0, cy = 0; rpg::cursorget(cx, cy);
        int w = 0, h = 0; rpg_screenwh(w, h);
        rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
        rpg_rmbheld = true; rpg_rmbdrag = false;
        rpg_rmbpx = rpg_rmblx = cx; rpg_rmbpy = rpg_rmbly = cy;
    }
    static void rpg_rmbrelease(int button)
    {
        bool held = rpg_rmbheld, drag = rpg_rmbdrag;
        rpg_rmbheld = rpg_rmbdrag = false;
        if(!held || drag) return; // drag release: steering ends, never attacks
        if(!rpg::mapactive(getclientmap()) || !player1 || player1->state != CS_ALIVE || g3d_gui2dopen()) return;
        rpg_doclick(button); // classic right-click: select + auto-attack
    }
    // --- Hotbar Shift+drag (Dec 1, drag-and-drop step 2) ---
    // Locked rule (Ed): HOLD SHIFT + DRAG to move a slot; plain drag moves
    // nothing. State machine follows the RMB-steering pattern above:
    // press arms, movement past RPG_RMB_DRAGPX (12 px) makes the drag live,
    // release drops. A Shift+press that never moves is a plain click and
    // still casts (via rpg_castslot, the same path abilityN takes, so the
    // harness can prove it without the hardware gate). A live drag never
    // casts on release. Drop on a slot swaps STORED assignments through
    // rpg::hotbarset (one call: its duplicate-swap turns a move onto an
    // occupied slot into a swap, and onto an auto-filled/empty slot into
    // a move with the source re-filling); drop off the bar UNASSIGNS
    // (decision D1, WoW-like, auto-fill returns it); drop on the same
    // slot is a no-op. Shift is read at PRESS time only (SDL_GetModState
    // & KMOD_SHIFT); releasing Shift mid-drag does not kill it (D4).
    // Blocked while dead/spectator, dialogue open (rpg_isdlgo), or
    // placing a ground AoE (rpg_placingclick runs first); cancelled if a
    // GUI opens mid-drag. Number keys keep working off the resolved map.
    static bool rpg_dragheld = false, rpg_draglive = false;
    static float rpg_dragpx = 0, rpg_dragpy = 0; // press point, screen px
    static int rpg_dragsrc = -1;                 // source slot, 0-based
    static int rpg_dragability = -1;
    static int rpg_testshift = 0; // harness Shift override (see rpgtestshift)
    bool rpg_hotbardraglive() { return rpg_draglive; } // fps.cpp: ghost + highlight
    int rpg_hotbardragsrc() { return rpg_draglive ? rpg_dragsrc : -1; }
    int rpg_hotbardragability() { return rpg_draglive ? rpg_dragability : -1; }
    void rpg_hotbardragupdate()
    {
        if(!rpg_dragheld) return;
        // Cancelled if a GUI opens mid-drag, the player dies, or the map
        // stops being an RPG map (same gates as the RMB press path).
        if(!player1 || player1->state != CS_ALIVE || g3d_gui2dopen() || rpg_isdlgo() ||
           (!rpg_testforce && !rpg::mapactive(getclientmap())))
        {
            if(rpg_draglive) conoutf("rpg: hotbar drag cancelled");
            rpg_dragheld = rpg_draglive = false; rpg_dragsrc = -1; rpg_dragability = -1;
            return;
        }
        if(!rpg_draglive)
        {
            float cx = 0, cy = 0; rpg::cursorget(cx, cy);
            if(fabsf(cx - rpg_dragpx) > RPG_RMB_DRAGPX || fabsf(cy - rpg_dragpy) > RPG_RMB_DRAGPX)
            {
                rpg_draglive = true;
                conoutf("rpg: dragging %s from slot %d", rpg::ability(rpg_dragability).name, rpg_dragsrc+1);
            }
        }
    }
    static void rpg_lmbpress()
    {
        // Ground AoE placing runs first, exactly as in rpg_doclick: a
        // click while placing drops/cancels the ring, never arms a drag.
        if(rpg_placing >= 0) { rpg_doclick(0); return; }
        if(!rpg_isdlgo() && player1 && player1->state == CS_ALIVE &&
           (rpg_testforce || rpg::mapactive(getclientmap())) && !g3d_gui2dopen())
        {
            int w = 0, h = 0; rpg_screenwh(w, h);
            float cx = 0, cy = 0;
            rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
            int slot = rpg_hotbarslotat(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h);
            if(slot >= 0)
            {
                int aid = rpg::hotbarability(player1->name, slot+1);
                bool shift = (SDL_GetModState() & KMOD_SHIFT) != 0 || rpg_testshift != 0;
                if(aid >= 0 && shift)
                {
                    rpg_dragheld = true; rpg_draglive = false;
                    rpg_dragpx = cx; rpg_dragpy = cy;
                    rpg_dragsrc = slot; rpg_dragability = aid;
                    conoutf("rpg: hotbar drag armed: %s slot %d (Shift held)", rpg::ability(aid).name, slot+1);
                    return;
                }
            }
        }
        rpg_doclick(0);
    }
    static void rpg_lmbrelease()
    {
        if(!rpg_dragheld) return; // plain release: the press already did everything
        int src = rpg_dragsrc, aid = rpg_dragability;
        bool live = rpg_draglive;
        rpg_dragheld = rpg_draglive = false; rpg_dragsrc = -1; rpg_dragability = -1;
        if(!player1 || player1->state != CS_ALIVE || g3d_gui2dopen() || rpg_isdlgo())
        {
            conoutf("rpg: hotbar drag cancelled");
            return;
        }
        if(!live)
        {
            // Shift+click that never moved: a plain click, casts the slot.
            conoutf("rpg: hotbar drag: no move, casting slot %d (%s)", src+1, rpg::ability(aid).name);
            rpg_castslot(src+1);
            return;
        }
        int w = 0, h = 0; rpg_screenwh(w, h);
        float cx = 0, cy = 0;
        rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
        int target = rpg_hotbarslotat(cx*hudvirtualheight(h)/h, cy*hudvirtualheight(h)/h);
        if(target < 0)
        {
            // D1: drop off the bar unassigns (WoW-like); auto-fill returns it.
            if(rpg::hotbarunassign(player1->name, aid))
                conoutf("rpg: %s dragged off the bar and unassigned", rpg::ability(aid).name);
            else
                conoutf("rpg: %s dragged off the bar (was auto-filled, nothing stored)", rpg::ability(aid).name);
        }
        else if(target == src) conoutf("rpg: hotbar drag: same slot, no change");
        else if(rpg::hotbarset(player1->name, target+1, aid))
            conoutf("rpg: %s moved slot %d -> slot %d", rpg::ability(aid).name, src+1, target+1);
        else conoutf("rpg: hotbar drag: could not move %s to slot %d", rpg::ability(aid).name, target+1);
    }
    // v0.1.9 playtest fix (chat tabs never switched - ROOT CAUSE): the "Di"
    // params were swapped. The engine appends the D down-state AFTER the
    // script args (CODE_COMD in command.cpp appends it at args[numargs]) -
    // the same convention as the stock attack command's (int *altfire,
    // int *down). So the first proto param receives the script's button
    // literal and the second receives the down-state. As written, a MOUSE1
    // press ("rpgclick 0") arrived as down=0,button=1 and fell into
    // rpg_rmbrelease(1), which no-ops when no RMB press is armed - the left
    // click did absolutely nothing, so tab clicks (and left-click target
    // selection) were dead. Right-click worked only by accident. The body is
    // unchanged; only the proto order now matches the engine.
    ICOMMAND(rpgclick, "Di", (int *button, int *down),
    {
        if(*button == 1) { if(*down) rpg_rmbpress(); else rpg_rmbrelease(*button); }
        else if(*down) rpg_lmbpress(); // left press: Shift+drag arm or plain click
        else rpg_lmbrelease();         // left release: drop a live drag, or no-op
    });
    // TEST-ONLY: drive the left-button state machine without an OS pointer.
    ICOMMAND(rpgtestlmbpress, "", (), rpg_lmbpress());
    ICOMMAND(rpgtestlmbrelease, "", (), rpg_lmbrelease());
    // TEST-ONLY: Shift override for the drag harness. Under Xvfb no real
    // Shift key is ever down, so the harness sets this to 1 before a
    // drag press and 0 after; production always reads the real SDL state.
    ICOMMAND(rpgtestshift, "i", (int *v), { rpg_testshift = *v != 0; conoutf("rpgtestshift: %d", rpg_testshift ? 1 : 0); });
    // TEST-ONLY: dump the drag state machine for log assertions.
    ICOMMAND(rpgtestdragstate, "", (),
    {
        float cx = 0; float cy = 0; rpg::cursorget(cx, cy);
        conoutf("rpgtestdragstate: held=%d live=%d src=%d ability=%d cursor=%.0f,%.0f",
            rpg_dragheld ? 1 : 0, rpg_draglive ? 1 : 0, rpg_dragsrc, rpg_dragability, cx, cy);
    });
    // TEST-ONLY: drive the right-button state machine without an OS pointer.
    ICOMMAND(rpgtestrmbpress, "", (), rpg_rmbpress());
    ICOMMAND(rpgtestrmbrelease, "", (), rpg_rmbrelease(1));
    ICOMMAND(rpgtestyaw, "", (),
    {
        conoutf("rpg: rpgtest: yaw player=%.1f camera=%.1f", player1 ? player1->yaw : -1, camera1 ? camera1->yaw : -1);
    });
    // TEST-ONLY (harness): write yaw/state to a file (console output is not
    // captured in the headless harness). Also rpg_testforce bypasses the
    // mapactive gate so turning/steering can be exercised on stock maps when
    // the RPG maps won't load in the harness environment.
    ICOMMAND(rpgteststrafe, "i", (int *v), { if(player1) player1->strafe = *v; });
    ICOMMAND(rpgtestmove, "i", (int *v), { if(player1) player1->move = *v; });
    // TEST-ONLY (harness): place the player at an exact position (radar proofs).
    ICOMMAND(rpgtestteleport, "fff", (float *x, float *y, float *z), { if(player1) { player1->o = vec(*x, *y, *z); player1->resetinterp(); player1->vel = vec(0, 0, 0); } });
    ICOMMAND(rpgtestlook, "ff", (float *yaw, float *pitch), { if(player1) { player1->yaw = *yaw; player1->pitch = *pitch; } if(camera1) { camera1->yaw = *yaw; camera1->pitch = *pitch; } }); // Dec 30: camera yaw drives player yaw in RPG mode; setting player only snapped back to spawn yaw
    static int rpg_testcamhold = 0; // TEST-ONLY: freeze player/camera yaw steering for orbit proof shots
    static void rpg_testnpcpos(int *i) { float x = 0, y = 0, z = 0, yaw = 0; bool moving = false; rpg::npcpos(*i, x, y, z, yaw, moving); const rpg::npcdef *nd = rpg::npcat(*i); conoutf("rpgtestnpcpos: %d %s %.1f %.1f %.1f yaw %.1f moving %d", *i, nd ? nd->id : "?", x, y, z, yaw, moving ? 1 : 0); }
    ICOMMAND(rpgtestnpcpos, "i", (int *i), rpg_testnpcpos(i));
    // TEST-ONLY (harness, client-only): frame an NPC for proof shots.
    // rpgtestnpccam <index> <dist> <yaw-offset>: place the player eye
    // at NPC feet+15, dist units from the NPC along NPC facing rotated
    // by yaw-offset (0 = in front of the NPC, 90 = side, 180 = behind),
    // looking back at the NPC (pitch -5). Index -1 orbits the camera
    // around the player instead: yaw-offset is added to the player yaw
    // for the camera only (0 = back view, 90 = side, 180 = front),
    // dist unused; the body facing is untouched because only mousemove
    // syncs player yaw from the camera. No server state is touched.
    static void rpg_testnpccam(int *i, float *dist, float *yawoff)
    {
        if(!player1) return;
        if(*i < 0)
        {
            rpg_testcamhold = 1;
            if(camera1 && camera1 != player1) { camera1->yaw = player1->yaw + *yawoff; camera1->pitch = -5; }
            conoutf("rpgtestnpccam: self orbit yawoff %.1f pyaw %.1f cyaw %.1f", *yawoff, player1->yaw, camera1 ? camera1->yaw : -999);
            return;
        }
        rpg_testcamhold = 0;
        float x = 0, y = 0, z = 0, yaw = 0; bool moving = false;
        rpg::npcpos(*i, x, y, z, yaw, moving);
        const rpg::npcdef *nd = rpg::npcat(*i);
        if(!nd) { conoutf("rpgtestnpccam: bad index %d", *i); return; }
        float cyaw = yaw + *yawoff;
        vec fwd(-sinf(cyaw*RAD), cosf(cyaw*RAD), 0);
        player1->o = vec(x + fwd.x**dist, y + fwd.y**dist, z + 15);
        player1->resetinterp(); player1->vel = vec(0, 0, 0);
        float look = cyaw + 180;
        player1->yaw = look; player1->pitch = -5;
        if(camera1) { camera1->yaw = look; camera1->pitch = -5; }
        conoutf("rpgtestnpccam: %d %s npc %.1f %.1f %.1f yaw %.1f moving %d eye %.1f %.1f %.1f look %.1f",
            *i, nd->id, x, y, z, yaw, moving ? 1 : 0, player1->o.x, player1->o.y, player1->o.z, look);
    }
    ICOMMAND(rpgtestnpccam, "iff", (int *i, float *dist, float *yawoff), rpg_testnpccam(i, dist, yawoff));
    ICOMMAND(rpgtesttalk, "i", (int *i), addmsg(N_RPG_TALK, "ri", *i));
    // TEST-ONLY: set the RPG monster target by clientnum (headless
    // harness cannot click). Same style as rpgtestteleport/rpgtestgod.
    ICOMMAND(rpgtesttarget, "i", (int *cn), { rpg::selecttarget(*cn); conoutf("rpgtesttarget: %d", *cn); });
    // TEST-ONLY (harness): dump every live monster's position plus its
    // distance to the nearest RPG spawn point (mob-behaviour proofs:
    // anchoring, leash return, fresh-load village safety).
    ICOMMAND(rpgtestmobdump, "s", (char *f),
    {
        if(!f || !f[0]) return;
        FILE *fp = fopen(f, "w");
        if(!fp) return;
        int pmana = -1; int pmaxmana = -1;
        if(player1) rpg::getmana(player1->name, pmana, pmaxmana);
        fprintf(fp, "player o=%.0f,%.0f,%.0f health=%d maxhealth=%d mana=%d maxmana=%d state=%d yaw=%.1f dlg=%d phys=%d inwater=%d swimdepth=%.1f vel=%.1f,%.1f,%.1f\n",
            player1 ? player1->o.x : -1, player1 ? player1->o.y : -1, player1 ? player1->o.z : -1,
            player1 ? player1->health : -1, player1 ? player1->maxhealth : -1, pmana, pmaxmana, player1 ? (int)player1->state : -1, player1 ? player1->yaw : -999, rpg_isdlgo() ? 1 : 0, player1 ? (int)player1->physstate : -1, player1 ? player1->inwater : -1, player1 ? player1->swimdepth : -1, player1 ? player1->vel.x : 0, player1 ? player1->vel.y : 0, player1 ? player1->vel.z : 0);
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(d && d != player1 && d->ai.type == ai::AI_TYPE_BOT)
                { ai::bot::BotAiInfo *bai = d->ai.local ? ai::bot::getBotState(d) : NULL;
                  fprintf(fp, "bot cn=%d name=%s team=%s hp=%d state=%d o=%.0f,%.0f,%.0f yaw=%.0f lastnode=%d aistate=%d targ=%d route=%d spot=%.0f,%.0f\n",
                    d->clientnum, d->name, d->team, d->health, (int)d->state, d->o.x, d->o.y, d->o.z, d->yaw, d->lastnode,
                    bai && !bai->state.empty() ? bai->state.last().type : -1,
                    bai && !bai->state.empty() ? bai->state.last().target : -1,
                    bai ? bai->route.length() : -1,
                    bai ? bai->spot.x : -1, bai ? bai->spot.y : -1); }
            if(!d || d == player1 || d->ai.type != ai::AI_TYPE_MONSTER) continue;
            int best = -1; float bestd = 1e18f;
            loopj(rpg::spawnpointcount())
            {
                const rpg::spawndef *sp = rpg::spawnpoint(j);
                float dd = d->o.squaredist(vec(sp->x, sp->y, sp->z));
                if(dd < bestd) { bestd = dd; best = j; }
            }
            fprintf(fp, "mon cn=%d name=%s hp=%d/%d state=%d o=%.0f,%.0f,%.0f nearestspawn=%d dist=%.1f\n",
                d->clientnum, d->name, d->health, d->maxhealth, (int)d->state, d->o.x, d->o.y, d->o.z, best, best >= 0 ? sqrtf(bestd) : -1.0f);
        }
        fclose(fp);
    });
    ICOMMAND(rpgtestwritestate, "s", (char *f),
    {
        if(!f || !f[0]) return;
        FILE *fp = fopen(f, "w");
        if(!fp) return;
        fprintf(fp, "player_yaw=%.1f camera_yaw=%.1f strafe=%d rmbheld=%d rmbdrag=%d\n",
            player1 ? player1->yaw : -999, camera1 ? camera1->yaw : -999,
            player1 ? player1->strafe : -99, rpg_rmbheld ? 1 : 0, rpg_rmbdrag ? 1 : 0);
        fprintf(fp, "camera_pitch=%.1f campitch=%.1f player_pitch=%.1f editmode=%d player_state=%d detached=%d\n",
            camera1 ? camera1->pitch : -999, rpg_campitch, player1 ? player1->pitch : -999,
            editmode ? 1 : 0, player1 ? (int)player1->state : -1, (camera1 && player1 && camera1 != player1) ? 1 : 0);
        fprintf(fp, "health=%d state=%d deaths=%d\n",
            player1 ? player1->health : -1, player1 ? (int)player1->state : -1, player1 ? player1->deaths : -1);
        fclose(fp);
    });
    // Quest chain: talk (F key on RPG maps). The server runs the dialogue
    // state machine; right-click stays auto-attack (never talk).
    // CLEANUP item 4: no prior selection step. F talks to the NPC in the
    // player's sights; with nobody in sights it sends -1 and the server
    // resolves the nearest NPC inside talk range (and re-validates the
    // distance itself). A left-click selection, when one exists, still wins.
    // (plain function: the ICOMMAND macro parser splits on bare commas)
    static void rpg_dtalk()
    {
        // v0.1.27 (item 1): the old early return was silent, so a failed
        // F press left no trace at all. Log why, and log every send, so
        // the console shows whether F reached the server or died here.
        if(!rpg::mapactive(getclientmap()) || !player1 || player1->state != CS_ALIVE) { conoutf("rpg: talk: F ignored (not on an RPG map, or not alive)"); return; }
        // Dec 27 leveling fix: a stale selection must never eat the talk.
        // The nearest NPC inside talk range (36u) wins; the cursor pick
        // only breaks ties toward the NPC in front, and a selection that
        // is out of range (or farther than another NPC in range) is
        // ignored. With nobody in range we send -1 so the server replies
        // with a clear toast naming the nearest NPC and its distance.
        // Mining (Dec 29): F is unified -- nearest NPC (36u) vs
        // nearest active vein (rpg::GATHER_RANGE 32u), strictly nearer
        // wins, the same decision the drawrpgtarget prompt shows. A
        // vein beside a quest giver never steals the talk, and
        // talking never eats a mine the player is standing on.
        // Refusals (no pickaxe in pack, depleted) come back as server
        // notice toasts; the skill gate is soft (slower/failable
        // swings, gathering.h), never a refusal. While channeling, F
        // toggles the channel off (same node id again, per protocol).
        int startms, durationms, miningnode;
        if(rpg_gather_mining(player1->clientnum, startms, durationms, miningnode) && miningnode >= 0)
        {
            conoutf("rpg: gather: sending N_RPG_GATHER node %d (stop toggle)", miningnode);
            addmsg(N_RPG_GATHER, "ri", miningnode);
            return;
        }
        int ni = -1, nodei = -1;
        float bestd = 36.0f, noded = rpg::GATHER_RANGE;
        rpg_gather_nearestboth(ni, bestd, nodei, noded);
        if(nodei >= 0 && (ni < 0 || noded < bestd))
        {
            conoutf("rpg: gather: sending N_RPG_GATHER node %d (%s)", nodei, rpg_gather_nodename(nodei));
            addmsg(N_RPG_GATHER, "ri", nodei);
            return;
        }
        if(ni < 0)
        {
            int w = 0; int h = 0; rpg_screenwh(w, h);
            float cx = 0; float cy = 0; rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);
            rpgpickresult pk = rpg_pick(cx, cy, w, h);
            if(pk.kind == 3 && pk.npci >= 0)
            {
                float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
                rpg::npcpos(pk.npci, nx, ny, nz, nyaw, nmoving);
                if(vec(nx - player1->o.x, ny - player1->o.y, 0).magnitude() <= 36.0f) ni = pk.npci;
            }
        }
        // Click-to-select ring (Nov 13): F-talk puts the gold ring on the
        // NPC being talked to, so the marker matches the dialogue. Only
        // when a real NPC was resolved (ni -1 = server nearest, resolved
        // when the dialogue opens via N_RPG_DIALOG).
        if(ni >= 0) rpg::selectnpc(ni);
        conoutf("rpg: talk: sending N_RPG_TALK npc %d", ni);
        addmsg(N_RPG_TALK, "ri", ni);
    }
    ICOMMAND(rpgtalk, "", (), rpg_dtalk());
    // v0.1.27 (item 1): talk to the NEAREST NPC in range, bypassing
    // selection and the in-sights pick entirely. If F-talk fails but
    // standing next to an NPC and typing rpgtalknear works, the bind
    // or selection is at fault; if it fails too, the server's reply
    // names the cause. Diagnostic + workaround in one command.
    ICOMMAND(rpgtalknear, "", (), { if(!require_hardware_event("rpgtalknear")) return; conoutf("rpg: talk: sending N_RPG_TALK nearest (-1)"); addmsg(N_RPG_TALK, "ri", -1); });
    // v0.1.27 (item 5): open the NPC editor from the console, bypassing
    // the F7 editbind entirely. If F7 in edit mode still flashes (the
    // screenshot bind firing means editing is not actually toggled on,
    // or the editbind did not register), this command opens the editor
    // regardless. Also confirms in the console that it ran.
    ICOMMAND(shownpceditor, "", (), { conoutf("rpg: editor: opening npceditor"); showgui("npceditor"); });
    // v0.1.26: open Glimmer's shop directly, bypassing the F-talk path.
    // Lets Ed test the vendor GUI itself (and use the shop) even if talk
    // still fails, isolating GUI problems from talk-path problems.
    ICOMMAND(rpgopenshop, "", (), { if(identexists("rpgvendoropen")) execute("rpgvendoropen"); else showgui("rpgvendor"); });
    ICOMMAND(rpgcleartarget, "", (), rpg::cleartargeting());
    // --- quest engine v2: dialogue panel state (display only; the server owns the flow) ---
    // The server sends node text + response buttons (N_RPG_DIALOG,
    // variable count since protocol 291 - no button cap);
    // the panel (data/menus/rpg.cfg) renders them; rpgrespond sends back the
    // button index (N_RPG_RESPOND). Nodeid -1 from the server closes the panel.
    static string rpg_dlg_npc;
    static std::vector<std::string> rpg_dlg_lines;
    static std::vector<std::string> rpg_dlg_resps;
    static std::vector<std::vector<std::string> > rpg_dlg_resp_lines; // pre-wrapped lines per response (Notes 98/99)
    static int rpg_dlg_nresp() { return (int)rpg_dlg_resps.size(); }
    static bool rpg_dlg_open = false;
    static int rpg_dlg_npcidx = -1; // dialogue anchor for walk-away auto-close (index into rpg::npcat)
    // word-wrap one paragraph (no newlines) onto lines of at most width
    // chars and append them to out. 36 chars at the 0.6 dialog scale is
    // 21.6 FONTW, inside the 24-FONTW column with 2.4 FONTW of breathing
    // room (Note 96).
    static void rpg_dlg_wordwrap(const char *para, std::vector<std::string> &out, size_t width)
    {
        const char *w = para;
        while(*w)
        {
            size_t len = strlen(w);
            if(len > width)
            {
                len = width;
                while(len > 0 && w[len] != ' ' && w[len] != '\0') len--;
                if(len == 0) len = width;
            }
            char line[72];
            memcpy(line, w, len); line[len] = '\0';
            out.push_back(std::string(line));
            w += len;
            while(*w == ' ') w++;
        }
    }
    // split text into paragraphs on any newline form, then word-wrap each.
    // The quest content parser (parsecontentfile, items.cpp) reads
    // quests.cfg directly and does NOT run CubeScript unescapestring, so
    // a ^n in quests.cfg arrives here as the literal two characters ^ + n
    // (and a \n arrives as a literal backslash-n). Accept all three: a
    // real 0x0A newline, the two-character sequence \ + n, and the
    // two-character sequence ^ + n. (Note 99: the .114 fix only handled
    // the first two, so the ^n in Lady Abbott's greeting rendered as the
    // literal text "^N" and the greeting stayed one long string.)
    static void rpg_dlg_wrap(const char *text)
    {
        rpg_dlg_lines.clear();
        if(!text) return;
        const char *p = text;
        char para[4096];
        while(*p)
        {
            const char *nl = strchr(p, '\n');
            const char *lit = NULL;
            int skip = 1;
            for(const char *q = p; *q && q[1]; q++)
            {
                if((q[0] == '\\' || q[0] == '^') && q[1] == 'n') { lit = q; break; }
            }
            if(lit && (!nl || lit < nl)) { nl = lit; skip = 2; }
            size_t plen = nl ? (size_t)(nl - p) : strlen(p);
            if(plen >= sizeof(para)) plen = sizeof(para) - 1;
            memcpy(para, p, plen); para[plen] = '\0';
            rpg_dlg_wordwrap(para, rpg_dlg_lines, 36);
            if(!nl) break;
            p = nl + skip;
        }
    }
    // wrap one response string the same way, into its own line vector.
    // Responses are drawn with a "N. " prefix (3 chars) on the first line,
    // so wrap at 33: 33 + 3 = 36, the same 21.6 FONTW as the greeting.
    // (Notes 98/99: responses were never wrapped, so a 42-char option
    // overflowed the 24-FONTW column and clipped at the right edge.)
    static void rpg_dlg_wrap_resp(int idx, const char *text)
    {
        rpg_dlg_resp_lines[idx].clear();
        if(!text) return;
        const char *p = text;
        char para[4096];
        while(*p)
        {
            const char *nl = strchr(p, '\n');
            const char *lit = NULL;
            int skip = 1;
            for(const char *q = p; *q && q[1]; q++)
            {
                if((q[0] == '\\' || q[0] == '^') && q[1] == 'n') { lit = q; break; }
            }
            if(lit && (!nl || lit < nl)) { nl = lit; skip = 2; }
            size_t plen = nl ? (size_t)(nl - p) : strlen(p);
            if(plen >= sizeof(para)) plen = sizeof(para) - 1;
            memcpy(para, p, plen); para[plen] = '\0';
            rpg_dlg_wordwrap(para, rpg_dlg_resp_lines[idx], 33);
            if(!nl) break;
            p = nl + skip;
        }
        if(rpg_dlg_resp_lines[idx].empty()) rpg_dlg_resp_lines[idx].push_back(std::string(text));
    }
    ICOMMAND(rpg_dlg_npc, "", (), result(rpg_dlg_npc));
    ICOMMAND(rpg_dlg_lines, "", (), intret((int)rpg_dlg_lines.size()));
    ICOMMAND(rpg_dlg_line, "i", (int *i),
        result(*i >= 0 && *i < (int)rpg_dlg_lines.size() ? rpg_dlg_lines[*i].c_str() : ""));
    ICOMMAND(rpg_dlg_n, "", (), intret(rpg_dlg_nresp()));
    ICOMMAND(rpg_dlg_resp, "i", (int *i),
        result(*i >= 0 && *i < rpg_dlg_nresp() ? rpg_dlg_resps[*i].c_str() : ""));
    ICOMMAND(rpg_dlg_resp_lines, "i", (int *i),
        intret(*i >= 0 && *i < rpg_dlg_nresp() ? (int)rpg_dlg_resp_lines[*i].size() : 0));
    ICOMMAND(rpg_dlg_resp_line, "ii", (int *i, int *j),
        result(*i >= 0 && *i < rpg_dlg_nresp() && *j >= 0 && *j < (int)rpg_dlg_resp_lines[*i].size() ? rpg_dlg_resp_lines[*i][*j].c_str() : ""));
    ICOMMAND(rpgdlgo, "", (), intret(rpg_dlg_open ? 1 : 0)); // 1 while the dialogue panel is open
    int rpg_talkingnpc() { return rpg_dlg_open ? rpg_dlg_npcidx : -1; } // Dec 16: talking anim while dialogue open
    static bool rpg_isdlgo() { return rpg_dlg_open; } // v0.1.42: click-path dialogue gate
    ICOMMAND(rpgrespond, "i", (int *i), { if(!require_hardware_event("rpgrespond")) return; if(rpg_dlg_open && *i >= 0 && *i < rpg_dlg_nresp()) addmsg(N_RPG_RESPOND, "ri", *i); });
    // v0.1.8: close dialogue from the X button (sends a -1 response to end)
    ICOMMAND(rpg_closerdlg, "", (), { if(rpg_dlg_open) { addmsg(N_RPG_RESPOND, "ri", -1); rpg_dlg_open = false; cleargui(1); } });
    // J-key quest log: a derived view (no new table). rpgjournal rebuilds the
    // lines from the client quest caches and opens the panel.
    ICOMMAND(rpgjournal, "", (), { addmsg(N_RPG_INVL, "r"); rpg::rpg_buildjournal(); showgui("rpgjournal"); });
    // Dec 11 Lua journal: same sync request + rebuild as rpgjournal,
    // without opening the CubeScript panel (lua_ui_frame_journal is
    // the entry point; the newgui definition stays intact).
    ICOMMAND(rpgjournalreq, "", (), { addmsg(N_RPG_INVL, "r"); rpg::rpg_buildjournal(); });
    ICOMMAND(rpg_journal_rows, "", (), intret(rpg::rpg_journal_rows()));
    // field: 0 qid, 1 pool, 2 stage, 3 have, 4 need
    ICOMMAND(rpg_journal_row_int, "ii", (int *i, int *f),
        { const rpg::journalrow *r = rpg::rpg_journal_row(*i);
          int v = -1;
          if(r) switch(*f) { case 0: v = r->qid; break; case 1: v = r->pool; break;
              case 2: v = r->stage; break; case 3: v = r->have; break; case 4: v = r->need; break; case 5: v = r->level; break; }
          intret(v); });
    // field: 0 name, 1 giver, 2 detail
    ICOMMAND(rpg_journal_row_str, "ii", (int *i, int *f),
        { const rpg::journalrow *r = rpg::rpg_journal_row(*i);
          result(!r ? "" : *f == 0 ? r->name : *f == 1 ? r->giver : r->detail); });
    // TEST-ONLY: seed the client quest cache (the setclientquest path
    // N_RPG_QUEST uses) so the Lua journal can be proofed headless.
    ICOMMAND(rpgtestquest, "iiiii", (int *qid, int *st, int *have, int *need, int *pool),
        { rpg::setclientquest(*qid, *st, *have, *need, *pool);
          conoutf("rpgtestquest: qid %d stage %d pool %d", *qid, *st, *pool); });
    ICOMMAND(rpg_journal_lines, "", (), intret(rpg::rpg_journal_lines()));
    ICOMMAND(rpg_journal_line, "i", (int *i),
        { char b[256]; rpg::rpg_journal_line(*i, b, sizeof(b)); result(b); });
    // Quest pools + abandon (Dec 11): pool is server-derived and
    // cached from N_RPG_QUEST (0 none, 1 available, 2 active,
    // 3 completed) for ! markers / quest board later. Abandon is a
    // journal button click (user action, rpgsocialcmd precedent: no
    // hardware gate); the server validates and re-syncs.
    ICOMMAND(rpgquestpool, "i", (int *qid), intret(rpg::clientquestpool(*qid)));
    ICOMMAND(rpgquestabandon, "i", (int *qid), { addmsg(N_RPG_QABANDON, "ri", *qid); });
    // Quest sharing (Dec 29 audit): journal Share button + accept/decline.
    ICOMMAND(rpgquestshare, "i", (int *qid), { addmsg(N_RPG_QSHARE, "ri2", 0, *qid); });
    ICOMMAND(rpgquestshareaccept, "", (), { addmsg(N_RPG_QSHARE, "ri2", 1, 0); });
    ICOMMAND(rpgquestsharedecline, "", (), { addmsg(N_RPG_QSHARE, "ri2", 2, 0); });
    ICOMMAND(rpg_journal_active, "", (), intret(rpg::rpg_journal_active()));
    ICOMMAND(rpg_journal_active_qid, "i", (int *i), intret(rpg::rpg_journal_active_qid(*i)));
    ICOMMAND(rpg_journal_active_name, "i", (int *i),
        { const rpg::questdef *qd = rpg::questdefbyid(rpg::rpg_journal_active_qid(*i));
          result(qd ? qd->name : ""); });
    // --- social window v1 (.148, Nov 25) ---
    // Open: request fresh data for every tab, then show the GUI. Buttons
    // call rpgsocialcmd, a raw N_TEXT slash send with no chat throttle or
    // hardware gate — the click IS the user action, same as the client's
    // own slash fallback in rpg_chatslash (line 2876).
    ICOMMAND(rpgsocial, "", (), {
        addmsg(N_RPG_SOCREQ, "ris", SOC_ROSTER, "");
        addmsg(N_RPG_SOCREQ, "ris", SOC_FRIENDS, "");
        addmsg(N_RPG_SOCREQ, "ris", SOC_WHO, "");
        addmsg(N_RPG_SOCREQ, "ris", SOC_IGNORE, "");
        showgui("rpgsocial");
    });
    ICOMMAND(rpgsocialreq, "is", (int *kind, char *arg), { addmsg(N_RPG_SOCREQ, "ris", *kind, arg ? arg : ""); });
    // --- GM support Phase 1 (protocol 282, Dec 12) ---
    // Support icon -> rpgsupport window: question/bug ticket chat.
    // Lines are display-only text from the server (bot or Ed relay);
    // nothing arriving here can execute script or gameplay actions.
    static vector<char *> rpg_gm_lines;
    static int rpg_gm_ticket = 0;
    static void rpg_gm_addline(const char *who, const char *text)
    {
        // wrap at 40 chars on word boundaries for the support panel (Dec 12: 48 ran off at Ed res)
        char buf[2048]; formatstring(buf)("%s: %s", who, text ? text : "");
        char *cur = buf;
        while(*cur)
        {
            int len = (int)strlen(cur);
            if(len <= 40) { rpg_gm_lines.add(newstring(cur)); break; }
            int cut = 40; while(cut > 16 && cur[cut] != ' ') cut--;
            if(cur[cut] != ' ') cut = 40;
            char save = cur[cut]; cur[cut] = '\0';
            rpg_gm_lines.add(newstring(cur));
            cur[cut] = save; cur += cut; while(*cur == ' ') cur++;
        }
        while(rpg_gm_lines.length() > 40) delete[] rpg_gm_lines.remove(0);
    }
    ICOMMAND(rpgsupport, "", (), { showgui("rpgsupport"); });
    ICOMMAND(rpgsupport_send, "is", (int *kind, char *text), {
        if(!text || !text[0]) return;
        if(*kind != 2) rpg_gm_addline("You", text); // close: no echo line
        addmsg(N_RPG_GM, "riis", *kind, rpg_gm_ticket, text);
        if(*kind == 2) rpg_gm_ticket = 0;
    });
    ICOMMAND(rpgsupport_lines, "", (), intret(rpg_gm_lines.length()));
    ICOMMAND(rpgsupport_line, "i", (int *i),
        { result(*i >= 0 && *i < rpg_gm_lines.length() ? rpg_gm_lines[*i] : ""); });
    ICOMMAND(rpgsupport_ticket, "", (), intret(rpg_gm_ticket));
    // TEST-ONLY: seed support lines for headless screenshot proof.
    ICOMMAND(rpgtestgm, "is", (int *ticket, char *text),
        { rpg_gm_ticket = *ticket; rpg_gm_addline("GM Jarvis", text); });
    ICOMMAND(rpgsocialcmd, "C", (char *s), {
        if(!s || !s[0] || s[0] != '/') { conoutf("rpgsocialcmd: expected a /command"); return; }
        addmsg(N_TEXT, "rcs", player1, s);
    });
    ICOMMAND(rpgsocial_settab, "i", (int *v), { rpg::rpg_social_settab(*v); });
    ICOMMAND(rpgsocial_setmode, "i", (int *v), { rpg::rpg_social_setmode(*v); });
    ICOMMAND(rpgsocial_setshowoff, "i", (int *v), { rpg::rpg_social_setshowoff(*v != 0); });
    ICOMMAND(rpgsocial_setcontrol, "i", (int *v), { rpg::rpg_social_setcontrol(*v != 0); });
    ICOMMAND(rpgsocial_setinfo, "i", (int *v), { rpg::rpg_social_setinfo(*v != 0); });
    ICOMMAND(rpgsocial_setsel, "i", (int *v), { rpg::rpg_social_setsel(*v); });
    ICOMMAND(rpgsocial_setranksel, "i", (int *v), { rpg::rpg_social_setrank_sel(*v); });
    // GUI state accessors (called as functions from rpg.cfg).
    ICOMMAND(rpgsocial_inclan, "", (), { intret(rpg::rpg_social_inclan() ? 1 : 0); });
    // Clan-create result push (SOC_CLANRESULT): message + ok flag for
    // the clan window's visible result line.
    ICOMMAND(rpgsocial_clanresult, "", (), { char b[256]; rpg::rpg_social_clanresult(b, sizeof(b), NULL); result(b); });
    ICOMMAND(rpgsocial_clanresultok, "", (), { int ok = 0; rpg::rpg_social_clanresult(NULL, 0, &ok); intret(ok); });
    ICOMMAND(rpgsocial_tab, "", (), { intret(rpg::rpg_social_tab()); });
    ICOMMAND(rpgsocial_mode, "", (), { intret(rpg::rpg_social_mode()); });
    ICOMMAND(rpgsocial_showoff, "", (), { intret(rpg::rpg_social_showoff() ? 1 : 0); });
    ICOMMAND(rpgsocial_control, "", (), { intret(rpg::rpg_social_control() ? 1 : 0); });
    ICOMMAND(rpgsocial_info, "", (), { intret(rpg::rpg_social_info() ? 1 : 0); });
    ICOMMAND(rpgsocial_sel, "", (), { intret(rpg::rpg_social_sel()); });
    ICOMMAND(rpgsocial_ranksel, "", (), { intret(rpg::rpg_social_rank_sel()); });
    // Clan header by field: 0 name, 1 tag, 2 leader, 3 motd, 4 info,
    // 5 member count, 6 online count, 7 my privilege bits.
    ICOMMAND(rpgsocial_claninfo, "i", (int *f), {
        char n[64]; char t[32]; char l[64]; char m[129]; char inf[121]; int c; int o; int p;
        rpg::rpg_social_claninfo(n, sizeof(n), t, sizeof(t), l, sizeof(l), m, sizeof(m), inf, sizeof(inf), &c, &o, &p);
        switch(*f)
        {
            case 0: result(n); break;
            case 1: result(t); break;
            case 2: result(l); break;
            case 3: result(m); break;
            case 4: result(inf); break;
            case 5: intret(c); break;
            case 6: intret(o); break;
            case 7: intret(p); break;
            default: result(""); break;
        }
    });
    ICOMMAND(rpgsocial_rows, "i", (int *tab), { intret(rpg::rpg_social_rows(*tab)); });
    ICOMMAND(rpgsocial_row, "ii", (int *tab, int *row), {
        char b[256]; rpg::rpg_social_row(*tab, *row, b, sizeof(b)); result(b);
    });
    ICOMMAND(rpgsocial_rowheader, "i", (int *tab), {
        char b[128]; rpg::rpg_social_rowheader(*tab, b, sizeof(b)); result(b);
    });
    ICOMMAND(rpgsocial_cell, "iii", (int *tab, int *row, int *col), {
        char b[256]; rpg::rpg_social_cell(*tab, *row, *col, b, sizeof(b)); result(b);
    });
    // Unignore by ignore-list row (index baked into the button action at
    // GUI build time — the name/kind are read from the cache at click time).
    ICOMMAND(rpgsocial_unignore, "i", (int *row), {
        char name[64]; char kind[16];
        rpg::rpg_social_ignorecell(*row, 0, name, sizeof(name));
        rpg::rpg_social_ignorecell(*row, 1, kind, sizeof(kind));
        if(!name[0]) { conoutf("rpgsocial_unignore: no such row"); return; }
        string cmd;
        formatstring(cmd)("/%s %s", !strcmp(kind, "muted") ? "mute" : "block", name);
        addmsg(N_TEXT, "rcs", player1, cmd);
    });
    // Selected-row details by field: 0 name, 1 rank index, 2 rank name,
    // 3 online, 4 level, 5 class, 6 zone, 7 last seen, 8 note, 9 officer note.
    ICOMMAND(rpgsocial_selinfo, "i", (int *f), {
        char n[64]; char rn[32]; char cls[32]; char zone[64]; char last[32]; char note[32]; char onote[32];
        int rank; int online; int level;
        rpg::rpg_social_selinfo(n, sizeof(n), &rank, rn, sizeof(rn), &online, &level, cls, sizeof(cls), zone, sizeof(zone), last, sizeof(last), note, sizeof(note), onote, sizeof(onote));
        switch(*f)
        {
            case 0: result(n); break;
            case 1: intret(rank); break;
            case 2: result(rn); break;
            case 3: intret(online); break;
            case 4: intret(level); break;
            case 5: result(cls); break;
            case 6: result(zone); break;
            case 7: result(last); break;
            case 8: result(note); break;
            case 9: result(onote); break;
            default: result(""); break;
        }
    });
    ICOMMAND(rpgsocial_can, "i", (int *priv), { intret(rpg::rpg_social_can(*priv) ? 1 : 0); });
    ICOMMAND(rpgsocial_rankrows, "", (), { intret(rpg::rpg_social_rankrows()); });
    ICOMMAND(rpgsocial_rankcell, "ii", (int *row, int *col), {
        char b[64]; rpg::rpg_social_rankcell(*row, *col, b, sizeof(b)); result(b);
    });
    ICOMMAND(rpgsocial_rankprivs_sel, "", (), { intret(rpg::rpg_social_rankprivs_sel()); });
    ICOMMAND(rpgsocial_logrows, "", (), { intret(rpg::rpg_social_logrows()); });
    ICOMMAND(rpgsocial_logline, "i", (int *i), {
        char b[256]; rpg::rpg_social_logline(*i, b, sizeof(b)); result(b);
    });
    ICOMMAND(rpgsocial_ignorerows, "", (), { intret(rpg::rpg_social_ignorerows()); });
    ICOMMAND(rpgsocial_ignorecell, "ii", (int *row, int *col), {
        char b[64]; rpg::rpg_social_ignorecell(*row, *col, b, sizeof(b)); result(b);
    });
    // TEST-ONLY (harness, .148): inject a SOCSYNC packet through the REAL
    // parsemessages() receive path (same idiom as rpgtestchatrecv), then
    // dump the parsed cache. Payload uses '|' between fields and ';'
    // between lines (the -x script cannot carry \x1f/\n bytes); the probe
    // translates them and sends clear + <200-char chunks, exactly like the
    // server does, so the chunk protocol itself is exercised.
    void parsemessages(int cn, fpsent *d, ucharbuf &p); // defined below
    ICOMMAND(rpgtestsocial, "is", (int *kind, char *s),
    {
        if(!s || !s[0]) { conoutf("rpgtestsocial: usage: rpgtestsocial <kind 0..5> <payload, | fields, ; lines>"); return; }
        char payload[1024]; copystring(payload, s, sizeof(payload));
        for(int i = 0; payload[i]; i++) { if(payload[i] == '|') payload[i] = '\x1f'; else if(payload[i] == ';') payload[i] = '\n'; }
        static uchar buf[512];
        { // clear packet
            ucharbuf p(buf, sizeof(buf));
            putint(p, N_RPG_SOCSYNC); putint(p, *kind); sendstring("", p);
            ucharbuf q(buf, p.length()); parsemessages(-1, NULL, q);
        }
        string out; out[0] = '\0';
        const char *cur = payload;
        while(cur && *cur)
        {
            const char *nl = strchr(cur, '\n');
            int linelen = nl ? (int)(nl - cur) : (int)strlen(cur);
            if(out[0] && (int)strlen(out) + 1 + linelen > 200)
            {
                ucharbuf p(buf, sizeof(buf));
                putint(p, N_RPG_SOCSYNC); putint(p, *kind); sendstring(out, p);
                ucharbuf q(buf, p.length()); parsemessages(-1, NULL, q);
                out[0] = '\0';
            }
            if(out[0]) concatstring(out, "\n");
            int olen = (int)strlen(out);
            if(olen + linelen < (int)sizeof(out)) { memcpy(out + olen, cur, linelen); out[olen + linelen] = '\0'; }
            cur = nl ? nl + 1 : NULL;
        }
        if(out[0])
        {
            ucharbuf p(buf, sizeof(buf));
            putint(p, N_RPG_SOCSYNC); putint(p, *kind); sendstring(out, p);
            ucharbuf q(buf, p.length()); parsemessages(-1, NULL, q);
        }
        conoutf("rpgtestsocial: kind %d injected", *kind);
        rpg::rpg_social_dump();
    });
    ICOMMAND(rpgtestsocialdump, "", (), { rpg::rpg_social_dump(); });
    // --- TEST-ONLY scaffolding (mouse & targeting v1 harness) ---
    // The headless harness cannot move the OS pointer, so these drive the same
    // code paths the real input takes: rpgtestdelta exercises game::cursormove
    // (the exact function the engine event loop calls), rpgtestsnap projects
    // the nearest live monster to screen space and parks the cursor on it so
    // rpgclick runs the genuine raycast pick, and rpgtestmouselook exposes the
    // mouse-look gate for both map kinds.
    ICOMMAND(rpgtestdelta, "ii", (int *dx, int *dy), cursormove(*dx, *dy));
    // TEST-ONLY (harness): drive engine mousemove() - the exact function the
    // SDL event loop calls for pointer motion - because XTEST pointer warps
    // never reach SDL relative mode under Xvfb (measured: cursor frozen).
    // Exercises the real allowmouselook() gate: no-op in RPG play mode, live
    // in edit mode (the Oct 20 edit-camera proof).
    ICOMMAND(rpgtestmousemove, "ii", (int *dx, int *dy), mousemove(*dx, *dy)); // renamed Dec 30: duplicate rpgtestlook registration shadowed the absolute yaw/pitch harness command in shipped .228 (yaw stuck)
    ICOMMAND(rpgcursorpos, "", (),
    {
        float cx = 0; float cy = 0; rpg::cursorget(cx, cy);
        conoutf("rpgtest: cursorpos %.0f %.0f", cx, cy);
    });
    ICOMMAND(rpgtestmouselook, "", (), conoutf("rpgtest: allowmouselook=%d (map %s)", allowmouselook() ? 1 : 0, getclientmap()));
    ICOMMAND(rpgtestbinds, "", (),
    {
        char *b1 = executestr("getbind MOUSE1"); char *b2 = executestr("getbind MOUSE2");
        conoutf("rpgtest: MOUSE1=[%s] MOUSE2=[%s]", b1 ? b1 : "(none)", b2 ? b2 : "(none)");
        delete[] b1; delete[] b2;
    });
    static int rpg_snapok = 0;
    static int rpg_snapwait_until = 0;
    static bool rpg_dosnap()
    {
        rpg_snapok = 0;
        if(!rpg::mapactive(getclientmap()) || !player1 || !camera1) return false;
        fpsent *best = NULL; float bestd = 1e16f;
        loopv(clients)
        {
            fpsent *d = clients[i];
            if(!d || d == player1 || d->ai.type != ai::AI_TYPE_MONSTER || d->state != CS_ALIVE) continue;
            float dist = d->o.dist(player1->o);
            if(dist < bestd) { best = d; bestd = dist; }
        }
        if(!best) { conoutf("rpgtestsnap: no live monster"); return false; }
        vec p = best->feetpos(); p.z += rpg_visualheight(best)*0.55f;
        vec4 in; in.x = p.x; in.y = p.y; in.z = p.z; in.w = 1.0f;
        vec4 v; mvmatrix.transform(in, v);
        if(v.z >= -2.0f) { conoutf("rpgtestsnap: '%s' behind camera, not snapping", best->name); return false; }
        vec4 c; mvpmatrix.transform(in, c);
        if(c.w == 0) return false;
        int w = 0; int h = 0; rpg_screenwh(w, h);
        float nx = c.x/c.w; float ny = c.y/c.w;
        float sx = (nx*0.5f + 0.5f)*w; float sy = (0.5f - ny*0.5f)*h;
        rpg::cursorset(sx, sy);
        conoutf("rpgtestsnap: cursor -> %.0f,%.0f on '%s' (mon o=%.0f,%.0f,%.0f cam=%.0f,%.0f,%.0f yaw=%.0f player=%.0f,%.0f,%.0f pyaw=%.0f)",
            sx, sy, best->name, best->o.x, best->o.y, best->o.z, camera1->o.x, camera1->o.y, camera1->o.z,
            camera1->yaw, player1->o.x, player1->o.y, player1->o.z, player1->yaw);
        // deep pick diagnostic: rebuild the ray and test the monster + world explicitly
        {
            vec4 dscr; dscr.x = 2.0f*sx/w - 1.0f; dscr.y = 1.0f - 2.0f*sy/h; dscr.z = 0.0f; dscr.w = 1.0f;
            vec dwp = invmvpmatrix.perspectivetransform(dscr);
            vec ddir = vec(dwp).sub(camera1->o); ddir.normalize();
            vec dhit; float dworld = raycubepos(camera1->o, ddir, dhit, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
            float ddist = -2; bool dh = rpg_pickintersect(best, camera1->o, vec(ddir).mul(1024.0f).add(camera1->o), ddist);
            conoutf("rpgtestsnap: diag dir=%.2f,%.2f,%.2f worldd=%.1f inthit=%d intdist=%.1f cyl r=%.1f eye=%.1f above=%.1f",
                ddir.x, ddir.y, ddir.z, dworld, dh ? 1 : 0, ddist, best->radius, best->eyeheight, best->aboveeye);
        }
        {
            vec off = vec(best->o).sub(camera1->o);
            conoutf("rpgtestsnap: basis camdir=%.2f,%.2f,%.2f camright=%.2f,%.2f,%.2f off=%.1f,%.1f,%.1f fwd=%.1f right=%.1f",
                camdir.x, camdir.y, camdir.z, camright.x, camright.y, camright.z,
                off.x, off.y, off.z, off.dot(camdir), off.dot(camright));
        }
        rpgpickresult verify = rpg_pick(sx, sy, w, h);
        conoutf("rpgtestsnap: verify pick kind=%d %s", verify.kind, verify.mon ? verify.mon->name : "(none)");
        rpg_snapok = (verify.kind == 2) ? 1 : 0;
        return verify.kind == 2;
    }
    ICOMMAND(rpgtestsnap, "", (), rpg_dosnap(););
    ICOMMAND(rpgtestsnapok, "", (), intret(rpg_snapok));
    static int rpg_snapclick_btn = -1;
    ICOMMAND(rpgtestsnapwait, "", (), { rpg_snapok = 0; rpg_snapclick_btn = -1; rpg_snapwait_until = totalmillis + 15000; conoutf("rpgtestsnapwait: tracking monster each frame for 15s"); });
    ICOMMAND(rpgtestsnapstop, "", (), { rpg_snapwait_until = 0; rpg_snapclick_btn = -1; conoutf("rpgtestsnapwait: stopped"); });
    static string rpg_shotarm;
    ICOMMAND(rpgtestsnapshot, "s", (char *n), { copystring(rpg_shotarm, n); conoutf("rpgtestsnapshot: armed '%s'", n); });
    ICOMMAND(rpgtestshottaken, "", (), intret(rpg_shotarm[0] ? 0 : 1));
    ICOMMAND(rpgtestsnapclick, "i", (int *b), { rpg_snapok = 0; rpg_snapclick_btn = *b; rpg_snapwait_until = totalmillis + 15000; conoutf("rpgtestsnapclick: snap+click(%d)", *b); });
    ICOMMAND(rpgtestcursorset, "ii", (int *x, int *y), rpg::cursorset(float(*x), float(*y)););
    // TEST-ONLY (harness): prove chat tab clicks switch through the REAL click
    // path. Reads the recorded rpg_chattabs[i] rect (fps.cpp), parks the free
    // cursor on its center (virtual -> screen px), and fires rpg_doclick(0)
    // exactly as the fixed MOUSE1 bind does. Prints rpg_chattab before/after.
    // Needs rpg_testforce=1, a live player1, and a frame where drawrpgchat has
    // recorded the rects (chatboxactive() is true under rpg_testforce).
    bool rpg_chattabrect(int i, float *r); // fps.cpp
    int rpg_chattabval();                 // fps.cpp
    ICOMMAND(rpgtesttabclick, "i", (int *i),
    {
        float r[4];
        int before = rpg_chattabval();
        if(!rpg_chattabrect(*i, r)) { conoutf("rpgtesttabclick: bad tab index %d", *i); return; }
        if(r[2] <= r[0] || r[3] <= r[1])
        {
            conoutf("rpgtesttabclick: tab %d rect not recorded yet (drawrpgchat has not run)", *i);
            return;
        }
        int w = 0; int h = 0; rpg_screenwh(w, h);
        if(h <= 0) { conoutf("rpgtesttabclick: no window"); return; }
        float cx = (r[0] + r[2])*0.5f; float cy = (r[1] + r[3])*0.5f; // virtual center
        float sx = cx*h/hudvirtualheight(h); float sy = cy*h/hudvirtualheight(h); // -> screen px
        rpg::cursorset(sx, sy);
        rpg_doclick(0);
        inputcommand(NULL, NULL, NULL, NULL); // click-to-open (Phase 2) leaves the chat input open; close it so later harness steps keep the console
        int after = rpg_chattabval();
        conoutf("rpgtesttabclick: tab %d center virtual (%.0f,%.0f) -> screen (%.0f,%.0f); rpg_chattab %d -> %d %s",
            *i, cx, cy, sx, sy, before, after, after == *i ? "OK" : "NO-SWITCH");
    });
    // TEST-ONLY (harness): prove radar-button clicks through the REAL click
    // path. Reads the recorded radar rect (fps.cpp), parks the free cursor
    // on its center (virtual -> screen px), and fires rpg_doclick(0)
    // exactly as the MOUSE1 bind does. The console `rpgclick 0 1` CANNOT
    // do this: the compiler pops the extra arg and the D down-state is 0
    // with no key pressed, so it arrives as button=0,down=0 and no-ops.
    // Needs a live player1 and a frame where drawrpgradar has recorded the
    // rects. Index: 0=char, 1=bag, 2=craft, 3=social, 4=zoomin, 5=zoomout.
    bool rpg_radarrect(int i, float *r); // fps.cpp
    ICOMMAND(rpgtestradarclick, "i", (int *i),
    {
        float r[4];
        if(!rpg_radarrect(*i, r)) { conoutf("rpgtestradarclick: radar %d rect not recorded yet (drawrpgradar has not run)", *i); return; }
        if(r[2] <= r[0] || r[3] <= r[1])
        {
            conoutf("rpgtestradarclick: radar %d rect empty", *i);
            return;
        }
        int w = 0; int h = 0; rpg_screenwh(w, h);
        if(h <= 0) { conoutf("rpgtestradarclick: no window"); return; }
        float cx = (r[0] + r[2])*0.5f; float cy = (r[1] + r[3])*0.5f; // virtual center
        float sx = cx*h/hudvirtualheight(h); float sy = cy*h/hudvirtualheight(h); // -> screen px
        rpg::cursorset(sx, sy);
        rpg_doclick(0);
        conoutf("rpgtestradarclick: radar %d center virtual (%.0f,%.0f) -> screen (%.0f,%.0f); doclick fired", *i, cx, cy, sx, sy);
    });
    ICOMMAND(rpgteststats, "", (), { int l = 0; int x = 0; rpg::getclientstats(l, x); conoutf("rpgteststats: level=%d xp=%d", l, x); });

    void parsemessages(int cn, fpsent *d, ucharbuf &p); // defined below
    static bool rpg_chatslash(char *text); // defined below (slash parser)
    // TEST-ONLY (harness, WoW chat Phase 3): send-path probe. Runs a literal
    // line through the REAL slash parser (rpg_chatslash — the same function
    // toserver()/sayteam()/sayclan() call after the gate + throttle) and,
    // for plain text, the same echo + N_TEXT send toserver() does. NOTE:
    // a sleep-timer callback is NOT a hardware event, so calling toserver()
    // itself here would hit the sandbox gate and send nothing (run 1 proved
    // exactly that: every timer send was blocked, gate working as designed).
    // The probe therefore calls the parser directly — gate + throttle are
    // the pre-existing Phase 1 code and are only exercisable from real key
    // / console input (hline::run, hardware-wrapped). Reports the active
    // tab before/after; the server's answers (e.g. /w to an offline name)
    // come back as System-tab lines.
    ICOMMAND(rpgtestchatsend, "C", (char *s),
    {
        if(!s || !s[0]) { conoutf("rpgtestchatsend: usage: rpgtestchatsend <line>"); return; }
        int tabbefore = rpg_chattabval();
        bool handled = rpg_chatslash(s);
        if(!handled)
        {
            addmsg(N_RPG_CHAT, "riss", CHAT_MSG_SAY, "", s); // typed, server copy echoes
        }
        conoutf("rpgtestchatsend: [%s] handled=%d tab %d -> %d (parser probe: no hardware gate, no throttle)", s, handled ? 1 : 0, tabbefore, rpg_chattabval());
    });

    // TEST-ONLY (harness, WoW chat Phase 3): receive-path probe. Builds a
    // minimal server packet for one chat event and runs it through the REAL
    // parsemessages() receive path (parse + CHAT_MSG_* routing + tab), then
    // dumps the tab it should have landed in. Sender cn is player1 (the
    // only client that resolves in a single-client harness). kind: 0 SAY
    // direct (N_TEXT + cn, the RPG relay format), 1 SAY wrapped (N_CLIENT,
    // the stock format), 2 GUILD (N_RPG_CLANCHAT), 3 WHISPER in,
    // 4 WHISPER inform, 5 SYSTEM (N_RPG_QMSG).
    ICOMMAND(rpgtestchatrecv, "i", (int *kind),
    {
        if(!player1) { conoutf("rpgtestchatrecv: no player1"); return; }
        int scn = player1->clientnum;
        static uchar buf[512];
        ucharbuf p(buf, sizeof(buf));
        int tab = -1;
        switch(*kind)
        {
            case 0: putint(p, N_TEXT); putint(p, scn); sendstring("harness world probe", p); tab = RPG_CHAT_WORLD; break;
            case 1:
            {
                // stock format: the message wrapped in N_CLIENT with the sender cn
                uchar inner[256]; ucharbuf q(inner, sizeof(inner));
                putint(q, N_TEXT); sendstring("harness world probe (wrapped)", q);
                putint(p, N_CLIENT); putint(p, scn); putuint(p, q.length()); p.put(inner, q.length());
                tab = RPG_CHAT_WORLD;
                break;
            }
            case 2: putint(p, N_RPG_CLANCHAT); putint(p, scn); sendstring("TAG", p); sendstring("harness clan probe", p); tab = RPG_CHAT_CLAN; break;
            case 3: putint(p, N_RPG_WHISPER); putint(p, scn); sendstring("harness whisper probe", p); putint(p, 0); tab = RPG_CHAT_WHISPER; break;
            case 4: putint(p, N_RPG_WHISPER); putint(p, scn); sendstring("harness whisper-inform probe", p); putint(p, 1); tab = RPG_CHAT_WHISPER; break;
            case 5: putint(p, N_RPG_QMSG); sendstring("harness system probe", p); tab = RPG_CHAT_SYSTEM; break;
            // Chat Phase B typed kinds 6..10: SAY/GUILD/WHISPER/INFORM/SYSTEM
            case 6: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_SAY); putint(p, scn); sendstring("", p); sendstring("harness typed world probe", p); putint(p, 0); tab = RPG_CHAT_WORLD; break;
            case 7: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_GUILD); putint(p, scn); sendstring("TAG", p); sendstring("harness typed clan probe", p); putint(p, 0); tab = RPG_CHAT_CLAN; break;
            case 8: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_WHISPER); putint(p, scn); sendstring("", p); sendstring("harness typed whisper probe", p); putint(p, 0); tab = RPG_CHAT_WHISPER; break;
            case 9: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_WHISPER_INFORM); putint(p, scn); sendstring("", p); sendstring("harness typed whisper-inform probe", p); putint(p, 1); tab = RPG_CHAT_WHISPER; break;
            case 10: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_SYSTEM); putint(p, -1); sendstring("", p); sendstring("harness typed system probe", p); putint(p, 0); tab = RPG_CHAT_SYSTEM; break;
            case 11: putint(p, N_RPG_CHAT); putint(p, CHAT_MSG_PARTY); putint(p, scn); sendstring("", p); sendstring("harness typed party probe", p); putint(p, 0); tab = RPG_CHAT_PARTY; break;
            default: conoutf("rpgtestchatrecv: unknown kind %d (0..11)", *kind); return;
        }
        ucharbuf q(buf, p.length());
        parsemessages(-1, NULL, q);
        conoutf("rpgtestchatrecv: kind %d parsed, expect tab %d", *kind, tab);
        if(tab >= 0) rpg_chatdump(tab);
    });
    ICOMMAND(rpgtestchatdump, "i", (int *tab), { rpg_chatdump(*tab); });
    // Target-frame queries for the HUD (never authoritative)
    ICOMMAND(rpgtargetname, "", (), { fpsent *d = rpg_selmon(); result(d ? d->name : ""); });
    ICOMMAND(rpgtargethp, "", (), { fpsent *d = rpg_selmon(); intret(d ? d->health : 0); });
    ICOMMAND(rpgtargetmaxhp, "", (), { fpsent *d = rpg_selmon(); intret(d ? d->maxhealth : 0); });

    static int rpg_testforcerange = 0; // TEST-ONLY: bypass auto-attack client range check
    ICOMMAND(rpgtestsetxp, "i", (int *v), { rpg::setclientxp(*v); conoutf("rpgtestsetxp: %d", *v); });
    ICOMMAND(rpgtestforcerange, "i", (int *v), { rpg_testforcerange = *v ? 1 : 0; conoutf("rpgtestforcerange: %s", rpg_testforcerange ? "ON" : "OFF"); });
    // CLEANUP item 4: which cursor an NPC shows. Driven by the client quest
    // cache (server-synced; display only - the server re-validates on talk).
    // Maren (npc 0) is the chain giver: "?" while she has a quest to offer,
    // "!" when the active quest can be turned in to her. Tomas (npc 1) only
    // matters during the errand: "!" while you carry the tonic to him.
    static int rpg_potioncount()
    {
        rpg::itemstack inv[64];
        int n = 0, eq[rpg::SLOT_COUNT];
        if(!rpg::getclientinv(inv, 64, n, eq)) return 0;
        int pi = rpg::finditem("health_potion");
        if(pi < 0) return 0;
        int c = 0;
        loopi(n) if(inv[i].item == pi) c += inv[i].count;
        return c;
    }

    static int rpg_npchover(int npci)
    {
        // quest engine v2 hover states (display only)
        if(npci == 0) // Elder Maren
        {
            int qid = 0, st = -1, kills = 0, need = 0;
            bool active = rpg::getclientquest(qid, st, kills, need);
            if(active)
            {
                const rpg::questdef *qd = rpg::questdefbyid(qid);
                if(qd && qd->giver == 0)
                {
                    if(qid == 5) return rpg_potioncount() == 0 ? rpg::RPG_HOVER_QUEST : rpg::RPG_HOVER_DEFAULT; // a replacement tonic waits
                    return (need > 0 && kills >= need) ? rpg::RPG_HOVER_TURNIN : rpg::RPG_HOVER_DEFAULT;
                }
            }
            // she has work when any of her quests is unstarted
            int nq = rpg::questdefcount();
            loopi(nq)
            {
                const rpg::questdef *qd = rpg::questdefbyindex(i);
                if(qd && qd->giver == 0 && rpg::clientqueststate(qd->qid) <= 0) return rpg::RPG_HOVER_QUEST;
            }
            return rpg::RPG_HOVER_DEFAULT;
        }
        if(npci == 1) // Tomas
        {
            if(rpg::clientqueststate(5) == 1 && rpg_potioncount() > 0) return rpg::RPG_HOVER_TURNIN;
            return rpg::RPG_HOVER_DEFAULT;
        }
        if(npci == 2) // Corvin
        {
            if(rpg::clientqueststate(4) == 1) return rpg::RPG_HOVER_QUEST; // waiting for the letter
            return rpg::RPG_HOVER_DEFAULT;
        }
        if(npci == 6) // Call to Arms board (Nov 18, Note 193): it is a
        // questgiver (quests 9-11) but had no hover case, so it never showed
        // the quest ! / turn-in ? icon like the other quest givers. Mirror
        // the Maren case: turn-in when the active board quest is complete,
        // quest ! when any board quest is unstarted.
        {
            int qid = 0, st = -1, kills = 0, need = 0;
            if(rpg::getclientquest(qid, st, kills, need))
            {
                const rpg::questdef *qd = rpg::questdefbyid(qid);
                if(qd && qd->giver == 6 && need > 0 && kills >= need) return rpg::RPG_HOVER_TURNIN;
            }
            int nq = rpg::questdefcount();
            loopi(nq)
            {
                const rpg::questdef *qd = rpg::questdefbyindex(i);
                if(qd && qd->giver == 6 && rpg::clientqueststate(qd->qid) <= 0) return rpg::RPG_HOVER_QUEST;
            }
            return rpg::RPG_HOVER_DEFAULT;
        }
        return rpg::RPG_HOVER_DEFAULT;
    }

    // Per-frame targeting maintenance. Called from updateworld() on RPG maps.
    void updatetargeting()
    {
        if(rpg_snapwait_until && rpg::mapactive(getclientmap()))
        {
            if(totalmillis >= rpg_snapwait_until) { rpg_snapwait_until = 0; rpg_snapclick_btn = -1; conoutf("rpgtestsnapwait: timed out"); }
            else if(rpg_dosnap())
            {
                if(rpg_shotarm[0]) { conoutf("rpgtestsnapshot: taking '%s'", rpg_shotarm); defformatstring(cmd)("screenshot %s", rpg_shotarm); rpg_shotarm[0] = '\0'; executestr(cmd); }
                if(rpg_snapclick_btn >= 0)
                {
                    int b = rpg_snapclick_btn;
                    rpg_snapclick_btn = -1; rpg_snapwait_until = 0;
                    conoutf("rpgtestsnapclick: snapped, clicking %d", b);
                    rpg_doclick(b);
                }
                else if(!rpg_snapok) { rpg_snapok = 1; conoutf("rpgtestsnapwait: tracking"); }
            }
        }
        if((!rpg_testforce && !rpg::mapactive(getclientmap())) || !player1) return;
        // Walk-away auto-close (Nov 3, Ed): a vendor or dialogue window
        // closes when the player walks past talk range (16u horizontal)
        // from its NPC. Gated on the window actually being open
        // (guishowing), never on a flag alone, so a stale flag after an
        // Esc/X close can never close another window. Each close mirrors
        // its manual button: dialogue notifies the server (RESPOND -1)
        // and pops one window; vendor resets at-vendor and clears all.
        if(player1->state == CS_ALIVE)
        {
            const rpg::npcdef *anchor = NULL;
            int anchoridx = -1;
            bool closedlg = false, closevendor = false;
            if(rpg_dlg_open && rpg_dlg_npcidx >= 0 && guishowing("rpgdialog")) { anchoridx = rpg_dlg_npcidx; anchor = rpg::npcat(anchoridx); closedlg = anchor != NULL; }
            else if(guishowing("rpgvendor_pvp")) { anchoridx = rpg::npcindexbyid("blasque"); anchor = rpg::npcat(anchoridx); closevendor = anchor != NULL; }
            else if(guishowing("rpgvendor")) { anchoridx = rpg::npcindexbyid("glimmer"); anchor = rpg::npcat(anchoridx); closevendor = anchor != NULL; }
            if(anchor)
            {
                float ax = anchor->x, ay = anchor->y, az = anchor->z, ayaw = anchor->yaw; bool amoving = false;
                rpg::npcpos(anchoridx, ax, ay, az, ayaw, amoving); // patrol live pos (Dec 16)
                float dx = player1->o.x - ax, dy = player1->o.y - ay;
                if(dx*dx + dy*dy > 36.0f*36.0f)
                {
                    if(closedlg) { addmsg(N_RPG_RESPOND, "ri", -1); rpg_dlg_open = false; rpg_dlg_npcidx = -1; cleargui(1); }
                    else if(closevendor) { executestr("rpg_atvendor = 0"); cleargui(0); } // 0 = whole stack, like the bare Close Shop button
                }
            }
        }
        // Social window heartbeat (v0.1.148-test, Ed Nov 25): while any
        // social window is open, re-request all social data every 15s so
        // the lists stay fresh with no Refresh button. Gated on guishowing
        // (never a flag alone), same pattern as the walk-away auto-close
        // above. The timer resets when the windows close, so no polling
        // ever happens while closed; the first beat lands a full 15s
        // after opening. Six tiny messages (roster/friends/who/log/ranks/
        // ignore) per beat; the server side is a handful of small SQLite
        // reads, so the load is negligible even with many players online.
        static int rpg_social_lastbeat = 0;
        if(guishowing("rpgsocial") || guishowing("rpgclancontrol") || guishowing("rpgclaninfo"))
        {
            if(!rpg_social_lastbeat) rpg_social_lastbeat = totalmillis;
            else if(totalmillis - rpg_social_lastbeat >= 15000)
            {
                rpg_social_lastbeat = totalmillis;
                addmsg(N_RPG_SOCREQ, "ris", SOC_ROSTER, "");
                addmsg(N_RPG_SOCREQ, "ris", SOC_FRIENDS, "");
                addmsg(N_RPG_SOCREQ, "ris", SOC_WHO, "");
                addmsg(N_RPG_SOCREQ, "ris", SOC_LOG, "");
                addmsg(N_RPG_SOCREQ, "ris", SOC_RANKS, "");
                addmsg(N_RPG_SOCREQ, "ris", SOC_IGNORE, "");
            }
        }
        else rpg_social_lastbeat = 0;
        updateprojectilefx(); // projectile spell visuals (no-op when none)
        updateaoefx(); // Magi AoE visuals: zone particles + fallback expiry (no-op when none)
        rpg_updateplacing(); // Magi AoE placing: refresh the clamped ground point (no-op when not placing)
        int w, h; rpg_screenwh(w, h);
        if(w <= 0 || h <= 0) return;
        float cx, cy; rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h); rpg::cursorget(cx, cy);

        // hover state (real pick every frame; logs transitions only)
        // DIAGNOSTIC (v0.1.64): hovChanged tracks whether the hover state
        // changed this frame. The .63 log ended after a hover change with a
        // bare "[" — the crash is in the frame code after the hover, in a path
        // with no diagnostics. The "targeting done" line at the end of this
        // function proves updatetargeting() ran to completion on such a frame.
        bool hovChanged = false;
        rpgpickresult pk = rpg_pick(cx, cy, w, h);
        int hov = rpg::RPG_HOVER_DEFAULT;
        if(pk.kind == 2) hov = rpg::RPG_HOVER_HOSTILE;
        else if(pk.kind == 1) hov = rpg::RPG_HOVER_LOOT;
        else if(pk.kind == 3 && pk.npci >= 0) hov = rpg_npchover(pk.npci);
        if(hov != rpg::hoverstate())
        {
            rpg::sethoverstate(hov);
            hovChanged = true;
            conoutf("rpg: hover %s", hov == rpg::RPG_HOVER_HOSTILE ? "hostile" : (hov == rpg::RPG_HOVER_LOOT ? "loot" : (hov == rpg::RPG_HOVER_QUEST ? "quest" : (hov == rpg::RPG_HOVER_TURNIN ? "turnin" : "default"))));
        }

        // selection validity: target died or left -> deselect, stop auto-attack
        fpsent *sel = rpg_selmon();
        if(rpg::selectedtarget() >= 0 && !sel)
        {
            conoutf("rpg: target lost, deselecting");
            rpg::selecttarget(-1); rpg::setautoattack(false);
            return;
        }
        if(player1->state != CS_ALIVE)
        {
            if(rpg::autoattacking()) { rpg::setautoattack(false); conoutf("rpg: auto-attack stopped (you died)"); }
            return;
        }

        // --- Playtest fix (Oct 19; stutter fixed Oct 20): A/D turning ---
        // TURN IS STATE-DRIVEN: the held-key flags (k_left/k_right, maintained
        // by the engine's left/right commands) are read every frame and the yaw
        // is integrated with frametime, so rotation starts on the first frame
        // and stays continuous while held. The original code consumed
        // player1->strafe, which is only written by key press/release EVENTS:
        // with in-engine key repeat disabled, a held key re-fires 'left' only
        // via OS key repeats — one twitch on press, a ~500ms hitch (the OS
        // repeat delay), then steppy repeat-rate rotation. That was the
        // reported start stutter. Held-state integration removes it.
        // A/D (strafe keys) rotate the follow camera on world maps; the
        // character follows through the facing sync below, so W walks the
        // new heading. The strafe slide is consumed (no sideways drift).
        // Battleground maps are untouched (mouse-look owns the camera there).
        int turndir = (player1->k_left ? 1 : 0) - (player1->k_right ? 1 : 0);
        if(turndir)
        {
            camera1->yaw -= turndir * rpg_turnrate * (curtime/1000.0f);
            while(camera1->yaw < 0.0f) camera1->yaw += 360.0f;
            while(camera1->yaw >= 360.0f) camera1->yaw -= 360.0f;
        }
        if(player1->strafe) player1->strafe = 0;
        // Right-drag camera pitch: once past the drag threshold the
        // cursor is pinned to the press point (it can't wander off) and each
        // frame's fresh mouse delta pitches the camera (speed-following).
        if(rpg_rmbheld)
        {
            float cx = 0, cy = 0; rpg::cursorget(cx, cy);
            if(!rpg_rmbdrag)
            {
                if(fabsf(cx - rpg_rmbpx) > RPG_RMB_DRAGPX || fabsf(cy - rpg_rmbpy) > RPG_RMB_DRAGPX)
                {
                    rpg_rmbdrag = true;
                    rpg_rmblx = cx; rpg_rmbly = cy;
                    conoutf("rpg: pitching camera (right-drag)");
                }
            }
            else
            {
                float dy = cy - rpg_rmbly;
                // CLEANUP item 7: horizontal drag no longer steers the
                // camera (it fought the A/D turn keys); right-drag is
                // pitch-only. A/D turning and wheel zoom are unchanged.
                // Vertical drag pitches the view, stock mouse feel: drag up
                // (dy < 0) looks up, exactly like the stock mousemove path.
                rpg_campitch = clamp(rpg_campitch - dy * RPG_RMB_STEERSENS, RPG_CAM_PITCH_MIN, RPG_CAM_PITCH_MAX);
                rpg::cursorset(rpg_rmbpx, rpg_rmbpy);
                rpg_rmblx = rpg_rmbpx; rpg_rmbly = rpg_rmbpy;
            }
        }
        camera1->pitch = rpg_campitch; // follow-cam elevation, applied every frame (see rpg_campitch note)

        // Follow-camera facing (user design, Oct 19; reworked Dec 11,
        // .177 playtest): the character faces the camera's forward
        // direction (movement heading). SELECTION ALONE NEVER ROTATES
        // THE CHARACTER OR CAMERA: the old code steered player1->yaw to
        // the selected target every frame ("a selected target IS the
        // fight"), so merely selecting a mob locked facing onto it and
        // the camera felt wrong while moving. Target facing now happens
        // only inside the cast face-hold window (rpg_facetill, set by
        // rpg_facetarget/rpg_facepoint at the moment of an actual cast
        // or auto-attack swing) and only while standing still: moving
        // (or A/D turning) hands facing back to the movement/camera
        // heading immediately, even mid-hold, so the player can always
        // run away from a selected mob facing where they are going.
        bool rpg_targetdriven = false;
        {
            float hspeed = sqrtf(player1->vel.x*player1->vel.x + player1->vel.y*player1->vel.y);
            bool moving = hspeed > 1.0f || player1->move != 0;
            if(sel && !turndir && !moving && totalmillis < rpg_facetill)
            {
                vec delta(sel->o); delta.sub(player1->o); delta.z = 0;
                if(delta.magnitude() > 0.01f)
                {
                    float fyaw, fpitch;
                    vectoyawpitch(delta, fyaw, fpitch);
                    player1->yaw = rpg_steeryaw(player1->yaw, fyaw, rpg_faceturn * (curtime/1000.0f));
                    rpg_targetdriven = true;
                    // Camera (Dec 7, Note 5): targeting is SELECTION-ONLY.
                    // The camera is never steered to the target; it
                    // follows the PLAYER per rpg_camfollow below.
                }
            }
            if(!rpg_targetdriven && !rpg_testcamhold)
                player1->yaw = rpg_steeryaw(player1->yaw, camera1->yaw, rpg_faceturn * (curtime/1000.0f));
        }

        // Camera Following Style (Ed, Dec 7, Note 5; WoW cameraSmoothStyle):
        // the camera follows the PLAYER, never the target. It eases toward
        // the character's facing at the combat turn rate, gated by
        // rpg_camfollow: 0 Never (no recentring, the camera stays exactly
        // where the player left it until they move it with the mouse or
        // A/D), 1 Only when moving (default, the WoW default: recentre
        // only while the player is actually moving, by horizontal
        // velocity, so falling or jumping does not count), 2 Always
        // (recentre whenever the camera is off the character's facing).
        // Standing still and turning to face a target never moves the
        // camera, so a target running around the player can no longer
        // spin the view. A/D turning always wins: while A/D is held the
        // player is deliberately turning the camera, so the recentring
        // is skipped (it would otherwise fight the turn). Mouse-look
        // needs no guard: it writes camera1->yaw and player->yaw together,
        // so the two are already aligned after a mouse move.
        // Dec 7, Note 7: the .170 fix was incomplete — the camera STILL
        // followed the target until engage, then stopped. The direct
        // steer is gone, but the recentring below followed the target
        // INDIRECTLY: while a target is selected the character faces
        // the target (the face-target steer above), so easing the camera
        // toward the character's facing eased it toward the target. With
        // the default Only-when-moving it ran while Ed walked up to the
        // mob and stopped the moment he planted his feet to attack —
        // exactly the reported "follows until engage, then stops".
        // So the recentring is skipped only while the character's
        // facing is actually target-driven (rpg_targetdriven: inside a
        // cast face-hold, standing still). Dec 11 (.177 playtest):
        // selection alone no longer drives facing, so a selected target
        // must not block recentring either — the old !sel gate left the
        // camera un-recentred for as long as a mob stayed selected,
        // which read as the camera behaving weirdly around a selection.
        // The camera recentres behind the player per rpg_camfollow
        // whenever facing is the player's own; targeting is truly
        // selection-only and the camera never follows the target
        // before engage, during, or after.
        if(rpg_camfollow > 0 && !turndir && !rpg_targetdriven && !rpg_testcamhold && player1->state == CS_ALIVE)
        {
            bool recentre = rpg_camfollow == 2;
            if(!recentre && rpg_camfollow == 1)
            {
                float hspeed = sqrtf(player1->vel.x*player1->vel.x + player1->vel.y*player1->vel.y);
                recentre = hspeed > 1.0f;
            }
            if(recentre)
            {
                camera1->yaw = rpg_steeryaw(camera1->yaw, player1->yaw, rpg_faceturn * (curtime/1000.0f));
                while(camera1->yaw < 0.0f) camera1->yaw += 360.0f;
                while(camera1->yaw >= 360.0f) camera1->yaw -= 360.0f;
            }
        }

        // Zone music (Nov 18): switch the music when the player crosses
        // a zone boundary, so the change is immediate instead of waiting
        // for the current track to end. playASong picks the right track
        // for the zone (town = Old Tower Inn, forest = forest theme,
        // elsewhere = normal playlist). The zone starts at town because
        // the player spawns there, so the intro theme is not cut off on
        // the first frame. Bounds must match the isintown / isforest
        // ICOMMANDs in fps.cpp (town: X 1000-2400, Y 1800-2800;
        // forest: X 1000-2400, Y 2800-4096).
        // Nov 18 (.139, Notes 201/203): RPG map ONLY. rpg::mapactive is
        // true on battleground maps too (ctf/koth/tff), so this zone check
        // ran there as well, and the battleground's X/Y crossed the rpg_01
        // town/forest bounds as the player moved between forts, calling
        // playASong and restarting battleThemeA at every crossing. On a
        // battleground the theme must loop untouched for the whole match.
        if(!strcmp(getclientmap(), "rpg_01"))
        {
            static int rpg_zone = 1; // 0 = elsewhere, 1 = town, 2 = forest
            int nowzone = 0;
            if(player1->o.x >= 1000.0f && player1->o.x <= 2400.0f && player1->o.y >= 1800.0f && player1->o.y <= 2800.0f) nowzone = 1;
            else if(player1->o.x >= 1000.0f && player1->o.x <= 2400.0f && player1->o.y > 2800.0f && player1->o.y <= 4096.0f) nowzone = 2;
            if(nowzone != rpg_zone)
            {
                rpg_zone = nowzone;
                execute("playASong");
            }
        }

        // auto-attack: repeated slot-1 filler (v0.1.146: Quick Shot for
        // Ranger, Quick Slash for Warrior; Basic Attack (2) only as the
        // no-archetype fallback inside rpg_autoattackability) through the
        // real, server-validated cast path. Client-side pre-checks only
        // avoid chat spam; cooldown/mana/range/line-of-sight are enforced
        // by the server.
        // Out of range: HOLD in place (no teleport, no auto-path) and say so.
        if(rpg::autoattacking() && sel)
        {
            static int lasttry = 0, lastholdlog = 0;
            static bool washolding = false;
            if(totalmillis - lasttry >= 250)
            {
                lasttry = totalmillis;
                int aaid = rpg_autoattackability();
                const rpg::abilitydef &ab = rpg::ability(aaid);
                vec delta(sel->o); delta.sub(player1->o);
                bool inrange = rpg_testforcerange || delta.magnitude() <= ab.range; // TEST-ONLY
                if(!inrange)
                {
                    if(!washolding || totalmillis - lastholdlog > 5000)
                    {
                        conoutf("rpg: auto-attack holding - target out of range (%.0f > %.0f)", delta.magnitude(), ab.range);
                        lastholdlog = totalmillis;
                    }
                    washolding = true;
                }
                else if(rpg::cooldownleft(aaid, totalmillis) > 0) washolding = false;
                else
                {
                    int mana = 0, maxmana = 0;
                    rpg::getclientmana(mana, maxmana);
                    if(mana >= ab.manacost)
                    {
                        if(washolding) conoutf("rpg: auto-attack resumed");
                        washolding = false;
                        conoutf("rpg: auto-attack tick -> '%s' (hp %d/%d)", sel->name, sel->health, sel->maxhealth);
                        rpg_castability(aaid);
                    }
                    else if(!washolding || totalmillis - lastholdlog > 5000)
                    {
                        conoutf("rpg: auto-attack holding - waiting for mana");
                        lastholdlog = totalmillis; washolding = true;
                    }
                }
            }
        }
        // DIAGNOSTIC (v0.1.64): proves updatetargeting() ran to completion on
        // a frame where the hover changed. If the next log shows a hover line
        // without this line (and without an early-return log like "target
        // lost" or "auto-attack stopped"), the crash is inside this function
        // after the hover. If this line shows, the crash is after this
        // function returns (rendering or the server loop).
        if(hovChanged) { conoutf("rpg: frame: targeting done"); fflush(stdout); }
    }
    ICOMMAND(rpginventory, "", (), { addmsg(N_RPG_INVL, "r"); showgui("rpginv"); });
    // Dec 11 Lua inventory: the sync half of rpginventory, no panel
    // (rpgjournalreq precedent). The Lua panel opens itself.
    ICOMMAND(rpginvreq, "", (), { addmsg(N_RPG_INVL, "r"); });
    ICOMMAND(rpgcharacter, "", (), { addmsg(N_RPG_INVL, "r"); showgui("rpgchar"); });
    // Dec 11 Lua character sheet: the sync half of rpgcharacter, no
    // panel (rpgjournalreq/rpginvreq precedent). Lua opens itself.
    ICOMMAND(rpgcharreq, "", (), { addmsg(N_RPG_INVL, "r"); });
    // v0.1.23 vendor: buy/sell (server validates gold + ownership).
    ICOMMAND(rpgbuy, "s", (char *itemid), { if(!require_hardware_event("rpgbuy")) return; addmsg(N_RPG_BUY, "rs", itemid); });
    ICOMMAND(rpgsell, "s", (char *itemid), { if(!require_hardware_event("rpgsell")) return; addmsg(N_RPG_SELL, "rs", itemid); });
    ICOMMAND(rpgvendor, "", (), { addmsg(N_RPG_INVL, "r"); if(identexists("rpgvendoropen")) execute("rpgvendoropen"); else showgui("rpgvendor"); });
    // --- RPG: editor Phase 1 (Oct 24, 2026) - NPC placement tool (F7 in edit mode) ---
    // Client-only: the editor edits the LOCAL NPC table and saves it to
    // data/rpg/npcs_<map>.cfg. The server reloads the same file on map change,
    // so a saved edit takes effect for talk range checks after a map reload.
    // View-target raycast: from the camera along the view direction, same
    // raycubepos the pick code uses. Falls back to 100u ahead on no hit.
    static bool npc_viewtarget(vec &hit)
    {
        if(!camera1) return false;
        vec dir;
        vecfromyawpitch(camera1->yaw, camera1->pitch, 1, 0, dir);
        float d = raycubepos(camera1->o, dir, hit, 0, RAY_CLIPMAT|RAY_SKIPFIRST);
        if(d < 0) hit = vec(dir).mul(100.0f).add(camera1->o);
        return true;
    }
    // Yaw for an NPC at `at` to face the player (uses the engine conversion).
    static float npc_facetowardplayer(const vec &at)
    {
        if(!player1) return 0.0f;
        vec delta = vec(player1->o).sub(at);
        float yaw = 0.0f, pitch = 0.0f;
        vectoyawpitch(delta, yaw, pitch);
        return yaw;
    }
    ICOMMAND(npc_count, "", (), intret(rpg::npccount()));
    ICOMMAND(npc_id, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); result(nd ? nd->id : ""); });
    ICOMMAND(npc_name, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); result(nd ? nd->name : ""); });
    ICOMMAND(npc_model, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); result(nd ? nd->model : ""); });
    ICOMMAND(npc_dialogue, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); result(nd ? nd->dialogue : ""); });
    ICOMMAND(npc_type, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); result(nd ? nd->type : ""); });
    ICOMMAND(npc_x, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); floatret(nd ? nd->x : 0); });
    ICOMMAND(npc_y, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); floatret(nd ? nd->y : 0); });
    ICOMMAND(npc_z, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); floatret(nd ? nd->z : 0); });
    ICOMMAND(npc_yaw, "i", (int *i), { const rpg::npcdef *nd = rpg::npcat(*i); floatret(nd ? nd->yaw : 0); });
    ICOMMAND(npc_loaded_map, "", (), result(rpg::npcs_loaded_map()));
    ICOMMAND(npc_from_file, "", (), intret(rpg::npcs_from_file() ? 1 : 0));
    ICOMMAND(npc_list, "", (),
    {
        conoutf("rpg: npcs: %d NPCs (map '%s', %s)", rpg::npccount(), rpg::npcs_loaded_map(), rpg::npcs_from_file() ? "from file" : "fallback");
        loopi(rpg::npccount())
        {
            const rpg::npcdef *nd = rpg::npcat(i);
            if(nd) conoutf("rpg: [%d] %s \"%s\" %s (%.0f %.0f %.0f) yaw %.0f dlg %s", i, nd->id, nd->name, nd->model, nd->x, nd->y, nd->z, nd->yaw, nd->dialogue);
        }
    });
    ICOMMAND(npc_add_here, "sss", (char *id, char *name, char *model),
    {
        if(!player1) { conoutf("rpg: npcs: no player"); intret(-1); return; }
        int idx = rpg::npc_add(id, name, model, player1->o.x, player1->o.y, player1->o.z, player1->yaw, "", "ambient");
        if(idx < 0) { conoutf("rpg: npcs: add failed (duplicate id or table full)"); intret(-1); }
        else { conoutf("rpg: npcs: added '%s' at (%.0f %.0f %.0f) - save with npc_save", id, player1->o.x, player1->o.y, player1->o.z); intret(idx); }
    });
    ICOMMAND(npc_add_view, "sss", (char *id, char *name, char *model),
    {
        vec hit;
        if(!npc_viewtarget(hit)) { conoutf("rpg: npcs: no camera"); intret(-1); return; }
        float yaw = npc_facetowardplayer(hit);
        int idx = rpg::npc_add(id, name, model, hit.x, hit.y, hit.z, yaw, "", "ambient");
        if(idx < 0) { conoutf("rpg: npcs: add failed (duplicate id or table full)"); intret(-1); }
        else { conoutf("rpg: npcs: added '%s' at (%.0f %.0f %.0f) - save with npc_save", id, hit.x, hit.y, hit.z); intret(idx); }
    });
    // Editor Phase 2 (Dec 3, 2026): set a selected NPC's type / dialogue.
    // npc_set_type only accepts the three known kinds; npc_set_dialogue
    // warns when the graph name has no dialogue graph loaded. Both print
    // on failure and return 0; 1 on success.
    ICOMMAND(npc_set_type, "is", (int *i, char *type),
    {
        if(!rpg::npc_set_type(*i, type)) { conoutf("rpg: npcs: set type failed (bad index %d or unknown type '%s')", *i, type); intret(0); }
        else intret(1);
    });
    ICOMMAND(npc_set_dialogue, "is", (int *i, char *dialogue),
    {
        if(!rpg::npc_set_dialogue(*i, dialogue)) { conoutf("rpg: npcs: set dialogue failed (bad index %d)", *i); intret(0); }
        else intret(1);
    });
    ICOMMAND(npc_move_here, "i", (int *i),
    {
        if(!player1) { conoutf("rpg: npcs: no player"); return; }
        if(!rpg::npc_move(*i, player1->o.x, player1->o.y, player1->o.z, player1->yaw)) conoutf("rpg: npcs: move failed (bad index %d)", *i);
        else conoutf("rpg: npcs: moved [%d] to (%.0f %.0f %.0f) - save with npc_save", *i, player1->o.x, player1->o.y, player1->o.z);
    });
    ICOMMAND(npc_move_view, "i", (int *i),
    {
        vec hit;
        if(!npc_viewtarget(hit)) { conoutf("rpg: npcs: no camera"); return; }
        const rpg::npcdef *nd = rpg::npcat(*i);
        float yaw = nd ? nd->yaw : 0.0f;
        if(!rpg::npc_move(*i, hit.x, hit.y, hit.z, yaw)) conoutf("rpg: npcs: move failed (bad index %d)", *i);
        else conoutf("rpg: npcs: moved [%d] to (%.0f %.0f %.0f) - save with npc_save", *i, hit.x, hit.y, hit.z);
    });
    ICOMMAND(npc_move_coord, "iffff", (int *i, float *x, float *y, float *z, float *yaw),
    {
        if(!rpg::npc_move(*i, *x, *y, *z, *yaw)) conoutf("rpg: npcs: move failed (bad index %d)", *i);
    });
    ICOMMAND(npc_remove, "i", (int *i),
    {
        if(!rpg::npc_remove(*i)) conoutf("rpg: npcs: remove failed (bad index %d)", *i);
        else conoutf("rpg: npcs: removed [%d] - save with npc_save", *i);
    });
    ICOMMAND(npc_save, "", (),
    {
        const char *map = getclientmap();
        if(!map || !map[0]) { conoutf("rpg: npcs: npc_save: no map"); return; }
        if(rpg::savenpcs(map)) conoutf("rpg: npcs: saved to data/rpg/npcs_%s.cfg (reload map for server to pick it up)", map);
    });
    ICOMMAND(spawn_save, "", (),
    {
        const char *map = getclientmap();
        if(!map || !map[0]) { conoutf("rpg: spawns: spawn_save: no map"); return; }
        if(rpg::savespawns(map)) conoutf("rpg: spawns: saved to data/rpg/spawns_%s.cfg (reload map for server to pick it up)", map);
    });

    // --- MMO editor step 4 (Dec 3, 2026): edit-mode NPC / mob-spawn gizmo target ---
    // The engine gizmo (world.cpp) asks the game for the target origin and
    // routes drags here via the game::editgizmo* hooks (igame.h). Target 0 =
    // none (the engine uses the entity selection), 1 = NPC (rpg::npcat),
    // 2 = mob spawn point (rpg::spawnpoint). NPCs are client-rendered from
    // the local table, so a gizmo drag moves the model immediately
    // (npc_move). Mob spawn points are data; the live mob is server-owned
    // and re-anchors to the moved point on respawn.
    static int editgizmo_target = 0, editgizmo_idx = -1;

    bool editgizmoorigin(vec &o)
    {
        if(editgizmo_target == 1 && editgizmo_idx >= 0)
        {
            const rpg::npcdef *nd = rpg::npcat(editgizmo_idx);
            if(nd) { o = vec(nd->x, nd->y, nd->z); return true; }
        }
        if(editgizmo_target == 2 && editgizmo_idx >= 0)
        {
            const rpg::spawndef *sp = rpg::spawnpoint(editgizmo_idx);
            if(sp) { o = vec(sp->x, sp->y, sp->z); return true; }
        }
        return false;
    }
    bool editgizmocanyaw() { return editgizmo_target == 1 && editgizmo_idx >= 0 && rpg::npcat(editgizmo_idx) != NULL; }
    bool editgizmove(int axis, float amount)
    {
        if(axis < 0 || axis > 2 || !amount) return false;
        if(editgizmo_target == 1 && editgizmo_idx >= 0)
        {
            const rpg::npcdef *nd = rpg::npcat(editgizmo_idx);
            if(!nd) return false;
            vec p(nd->x, nd->y, nd->z);
            p[axis] += amount;
            if(gizmosnapground && axis != 2)
            {
                entity e; e.type = ET_MAPMODEL; e.o = p; // ET_MAPMODEL: dropheight 0, feet land on the floor
                dropenttofloor(&e);
                p.z = e.o.z;
            }
            return rpg::npc_move(editgizmo_idx, p.x, p.y, p.z, nd->yaw);
        }
        if(editgizmo_target == 2 && editgizmo_idx >= 0)
        {
            const rpg::spawndef *sp = rpg::spawnpoint(editgizmo_idx);
            if(!sp) return false;
            vec p(sp->x, sp->y, sp->z);
            p[axis] += amount;
            if(gizmosnapground && axis != 2)
            {
                entity e; e.type = ET_MAPMODEL; e.o = p;
                dropenttofloor(&e);
                p.z = e.o.z;
            }
            return rpg::spawn_move(editgizmo_idx, p.x, p.y, p.z);
        }
        return false;
    }
    bool editgizmoyaw(int degrees)
    {
        if(!degrees || editgizmo_target != 1 || editgizmo_idx < 0) return false;
        const rpg::npcdef *nd = rpg::npcat(editgizmo_idx);
        if(!nd) return false;
        float yaw = nd->yaw + degrees;
        while(yaw >= 360) yaw -= 360;
        while(yaw < 0) yaw += 360;
        return rpg::npc_move(editgizmo_idx, nd->x, nd->y, nd->z, yaw);
    }
    void editgizmoclear() { editgizmo_target = 0; editgizmo_idx = -1; }

    // Perpendicular distance from the camera ray to a point; t = along-ray
    // distance. Used by npcpick (below) and mirrors the engine's
    // gizmo_axis_closest (world.cpp), which is static to the engine.
    static bool ray_point_closest(const vec &o, const vec &ray, const vec &p, float &t, float &dist)
    {
        vec d = vec(p).sub(o);
        t = d.dot(ray);
        if(t < 0) return false;
        dist = vec(ray).mul(t).add(o).dist(p);
        return true;
    }

    // Click-to-select for the edit-mode NPC / mob gizmo (called from the
    // stdedit editdrag alias before entdrag). Returns 1 when an NPC or a
    // mob spawn was selected (the gizmo moves to it and the entity drag is
    // skipped), 0 otherwise. When a gizmo axis is already hovered the axis
    // drag owns the click, so stay out. Clicking empty space clears the
    // game target (deselect). Mobs are picked by the LIVE mob's position
    // (the visible model) and select its nearest spawn point (the thing
    // the gizmo moves).
    ICOMMAND(npcpick, "", (),
    {
        if(!editmode || !rpg::mapactive(getclientmap()) || !camera1) { intret(0); return; }
        if(gizmohit >= 0) { intret(0); return; } // gizmo axis hovered: axis drag owns the click
        vec o = camera1->o;
        vec ray = camdir;
        float best = 1e16f;
        int besttype = 0;
        int bestidx = -1;
        loopi(rpg::npccount())
        {
            const rpg::npcdef *nd = rpg::npcat(i);
            if(!nd) continue;
            vec c(nd->x, nd->y, nd->z + 30); // mid-body
            float t = 0;
            float dist = 0;
            if(!ray_point_closest(o, ray, c, t, dist)) continue;
            if(dist < 22 && t < best) { best = t; besttype = 1; bestidx = i; }
        }
        loopv(players)
        {
            fpsent *d = players[i];
            if(!d || d == player1 || d->state == CS_DEAD || d->ai.type != ai::AI_TYPE_MONSTER) continue;
            vec c = vec(d->o).add(vec(0, 0, 30)); // mid-body
            float t = 0;
            float dist = 0;
            if(!ray_point_closest(o, ray, c, t, dist)) continue;
            if(dist < 25 && t < best)
            {
                int bs = -1; float bd = 1e18f;
                loopj(rpg::spawnpointcount())
                {
                    const rpg::spawndef *sp = rpg::spawnpoint(j);
                    float dd = d->o.squaredist(vec(sp->x, sp->y, sp->z));
                    if(dd < bd) { bd = dd; bs = j; }
                }
                if(bs >= 0) { best = t; besttype = 2; bestidx = bs; }
            }
        }
        if(besttype)
        {
            editgizmo_target = besttype; editgizmo_idx = bestidx;
            if(besttype == 1) { const rpg::npcdef *nd = rpg::npcat(bestidx); conoutf("npcpick: NPC [%d] '%s' (%s)", bestidx, nd ? nd->name : "?", nd ? nd->type : "?"); }
            else { const rpg::spawndef *sp = rpg::spawnpoint(bestidx); conoutf("npcpick: mob spawn [%d] '%s' %s", bestidx, sp ? sp->type : "?", sp ? sp->area : ""); }
            intret(1);
        }
        else { editgizmoclear(); intret(0); }
    });
    // Read the gizmo target (test/debug): target*100 + idx (0 = none,
    // 1xx = NPC, 2xx = mob spawn). Also prints it to the console.
    ICOMMAND(gizmotarget, "", (),
    {
        conoutf("gizmotarget: %d idx %d", editgizmo_target, editgizmo_idx);
        intret(editgizmo_target*100 + max(editgizmo_idx, 0));
    });
    // Read an NPC / spawn point's position (test/debug, mirrors entpos).
    ICOMMAND(npcpos, "i", (int *i),
    {
        const rpg::npcdef *nd = rpg::npcat(*i);
        if(nd) conoutf("npcpos: [%d] %.1f %.1f %.1f yaw %.1f", *i, nd->x, nd->y, nd->z, nd->yaw);
        else conoutf("npcpos: bad index %d", *i);
    });
    ICOMMAND(spawnpos, "i", (int *i),
    {
        const rpg::spawndef *sp = rpg::spawnpoint(*i);
        if(sp) conoutf("spawnpos: [%d] %.1f %.1f %.1f", *i, sp->x, sp->y, sp->z);
        else conoutf("spawnpos: bad index %d", *i);
    });
    ICOMMAND(rpgequip, "s", (char *s), { if(!require_hardware_event("rpgequip")) return; addmsg(N_RPG_EQUIP, "rs", s); });
    ICOMMAND(rpgunequip, "s", (char *s), { if(!require_hardware_event("rpgunequip")) return; addmsg(N_RPG_UNEQUIP, "ri", rpg::slotid(s)); });
    ICOMMAND(rpguse, "s", (char *s), { if(!require_hardware_event("rpguse")) return; addmsg(N_RPG_USE, "rs", s); });
    // TEST-ONLY (harness): use an item through the same path as rpguse
    // (same N_RPG_USE message; the server still validates ownership and
    // item usability), without the hardware-event gate (Nov 14 sandbox
    // blocks rpguse from -x scripts, so headless checks cannot apply
    // crafted buffs otherwise). Console-only, like the rest of the
    // rpgtest* family.
    ICOMMAND(rpgtestuse, "s", (char *s), { addmsg(N_RPG_USE, "rs", s); conoutf("rpgtestuse: sent '%s'", s); });
    // TEST-ONLY (harness): equip through the same path as rpgequip
    // (same N_RPG_EQUIP message; server validates ownership/slot),
    // without the hardware-event gate, mirroring rpgtestuse.
    ICOMMAND(rpgtestequip, "s", (char *s), { addmsg(N_RPG_EQUIP, "rs", s); conoutf("rpgtestequip: sent '%s'", s); });
    // Drag-and-drop step 6: move one inventory display position
    // (from, to, 0-based). One message per completed drag, no streaming.
    ICOMMAND(rpginvmove, "ii", (int *from, int *to), { if(!require_hardware_event("rpginvmove")) return; addmsg(N_RPG_INVMOVE, "rii", *from, *to); });
    // TEST-ONLY (harness): same path as rpginvmove, no hardware gate.
    ICOMMAND(rpgtestinvmove, "ii", (int *from, int *to), { addmsg(N_RPG_INVMOVE, "rii", *from, *to); conoutf("rpgtestinvmove: sent %d -> %d", *from, *to); });
    ICOMMAND(rpgdrop, "s", (char *s), { if(!require_hardware_event("rpgdrop")) return; addmsg(N_RPG_DROP, "rs", s); });
    // client cache queries for the GUIs (never authoritative)
    static int rpg_cln = 0;
    static rpg::itemstack rpg_clinv[64];
    static int rpg_cleq[rpg::SLOT_COUNT];
    static void rpg_refreshcl() { rpg::getclientinv(rpg_clinv, 64, rpg_cln, rpg_cleq); }
    // Phase 3 client gear bonus (display only, never authoritative): the
    // post-weighting sum over equipped armor, using the same archetype
    // lookup the sheet header (rpgclass) already uses. Unknown class
    // fails closed to half value, exactly like the server.
    static int rpg_clientgearbonus(int attr)
    {
        if(!player1 || attr < 0 || attr >= rpg::ATTR_COUNT) return 0;
        char arch[32]; arch[0] = '\0';
        rpg::chararchetype(player1->name, arch, sizeof(arch));
        rpg_refreshcl();
        int total = 0;
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.gearstat == attr && d.gearbonus > 0) total += rpg::gearweight(d.gearbonus, attr, arch);
        }
        return total;
    }
    ICOMMAND(rpginvcount, "", (), { rpg_refreshcl(); intret(rpg_cln); });
    ICOMMAND(rpginvid, "i", (int *i), { rpg_refreshcl(); result(*i >= 0 && *i < rpg_cln ? rpg::item(rpg_clinv[*i].item).id : ""); });
    ICOMMAND(rpginvname, "i", (int *i), { rpg_refreshcl(); result(*i >= 0 && *i < rpg_cln ? rpg::itemname(rpg_clinv[*i].item) : ""); });
    ICOMMAND(rpginvicon, "i", (int *i), { rpg_refreshcl(); result(*i >= 0 && *i < rpg_cln ? rpg::item(rpg_clinv[*i].item).icon : ""); });
    ICOMMAND(rpginvnum, "i", (int *i), { rpg_refreshcl(); intret(*i >= 0 && *i < rpg_cln ? rpg_clinv[*i].count : 0); });
    ICOMMAND(rpginvtype, "i", (int *i), { rpg_refreshcl(); intret(*i >= 0 && *i < rpg_cln && rpg_clinv[*i].item >= 0 ? rpg::item(rpg_clinv[*i].item).type : -1); }); // fixed slots: an empty slot is type -1, not CONSUMABLE (item(-1) is the invalid def)
    ICOMMAND(rpgeqid, "s", (char *s), { rpg_refreshcl(); int id = rpg::slotid(s); result(id >= 0 && rpg_cleq[id] >= 0 ? rpg::item(rpg_cleq[id]).id : ""); });
    ICOMMAND(rpgeqname, "s", (char *s), { rpg_refreshcl(); int id = rpg::slotid(s); result(id >= 0 && rpg_cleq[id] >= 0 ? rpg::itemname(rpg_cleq[id]) : "(empty)"); });
    ICOMMAND(rpgeqicon, "s", (char *s), { rpg_refreshcl(); int id = rpg::slotid(s); result(id >= 0 && rpg_cleq[id] >= 0 ? rpg::item(rpg_cleq[id]).icon : "packages/ui/rpg/icons/icon_empty.png"); });
    ICOMMAND(rpgcharline, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); defformatstring(s)("Level %d   XP %d", l, x); result(s); });
    ICOMMAND(rpgcdleft, "i", (int *i), intret(rpg::cooldownleft(*i, totalmillis)));
    ICOMMAND(rpgcell, "i", (int *i), {
        rpg_refreshcl();
        static string p;
        if(*i >= 0 && *i < rpg_cln)
        {
            const rpg::itemdef &it = rpg::item(rpg_clinv[*i].item);
            // Prefer a full-id cell (cell_<full id>.png) when it exists,
            // so items sharing a suffix (every potion) can have distinct
            // art; otherwise fall back to the suffix cell as before.
            // FIX (Note 93, Nov 14): the old fallback used strchr (first
            // '_'), so a single-word id like "cape" retried the same
            // missing cell_cape.png and returned a dead path, leaving the
            // inventory slot blank. Now: last-underscore suffix (strrchr),
            // then the item's own icon (every item def specifies one),
            // then the empty slot — result(p) never returns a dead path.
            formatstring(p)("packages/ui/rpg/icons/cell_%s.png", it.id);
            if(!findfile(p, "e") && !fileexists(p, "r"))
            {
                // Strip _enh[_tN]/_tN tier suffixes: variant cell art is
                // the base art (items.cfg), and cell_sel_* variants exist.
                string stem; copystring(stem, it.id);
                char *e = strstr(stem, "_enh"); if(e) *e = 0;
                else { char *u = strrchr(stem, '_'); if(u && u[1]=='t' && u[2]>='1' && u[2]<='4' && !u[3]) *u = 0; }
                formatstring(p)("packages/ui/rpg/icons/cell_%s.png", stem);
                const char *base = strrchr(it.id, '_');
                if(findfile(p, "e") || fileexists(p, "r")) base = NULL;
                else if(base) formatstring(p)("packages/ui/rpg/icons/cell_%s.png", base + 1);
                if((!base && !findfile(p, "e") && !fileexists(p, "r")) || (base && !findfile(p, "e") && !fileexists(p, "r")))
                {
                    // icon_empty.png is a solid-grey placeholder (shields
                    // have no cell art yet): returning it drew a white
                    // square in the Off Hand slot (Dec 29 proof). Treat
                    // it as no icon and fall back to the glass slot.
                    if(it.icon && it.icon[0] && !strstr(it.icon, "icon_empty") && (findfile(it.icon, "e") || fileexists(it.icon, "r"))) copystring(p, it.icon);
                    else copystring(p, "packages/ui/rpg/slots/slot_glass.png");
                }
            }
            result(p);
        }
        else result("packages/ui/rpg/slots/slot.png");
    });
    // --- RPG: crafting Phase 1 (additive, Oct 27) ---
    // The client only HOLDS the two craft slots and DISPLAYS the server's
    // recipe lines; it never resolves a craft. Slots hold item ids ("" =
    // empty). rpgcraftadd fills the first empty slot from an inventory
    // index; rpgcraftsend asks the server, which validates everything.
    static string rpg_craftslot[2];
    static string rpg_craftrecipes[64];
    static int rpg_craftrecipen = 0;
    // v0.1.34: last craft result, for the persistent in-window result line.
    // Set only by the N_RPG_CRAFTRESULT handler; cleared on every send so
    // a stale result never poses as the outcome of the next craft.
    static string rpg_craftresult;
    static int rpg_craftresultok = 0;
    static bool rpg_craftresultset = false;
    // Dec 11: Lua crafting panel replaces the entry point; the
    // CubeScript newgui rpgcraft definition stays intact. Sync
    // requests unchanged, then lua_ui_frame_craft opens the panel.
    ICOMMAND(rpgcraftopen, "", (), { addmsg(N_RPG_INVL, "r"); addmsg(N_RPG_CRAFTL, "r"); execute("lua_ui_frame_craft"); });
    ICOMMAND(rpgcraft, "", (), { addmsg(N_RPG_INVL, "r"); addmsg(N_RPG_CRAFTL, "r"); execute("lua_ui_frame_craft"); });
    ICOMMAND(rpgcraftadd, "i", (int *i), {
        if(!require_hardware_event("rpgcraftadd")) return;
        rpg_refreshcl();
        if(*i < 0 || *i >= rpg_cln) return;
        const char *id = rpg::item(rpg_clinv[*i].item).id;
        if(!strcmp(rpg_craftslot[0], id) || !strcmp(rpg_craftslot[1], id)) return; // already slotted
        if(!rpg_craftslot[0][0]) copystring(rpg_craftslot[0], id, sizeof(string));
        else if(!rpg_craftslot[1][0]) copystring(rpg_craftslot[1], id, sizeof(string));
        else conoutf("rpg: craft: both slots full - clear one first");
    });
    // By-id variant (same effect as rpgcraftadd, for console/macros; the
    // server still validates ownership and the recipe on rpgcraftsend).
    ICOMMAND(rpgcraftset, "is", (int *slot, char *id), {
        if(*slot < 0 || *slot >= 2) return;
        rpg_refreshcl();
        int idn = rpg::finditem(id);
        if(idn < 0) { conoutf("rpg: craft: unknown item %s", id); return; }
        bool owned = false;
        loopi(rpg_cln) if(rpg_clinv[i].item == idn) owned = true;
        if(!owned) { conoutf("rpg: craft: %s not in inventory", id); return; }
        copystring(rpg_craftslot[*slot], id, sizeof(string));
    });
    ICOMMAND(rpgcraftslot, "i", (int *i), { result(*i >= 0 && *i < 2 ? rpg_craftslot[*i] : ""); });
    ICOMMAND(rpgcraftslotname, "i", (int *i), {
        if(*i < 0 || *i >= 2 || !rpg_craftslot[*i][0]) result("(empty)");
        else result(rpg::itemname(rpg::finditem(rpg_craftslot[*i])));
    });
    ICOMMAND(rpgcraftsloticon, "i", (int *i), {
        if(*i < 0 || *i >= 2 || !rpg_craftslot[*i][0]) result("packages/ui/rpg/slots/slot.png");
        else
        {
            int id = rpg::finditem(rpg_craftslot[*i]);
            result(id >= 0 ? rpg::item(id).icon : "packages/ui/rpg/slots/slot.png");
        }
    });
    ICOMMAND(rpgcraftclear, "i", (int *i), { if(*i >= 0 && *i < 2) rpg_craftslot[*i][0] = '\0'; });
    // Shared send body for rpgcraftsend / rpgtestcraft / rpgcraftrecipe:
    // clear the stale result, send the two slot ids (the server still
    // validates ownership and the recipe), and re-show the window.
    // v0.1.34: window must STAY OPEN on Craft. rpgcraft is guistayopen
    // (menus.cpp only auto-closes when shouldclearmenu), so the drop
    // the user saw is guarded against here as well: after sending, the
    // window is explicitly re-shown (showgui restores an already-open
    // menu to the top, no duplicate push), and the stale result is
    // cleared so the new result line cannot show the old outcome.
    static void rpg_craftsend_now()
    {
        rpg_craftresult[0] = '\0'; rpg_craftresultok = 0; rpg_craftresultset = false;
        addmsg(N_RPG_CRAFT, "rss", rpg_craftslot[0], rpg_craftslot[1]);
        execute("lua_ui_frame_craft"); // Dec 11: re-show lands on the Lua panel, stay-open rule kept
    }
    ICOMMAND(rpgcraftsend, "", (), {
        if(!require_hardware_event("rpgcraftsend")) return;
        rpg_craftsend_now();
    });
    // TEST-ONLY (harness): send the craft request through the same path
    // as rpgcraftsend (same N_RPG_CRAFT message, same slots, same window
    // re-show; the server still validates ownership and the recipe),
    // without the hardware-event gate (Nov 14 sandbox blocks rpgcraftsend
    // from -x scripts, so headless checks cannot craft otherwise).
    // Console-only, like the rest of the rpgtest* family.
    ICOMMAND(rpgtestcraft, "", (), {
        rpg_craftsend_now();
        conoutf("rpgtestcraft: sent '%s' + '%s'", rpg_craftslot[0], rpg_craftslot[1]);
    });
    // --- RPG: craft from a discovered recipe (UI buttons pass, Nov 27) ---
    // The client only holds the recipe DISPLAY lines, so the ingredients
    // are resolved by matching the line against the locally loaded recipe
    // table (same data file, same "%d %s + %d %s = %s" format
    // rpg_sendrecipes uses) — display names are never parsed. A missing
    // ingredient refuses locally with the server's own wording and does
    // NOT send. The GUI switches to the Craft tab after the click (in
    // rpg.cfg), so the result line is visible either way.
    static const rpg::craftrecipe *rpg_recipebyline(int i)
    {
        if(i < 0 || i >= rpg_craftrecipen) return NULL;
        const char *line = rpg_craftrecipes[i];
        loopj(rpg::craftrecipecount())
        {
            const rpg::craftrecipe *r = rpg::craftrecipebyindex(j);
            if(!r) continue;
            defformatstring(mine)("%d %s + %d %s = %s",
                r->ingcount[0], rpg::itemname(rpg::finditem(r->ing[0])),
                r->ingcount[1], rpg::itemname(rpg::finditem(r->ing[1])),
                rpg::itemname(rpg::finditem(r->out)));
            if(!strcmp(mine, line)) return r;
        }
        return NULL;
    }
    // Owned count of one item id in the client inventory cache.
    static int rpg_craftowned(const char *id)
    {
        int idn = rpg::finditem(id);
        if(idn < 0) return 0;
        int n = 0;
        loopi(rpg_cln) if(rpg_clinv[i].item == idn) n += rpg_clinv[i].count;
        return n;
    }
    // Slottable id for ingredient k: the id itself when owned, else (an
    // enhance recipe's gear only) an owned enhanced variant of it, which
    // the server resolves back to the base recipe via enhbase. "" = not
    // owned in any usable form.
    static void rpg_craftslotid(const rpg::craftrecipe *r, int k, string &out)
    {
        out[0] = '\0';
        const char *id = r->ing[k];
        if(rpg_craftowned(id) > 0) { copystring(out, id, sizeof(string)); return; }
        if(!r->enhance || k != 0) return;
        loopi(rpg_cln)
        {
            const rpg::itemdef &d = rpg::item(rpg_clinv[i].item);
            if(d.enhbase && !strcmp(d.enhbase, id) && rpg_clinv[i].count > 0)
            { copystring(out, d.id, sizeof(string)); return; }
        }
    }
    // Refuse a recipe craft locally: set the result line (shown on the
    // Craft tab) and re-show the window. Returns false for the callers.
    static bool rpg_craftrecipe_refuse(const char *why)
    {
        copystring(rpg_craftresult, why, sizeof(string));
        rpg_craftresultok = 0; rpg_craftresultset = true;
        execute("lua_ui_frame_craft"); // Dec 11: refuse re-show lands on the Lua panel
        return false;
    }
    // Fill both slots from recipe i and send. False = refused locally
    // (stale line, or an ingredient not owned); nothing is sent then.
    static bool rpg_craftrecipe_go(int i)
    {
        const rpg::craftrecipe *r = rpg_recipebyline(i);
        if(!r) return rpg_craftrecipe_refuse("That recipe is no longer available.");
        rpg_refreshcl();
        string id0, id1;
        rpg_craftslotid(r, 0, id0);
        rpg_craftslotid(r, 1, id1);
        bool ok = id0[0] && id1[0];
        if(ok && !strcmp(r->ing[0], r->ing[1]))
            ok = rpg_craftowned(r->ing[0]) >= r->ingcount[0] + r->ingcount[1];
        else if(ok)
            ok = rpg_craftowned(id0) >= r->ingcount[0] && rpg_craftowned(id1) >= r->ingcount[1];
        if(!ok) return rpg_craftrecipe_refuse("You don't have those ingredients.");
        copystring(rpg_craftslot[0], id0, sizeof(string));
        copystring(rpg_craftslot[1], id1, sizeof(string));
        rpg_craftsend_now();
        return true;
    }
    ICOMMAND(rpgcraftrecipe, "i", (int *i), {
        if(!require_hardware_event("rpgcraftrecipe")) return;
        rpg_craftrecipe_go(*i);
    });
    // TEST-ONLY (harness): same fill-and-send as rpgcraftrecipe, without
    // the hardware-event gate, so headless checks can drive the recipe
    // button path from -x scripts. Console-only, like the rest of the
    // rpgtest* family.
    ICOMMAND(rpgtestcraftrecipe, "i", (int *i), {
        if(rpg_craftrecipe_go(*i))
            conoutf("rpgtestcraftrecipe: sent '%s' + '%s'", rpg_craftslot[0], rpg_craftslot[1]);
        else
            conoutf("rpgtestcraftrecipe: refused (see result line)");
    });
    ICOMMAND(rpg_craft_result, "", (), { result(rpg_craftresultset ? rpg_craftresult : ""); });
    ICOMMAND(rpg_craft_result_ok, "", (), intret(rpg_craftresultset ? rpg_craftresultok : 0));
    ICOMMAND(rpg_craft_result_has, "", (), intret(rpg_craftresultset ? 1 : 0));
    ICOMMAND(rpg_recipe_lines, "", (), intret(rpg_craftrecipen));
    ICOMMAND(rpg_recipe_line, "i", (int *i), { result(*i >= 0 && *i < rpg_craftrecipen ? rpg_craftrecipes[*i] : ""); });
    ICOMMAND(rpgeqcell, "s", (char *s), {
        rpg_refreshcl();
        int id = rpg::slotid(s);
        static string p;
        if(id >= 0 && rpg_cleq[id] >= 0)
        {
            // Same dead-path fallback as rpgcell (Note 93): the old
            // first-underscore suffix returned cell_magi_book.png for
            // pvp_magi_book, which does not exist, so the Lua sheet
            // skipped the whole off-hand cell and Shoulder shifted
            // into its place. Full id, last-underscore suffix, item
            // icon, empty slot -- never a dead path.
            const rpg::itemdef &it = rpg::item(rpg_cleq[id]);
            formatstring(p)("packages/ui/rpg/icons/cell_%s.png", it.id);
            if(!findfile(p, "e") && !fileexists(p, "r"))
            {
                // Strip _enh[_tN]/_tN tier suffixes: variant cell art is
                // the base art (items.cfg), and cell_sel_* variants exist.
                string stem; copystring(stem, it.id);
                char *e = strstr(stem, "_enh"); if(e) *e = 0;
                else { char *u = strrchr(stem, '_'); if(u && u[1]=='t' && u[2]>='1' && u[2]<='4' && !u[3]) *u = 0; }
                formatstring(p)("packages/ui/rpg/icons/cell_%s.png", stem);
                const char *base = strrchr(it.id, '_');
                if(findfile(p, "e") || fileexists(p, "r")) base = NULL;
                else if(base) formatstring(p)("packages/ui/rpg/icons/cell_%s.png", base + 1);
                if((!base && !findfile(p, "e") && !fileexists(p, "r")) || (base && !findfile(p, "e") && !fileexists(p, "r")))
                {
                    // icon_empty.png is a solid-grey placeholder (shields
                    // have no cell art yet): returning it drew a white
                    // square in the Off Hand slot (Dec 29 proof). Treat
                    // it as no icon and fall back to the glass slot.
                    if(it.icon && it.icon[0] && !strstr(it.icon, "icon_empty") && (findfile(it.icon, "e") || fileexists(it.icon, "r"))) copystring(p, it.icon);
                    else copystring(p, "packages/ui/rpg/slots/slot_glass.png");
                }
            }
            result(p);
        }
        else result("packages/ui/rpg/slots/slot_glass.png");
    });
    ICOMMAND(rpginvstat, "i", (int *i), {
        rpg_refreshcl();
        static string s; s[0] = 0;
        if(*i >= 0 && *i < rpg_cln)
        {
            const rpg::itemdef &d = rpg::item(rpg_clinv[*i].item);
            if(d.type == rpg::ITEM_WEAPON) formatstring(s)("+%d damage", d.damage);
            else if(d.type == rpg::ITEM_ARMOR && d.gearstat >= 0) formatstring(s)("Armor %d, +%d %s (gear)", d.armor, d.gearbonus, rpg::attrname(d.gearstat));
            else if(d.type == rpg::ITEM_ARMOR) formatstring(s)("Armor %d", d.armor);
            else if(d.type == rpg::ITEM_CONSUMABLE && d.buffattr >= 0) formatstring(s)("%s +%d", rpg::attrname(d.buffattr), rpg::buffmagnitude(d.tier));
            else if(d.type == rpg::ITEM_CONSUMABLE) formatstring(s)("Heals %d", d.heal);
        }
        result(s);
    });
    ICOMMAND(rpgeqstat, "s", (char *s), {
        rpg_refreshcl();
        int id = rpg::slotid(s);
        static string r; r[0] = 0;
        if(id >= 0 && rpg_cleq[id] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[id]);
            if(d.type == rpg::ITEM_WEAPON) formatstring(r)("+%d damage", d.damage);
            else if(d.type == rpg::ITEM_ARMOR && d.gearstat >= 0) formatstring(r)("Armor %d, +%d %s (gear)", d.armor, d.gearbonus, rpg::attrname(d.gearstat));
            else if(d.type == rpg::ITEM_ARMOR) formatstring(r)("Armor %d", d.armor);
        }
        result(r);
    });
    ICOMMAND(rpgeqtotal, "", (), {
        rpg_refreshcl();
        int wd = 0; int ar = 0;
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.type == rpg::ITEM_WEAPON) wd += d.damage;
            else if(d.type == rpg::ITEM_ARMOR) ar += d.armor;
        }
        defformatstring(s)("Weapon +%d dmg   Armor %d", wd, ar);
        result(s);
    });
    // --- RPG: Shattered Shield character-screen data (window confinement pass).
    // Read-only client-cache queries so the K screen can show real stats/tabs.
    ICOMMAND(rpglevel, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); intret(l); });
    ICOMMAND(rpgxp, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); intret(x); });
    // v0.1.23 currency: total copper (int) and formatted "Xg Ys Zc" string.
    ICOMMAND(rpgcopper, "", (), { intret(rpg::getclientcopper()); });
    ICOMMAND(rpgmoney, "", (), {
        int c = rpg::getclientcopper();
        int g = c / rpg::COPPER_PER_GOLD;
        int s = (c % rpg::COPPER_PER_GOLD) / rpg::COPPER_PER_SILVER;
        int cc = c % rpg::COPPER_PER_SILVER;
        defformatstring(m)("%dg %ds %dc", g, s, cc);
        result(m);
    });
    // PvP currency (Oct 31): plain int, no denominations — Blasque's shop
    // shows it as "Your Embers: X" via (rpgembers).
    ICOMMAND(rpgembers, "", (), { intret(rpg::getclientembers()); });
    ICOMMAND(rpgweapondmg, "", (), {
        rpg_refreshcl(); int wd = 0;
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.type == rpg::ITEM_WEAPON) wd += d.damage;
        }
        intret(wd);
    });
    ICOMMAND(rpgarmortotal, "", (), {
        rpg_refreshcl(); int ar = 0;
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.type == rpg::ITEM_ARMOR) ar += d.armor;
        }
        intret(ar);
    });
    ICOMMAND(rpgeqarmor, "s", (char *s), {
        rpg_refreshcl(); int id = rpg::slotid(s);
        intret(id >= 0 && rpg_cleq[id] >= 0 ? rpg::item(rpg_cleq[id]).armor : 0);
    });
    // Local player's class for shop/spell display (Dec 18 2026):
    // rpg::classforname reads the LOCAL DB, which may have no row (or
    // an empty/unrecognized archetype) for a character created on
    // another install, so the class-filtered shops showed nothing.
    // Fall back to the selected model's dir (playermodeldir<playermodel>
    // alias, the same source the character screen uses) first token
    // via the shared render.cpp derivation. Display only: the server
    // buy/equip gates are unchanged and still fail closed.
    static void rpg_localclass(char *arch, int max)
    {
        if(!arch || max <= 0) return;
        arch[0] = '\0';
        if(!player1) return;
        rpg::classforname(player1->name, arch, max);
        if(arch[0]) return;
        defformatstring(an)("playermodeldir%d", playermodel);
        const char *dir = getalias(an);
        const char *cls = dir ? rpg_classfrommodel(dir) : NULL;
        if(cls) copystring(arch, cls, max);
    }
    // --- RPG character screen (C key) WoW-style additions, read-only ---
    // rpgclass: character archetype ("Ranger"/"Warrior"/"Magi") for the
    // "Level N Class" header line and the class-filtered shop listings
    // (Glimmer's rpgvendor, Blasque's rpgvendor_pvp). Uses
    // rpg::classforname — archetype first, model-dir fallback — the same
    // derivation as the server's equip/buy gates, so the display can
    // never disagree with the server about the player's class. The old
    // chararchetype-only lookup read the stored archetype column alone,
    // which the codebase documents as unreliable/empty ("DB write
    // issue"); a character with an empty stored archetype showed no
    // class gear at all. "" when unknown (fail closed, same as before).
    ICOMMAND(rpgclass, "", (), {
        if(!player1) result("");
        else
        {
            char arch[32]; arch[0] = '\0';
            rpg_localclass(arch, sizeof(arch));
            result(arch);
        }
    });
    // rpgeqvalue: base worth of the equipped item in a slot (0 when empty).
    // Displayed as "Value" only; no vendor/currency system exists, so this
    // is never presented as a sell price.
    ICOMMAND(rpgeqvalue, "s", (char *s), {
        rpg_refreshcl(); int id = rpg::slotid(s);
        intret(id >= 0 && rpg_cleq[id] >= 0 ? rpg::item(rpg_cleq[id]).value : 0);
    });
    ICOMMAND(rpgabname, "i", (int *i), { result(rpg::validability(*i) ? rpg::ability(*i).name : ""); });
    ICOMMAND(rpgabdmg, "i", (int *i), { intret(rpg::validability(*i) ? rpg::ability(*i).damage : 0); });
    ICOMMAND(rpgabmana, "i", (int *i), { intret(rpg::validability(*i) ? rpg::ability(*i).manacost : 0); });
    ICOMMAND(rpgabcdstr, "i", (int *i), {
        if(rpg::validability(*i))
        {
            int ms = rpg::ability(*i).cooldownms;
            defformatstring(s)("%d.%ds", ms/1000, (ms%1000)/100);
            result(s);
        }
        else result("");
    });
    ICOMMAND(rpgmana, "", (), { int m = 0; int mm = 0; rpg::getclientmana(m, mm); intret(m); });
    ICOMMAND(rpgmaxmana, "", (), { int m = 0; int mm = 0; rpg::getclientmana(m, mm); intret(mm); });
    // --- stat system (milestone step 5): read-only client-cache queries for the K screen ---
    // Attributes derive from the client-known level (automatic growth); no protocol change.
    // Phase 3: displayed derived stats include the client's equipped gear
    // bonuses (post-weighting); timed buffs are server-side only and, as
    // before, are not reflected in these client-side rows.
    ICOMMAND(rpgmaxhp, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); intret(rpg::stat_maxhp(l, rpg_clientgearbonus(rpg::ATTR_VITALITY))); });
    ICOMMAND(rpgattrname, "i", (int *i), { result(rpg::attrname(*i)); });
    ICOMMAND(rpgattr, "i", (int *i), { int l = 1; int x = 0; rpg::getclientstats(l, x); intret(rpg::attrscore(l, *i)); });
    ICOMMAND(rpggearbonus, "i", (int *i), { intret(rpg_clientgearbonus(*i)); });
    ICOMMAND(rpggearline, "", (), {
        static string s; s[0] = 0;
        loopi(rpg::ATTR_COUNT)
        {
            int b = rpg_clientgearbonus(i);
            if(b > 0)
            {
                defformatstring(part)("%s +%d", rpg::attrname(i), b);
                if(s[0]) concatstring(s, ", ");
                concatstring(s, part);
            }
        }
        result(s);
    });
    ICOMMAND(rpgcritchance, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); defformatstring(s)("%.1f%%", rpg::stat_critchance(l, rpg_clientgearbonus(rpg::ATTR_DEXTERITY))); result(s); });
    ICOMMAND(rpgcritmult, "", (), { int l = 1; int x = 0; rpg::getclientstats(l, x); defformatstring(s)("x%.2f", rpg::stat_critmult(l, rpg_clientgearbonus(rpg::ATTR_CUNNING))); result(s); });
    ICOMMAND(rpgarmorred, "", (), {
        rpg_refreshcl(); int ar = 0;
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.type == rpg::ITEM_ARMOR) ar += d.armor;
        }
        defformatstring(s)("%d%%", rpg::stat_armorreductionpct(ar)); result(s);
    });
    ICOMMAND(rpgresistname, "i", (int *i), { result(rpg::resistname(*i)); });
    // data only: all resists are 0 until typed monster damage arrives (no behavior).
    ICOMMAND(rpgresist, "i", (int *i), { intret(0); });
    ICOMMAND(rpgabtype, "i", (int *i), { result(rpg::validability(*i) ? rpg::ability(*i).damagetype : ""); });
    // Attribute-derived ability damage for the Offense tab (Power Strike adds weapon + STR).
    // Phase 3: includes equipped gear bonuses (post-weighting) on the
    // ability's scaling attribute; timed buffs are server-side only.
    ICOMMAND(rpgabstatdmg, "i", (int *i), {
        if(!rpg::validability(*i)) { intret(0); return; }
        int l = 1; int x = 0; rpg::getclientstats(l, x);
        int wd = 0; rpg_refreshcl();
        loopi(rpg::SLOT_COUNT) if(rpg_cleq[i] >= 0)
        {
            const rpg::itemdef &d = rpg::item(rpg_cleq[i]);
            if(d.type == rpg::ITEM_WEAPON) wd += d.damage;
        }
        intret(rpg::ability(*i).melee ? rpg::stat_powerstrike(l, wd, rpg_clientgearbonus(rpg::ATTR_STRENGTH)) : rpg::stat_sparkbolt(l, rpg_clientgearbonus(rpg::ATTR_KNOWLEDGE)));
    });
    // Ability description (Nov 13): one-line text for the HUD tooltip and
    // the character-sheet Spells tab. "" when the id is invalid.
    ICOMMAND(rpgabdesc, "i", (int *i), { result(rpg::validability(*i) && rpg::ability(*i).desc ? rpg::ability(*i).desc : ""); });
    // Ability icon (Nov 13 rework): HUD icon path for an ability id, for
    // the character-sheet Spells side panel. Same table as the HUD's
    // abiconfiles (fps.cpp); Basic Attack (id 2) has no icon and falls
    // back to icon_ability_empty.png (dark HUD tile, Nov 27 - not the grey
    // item placeholder icon_empty.png used by rpgeqicon). The table lives outside
    // the ICOMMAND because the commas in a brace-initializer would split
    // the macro arguments.
    static const char *rpgabiconfiles[19] = {
        "packages/ui/rpg/hud/icon_powerstrike.png", // 0 Power Strike
        "packages/ui/rpg/hud/icon_sparkbolt.png",   // 1 Spark Bolt
        "",                                          // 2 Basic (right-click)
        "packages/ui/rpg/hud/icon_arcanebolt.png",  // 3 Arcane Bolt
        "packages/ui/rpg/hud/icon_icebolt.png",     // 4 Ice Bolt
        "packages/ui/rpg/hud/icon_arrowshot.png",   // 5 Arrow Shot
        "packages/ui/rpg/hud/icon_venomshot.png",   // 6 Venom Shot
        "packages/ui/rpg/hud/icon_rend.png",        // 7 Rend
        "packages/ui/rpg/hud/icon_quickshot.png",   // 8 Quick Shot (bow art on the HUD tile, Nov 27)
        "packages/ui/rpg/hud/icon_quickslash.png",  // 9 Quick Slash (sword art on the HUD tile, Nov 27)
        "packages/ui/rpg/hud/icon_arcanenova.png",  // 10 Arcane Nova (Magi AoE, Nov 29)
        "packages/ui/rpg/hud/icon_flamestrike.png", // 11 Flamestrike (Magi AoE, Nov 29)
        "packages/ui/rpg/hud/icon_blizzard.png",    // 12 Blizzard (Magi AoE, Nov 29)
        "packages/ui/rpg/hud/icon_cripplingshot.png", // 13 Crippling Shot (Ranger trio, Nov 29)
        "packages/ui/rpg/hud/icon_volley.png",      // 14 Volley (Ranger trio, Nov 29)
        "packages/ui/rpg/hud/icon_heartseeker.png", // 15 Heartseeker (Ranger trio, Nov 29)
        "packages/ui/rpg/hud/icon_shieldsmash.png", // 16 Shield Smash (Warrior trio, Nov 29)
        "packages/ui/rpg/hud/icon_concussiveblow.png", // 17 Concussive Blow (Warrior trio, Nov 29)
        "packages/ui/rpg/hud/icon_sweepingblow.png", // 18 Sweeping Blow (Warrior trio, Nov 29)
    };
    ICOMMAND(rpgabicon, "i", (int *i), {
        result(rpg::validability(*i) && *i >= 0 && *i < rpg::ABILITY_COUNT && rpgabiconfiles[*i] && rpgabiconfiles[*i][0] ? rpgabiconfiles[*i] : "packages/ui/rpg/hud/icon_ability_empty.png");
    });
    // Spells tab (Nov 13): ability id at position <slot> in the player's
    // class list (rpg::classabilities), or -1 when the slot is empty.
    // Lets the sheet list class spells without hardcoding ability ids;
    // the cfg guards on >= 0 so empty slots render nothing.
    ICOMMAND(rpgspellid, "i", (int *i), {
        int id = -1;
        if(player1 && *i >= 0)
        {
            char arch[32]; arch[0] = '\0';
            rpg_localclass(arch, sizeof(arch));
            if(arch[0])
            {
                int ids[6]; int n = rpg::classabilities(arch, ids, 6);
                if(*i < n) id = ids[*i];
            }
        }
        intret(id);
    });

    // Action-bar assignment (Nov 27): the Spells panel's ADD TO BAR button
    // calls rpghotbarassign with the row's ability id; the button label
    // reads rpghotbarslot to show ON BAR <slot> once assigned (clicking
    // then unassigns). Assign/unassign are real actions, so they take the
    // hardware gate like rpgbuy/rpgequip; a real button click passes it.
    // rpghotbarmap prints the resolved 10 slots for the log/verify path.
    ICOMMAND(rpghotbarslot, "i", (int *i), { intret(player1 ? rpg::hotbarslot(player1->name, *i) : 0); });
    ICOMMAND(rpghotbarmap, "", (), {
        if(!player1) return;
        int map[rpg::HOTBAR_SLOTS];
        int filled = rpg::hotbarmap(player1->name, map, rpg::HOTBAR_SLOTS);
        defformatstring(s)("hotbar %s:", player1->name);
        loopi(rpg::HOTBAR_SLOTS) { defformatstring(part)(" %d", map[i]); concatstring(s, part); }
        conoutf("%s (filled %d)", s, filled);
    });
    ICOMMAND(rpghotbarassign, "i", (int *i), {
        if(!require_hardware_event("rpghotbarassign")) return;
        if(!player1) return;
        int slot = 0;
        if(rpg::hotbarassign(player1->name, *i, slot)) conoutf("hotbar: %s assigned to slot %d", rpg::ability(*i).name, slot);
        else conoutf("hotbar: could not assign %d (not owned, or the bar is full)", *i);
    });
    ICOMMAND(rpghotbarunassign, "i", (int *i), {
        if(!require_hardware_event("rpghotbarunassign")) return;
        if(!player1) return;
        if(rpg::hotbarunassign(player1->name, *i)) conoutf("hotbar: %s removed from the bar", rpg::ability(*i).name);
        else conoutf("hotbar: %d is not assigned", *i);
    });
    // TEST-ONLY (harness): assign/unassign through the same internal path
    // without the hardware gate (Nov 14 sandbox blocks gated commands from
    // -x scripts, so headless checks cannot assign otherwise). Console-only,
    // like the rest of the rpgtest* family.
    ICOMMAND(rpgtesthotbarassign, "i", (int *i), {
        if(!player1) return;
        int slot = 0;
        if(rpg::hotbarassign(player1->name, *i, slot)) conoutf("rpgtesthotbarassign: %s -> slot %d", rpg::ability(*i).name, slot);
        else conoutf("rpgtesthotbarassign: could not assign %d", *i);
    });
    ICOMMAND(rpgtesthotbarunassign, "i", (int *i), {
        if(!player1) return;
        if(rpg::hotbarunassign(player1->name, *i)) conoutf("rpgtesthotbarunassign: %d removed", *i);
        else conoutf("rpgtesthotbarunassign: %d is not assigned", *i);
    });
    // Drag-and-drop step 1 (Dec 1): set ONE stored slot (slot 1..10,
    // ability -1 clears it). Hardware gate like rpghotbarassign; the
    // rpgtest* twin below is the ungated harness variant.
    ICOMMAND(rpghotbarset, "ii", (int *slot, int *ability), {
        if(!require_hardware_event("rpghotbarset")) return;
        if(!player1) return;
        if(rpg::hotbarset(player1->name, *slot, *ability))
        {
            if(*ability < 0) conoutf("hotbar: slot %d cleared", *slot);
            else conoutf("hotbar: %s set to slot %d", rpg::ability(*ability).name, *slot);
        }
        else conoutf("hotbar: could not set slot %d to %d (bad slot, or ability not owned)", *slot, *ability);
    });
    ICOMMAND(rpgtesthotbarset, "ii", (int *slot, int *ability), {
        if(!player1) return;
        if(rpg::hotbarset(player1->name, *slot, *ability))
        {
            if(*ability < 0) conoutf("rpgtesthotbarset: slot %d cleared", *slot);
            else if(rpg::validability(*ability)) conoutf("rpgtesthotbarset: %s -> slot %d", rpg::ability(*ability).name, *slot);
            else conoutf("rpgtesthotbarset: %d -> slot %d", *ability, *slot);
        }
        else conoutf("rpgtesthotbarset: could not set slot %d to %d", *slot, *ability);
    });
    // TEST-ONLY (harness): cast hotbar SLOT <n> through rpg_castslot, the
    // same path abilityN takes, without the hardware gate — so headless
    // checks can prove an assigned ability actually fires from its slot.
    // (rpgtestcast takes an ability id, which skips slot resolution.)
    ICOMMAND(rpgtestcastslot, "i", (int *i), {
        if(!player1) return;
        int aid = rpg::hotbarability(player1->name, *i);
        conoutf("rpgtestcastslot: slot %d -> ability %d", *i, aid);
        rpg_castslot(*i);
    });

    void switchname(const char *name)
    {
        filtertext(player1->name, name, NAMEALLOWSPACES, MAXNAMELEN);
        if(!player1->name[0]) copystring(player1->name, "unnamed");
        if (connectionState == CONNECTION_STATE_CONNECTED) addmsg(N_SWITCHNAME, "rcs", player1, player1->name);
    }
    void printname()
    {
        conoutf("your name is: %s", colorname(player1));
    }
    ICOMMAND(name, "sN", (char *s, int *numargs),
    {
        if(*numargs > 0) switchname(s);
        else if(!*numargs) printname();
        else result(colorname(player1));
    });
    ICOMMAND(getname, "", (), result(player1->name));

    void switchteam(const char *team)
    {
        if(player1->clientnum < 0) filtertext(player1->team, team, false, MAXTEAMLEN);
        else addmsg(N_SWITCHTEAM, "rs", team);
    }
    void printteam()
    {
        conoutf("your team is: %s", player1->team);
    }
    ICOMMAND(team, "sN", (char *s, int *numargs),
    {
        if(*numargs > 0) switchteam(s);
        else if(!*numargs) printteam();
        else result(player1->team);
    });
    ICOMMAND(getteam, "", (), result(player1->team));

    void sendmapinfo()
    {
        if(connectionState != CONNECTION_STATE_CONNECTED) { DEBUG_ERROR("Trying to send map info while not connected."); return; }
        sendcrc = true;
        if(player1->state!=CS_SPECTATOR || player1->privilege) senditemstoserver = true;
    }

    void writeclientinfo(stream *f)
    {
        f->printf("name %s\n", escapestring(player1->name));
    }

    bool allowedittoggle()
    {
        if(editmode) return true;
        if(isconnected() && multiplayer(false) && !m_edit)
        {
            conoutf(CON_ERROR, "editing in multiplayer requires coop edit mode (1)");
            return false;
        }
        if(identexists("allowedittoggle") && !execute("allowedittoggle"))
            return false;
        return true;
    }

    // Quiet edit-availability check for menus (Dec 3, 2026, editor fix):
    // true everywhere edittoggle can engage (offline, local SP incl. the
    // RPG world, coop edit, or already editing); false only in online
    // non-edit multiplayer, where allowedittoggle() refuses. Unlike
    // allowedittoggle() it prints nothing and does NOT consult the
    // allowedittoggle alias: the allowspedit key hold is a press-time
    // rule, not a visibility rule — in SP modes the button shows and a
    // click without the key prints the hold-the-key error, same as the
    // E key. The sspause Map Editor button uses this: the old condition
    // (! (isconnected)) hid the button in local SP, where the client
    // IS connected (to its own local server) yet editing is allowed.
    ICOMMAND(editallowed, "", (), intret(editmode || !(isconnected() && multiplayer(false) && !m_edit)));

    void edittoggled(bool on)
    {
        addmsg(N_EDITMODE, "ri", on ? 1 : 0);
        if(player1->state==CS_DEAD) deathstate(player1, true);
        else if(player1->state==CS_EDITING && player1->editstate==CS_DEAD) showscores(false);
        disablezoom();
        player1->suicided = player1->respawned = -2;
    }

    const char *getclientname(int cn)
    {
        fpsent *d = getclient(cn);
        return d ? d->name : "";
    }
    ICOMMAND(getclientname, "i", (int *cn), result(getclientname(*cn)));

    const char *getclientteam(int cn)
    {
        fpsent *d = getclient(cn);
        return d ? d->team : "";
    }
    ICOMMAND(getclientteam, "i", (int *cn), result(getclientteam(*cn)));

    int getclientmodel(int cn)
    {
        fpsent *d = getclient(cn);
        return d ? d->playermodel : -1;
    }
    ICOMMAND(getclientmodel, "i", (int *cn), intret(getclientmodel(*cn)));

    const char *getclienticon(int cn)
    {
        fpsent *d = getclient(cn);
        if(!d || d->state==CS_SPECTATOR) return "spectator";

        const playermodelinfo &mdl = getplayermodelinfo(d);

        const char *icon = isteam(player1->team, d->team) ? mdl.blueicon : mdl.redicon;
        return (!m_teammode || d->isInfected() || icon == NULL) ? mdl.ffaicon : icon;
    }
    ICOMMAND(getclienticon, "i", (int *cn), result(getclienticon(*cn)));

    bool ismaster(int cn)
    {
        fpsent *d = getclient(cn);
        return d && d->privilege >= PRIV_MASTER;
    }
    ICOMMAND(ismaster, "i", (int *cn), intret(ismaster(*cn) ? 1 : 0));

    bool isadmin(int cn)
    {
        fpsent *d = getclient(cn);
        return d && d->privilege >= PRIV_ADMIN;
    }
    ICOMMAND(isadmin, "i", (int *cn), intret(isadmin(*cn) ? 1 : 0));

    ICOMMAND(getmastermode, "", (), intret(mastermode));
    ICOMMAND(mastermodename, "i", (int *mm), result(server::mastermodename(*mm, "")));

    bool isspectator(int cn)
    {
        fpsent *d = getclient(cn);
        return d && d->state==CS_SPECTATOR;
    }
    ICOMMAND(isspectator, "i", (int *cn), intret(isspectator(*cn) ? 1 : 0));

    bool isai(int cn, int type)
    {
        fpsent *d = getclient(cn);
        int aitype = type > 0 && type < ai::AI_TYPE_NUM ? type : ai::AI_TYPE_BOT;
        return d && d->ai.type==aitype;
    }
    ICOMMAND(isai, "ii", (int *cn, int *type), intret(isai(*cn, *type) ? 1 : 0));

    int parseplayer(const char *arg)
    {
        char *end;
        int n = strtol(arg, &end, 10);
        if(*arg && !*end)
        {
            if(n!=player1->clientnum && !clients.inrange(n)) return -1;
            return n;
        }
        // try case sensitive first
        loopv(players)
        {
            fpsent *o = players[i];
            if(!strcmp(arg, o->name)) return o->clientnum;
        }
        // nothing found, try case insensitive
        loopv(players)
        {
            fpsent *o = players[i];
            if(!strcasecmp(arg, o->name)) return o->clientnum;
        }
        return -1;
    }
    ICOMMAND(getclientnum, "s", (char *name), intret(name[0] ? parseplayer(name) : player1->clientnum));

    void listclients(bool local, bool bots)
    {
        vector<char> buf;
        string cn;
        int numclients = 0;
        if(local && connectionState == CONNECTION_STATE_CONNECTED)
        {
            formatstring(cn)("%d", player1->clientnum);
            buf.put(cn, strlen(cn));
            numclients++;
        }
        loopv(clients) if(clients[i] && (bots || clients[i]->ai.type == ai::AI_TYPE_NONE))
        {
            formatstring(cn)("%d", clients[i]->clientnum);
            if(numclients++) buf.add(' ');
            buf.put(cn, strlen(cn));
        }
        buf.add('\0');
        result(buf.getbuf());
    }
    ICOMMAND(listclients, "bb", (int *local, int *bots), listclients(*local>0, *bots!=0));

    void clearbans()
    {
        addmsg(N_CLEARBANS, "r");
    }
    COMMAND(clearbans, "");

    void kick(const char *arg)
    {
        int i = parseplayer(arg);
        if(i>=0 && i!=player1->clientnum) addmsg(N_KICK, "ri", i);
    }
    COMMAND(kick, "s");

    void setteam(const char *arg1, const char *arg2)
    {
        int i = parseplayer(arg1);
        if(i>=0 && i!=player1->clientnum) addmsg(N_SETTEAM, "ris", i, arg2);
    }
    COMMAND(setteam, "ss");
    ICOMMAND(switchteamcn, "i", (int *cn), defformatstring(who)("%d", *cn); if (!strcmp(getclientteam(*cn), TEAM_0)) { setteam(who, TEAM_1); } else { setteam(who, TEAM_0); } );

    void hashpwd(const char *pwd)
    {
        if(player1->clientnum<0) return;
        string hash;
        server::hashpassword(player1->clientnum, sessionid, pwd, hash);
        result(hash);
    }
    COMMAND(hashpwd, "s");

    void setmaster(const char *arg, const char *who)
    {
        if(!arg[0]) return;
        int val = 1, target = -1;
        if(who[0])
        {
            target = parseplayer(who);
            if(target < 0) return;
        }
        string hash = "";
        if(!arg[1] && isdigit(arg[0])) val = parseint(arg);
        else
        {
            if(target != player1->clientnum && target >= 0) return;
            server::hashpassword(player1->clientnum, sessionid, arg, hash);
        }
        addmsg(N_SETMASTER, "riis", target == -1 ? player1->clientnum : target, val, hash);
    }
    COMMAND(setmaster, "ss");
    ICOMMAND(mastermode, "i", (int *val), addmsg(N_MASTERMODE, "ri", *val));

    void togglespectator(int val, const char *who)
    {
        int i = who[0] ? parseplayer(who) : player1->clientnum;
        if(i>=0) addmsg(N_SPECTATOR, "rii", i, val);
    }
    ICOMMAND(spectator, "is", (int *val, char *who), togglespectator(*val, who));

    ICOMMAND(checkmaps, "", (), addmsg(N_CHECKMAPS, "r"));

    VARP(localmode, MIN_GAMEMODE, DEFAULT_MODE, MAX_GAMEMODE);
    SVARP(localmap, DEFAULT_MAP);

    VARP(lobbymode, MIN_GAMEMODE, DEFAULT_MODE, MAX_GAMEMODE);
    SVARP(lobbymap, DEFAULT_MAP);

    // Stronger gate (Oct 26, Ed): developer-only edit flag. Persistent (VARP),
    // default 0 (players cannot edit). Ed sets `dev_edit 1` in console once;
    // it saves to config, so it persists. Checked by allowedittoggle (CFG)
    // and by the `mode` command (setmode below).
    VARP(dev_edit, 0, 0, 1);

    int gamemode = INT_MAX, nextmode = INT_MAX;
    string clientmap = "";
    // Incoming map for preload-time gating (load-time fix, Oct 22): set in
    // changemapserv() before load_world(); read via getincomingmapname().
    static string incomingmapname = "";
    const char *getincomingmapname() { return incomingmapname; }

    // Battlegrounds load screen flag (Oct 31): true only between
    // changemapserv's load_world() and startgame() for a battleground
    // changemap, so the dedicated load screen shows exactly for
    // battleground match loads — never for RPG loads, menus, edits, or
    // in-match progress calls (a texture load mid-match must not redraw it).
    static bool bgloading = false;

    bool getbgloadinfo(const char *&mapdisplay, const char *&modelabel, const char *&flavor)
    {
        if(!bgloading) return false;
        // Battleground map display names (Ed's naming). Twin Keeps is the
        // CTF map; Riverbend is the KOTH map; Crater Battlefield is the
        // TFF map. ("Frostgate Keep" was the planned KOTH name; Ed chose
        // Riverbend Nov 6, and the queue text was updated to match.)
        if(!strcmp(incomingmapname, "ctf_twinkeeps_b1"))
        {
            mapdisplay = "Twin Keeps";
            // Only mode 7 (CTF) is used by the battleground flow today; the
            // fallback covers any future battleground mode id.
            modelabel = gamemode == 7 ? "Capture the Flag" : server::modename(gamemode);
        }
        else if(!strcmp(incomingmapname, "koth_riverbend_b1"))
        {
            mapdisplay = "Riverbend";
            modelabel = "King of the Hill";
        }
        else if(!strcmp(incomingmapname, "tff_craterbattlefield_b1"))
        {
            mapdisplay = "Crater Battlefield";
            modelabel = "Team Free-For-All";
        }
        else return false;
        // Neutral prepare line: the Abbott flavor draft was never approved,
        // so no lore line is used here until Ed supplies one.
        flavor = "Prepare for battle.";
        return true;
    }

    void changemapserv(const char *name, int mode)        // forced map change from the server
    {
        diaglog("changemapserv: entry name='%s' mode=%d", name ? name : "", mode);
        // Effekseer (Flamestrike proof, Dec 8): stop any live effect and
        // drop the AoE entries so a map change cannot leave an effect
        // playing.
        rpg_clear_aoefxs();
        // Battlegrounds (v0.1.40): remember the previous map/mode for
        // the Abbott return spawn, and clear the queue display (the
        // match map load replaces it with the start countdown).
        copystring(bgprevmap, getclientmap());
        bgprevmode = gamemode;
        bgqueue_until = 0;
        if(multiplayer(false) && !m_mp(mode))
        {
            conoutf(CON_ERROR, "mode %s (%d) not supported in multiplayer", server::modename(gamemode), gamemode);
            RR_FOREACH_GAMEMODE
            {
                if(m_mp(i))
                {
                    mode = gameModes[i].id;
                    break;
                }
            }
        }

        // Same-map restart (Dec 27, Ed .223 playtest): the battleground
        // instance preloads the assigned map, the player loads it on
        // redirect, runs around during the arrival grace, and then the
        // match-start changemap reloads the identical map/mode from
        // scratch (~60s on the game PC) before the countdown. That
        // second full load is the "sudden restart" and most of the
        // 1m5s load. When the incoming map/mode is already loaded,
        // skip load_world entirely and just reset match state via
        // startmap() (respawn + entity reset, the same tail
        // load_world runs) and startgame() below.
        bool samemap = name && name[0] && clientmap[0] && !strcmp(name, clientmap) && mode == gamemode && !editmode && !bgsync_forcereload;
        bgsync_forcereload = false;
        gamemode = mode;
        nextmode = mode;
        if(editmode) toggleedit();
        if(m_demo) { entities::resetspawns(); return; }
        copystring(incomingmapname, name ? name : "");
        // BG map auto-sync: report our bundle hash for this map once
        // loaded (sendmessages, next to N_MAPCRC). Set even if the
        // load then fails (missing .ogz -> emptymap), so a client
        // missing the map entirely still gets pushed the bundle.
        if(name && rpg::bgmap(name)) { sendbgsync = true; copystring(bgsyncmap, name); }
        // Battlegrounds load screen (Oct 31): arm the dedicated screen for
        // this load only when it is a battleground match changemap (mode 7
        // into Twin Keeps), or any non-edit load of Riverbend or Crater
        // Battlefield — the KOTH/TFF flows arm on the map name, same as
        // Riverbend did before the mode ids existed.
        // Cleared after startgame() below; the m_demo early-return above
        // never arms it.
        bgloading = !samemap && ((mode == 7 && name && !strcmp(name, "ctf_twinkeeps_b1")) || (name && !strcmp(name, "koth_riverbend_b1") && !editmode) || (name && !strcmp(name, "tff_craterbattlefield_b1") && !editmode));
        // --- RPG: editor Phase 1 (Oct 24, 2026) ---
        // Load per-map NPCs BEFORE the preload loop below, so the loop
        // preloads the models for THIS map's NPC file, not the previous map's.
        // Falls back to the hardcoded table when npcs_<map>.cfg is missing.
        if(name && name[0]) rpg::loadnpcs(name);
        // Mining (Dec 29): gather nodes are per-map content beside
        // the NPCs (data/rpg/gather_<map>.cfg); reset the synced
        // active/charges + swing cache so the old map's veins never
        // render or prompt on the new one. The server full-syncs
        // node state on join (N_RPG_GATHERNODE).
        rpg_gather_reset();
        if(name && name[0]) rpg::loadgather(name);
        // --- RPG: quest load fix (Oct 26, 2026) ---
        // Load quests AFTER NPCs, so ss_quest_giver ids resolve against the
        // full NPC table. loadquests() is a no-op once loaded and retries
        // on later map changes until it succeeds.
        // Only on a real map load: an empty map has no NPC table to resolve
        // against, and quests are not needed there.
        if(name && name[0]) rpg::loadquests();
        // --- RPG: spawn table load (Nov 28, Claude plan item 5) ---
        // Same hook as the server: spawns are content (data/rpg/spawns_<map>.cfg).
        if(name && name[0]) rpg::loadspawns(name);
        // --- RPG: Shattered Shield (load-time fix, Oct 22) ---
        // Warm the quest-giver NPC models BEFORE load_world() queues and
        // flushes. game::preload() runs before startmap() publishes the new
        // clientmap, so the old home of this loop (keyed on getclientmap())
        // never fired on first entry — Maren/Tomas/Corvin then cold-decoded
        // on the first frame instead of behind the progress bar.
        if(!samemap && rpg::mapactive(name))
        {
            diaglog("changemapserv: warming %d NPC models", rpg::npccount());
            for(int i = 0; i < rpg::npccount(); i++)
            {
                const rpg::npcdef *nd = rpg::npcat(i);
                if(nd && nd->model && nd->model[0])
                {
                    diaglog("changemapserv: preload NPC model '%s'", nd->model);
                    preloadmodel(nd->model);
                    diaglog("changemapserv: preloaded NPC model '%s'", nd->model);
                }
            }
            diaglog("changemapserv: NPC models warmed");
            // Mining (Dec 29): warm the vein models (from the loaded
            // kind table, so content renames just work; duplicates
            // are cached) + the pickaxe vwep behind the same load
            // bar, so the first vein/swing never cold-decodes.
            loopi(rpg_gather_nodecount()) preloadmodel(rpg_gather_nodemodel(i));
            preloadmodel("playermodels/vwep/pickaxe");
        }
        int t0 = SDL_GetTicks();
        if(samemap)
        {
            diaglog("changemapserv: same map/mode already loaded, skipping load_world");
            conoutf("rpg: match restart on %s: map already loaded, no reload", name);
            startmap(name);
        }
        else
        {
            diaglog("changemapserv: calling load_world('%s')", name ? name : "");
            if((m_edit && !name[0]) || !load_world(name))
            {
                emptymap(0, true, name);
                senditemstoserver = false;
            }
        }
        diaglog("changemapserv: load_world returned, calling startgame()");
        startgame();
        diaglog("changemapserv: startgame returned");
        bgloading = false;
        if(rpg_loadprofile) conoutf("rpgprof: changemapserv(%s): load_world+startgame %dms", name ? name : "", SDL_GetTicks()-t0);
        // v0.1.40 (Ed Oct 30, .39 note 5): entering an RPG map clears the
        // visible console, so the map-load chatter (LOADED entities, the
        // fps-header warning, READ MAP, GAME MODE, RECORDING DEMO) is off
        // the screen. clearconsole pops only the visible conlines buffer:
        // log-file/stdout history is intact, and demo recording itself is
        // NOT disabled. Gated on map identity (Dec 11, Ed), not mode:
        // a wrong mode (FFA on rpg_01) used to skip the clear and leave
        // load chatter over the spawn fade. FPS maps keep their console.
        if(rpg::mapactive(name)) execute("clearconsole");
        // Battleground music: entering a battleground starts the battle
        // theme at once; leaving one resumes the normal playlist.
        // bgprevmode holds the mode we came from (set above, before
        // gamemode = mode). playASong re-checks isbattleground, so the
        // theme loops for the whole match and normal music resumes after.
        if(bg_isbgmode(mode) && !bg_isbgmode(bgprevmode))
            execute("music \"packages/sounds/music/battleThemeA.ogg\" playASong");
        else if(!bg_isbgmode(mode) && bg_isbgmode(bgprevmode))
            execute("playASong");
    }

    int getmode() { return gamemode; };
    void setmode(int mode)
    {
        if(multiplayer(false) && !m_mp(mode))
        {
            conoutf(CON_ERROR, "mode %s (%d) not supported in multiplayer",  server::modename(mode), mode);
            intret(0);
            return;
        }
        // Stronger gate (Oct 26, Ed): players cannot switch modes on their own.
        // Game-triggered changes (server forcemap, changemapserv, battleground
        // queue) do not call setmode, so they bypass this gate by design.
        if(!dev_edit)
        {
            conoutf(CON_ERROR, "mode switching is restricted to developers");
            intret(0);
            return;
        }
        nextmode = mode;
        intret(1);
    }
    ICOMMAND(mode, "i", (int *val), setmode(*val));
    ICOMMAND(getmode, "", (), intret(gamemode));
    ICOMMAND(getmodename, "i", (int *i), result(server::modename(*i)));
    ICOMMAND(timeremaining, "i", (int *formatted),
    {
        int val = max(maplimit - lastmillis, 0)/1000;
        if(*formatted)
        {
            defformatstring(str)("%d:%02d", val/60, val%60);
            result(str);
        }
        else intret(val);
    });
    ICOMMANDS("m_noitems", "i", (int *mode), { int gamemode = *mode; intret(m_noitems); });
    ICOMMANDS("m_noammo", "i", (int *mode), { int gamemode = *mode; intret(m_noammo); });
    ICOMMANDS("m_insta", "i", (int *mode), { int gamemode = *mode; intret(m_insta); });
    ICOMMANDS("m_tactics", "i", (int *mode), { int gamemode = *mode; intret(m_tactics); });
    ICOMMANDS("m_efficiency", "i", (int *mode), { int gamemode = *mode; intret(m_efficiency); });
    ICOMMANDS("m_capture", "i", (int *mode), { int gamemode = *mode; intret(m_capture); });
    ICOMMANDS("m_regencapture", "i", (int *mode), { int gamemode = *mode; intret(m_regencapture); });
    ICOMMANDS("m_ctf", "i", (int *mode), { int gamemode = *mode; intret(m_ctf); });
    ICOMMANDS("m_koth", "i", (int *mode), { int gamemode = *mode; intret(m_koth); });
    ICOMMANDS("m_tff", "i", (int *mode), { int gamemode = *mode; intret(m_tff); });
    ICOMMANDS("m_protect", "i", (int *mode), { int gamemode = *mode; intret(m_protect); });
    ICOMMANDS("m_hold", "i", (int *mode), { int gamemode = *mode; intret(m_hold); });
    ICOMMANDS("m_infection", "i", (int *mode), { int gamemode = *mode; intret(m_infection); });
    ICOMMANDS("m_juggernaut", "i", (int *mode), { int gamemode = *mode; intret(m_juggernaut); });
    ICOMMANDS("m_teammode", "i", (int *mode), { int gamemode = *mode; intret(m_teammode); });
    ICOMMANDS("m_demo", "i", (int *mode), { int gamemode = *mode; intret(m_demo); });
    ICOMMANDS("m_edit", "i", (int *mode), { int gamemode = *mode; intret(m_edit); });
    ICOMMANDS("m_lobby", "i", (int *mode), { int gamemode = *mode; intret(m_lobby); });
    ICOMMANDS("m_sp", "i", (int *mode), { int gamemode = *mode; intret(m_sp); });
    ICOMMANDS("m_dmsp", "i", (int *mode), { int gamemode = *mode; intret(m_dmsp); });
    ICOMMANDS("m_classicsp", "i", (int *mode), { int gamemode = *mode; intret(m_classicsp); });
    ICOMMANDS("m_survival", "i", (int *mode), { int gamemode = *mode; intret(m_survival); });
    ICOMMANDS("m_survivalb", "i", (int *mode), { int gamemode = *mode; intret(m_survivalb); });
    ICOMMANDS("m_oneteam", "i", (int *mode), { int gamemode = *mode; intret(m_oneteam); });

    extern int sortvotes;
    struct mapvote
    {
        vector<fpsent *> players;
        string map;
        int millis, mode, muts;

        mapvote() {}
        ~mapvote() { players.shrink(0); }

        static bool compare(const mapvote &a, const mapvote &b)
        {
            if(sortvotes)
            {
                return a.players.length() < b.players.length();
            }
            else
            {
                return a.millis < b.millis;
            }
        }
    };
    vector<mapvote> mapvotes;

    VARFP(sortvotes, 0, 0, 1, mapvotes.sort(mapvote::compare));
    VARFP(cleanvotes, 0, 0, 1, {
        if(cleanvotes && !mapvotes.empty()) loopvrev(mapvotes) if(mapvotes[i].players.empty()) mapvotes.remove(i);
    });

    void clearvotes()
    {
        mapvotes.shrink(0);
    }
    
    void clearvotes(fpsent *d, bool msg)
    {
        int found = 0;
        loopvrev(mapvotes) if(mapvotes[i].players.find(d) >= 0)
        {
            found++;
            mapvotes[i].players.removeobj(d);
            if(cleanvotes && mapvotes[i].players.empty()) mapvotes.remove(i);
        }
        if(found)
        {
            if(!mapvotes.empty()) mapvotes.sort(mapvote::compare);
            if(msg && d == game::player1) conoutf(CON_INFO, "%s cleared their previous vote", game::colorname(d));
        }
        if(d == player1)
        {
            addmsg(N_CLEARVOTE, "r");
        }
    }

    void vote(fpsent *d, const char *text, int mode)
    {
        mapvote *m = NULL;
        if(!mapvotes.empty()) loopvrev(mapvotes)
        {
            if(mapvotes[i].players.find(d) >= 0)
            {
                if(!strcmp(text, mapvotes[i].map) && mode == mapvotes[i].mode) return;
                mapvotes[i].players.removeobj(d);
                if(cleanvotes && mapvotes[i].players.empty()) mapvotes.remove(i);
            }
            if(!strcmp(text, mapvotes[i].map) && mode == mapvotes[i].mode) m = &mapvotes[i];
        }
        if(!m)
        {
            m = &mapvotes.add();
            copystring(m->map, text);
            m->mode = mode;
            m->millis = totalmillis;
        }
        m->players.add(d);
        mapvotes.sort(mapvote::compare);
    }

    void getvotes(int vote, int prop, int idx)
    {
        if(vote < 0) intret(mapvotes.length());
        else if(mapvotes.inrange(vote))
        {
            mapvote &v = mapvotes[vote];
            if(prop < 0) intret(4);
            else switch(prop)
            {
                case 0:
                    if(idx < 0) intret(v.players.length());
                    else if(v.players.inrange(idx)) intret(v.players[idx]->clientnum);
                    break;
                case 1: intret(v.mode); break;
                case 2: result(v.map); break;
            }
        }
    }
    
    ICOMMAND(clearvote, "", (), {
        clearvotes(player1, true);
    });
    ICOMMAND(getvote, "iiiN", (int *vote, int *prop, int *idx, int *numargs), {
        getvotes(*numargs >= 1 ? *vote : -1, *numargs >= 2 ? *prop : -1, *numargs >= 3 ? *idx : -1);
    });

    void changemap(const char *name, int mode) // request map change, server may ignore
    {
        if(m_checknot(mode, M_EDIT) && !name[0])
            name = clientmap[0] ? clientmap : (remote ? lobbymap : localmap);
        if(!remote)
        {
            server::forcemap(name, mode);
            if(!isconnected()) localconnect();
        }
        else if(player1->state!=CS_SPECTATOR || player1->privilege >= PRIV_MASTER) addmsg(N_MAPVOTE, "rsi", name, mode);
    }
    void changemap(const char *name)
    {
        changemap(name, m_valid(nextmode) ? nextmode : (remote ? lobbymode : localmode));
    }

    ICOMMAND(map, "s", (char *name), changemap(name));

    void forceedit(const char *name)
    {
        changemap(name, 1);
    }

    void newmap(int size)
    {
        addmsg(N_NEWMAP, "ri", size);
    }

    int needclipboard = -1;

    void sendclipboard()
    {
        uchar *outbuf = NULL;
        int inlen = 0, outlen = 0;
        if(!packeditinfo(localedit, inlen, outbuf, outlen))
        {
            outbuf = NULL;
            inlen = outlen = 0;
        }
        packetbuf p(16 + outlen, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_CLIPBOARD);
        putint(p, inlen);
        putint(p, outlen);
        if(outlen > 0) p.put(outbuf, outlen);
        sendclientpacket(p.finalize(), 1);
        needclipboard = -1;
    }

    void edittrigger(const selinfo &sel, int op, int arg1, int arg2, int arg3)
    {
        if(m_edit) switch(op)
        {
            case EDIT_FLIP:
            case EDIT_COPY:
            case EDIT_PASTE:
            case EDIT_DELCUBE:
            {
                switch(op)
                {
                    case EDIT_COPY: needclipboard = 0; break;
                    case EDIT_PASTE:
                        if(needclipboard > 0)
                        {
                            c2sinfo(true);
                            sendclipboard();
                        }
                        break;
                }
                addmsg(N_EDITF + op, "ri9i4",
                   sel.o.x, sel.o.y, sel.o.z, sel.s.x, sel.s.y, sel.s.z, sel.grid, sel.orient,
                   sel.cx, sel.cxs, sel.cy, sel.cys, sel.corner);
                break;
            }
            case EDIT_ROTATE:
            {
                addmsg(N_EDITF + op, "ri9i5",
                   sel.o.x, sel.o.y, sel.o.z, sel.s.x, sel.s.y, sel.s.z, sel.grid, sel.orient,
                   sel.cx, sel.cxs, sel.cy, sel.cys, sel.corner,
                   arg1);
                break;
            }
            case EDIT_MAT:
            case EDIT_FACE:
            case EDIT_TEX:
            {
                addmsg(N_EDITF + op, "ri9i6",
                   sel.o.x, sel.o.y, sel.o.z, sel.s.x, sel.s.y, sel.s.z, sel.grid, sel.orient,
                   sel.cx, sel.cxs, sel.cy, sel.cys, sel.corner,
                   arg1, arg2);
                break;
            }
            case EDIT_REPLACE:
            {
                addmsg(N_EDITF + op, "ri9i7",
                   sel.o.x, sel.o.y, sel.o.z, sel.s.x, sel.s.y, sel.s.z, sel.grid, sel.orient,
                   sel.cx, sel.cxs, sel.cy, sel.cys, sel.corner,
                   arg1, arg2, arg3);
                break;
            }
            case EDIT_REMIP:
            {
                addmsg(N_EDITF + op, "r");
                break;
            }
        }
    }

    void printvar(fpsent *d, ident *id)
    {
        if(id) switch(id->type)
        {
            case ID_VAR:
            {
                int val = *id->storage.i;
                string str;
                if(val < 0)
                    formatstring(str)("%d", val); 
                else if(id->flags&IDF_HEX && id->maxval==0xFFFFFF)
                    formatstring(str)("0x%.6X (%d, %d, %d)", val, (val>>16)&0xFF, (val>>8)&0xFF, val&0xFF);
                else
                    formatstring(str)(id->flags&IDF_HEX ? "0x%X" : "%d", val);
                conoutf("%s set map var \"%s\" to %s", colorname(d), id->name, str);
                break;
            }
            case ID_FVAR:
                conoutf("%s set map var \"%s\" to %s", colorname(d), id->name, floatstr(*id->storage.f));
                break;
            case ID_SVAR:
                conoutf("%s set map var \"%s\" to \"%s\"", colorname(d), id->name, *id->storage.s);
                break;
        }
    }

    void vartrigger(ident *id)
    {
        if(!m_edit) return;
        switch(id->type)
        {
            case ID_VAR:
                addmsg(N_EDITVAR, "risi", ID_VAR, id->name, *id->storage.i);
                break;

            case ID_FVAR:
                addmsg(N_EDITVAR, "risf", ID_FVAR, id->name, *id->storage.f);
                break;

            case ID_SVAR:
                addmsg(N_EDITVAR, "riss", ID_SVAR, id->name, *id->storage.s);
                break;
            default: return;
        }
        printvar(player1, id);
    }

    void pausegame(bool val)
    {
        if(connectionState != CONNECTION_STATE_CONNECTED) return;
        if(!remote) server::forcepaused(val);
        else addmsg(N_PAUSEGAME, "ri", val ? 1 : 0);
    }
    ICOMMAND(pausegame, "i", (int *val), pausegame(*val > 0));
    ICOMMAND(paused, "iN$", (int *val, int *numargs, ident *id),
    { 
        if(*numargs > 0) pausegame(clampvar(id, *val, 0, 1) > 0); 
        else if(*numargs < 0) intret(gamepaused ? 1 : 0);
        else printvar(id, gamepaused ? 1 : 0); 
    });

    bool ispaused() { return gamepaused; }

    bool allowmouselook()
    {
        // RPG: on RPG maps the mouse is a free cursor, not a camera control.
        // FPS/battleground maps are untouched.
        // Edit-mode carve-out (user request, Oct 20): while editing, mouse
        // look drives the stock editor camera even on RPG maps (paired with
        // the detachcamera() carve-out in fps.cpp); play mode is unaffected.
        return (!gamepaused || !remote || m_edit) && (!rpg::mapactive(getclientmap()) || editmode);
    }

    // RPG: raw mouse deltas for the free cursor. The engine calls this even
    // when mouse-look is gated off (see main.cpp event loop). Menus consume
    // deltas first via g3d_movecursor, so the world cursor freezes while a
    // menu is open and resumes when it closes.
    void cursormove(int dx, int dy)
    {
        if(rpg_testforce || rpg::mapactive(getclientmap())) rpg::cursoraccum(dx, dy);
        rpg_hotbardragupdate(); // Shift+drag: movement past 12 px makes the drag live
    }

    void changegamespeed(int val)
    {
        if(connectionState != CONNECTION_STATE_CONNECTED) return;
        if(!remote) server::forcegamespeed(val);
        else addmsg(N_GAMESPEED, "ri", val);
    }
    ICOMMAND(gamespeed, "iN$", (int *val, int *numargs, ident *id),
    {
        if(*numargs > 0) changegamespeed(clampvar(id, *val, 10, 1000));
        else if(*numargs < 0) intret(gamespeed);
        else printvar(id, gamespeed);
    });

    int scaletime(int t) { return t*gamespeed; }

    // collect c2s messages conveniently
    vector<uchar> messages;
    int messagecn = -1, messagereliable = false;

    void addmsg(int type, const char *fmt, ...)
    {
        if(connectionState == CONNECTION_STATE_NONE) { DEBUG_ERROR("premature message: %i(%s)", type, fmt); return;}
        static uchar buf[MAXTRANS];
        ucharbuf p(buf, sizeof(buf));
        putint(p, type);
        int numi = 1, numf = 0, nums = 0, mcn = -1;
        bool reliable = false;
        if(fmt)
        {
            va_list args;
            va_start(args, fmt);
            while(*fmt) switch(*fmt++)
            {
                case 'r': reliable = true; break;
                case 'c':
                {
                    fpsent *d = va_arg(args, fpsent *);
                    mcn = !d || d == player1 ? -1 : d->clientnum;
                    break;
                }
                case 'v':
                {
                    int n = va_arg(args, int);
                    int *v = va_arg(args, int *);
                    loopi(n) putint(p, v[i]);
                    numi += n;
                    break;
                }

                case 'i':
                {
                    int n = isdigit(*fmt) ? *fmt++-'0' : 1;
                    loopi(n) putint(p, va_arg(args, int));
                    numi += n;
                    break;
                }
                case 'f':
                {
                    int n = isdigit(*fmt) ? *fmt++-'0' : 1;
                    loopi(n) putfloat(p, (float)va_arg(args, double));
                    numf += n;
                    break;
                }
                case 's': sendstring(va_arg(args, const char *), p); nums++; break;
                case 'm':
                {
                    int n = va_arg(args, int);
                    if(*fmt == '+') putint(p, n);
                    p.put(va_arg(args, uchar *), n);
                    break;
                }
            }
            va_end(args);
        }
        int num = nums || numf ? 0 : numi, msgsize = server::msgsizelookup(type);
        if(msgsize && num!=msgsize) { fatal("inconsistent msg size for %d (is: %d != should be:%d)", type, num, msgsize); }
        if(reliable) messagereliable = true;
        if(mcn != messagecn)
        {
            static uchar mbuf[16];
            ucharbuf m(mbuf, sizeof(mbuf));
            putint(m, N_FROMAI);
            putint(m, mcn);
            messages.put(mbuf, m.length());
            messagecn = mcn;
        }
        messages.put(buf, p.length());
    }

    void connectattempt(const char *name, const char *password, const ENetAddress &address)
    {
        copystring(connectpass, password);
    }

    void connectfail()
    {
        memset(connectpass, 0, sizeof(connectpass));
    }

    void gameconnect(bool _remote)
    {
        remote = _remote;
        if(editmode) toggleedit();
        auth::init();
        // RPG: content data layer (crafting build step 0) - the client loads
        // the same data/rpg defs for display; the server's copy rules.
        rpg::loadcontent();
        // Quest load fix (Oct 26, 2026): quests are NOT loaded here. At
        // connect time the NPC table is still empty, so ss_quest_giver
        // lookups always failed. Quests load at map change instead, after
        // loadnpcs (see changemapserv below).
    }

    // MMO phase 2 (Nov 27): whether N_CONNECT has been sent on this
    // connection. The SERVINFO handler defers sendintro() until the
    // account login completes; rpg_enterworld sends it then. Cleared
    // in gamedisconnect. Defined here (before gamedisconnect) because
    // gamedisconnect clears it.
    static bool rpg_intro_sent = false;
    bool rpg_introsent() { return rpg_intro_sent; }
    // Battleground instances (Step D, Dec 8): true while a redirect is in
    // flight. Set by the N_BG_REDIRECT handler before disconnecting, and
    // read by the N_SERVINFO handler on the new server to re-enter with
    // the remembered character name. Deliberately NOT cleared by
    // gamedisconnect: the disconnect in the middle is part of the flow.
    // It is cleared in the SERVINFO handler once the re-enter fires.
    static bool bgredirect_pending = false;
    // Abbott return (Ed Dec 29: spawned at the starting point, not in
    // front of Lady Abbott): the old inference read bgprevmode/
    // bgprevmap, but the instance->world redirect disconnects with
    // cleanup=true, which resets gamemode=INT_MAX and clientmap="",
    // and changemapserv("rpg_01") then overwrote bgprev with those
    // blanks before the spawn hook ran -- so the hook never fired on
    // the instance path. This flag is set by the redirect handler
    // itself (instance_id 0 = returning to the world), survives the
    // disconnect and the rpg_01 map load like bgredirect_pending,
    // and is consumed by the first rpg_01 spawn. It is cleared if a
    // redirect instead takes us INTO a battleground (instance_id
    // nonzero), so a stale flag can never teleport a later spawn.
    static bool bgreturn_abbott = false;

    void gamedisconnect(bool cleanup)
    {
        if(remote) stopfollowing();
        // Effekseer (Flamestrike proof, Dec 8): stop any live effect and
        // drop the AoE entries on disconnect.
        rpg_clear_aoefxs();
        connectionState = CONNECTION_STATE_NONE;
        rpg_menu_disconnected(bgredirect_pending);
        remote = false;
        player1->clientnum = -1;
        sessionid = 0;
        rpg_intro_sent = false;
        mastermode = MM_OPEN;
        messages.setsize(0);
        messagereliable = false;
        messagecn = -1;
        player1->respawn(gamemode);
        player1->lifesequence = 0;
        player1->state = CS_ALIVE;
        player1->privilege = PRIV_NONE;
        sendcrc = senditemstoserver = false;
        demoplayback = false;
        gamepaused = false;
        gamespeed = 100;
        clearclients(false);
        if(cleanup)
        {
            nextmode = gamemode = INT_MAX;
            clientmap[0] = '\0';
        }
    }

    // v0.1.31 /GPS (Ed, Oct 27): in-game coordinates readout, client-side.
    // Yaw lives only on the client: the server gamestate carries position
    // but no yaw (see the savepos "yaw: not on gamestate" comments in
    // server.cpp), so a server-side /gps could never give the facing
    // Ed needs for NPC placement. Intercept here instead: print the
    // player's exact X Y Z + yaw, plus the NPC yaw that faces the player
    // (player yaw + 180, per Ed's confirmed placement rule: he stands
    // where a player would talk to the NPC, facing the NPC's spot).
    // The "rpg: " prefix routes the line to the chat box System tab
    // via rpg_chat_tap, and nothing is sent to the server, so /gps is
    // never broadcast to other players. Works from World and Clan tabs.
    static bool rpg_gps(char *text)
    {
        if(!text || strncmp(text, "/gps", 4) || (text[4] && text[4] != ' ')) return false;
        if(!player1) { conoutf("rpg: GPS: no player yet."); return true; }
        float pyaw = player1->yaw;
        float npcyaw = pyaw + 180.0f;
        while(npcyaw >= 360.0f) npcyaw -= 360.0f;
        while(npcyaw < 0.0f) npcyaw += 360.0f;
        // v0.1.31 fix: two short lines, not one long one. The chat
        // box truncates long lines at its right edge, so the single
        // line version cut off the yaw in game (headless proof v31).
        defformatstring(gps1)("rpg: GPS map %s pos (%.0f, %.0f, %.0f)",
            getclientmap(), player1->o.x, player1->o.y, player1->o.z);
        defformatstring(gps2)("rpg: GPS yaw %.0f -- NPC yaw %.0f", pyaw, npcyaw);
        conoutf("%s", gps1);
        conoutf("%s", gps2);
        return true;
    }
    // WoW chat Phase 3 (Nov 25): slash-command parsing for the chat input.
    // Runs in toserver()/sayteam()/sayclan() AFTER the hardware-event gate
    // and throttle, BEFORE the local echo and the channel send. Returns true
    // when the line was a slash command handled here; false means "not a
    // command we own — send it on as plain text" (the server's rpg_chatcmd
    // handles /phelp, /clancreate and the rest via N_TEXT, as before).
    // Owned commands: /w, /whisper, /t, /tell <name> <msg>; /r, /reply <msg>;
    // /g, /guild <msg>; /world, /clan, /system, /say (channel aliases).
    // NOTE: a leading "y" from the Y key (Phase 2 open flag: Y types a stray
    // "y" into the input by the same SDL_TEXTINPUT mechanism as "/") means a
    // "/w ..." typed after Y arrives as "y/w ..." and is NOT a command —
    // the player must delete the stray "y" first.
    static string rpg_lastwhisperfrom; // sticky whisper partner: last conversation (set on send AND receive), for /r and the Whisper tab
    static void rpg_sendwhisper(const char *target, const char *text) // raw send only: gate + throttle already passed by the caller
    {
        if(!target || !target[0]) { conoutf("rpg: Whisper to whom? Use /w <name> <message>."); return; }
        if(!text || !text[0]) { conoutf("rpg: Usage: /w <name> <message>"); return; }
        copystring(rpg_lastwhisperfrom, target); // sticky: sending starts/continues the conversation
        // no local echo: the server sends the inform packet back (the
        // CHAT_MSG_WHISPER_INFORM copy), so the sender's line is a real
        // server packet too. Errors come back as System-tab rpg_qmsg lines.
        addmsg(N_RPG_CHAT, "riss", CHAT_MSG_WHISPER, target, text);
    }
    static void rpg_sendclan(const char *text) // raw send only: server inform copy echoes on confirm (Dec 11, mirror whisper)
    {
        if(!text || !text[0]) return;
        addmsg(N_RPG_CHAT, "riss", CHAT_MSG_GUILD, "", text);
    }
    static void rpg_sendparty(const char *text) // raw send only: server inform copy echoes on confirm (Dec 22, mirror clan)
    {
        if(!text || !text[0]) return;
        addmsg(N_RPG_CHAT, "riss", CHAT_MSG_PARTY, "", text);
    }
    // Dec 11: System tab input is blocked with a visible note, never broadcast.
    ICOMMAND(rpgchatblocked, "", (), { conoutf("rpg: The System tab is read-only. Switch to World, Clan, Party or Whisper to chat."); });
    // Dec 11: dynamic chat prompt so the sticky whisper target is visible.
    // Dec 22: live version read by drawrpgchat every frame, so Tab cycling
    // and tab clicks while typing update the prompt immediately.
    const char *rpg_chatpromptlive()
    {
        extern int rpg_chattab;
        static string p;
        if(rpg_chattab == RPG_CHAT_WHISPER && rpg_lastwhisperfrom[0])
            formatstring(p)("[Whisper: %s]", rpg_lastwhisperfrom);
        else if(rpg_chattab == RPG_CHAT_SYSTEM) copystring(p, "[System: read-only]");
        else if(rpg_chattab == RPG_CHAT_CLAN) copystring(p, "[Clan]");
        else if(rpg_chattab == RPG_CHAT_PARTY) copystring(p, "[Party]");
        else copystring(p, "[Chat]");
        return p;
    }
    ICOMMAND(rpgchatprompt, "", (), { result(rpg_chatpromptlive()); });
    static bool rpg_chatslash(char *text)
    {
        if(!text || text[0] != '/') return false;
        // split "/cmd rest"
        string cmd, rest;
        const char *sp = strchr(text, ' ');
        if(sp) { copystring(cmd, text, min(int(sp - text) + 1, (int)sizeof(cmd))); copystring(rest, sp + 1); }
        else { copystring(cmd, text); rest[0] = '\0'; }
        // Dec 11: trim leading spaces (social window prefill "/w  Name  "
        // gave an empty target and a silent drop). Never silent on error.
        { const char *r = rest; while(*r == ' ') r++; if(r != rest) memmove(rest, r, strlen(r) + 1); }
        // ---- /w <name> <msg> (also /whisper, /t, /tell) ----
        if(!strcmp(cmd, "/w") || !strcmp(cmd, "/whisper") || !strcmp(cmd, "/t") || !strcmp(cmd, "/tell"))
        {
            const char *sp2 = strchr(rest, ' ');
            if(!sp2 || sp2 == rest) { conoutf("rpg: Whisper to whom? Use /w <name> <message>."); return true; }
            const char *msg = sp2 + 1; while(*msg == ' ') msg++;
            if(!msg[0]) { conoutf("rpg: Usage: /w <name> <message>"); return true; }
            string target; copystring(target, rest, min(int(sp2 - rest) + 1, (int)sizeof(target)));
            rpg_sendwhisper(target, msg);
            return true;
        }
        // ---- /r <msg> (also /reply): reply to the last whisper sender ----
        if(!strcmp(cmd, "/r") || !strcmp(cmd, "/reply"))
        {
            if(!rest[0]) { conoutf("rpg: Usage: /r <message> (replies to the last whisper)"); return true; }
            if(!rpg_lastwhisperfrom[0]) { conoutf("rpg: Nobody has whispered you yet."); return true; }
            rpg_sendwhisper(rpg_lastwhisperfrom, rest);
            return true;
        }
        // ---- /g <msg> (also /guild): clan chat ----
        if(!strcmp(cmd, "/g") || !strcmp(cmd, "/guild"))
        {
            if(!rest[0]) { rpg_chatsettab(RPG_CHAT_CLAN); return true; } // bare /g: switch to the Clan tab (WoW sticky type)
            rpg_chatsettab(RPG_CHAT_CLAN);
            rpg_sendclan(rest);
            return true;
        }
        // ---- /p <msg> (also /party): party chat (Dec 22) ----
        // NOTE: /pinvite /paccept etc. are distinct commands and still
        // fall through to the server dispatcher below.
        if(!strcmp(cmd, "/p") || !strcmp(cmd, "/party"))
        {
            if(!rest[0]) { rpg_chatsettab(RPG_CHAT_PARTY); return true; } // bare /p: switch to the Party tab (WoW sticky type)
            rpg_chatsettab(RPG_CHAT_PARTY);
            rpg_sendparty(rest);
            return true;
        }
        // ---- channel aliases: /world, /clan, /system, /say ----
        if(!strcmp(cmd, "/world") || !strcmp(cmd, "/say"))
        {
            rpg_chatsettab(RPG_CHAT_WORLD);
            if(!rest[0]) return true; // bare alias: switch tab only
            addmsg(N_RPG_CHAT, "riss", CHAT_MSG_SAY, "", rest); // server copy echoes (Phase B)
            return true;
        }
        if(!strcmp(cmd, "/clan"))
        {
            rpg_chatsettab(RPG_CHAT_CLAN);
            if(!rest[0]) return true;
            rpg_sendclan(rest);
            return true;
        }
        if(!strcmp(cmd, "/system"))
        {
            rpg_chatsettab(RPG_CHAT_SYSTEM);
            if(rest[0]) conoutf("rpg: The System tab is read-only.");
            return true;
        }
        return false;
    }
    // Chat throttle (Nov 14, WoW chat Phase 1): max 3 messages per 2 seconds,
    // counted only for messages that pass the hardware-event gate. Over the
    // limit the send is dropped and the player gets a local warning.
    static int rpg_chatsendcount = 0;
    static int rpg_chatsendwindow = 0;
    static bool rpg_chatthrottle()
    {
        if(lastmillis - rpg_chatsendwindow > 2000) { rpg_chatsendwindow = lastmillis; rpg_chatsendcount = 0; }
        if(rpg_chatsendcount >= 3)
        {
            conoutf(CON_INFO, "You are sending messages too quickly.");
            return false;
        }
        rpg_chatsendcount++;
        return true;
    }
    // WoW chat Phase 1 (Nov 14): sending requires a hardware event (the
    // sandbox counter), so scripts, quests and timers cannot flood chat.
    // The edit-box Enter handler and key binds run at depth > 0.
    static bool rpg_chatempty(char *text) { if(!text) return true; while(*text == ' ') text++; return !text[0]; } // Dec 11 empty-send guard (also trims in place via caller copy)
    void toserver(char *text) { if(!require_hardware_event("say")) return; if(rpg_chatempty(text)) return; while(*text == ' ') text++; if(!rpg_chatthrottle()) return; if(rpg_gps(text)) return; if(rpg_chatslash(text)) return; addmsg(N_RPG_CHAT, "riss", CHAT_MSG_SAY, "", text); } // Phase B typed; server copy echoes, no local echo
    COMMANDN(say, toserver, "C");

    void sayteam(char *text) { if(!require_hardware_event("sayteam")) return; if(rpg_chatempty(text)) return; while(*text == ' ') text++; if(!rpg_chatthrottle()) return; if(rpg_gps(text)) return; if(rpg_chatslash(text)) return; addmsg(N_RPG_CHAT, "riss", CHAT_MSG_GUILD, "", text); } // Phase B: team say is the Clan channel, typed
    COMMAND(sayteam, "C");

    // WoW chat Phase 3 (Nov 25): Clan-tab send. Same gate + throttle as
    // say/sayteam; goes out as N_RPG_CLANSAY (dedicated clan packet) instead
    // of N_SAYTEAM, so a player with no clan gets a System-tab error from
    // the server instead of a silent drop through stock team chat.
    void sayclan(char *text) { if(!require_hardware_event("sayclan")) return; if(rpg_chatempty(text)) return; while(*text == ' ') text++; if(!rpg_chatthrottle()) return; if(rpg_gps(text)) return; if(rpg_chatslash(text)) return; rpg_sendclan(text); }
    COMMAND(sayclan, "C");

    // Party-tab send (Dec 22): same gate + throttle as sayclan; typed
    // CHAT_MSG_PARTY, server validates party membership and echoes the
    // inform copy, so a not-in-party line errors instead of showing sent.
    void sayparty(char *text) { if(!require_hardware_event("sayparty")) return; if(rpg_chatempty(text)) return; while(*text == ' ') text++; if(!rpg_chatthrottle()) return; if(rpg_gps(text)) return; if(rpg_chatslash(text)) return; rpg_sendparty(text); }
    COMMAND(sayparty, "C");

    // WoW chat Phase 3 (Nov 25): Whisper-tab send (rpg.cfg routes the
    // Whisper tab here). Plain text goes to the last whisper sender (WoW
    // sticky whisper); slash lines still parse first, so "/w ..." typed in
    // the Whisper tab works. No last sender -> a usage note, never a send.
    void rpgwhisperreply(char *text) { if(!require_hardware_event("rpgwhisperreply")) return; if(rpg_chatempty(text)) return; while(*text == ' ') text++; if(!rpg_chatthrottle()) return; if(rpg_gps(text)) return; if(rpg_chatslash(text)) return; if(!rpg_lastwhisperfrom[0]) { conoutf("rpg: Whisper to whom? Use /w <name> <message>."); return; } rpg_sendwhisper(rpg_lastwhisperfrom, text); }
    COMMANDN(rpgwhisperreply, rpgwhisperreply, "C");

    void sendposition(fpsent *d, packetbuf &q)
    {
        putint(q, N_POS);
        putuint(q, d->clientnum);
        // 3 bits phys state, 1 bit life sequence, 2 bits move, 2 bits strafe
        uchar physstate = d->physstate | ((d->lifesequence&1)<<3) | ((d->move&3)<<4) | ((d->strafe&3)<<6);
        q.put(physstate);
        ivec o = ivec(vec(d->o.x, d->o.y, d->o.z-d->eyeheight).mul(DMF));
        uint vel = min(int(d->vel.magnitude()*DVELF), 0xFFFF), fall = min(int(d->falling.magnitude()*DVELF), 0xFFFF);
        // 3 bits position, 1 bit velocity, 3 bits falling, 1 bit material
        uint flags = 0;
        if(o.x < 0 || o.x > 0xFFFF) flags |= 1<<0;
        if(o.y < 0 || o.y > 0xFFFF) flags |= 1<<1;
        if(o.z < 0 || o.z > 0xFFFF) flags |= 1<<2;
        if(vel > 0xFF) flags |= 1<<3;
        if(fall > 0)
        {
            flags |= 1<<4;
            if(fall > 0xFF) flags |= 1<<5;
            if(d->falling.x || d->falling.y || d->falling.z > 0) flags |= 1<<6;
        }
        if((lookupmaterial(d->feetpos())&MATF_CLIP) == MAT_GAMECLIP) flags |= 1<<7;
        putuint(q, flags);
        loopk(3)
        {
            q.put(o[k]&0xFF);
            q.put((o[k]>>8)&0xFF);
            if(o[k] < 0 || o[k] > 0xFFFF) q.put((o[k]>>16)&0xFF);
        }
        uint dir = (d->yaw < 0 ? 360 + int(d->yaw)%360 : int(d->yaw)%360) + clamp(int(d->pitch+90), 0, 180)*360;
        q.put(dir&0xFF);
        q.put((dir>>8)&0xFF);
        q.put(clamp(int(d->roll+90), 0, 180));
        q.put(vel&0xFF);
        if(vel > 0xFF) q.put((vel>>8)&0xFF);
        float velyaw, velpitch;
        vectoyawpitch(d->vel, velyaw, velpitch);
        uint veldir = (velyaw < 0 ? 360 + int(velyaw)%360 : int(velyaw)%360) + clamp(int(velpitch+90), 0, 180)*360;
        q.put(veldir&0xFF);
        q.put((veldir>>8)&0xFF);
        if(fall > 0)
        {
            q.put(fall&0xFF);
            if(fall > 0xFF) q.put((fall>>8)&0xFF);
            if(d->falling.x || d->falling.y || d->falling.z > 0)
            {
                float fallyaw, fallpitch;
                vectoyawpitch(d->falling, fallyaw, fallpitch);
                uint falldir = (fallyaw < 0 ? 360 + int(fallyaw)%360 : int(fallyaw)%360) + clamp(int(fallpitch+90), 0, 180)*360;
                q.put(falldir&0xFF);
                q.put((falldir>>8)&0xFF);
            }
        }
    }

    void sendposition(fpsent *d, bool reliable)
    {
        if(d->state != CS_ALIVE && d->state != CS_EDITING) return;
        packetbuf q(100, reliable ? ENET_PACKET_FLAG_RELIABLE : 0);
        sendposition(d, q);
        sendclientpacket(q.finalize(), 0);
    }

    void sendpositions()
    {
        loopv(players)
        {
            fpsent *d = players[i];
            if((d == player1 || d->ai.local) && (d->state == CS_ALIVE || d->state == CS_EDITING))
            {
                packetbuf q(100);
                sendposition(d, q);
                for(int j = i+1; j < players.length(); j++)
                {
                    fpsent *d = players[j];
                    if((d == player1 || d->ai.local) && (d->state == CS_ALIVE || d->state == CS_EDITING))
                        sendposition(d, q);
                }
                sendclientpacket(q.finalize(), 0);
                break;
            }
        }
    }

    void sendmessages()
    {
        packetbuf p(MAXTRANS);
        if(sendcrc)
        {
            p.reliable();
            sendcrc = false;
            const char *mname = getclientmap();
            putint(p, N_MAPCRC);
            sendstring(mname, p);
            putint(p, mname[0] ? getmapcrc() : 0);
            conoutf("Server requests map integrity check.");
        }
        if(sendbgsync)
        {
            sendbgsync = false;
            if(multiplayer(false) && rpg::bgmap(bgsyncmap) && !strcmp(bgsyncmap, getclientmap()))
            {
                uint hash = 0;
                std::string err;
                if(!bgmapsync::localhash(bgsyncmap, hash, err))
                {
                    // Report hash 0: the server treats it as a
                    // mismatch and pushes the bundle, instead of the
                    // spawn hold waiting on a report that never comes.
                    conoutf(CON_ERROR, "bgmapsync: cannot hash local %s bundle: %s, reporting hash 0",
                            bgsyncmap, err.c_str());
                    hash = 0;
                }
                p.reliable();
                putint(p, N_BG_MAPSYNC);
                putint(p, 0); // subtype 0: bundle hash report
                sendstring(bgsyncmap, p);
                putint(p, (int)hash);
                conoutf("bgmapsync: sent bundle hash %08x for %s", hash, bgsyncmap);
            }
        }
        if(senditemstoserver)
        {
            if(!m_noitems || cmode!=NULL) p.reliable();
            if(!m_noitems) entities::putitems(p);
            if(cmode) cmode->senditems(p);
            senditemstoserver = false;
            conoutf("Server requests our items.");
        }
        if(messages.length())
        {
            p.put(messages.getbuf(), messages.length());
            messages.setsize(0);
            if(messagereliable) p.reliable();
            messagereliable = false;
            messagecn = -1;
        }
        if(totalmillis-lastping>250)
        {
            putint(p, N_PING);
            putint(p, totalmillis);
            lastping = totalmillis;
        }

        if(p.length())
        {
            sendclientpacket(p.finalize(), 1);
        }
    }

    void c2sinfo(bool force) // send update to the server
    {
        static int lastupdate = -1000;
        if(totalmillis - lastupdate < 33 && !force) return; // don't update faster than 30fps
        lastupdate = totalmillis;
        sendpositions();
        sendmessages();
        flushclient();
    }

    void sendintro()
    {
        rpg_intro_sent = true;
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_CONNECT);
        sendstring(player1->name, p);
        string hash = "";
        if(connectpass[0])
        {
            server::hashpassword(player1->clientnum, sessionid, connectpass, hash);
            memset(connectpass, 0, sizeof(connectpass));
        }
        putint(p, player1->playerclass = playerclass);
        putint(p, player1->playermodel = playermodel);
        sendstring(hash, p);
        sendclientpacket(p.finalize(), 1);
    }

    void updatepos(fpsent *d)
    {
        // update the position of other clients in the game in our world
        // don't care if he's in the scenery or other players,
        // just don't overlap with our client

        const float r = player1->radius+d->radius;
        const float dx = player1->o.x-d->o.x;
        const float dy = player1->o.y-d->o.y;
        const float dz = player1->o.z-d->o.z;
        const float rz = player1->aboveeye+d->eyeheight;
        const float fx = (float)fabs(dx), fy = (float)fabs(dy), fz = (float)fabs(dz);
        if(fx<r && fy<r && fz<rz && player1->state!=CS_SPECTATOR && d->state!=CS_DEAD)
        {
            if(fx<fy) d->o.y += dy<0 ? r-fy : -(r-fy);  // push aside
            else      d->o.x += dx<0 ? r-fx : -(r-fx);
        }
        int lagtime = totalmillis-d->lastupdate;
        if(lagtime)
        {
            if(d->state!=CS_SPAWNING && d->lastupdate) d->plag = (d->plag*5+lagtime)/6;
            d->lastupdate = totalmillis;
        }
    }

    void parsepositions(ucharbuf &p)
    {
        int type;
        while(p.remaining()) switch(type = getint(p))
        {
            case N_DEMOPACKET: break;
            case N_POS:                        // position of another client
            {
                int cn = getuint(p), physstate = p.get(), flags = getuint(p);
                vec o, vel, falling;
                float yaw, pitch, roll;
                loopk(3)
                {
                    int n = p.get(); n |= p.get()<<8; if(flags&(1<<k)) { n |= p.get()<<16; if(n&0x800000) n |= -1<<24; }
                    o[k] = n/DMF;
                }
                int dir = p.get(); dir |= p.get()<<8;
                yaw = dir%360;
                pitch = clamp(dir/360, 0, 180)-90;
                roll = clamp(int(p.get()), 0, 180)-90;
                int mag = p.get(); if(flags&(1<<3)) mag |= p.get()<<8;
                dir = p.get(); dir |= p.get()<<8;
                vecfromyawpitch(dir%360, clamp(dir/360, 0, 180)-90, 1, 0, vel);
                vel.mul(mag/DVELF);
                if(flags&(1<<4))
                {
                    mag = p.get(); if(flags&(1<<5)) mag |= p.get()<<8;
                    if(flags&(1<<6))
                    {
                        dir = p.get(); dir |= p.get()<<8;
                        vecfromyawpitch(dir%360, clamp(dir/360, 0, 180)-90, 1, 0, falling);
                    }
                    else falling = vec(0, 0, -1);
                    falling.mul(mag/DVELF);
                }
                else falling = vec(0, 0, 0);
                int seqcolor = (physstate>>3)&1;
                fpsent *d = getclient(cn);
                if(!d || d->lifesequence < 0 || seqcolor!=(d->lifesequence&1) || d->state==CS_DEAD) continue;
                float oldyaw = d->yaw, oldpitch = d->pitch, oldroll = d->roll;
                d->yaw = yaw;
                d->pitch = pitch;
                d->roll = roll;
                d->move = (physstate>>4)&2 ? -1 : (physstate>>4)&1;
                d->strafe = (physstate>>6)&2 ? -1 : (physstate>>6)&1;
                vec oldpos(d->o);
                if(allowmove(d))
                {
                    d->o = o;
                    d->o.z += d->eyeheight;
                    d->vel = vel;
                    d->falling = falling;
                    d->physstate = physstate&7;
                }
                updatephysstate(d);
                updatepos(d);
                if(smoothmove && d->smoothmillis>=0 && oldpos.dist(d->o) < smoothdist)
                {
                    // Godot item 23: track snapshot interval (EMA).
                    if(d->snaplastmillis > 0)
                    {
                        float interval = float(lastmillis - d->snaplastmillis);
                        if(interval >= 5 && interval <= 500)
                            d->snapinterval = d->snapinterval > 0
                                ? d->snapinterval*0.75f + interval*0.25f : interval;
                    }
                    d->snaplastmillis = lastmillis;
                    d->newpos = d->o;
                    d->newyaw = d->yaw;
                    d->newpitch = d->pitch;
                    d->newroll = d->roll;
                    d->o = oldpos;
                    d->yaw = oldyaw;
                    d->pitch = oldpitch;
                    d->roll = oldroll;
                    (d->deltapos = oldpos).sub(d->newpos);
                    d->deltayaw = oldyaw - d->newyaw;
                    if(d->deltayaw > 180) d->deltayaw -= 360;
                    else if(d->deltayaw < -180) d->deltayaw += 360;
                    d->deltapitch = oldpitch - d->newpitch;
                    d->deltaroll = oldroll - d->newroll;
                    d->smoothmillis = lastmillis;
                }
                else { d->smoothmillis = 0; d->snaplastmillis = 0; d->snapinterval = 0; }
                if(d->state==CS_LAGGED || d->state==CS_SPAWNING) d->state = CS_ALIVE;
                break;
            }

            case N_TELEPORT:
            {
                int cn = getint(p), tp = getint(p), td = getint(p);
                fpsent *d = getclient(cn);
                if(!d || d->lifesequence < 0 || d->state==CS_DEAD) continue;
                entities::teleporteffects(d, tp, td, false);
                break;
            }

            case N_JUMPPAD:
            {
                int cn = getint(p), jp = getint(p);
                fpsent *d = getclient(cn);
                if(!d || d->lifesequence < 0 || d->state==CS_DEAD) continue;
                entities::jumppadeffects(d, jp, false);
                break;
            }

            default:
                neterr("type");
                return;
        }
    }

    void parsestate(fpsent *d, ucharbuf &p, bool resume = false)
    {
        if(!d) { static fpsent dummy; d = &dummy; }
        if(resume)
        {
            if(d==player1) getint(p);
            else d->state = getint(p);
            d->frags = getint(p);
            d->flags = getint(p);
            if(d==player1) getint(p);
            else d->quadmillis = getint(p);
        }
        d->lifesequence = getint(p);
        d->guts = getint(p);
        d->health = getint(p);
        d->maxhealth = getint(p);
        d->armour = getint(p);
        d->armourtype = getint(p);
        int i;
        d->playerclass = (i = getint(p)) == -1 ? d->playerclass : i;
        d->playermodel = (i = getint(p)) == -1 ? d->playermodel : i;
        if(resume && d==player1)
        {
            getint(p);
            loopi(NUMWEAPS) getint(p);
        }
        else
        {
            d->gunselect = getint(p); //TODO: clamp
            loopi(NUMWEAPS) d->ammo[i] = getint(p);
        }
    }

    extern int deathscore;

    // Log routing (Oct 21, user call): every console line owned by the RPG
    // layer ("rpg: " prefix) is hidden from the on-screen console feed. The
    // meaningful ones live in the chat box System tab (rpg_chat_tap in
    // fps.cpp routes them there, skipping the high-frequency debug chatter);
    // the debug chatter stays available in the full console (F11). The engine
    // feed filter (console.cpp) calls this.
    // v0.1.9: specific server status lines ("Server requests ...", "All
    // clients loaded the map", pause/resume broadcasts) are also owned lines:
    // they live in the System tab (rpg_chat_tap routes them) and are hidden
    // from the main feed. Specific matches only - never blanket CON_INFO.
    bool rpg_serverline(const char *line); // fps.cpp: shared matcher
    bool rpg_ownline(int type, const char *line)
    {
        // v0.1.10 fix 5: drop the connected() gate -- the System tab tap
        // (fps.cpp) routes these lines without it, and the gate was letting
        // system lines leak to the top-left feed. The matchers below are
        // RPG-specific, so no gate is needed.
        if(type & (CON_CHAT|CON_TEAMCHAT|CON_WARN|CON_ERROR)) return false; // chat + errors stay visible (Ed Dec 16)
        if(line && strstr(line, "LEVEL UP")) return false; // Ed: level notification stays in the top-left feed
        if(line && strstr(line, "You craft")) return false; // v0.1.37 (Ed): craft results stay in the top-left feed, same precedent as LEVEL UP
        // Suppress routine console noise from the on-screen feed; full
        // console keeps everything. Inventory/action-bar drag lines are
        // CON_INFO ("hotbar: ...", "rpg: hotbar drag ...").
        if(type & (CON_INFO|CON_DEBUG|CON_INIT|CON_ECHO)) return true;
        if(line && !strncmp(line, "rpg: ", 5)) return true;
        if((type & CON_INFO) && rpg_serverline(line)) return true;
        return false;
    }

    void parsemessages(int cn, fpsent *d, ucharbuf &p)
    {
        static char text[MAXTRANS];
        int type;
        bool mapchanged = false, initmap = false, demopacket = false;

        while(p.remaining()) switch(type = getint(p))
        {
            case N_DEMOPACKET: demopacket = true; break;
            case N_SERVINFO:                   // welcome messsage from the server
            {
                int mycn = getint(p), prot = getint(p);
                if(prot!=PROTOCOL_VERSION)
                {
                    conoutf(CON_ERROR, "you are using a different game protocol (you: %d, server: %d)", PROTOCOL_VERSION, prot);
                    if (PROTOCOL_VERSION < prot) conoutf(CON_INFO, "\fbplease download the latest Revelade Revolution release from http://sourceforge.net/projects/rrevolution");
                    disconnect();
                    return;
                }
                sessionid = getint(p);
                player1->clientnum = mycn;      // we are now connected
                int authMode = getint(p);
                if(authMode & (1 << 0)) conoutf("this server is password protected");
                if(authMode & (1 << 1))
                {
                    //We'll be waiting for the server's certificate
                    conoutf("this server uses certificate based authentication");
                    connectionState = CONNECTION_STATE_SERVER_HELLO;
                }
                getstring(text, p);
                copystring(servinfo, text);
                // Account login (protocol 280): N_CONNECT
                // (sendintro) stays deferred until login +
                // character pick (rpg_enterworld sends it).
                // Register this install's client id now and
                // auto-login with the remembered token when one
                // is saved; no character list until LOGINOK.
                bool tokenlogin = rpg_send_hello();
                // Battleground instances (Step D, Dec 8): a redirect
                // is in flight, so re-enter with the remembered
                // character name instead of waiting for character
                // select — but only after the token LOGINOK on
                // this server (protocol 280: entering requires
                // the account). player1->name, playerclass and
                // playermodel all survive gamedisconnect. The
                // LOGINOK handler below sends sendintro() and
                // cleargui; the server then sends N_MAPCHANGE
                // for the BG map (or rpg_01 on the way home).
                // No remembered token: the redirect cannot
                // re-enter, land on the login screen.
                if(bgredirect_pending && !tokenlogin)
                {
                    bgredirect_pending = false;
                    rpg_on_loginfaill("badtoken", true);
                }
                break;
            }

            case N_WELCOME:
            {
                allowedweaps = getint(p);
                connectionState = CONNECTION_STATE_CONNECTED;
                break;
            }

            case N_PAUSEGAME:
            {
                bool val = getint(p) > 0;
                int cn = getint(p);
                fpsent *a = cn >= 0 ? getclient(cn) : NULL;
                if(!demopacket)
                {
                    gamepaused = val;
                    player1->attacking = false;
                }
                if(a) conoutf("%s %s the game", colorname(a), val ? "paused" : "resumed"); 
                else conoutf("game is %s", val ? "paused" : "resumed");
                if(identexists("map_paused_cutscene")) execute("map_paused_cutscene");
                else if(identexists("paused_cutscene")) execute("paused_cutscene");
                break;
            }

            case N_GAMESPEED:
            {
                int val = clamp(getint(p), 10, 1000), cn = getint(p);
                fpsent *a = cn >= 0 ? getclient(cn) : NULL;
                if(!demopacket) gamespeed = val;
                extern int slowmosp;
                if(m_sp && slowmosp) break;
                if(a) conoutf("%s set gamespeed to %d", colorname(a), val);
                else conoutf("gamespeed is %d", val);
                break;
            }

            case N_CLIENT:
            {
                int cn = getint(p), len = getuint(p);
                ucharbuf q = p.subbuf(len);
                parsemessages(cn, getclient(cn), q);
                break;
            }

            case N_SOUND:
                if(!d) return;
                playsound(getint(p), &d->o);
                break;

            case N_TEXT:
            {
                // Two wire formats, distinguished by the N_CLIENT wrapper:
                //  - stock path (wrapped): d is the sender, body is just the string.
                //  - RPG direct relay (server.cpp N_TEXT, RPG maps): no wrapper,
                //    so d is NULL and the body carries the sender cn first.
                // The old code returned here on !d, silently dropping every
                // remote World line on RPG maps (the sender only ever saw
                // their own local echo). WoW chat Phase 3 (Nov 25) fix.
                if(d) getstring(text, p);
                else
                {
                    int scn = getint(p);
                    getstring(text, p);
                    d = getclient(scn);
                    if(!d) break;
                }
                filtertext(text, text);
                if(d->state!=CS_DEAD && d->state!=CS_SPECTATOR)
                    particle_textcopy(d->abovehead(), text, PART_TEXT, 2000, 0x32FF64, 4.0f, -8);
                rpg_chat_event(CHAT_MSG_SAY, colorname(d), text);
                break;
            }

            case N_SAYTEAM:
            {
                int tcn = getint(p);
                fpsent *t = getclient(tcn);
                getstring(text, p);
                filtertext(text, text);
                if(!t) break;
                if(t->state!=CS_DEAD && t->state!=CS_SPECTATOR)
                    particle_textcopy(t->abovehead(), text, PART_TEXT, 2000, 0x6496FF, 4.0f, -8);
                rpg_chat_event(CHAT_MSG_GUILD, colorname(t), text);
                break;
            }

            case N_MAPCHANGE:
                getstring(text, p);
                changemapserv(text, getint(p));
                mapchanged = true;
                if(getint(p)) entities::spawnitems();
                else
                {
                    conoutf(CON_DEBUG, "Server has map items.");
                    senditemstoserver = false;
                }
                clearvotes();
                break;

            case N_FORCEDEATH:
            {
                int cn = getint(p);
                fpsent *d = cn==player1->clientnum ? player1 : newclient(cn);
                if(!d) break;
                if(d==player1)
                {
                    if(editmode) toggleedit();
                    stopfollowing();
                    // v0.1.24: on RPG maps death shows the death window, not
                    // the scoreboard (same gate as deathstate in fps.cpp).
                    if(deathscore && !rpg::mapactive(getclientmap())) showscores(true);
                }
                else d->resetinterp();
                d->state = CS_DEAD;
                break;
            }

            case N_ITEMLIST:
            {
                int n;
                while((n = getint(p))>=0 && !p.overread())
                {
                    if(mapchanged) entities::setspawn(n, true);
                    getint(p); // type
                }
                break;
            }

            case N_MAPRELOAD:          // server requests next map
            {
                defformatstring(nextmapalias)("nextmap_%s%s", (cmode ? cmode->prefixnextmap() : ""), getclientmap());
                const char *map = getalias(nextmapalias);     // look up map in the cycle
                addmsg(N_MAPCHANGE, "rsi", *map ? map : getclientmap(), nextmode);
                break;
            }

            case N_INITCLIENT:            // another client either connected or changed name/team
            {
                int cn = getint(p);
                fpsent *d = newclient(cn);
                if(!d)
                {
                    getstring(text, p);
                    getstring(text, p);
                    getint(p);
                    break;
                }
                getstring(text, p);
                filtertext(text, text, NAMEALLOWSPACES, MAXNAMELEN);
                if(!text[0]) copystring(text, "unnamed");
                if(d->name[0])          // already connected
                {
                    if(strcmp(d->name, text))
                        conoutf("%s is now known as %s", colorname(d), colorname(d, text));
                }
                else                    // new client
                {
                    conoutf("connected: %s", colorname(d, text));
                    if(needclipboard >= 0) needclipboard++;
                }
                copystring(d->name, text, MAXNAMELEN+1);
                getstring(text, p);
                filtertext(d->team, text, false, MAXTEAMLEN);

                d->playerclass = getint(p);
                d->playermodel = getint(p);
                break;
            }

            case N_SWITCHNAME:
                getstring(text, p);
                if(d)
                {
                    filtertext(text, text, NAMEALLOWSPACES, MAXNAMELEN);
                    if(!text[0]) copystring(text, "unnamed");
                    if(strcmp(text, d->name))
                    {
                        conoutf("%s is now known as %s", colorname(d), colorname(d, text));
                        copystring(d->name, text, MAXNAMELEN+1);
                    }
                }
                break;

            case N_CDIS:
                clientdisconnected(getint(p));
                break;

            case N_SPAWN:
            {
                if(d)
                {
                    if(d->state==CS_DEAD && d->lastpain) saveragdoll(d);
                    d->respawn(gamemode);
                }
                parsestate(d, p);
                if(!d) break;
                d->state = CS_SPAWNING;
                if(player1->state==CS_SPECTATOR && following==d->clientnum)
                    lasthit = 0;
                break;
            }

            case N_SPAWNSTATE:
            {
                int scn = getint(p);
                fpsent *s = getclient(scn);
                if(!s) { parsestate(NULL, p); break; }
                if(s->state==CS_DEAD && s->lastpain) saveragdoll(s);
                if(s==player1)
                {
                    if(editmode) toggleedit();
                    stopfollowing();
                }
                s->respawn(gamemode);
                parsestate(s, p);
                s->state = CS_ALIVE;
                // Getting Started tutorial (Ed, Dec 13): a just-created
                // character's first spawn in the RPG world opens the
                // photo tutorial, unless the player checked "don't
                // show again" on a previous character. Name match is
                // the guard: respawns and battleground returns also
                // arrive here, but closing the panel clears the
                // pending name, so it fires once per new character.
                if(s == player1 && gamemode == 16 && !strcmp(getclientmap(), "rpg_01"))
                    rpg_tutorial_maybe_show(s->name);
                // Battlegrounds (v0.1.40): first spawn after a battleground
                // return lands IN FRONT OF Lady Abbott in the RPG world
                // (Ed, Oct 30). This handler is the real spawn path:
                // map-start spawns arrive here via N_SPAWNSTATE, and the
                // spawnplayer() in fps.cpp only serves the offline
                // respawn path, so a hook there never fires for
                // listen-server spawns. Prev-map inference: no new
                // message needed. The player stands one talk-range step
                // in front of her (14 units; talk range is 16) facing
                // her (player yaw = Abbott yaw + 180, the /GPS rule),
                // so she can be talked to immediately. Consumed on
                // first use so later respawns use normal spawns.
                if(s == player1 && (bgreturn_abbott || ((bgprevmode == 7 || bgprevmode == 17 || bgprevmode == 18) && (!strcmp(bgprevmap, "krpg") || !strcmp(bgprevmap, "ctf_twinkeeps_b1") || !strcmp(bgprevmap, "koth_riverbend_b1") || !strcmp(bgprevmap, "tff_craterbattlefield_b1")))) && gamemode == 16 && !strcmp(getclientmap(), "rpg_01"))
                {
                    bgreturn_abbott = false;
                    bgprevmap[0] = '\0'; bgprevmode = 0;
                    int ai = rpg::npcindexbyid("abbott");
                    const rpg::npcdef *nd = ai >= 0 ? rpg::npcat(ai) : NULL;
                    if(nd)
                    {
                        float yaw = nd->yaw*RAD;
                        vec fwd(-sinf(yaw), cosf(yaw), 0);
                        s->o = vec(nd->x + fwd.x*14, nd->y + fwd.y*14, nd->z + 16);
                        s->yaw = fmodf(nd->yaw + 180, 360);
                        // The player arrives here mid-fall from the match
                        // (krpg match spawns fall back to map center, see
                        // the CTF pickspawn note below) with a large
                        // falling velocity and possibly a pending
                        // smoothmove interpolation toward the stale
                        // pre-spawn position. Either one drags the
                        // player back off Abbott-front after this
                        // handler runs (proven by s2br3/4/7: hook placed
                        // Abbott-front, quit-save still showed the old
                        // falling position). Cancel both so the placed
                        // position sticks.
                        s->vel = vec(0, 0, 0);
                        s->falling = vec(0, 0, 0);
                        s->physstate = PHYS_FLOOR;
                        s->timeinair = 0;
                        s->deltapos = vec(0, 0, 0);
                        s->newpos = s->o;
                        s->smoothmillis = -1;
                        s->move = 0; s->strafe = 0;
                    }
                    else if(cmode) cmode->pickspawn(s);
                    else findplayerspawn(s);
                }
                else if(cmode) cmode->pickspawn(s);
                else findplayerspawn(s);
                if(s == player1)
                {
                    showscores(false);
                    lasthit = 0;
                }
                if(cmode) cmode->respawned(s);
                ai::spawned(s);
                addmsg(N_SPAWN, "rcii", s, s->lifesequence, s->gunselect);
                break;
            }

            case N_SHOTFX:
            {
                int scn = getint(p), gun = getint(p), id = getint(p);
                vec from, to;
                loopk(3) from[k] = getint(p)/DMF;
                loopk(3) to[k] = getint(p)/DMF;
                int rays = getint(p);
                loopj(rays) loopk(3) shotrays[j][k] = getint(p)/DNF;
                fpsent *s = getclient(scn);
                if(!s || s==player1 || s->ai.local) break;
                if(WEAPONI(gun)>WEAP_FIST && WEAPONI(gun)<=WEAP_PISTOL && s->ammo[WEAPONI(gun)]) s->ammo[WEAPONI(gun)]--;
                s->gunselect = clamp(WEAPONI(gun), (int)WEAP_FIST, (int)WEAP_PISTOL);
                s->gunwait = WEAP(gun,attackdelay);
                int prevaction = s->lastaction;
                s->lastaction = lastmillis;
                s->lastattackgun = s->gunselect;
                shoteffects(gun, from, to, s, false, id, prevaction);
                break;
            }

            case N_EXPLODEFX:
            {
                int ecn = getint(p), gun = getint(p), id = getint(p);
                fpsent *e = getclient(ecn);
                if(!e) break;
                explodeeffects(gun, e, false, id);
                break;
            }
            case N_DAMAGE:
            {
                int tcn = getint(p),
                    acn = getint(p),
                    damage = getint(p),
                    armour = getint(p),
                    health = getint(p),
                    gun = getint(p);
                fpsent *target = getclient(tcn),
                       *actor = getclient(acn);
                if(!target || !actor) break;
                if (damage > 0) damage = min(damage, target->health+target->armour);
                else damage = max(damage, target->health-target->maxhealth);
                target->armour = armour;
                target->health = health;
                if(target->state == CS_ALIVE && actor != player1) target->lastpain = lastmillis;
                damaged(damage, target, actor, false, gun);
                // Oct 21 radar: track player<->monster damage exchange so the
                // radar keeps a marker on mobs in combat with the player
                // (aggro override). RPG maps only; stock modes never read it.
                if(rpg::mapactive(getclientmap()))
                {
                    fpsent *foe = NULL;
                    if(target == player1 && actor && actor->ai.type == ai::AI_TYPE_MONSTER) foe = actor;
                    else if(actor == player1 && target && target->ai.type == ai::AI_TYPE_MONSTER) foe = target;
                    if(foe) rpg::notecombatsignal(foe->clientnum);
                }
                break;
            }

            case N_HITPUSH:
            {
                int tcn = getint(p), gun = getint(p), damage = getint(p);
                fpsent *target = getclient(tcn);
                vec dir;
                loopk(3) dir[k] = getint(p)/DNF;
                if(target) target->hitpush(damage * (target->health<=0 ? deadpush : 1), dir, NULL, gun);
                break;
            }

            case N_DIED:
            {
                int vcn = getint(p), acn = getint(p), frags = getint(p), gun = getint(p), special = getint(p);
                fpsent *victim = getclient(vcn),
                       *actor = getclient(acn);
                if(!actor) break;
                actor->frags = frags;
                if(actor!=player1 && (!cmode || !cmode->hidefrags()))
                {
                    defformatstring(ds)("%d", actor->frags);
                    particle_textcopy(actor->abovehead(), ds, PART_TEXT, 2000, 0x32FF64, 4.0f, -8);
                }
                if(!victim) break;
                killed(victim, actor, gun, special);
                break;
            }

            case N_EFFECT:
            {
                int vcn = getint(p), effects = getint(p);
                fpsent *victim = getclient(vcn);
                if(!victim) break;
                victim->effects = effects;
                victim->updateEffects();
                break;
            }
            
            case N_GUNSELECT:
            {
                if(!d) return;
                int gun = getint(p);
                d->gunselect = max(gun, 0);
                playsound(S_WEAPLOAD, &d->o);
                break;
            }

            case N_TAUNT:
            {
                if(!d) return;
                d->lasttaunt = lastmillis;
                break;
            }

            case N_RESUME:
            {
                for(;;)
                {
                    int cn = getint(p);
                    if(p.overread() || cn<0) break;
                    fpsent *d = (cn == player1->clientnum ? player1 : newclient(cn));
                    parsestate(d, p, true);
                }
                break;
            }

            case N_ITEMSPAWN:
            {
                int i = getint(p);
                if(!entities::ents.inrange(i)) break;
                entities::setspawn(i, true);
                ai::itemspawned(i);
                playsound(S_ITEMSPAWN, &entities::ents[i]->o, NULL, 0, 0, 0, -1, 0, 1500);
                #if 0
                const char *name = entities::itemname(i);
                if(name) particle_text(entities::ents[i]->o, name, PART_TEXT, 2000, 0x32FF64, 4.0f, -8);
                #endif
                int icon = entities::itemicon(i);
                if(icon >= 0) particle_icon(vec(0.0f, 0.0f, 4.0f).add(entities::ents[i]->o), icon%8, icon/8, PART_HUD_ICON, 2000, 0xFFFFFF, 2.0f, -8);
                break;
            }

            case N_ITEMACC:            // server acknowledges that I picked up this item
            {
                int i = getint(p), cn = getint(p);
                fpsent *d = getclient(cn);
                entities::pickupeffects(i, d);
                break;
            }

            case N_CLIPBOARD:
            {
                int cn = getint(p), unpacklen = getint(p), packlen = getint(p);
                fpsent *d = getclient(cn);
                ucharbuf q = p.subbuf(max(packlen, 0));
                if(d) unpackeditinfo(d->edit, q.buf, q.maxlen, unpacklen);
                break;
            }

            case N_EDITF:              // coop editing messages
            case N_EDITT:
            case N_EDITM:
            case N_FLIP:
            case N_COPY:
            case N_PASTE:
            case N_ROTATE:
            case N_REPLACE:
            case N_DELCUBE:
            {
                if(!d) return;
                selinfo sel;
                sel.o.x = getint(p); sel.o.y = getint(p); sel.o.z = getint(p);
                sel.s.x = getint(p); sel.s.y = getint(p); sel.s.z = getint(p);
                sel.grid = getint(p); sel.orient = getint(p);
                sel.cx = getint(p); sel.cxs = getint(p); sel.cy = getint(p), sel.cys = getint(p);
                sel.corner = getint(p);
                int dir, mode, tex, newtex, mat, filter, allfaces, insel;
                ivec moveo;
                switch(type)
                {
                    case N_EDITF: dir = getint(p); mode = getint(p); if(sel.validate()) mpeditface(dir, mode, sel, false); break;
                    case N_EDITT: tex = getint(p); allfaces = getint(p); if(sel.validate()) mpedittex(tex, allfaces, sel, false); break;
                    case N_EDITM: mat = getint(p); filter = getint(p); if(sel.validate()) mpeditmat(mat, filter, sel, false); break;
                    case N_FLIP: if(sel.validate()) mpflip(sel, false); break;
                    case N_COPY: if(d && sel.validate()) mpcopy(d->edit, sel, false); break;
                    case N_PASTE: if(d && sel.validate()) mppaste(d->edit, sel, false); break;
                    case N_ROTATE: dir = getint(p); if(sel.validate()) mprotate(dir, sel, false); break;
                    case N_REPLACE: tex = getint(p); newtex = getint(p); insel = getint(p); if(sel.validate()) mpreplacetex(tex, newtex, insel>0, sel, false); break;
                    case N_DELCUBE: if(sel.validate()) mpdelcube(sel, false); break;
                }
                break;
            }
            case N_REMIP:
            {
                if(!d) return;
                conoutf("%s remipped", colorname(d));
                mpremip(false);
                break;
            }
            case N_EDITENT:            // coop edit of ent
            {
                if(!d) return;
                int i = getint(p);
                float x = getint(p)/DMF, y = getint(p)/DMF, z = getint(p)/DMF;
                int type = getint(p);
                int attr1 = getint(p), attr2 = getint(p), attr3 = getint(p), attr4 = getint(p), attr5 = getint(p);

                mpeditent(i, vec(x, y, z), type, attr1, attr2, attr3, attr4, attr5, false);
                break;
            }
            case N_EDITVAR:
            {
                if(!d) return;
                int type = getint(p);
                getstring(text, p);
                string name;
                filtertext(name, text, false, MAXSTRLEN-1);
                ident *id = getident(name);
                switch(type)
                {
                    case ID_VAR:
                    {
                        int val = getint(p);
                        if(id && id->flags&IDF_OVERRIDE && !(id->flags&IDF_READONLY)) setvar(name, val);
                        break;
                    }
                    case ID_FVAR:
                    {
                        float val = getfloat(p);
                        if(id && id->flags&IDF_OVERRIDE && !(id->flags&IDF_READONLY)) setfvar(name, val);
                        break;
                    }
                    case ID_SVAR:
                    {
                        getstring(text, p);
                        if(id && id->flags&IDF_OVERRIDE && !(id->flags&IDF_READONLY)) setsvar(name, text);
                        break;
                    }
                }
                printvar(d, id);
                break;
            }

            case N_PONG:
                addmsg(N_CLIENTPING, "i", player1->ping = (player1->ping*5+totalmillis-getint(p))/6);
                break;

            case N_CLIENTPING:
                if(!d) return;
                d->ping = getint(p);
                break;

            case N_TIMEUP:
                timeupdate(getint(p));
                break;

            case N_SERVMSG:
                getstring(text, p);
                conoutf("%s", text);
                break;

            case N_SENDDEMOLIST:
            {
                int demos = getint(p);
                if(demos <= 0) conoutf("no demos available");
                else loopi(demos)
                {
                    getstring(text, p);
                    if(p.overread()) break;
                    conoutf("%d. %s", i+1, text);
                }
                break;
            }

            case N_DEMOPLAYBACK:
            {
                int on = getint(p);
                if(on) player1->state = CS_SPECTATOR;
                else clearclients();
                demoplayback = on!=0;
                player1->clientnum = getint(p);
                gamepaused = false;
                const char *alias = on ? "demostart" : "demoend";
                if(identexists(alias)) execute(alias);
                break;
            }

            case N_CURRENTMASTER:
            {
                int mm = getint(p);

                if(mm != mastermode)
                {
                    mastermode = mm;
                    conoutf("mastermode is %s (%d)", server::mastermodename(mastermode), mastermode);
                }

                loopv(players) players[i]->privilege = PRIV_NONE;

                int player;
                while((player = getint(p)) >= 0 && !p.overread())
                {
                    int priv = getint(p);

                    fpsent *m = player==player1->clientnum ? player1 : newclient(player);
                    if(m) m->privilege = priv;
                }
                break;
            }

            case N_MASTERMODE:
            {
                mastermode = getint(p);
                conoutf("mastermode is %s (%d)", server::mastermodename(mastermode), mastermode);
                break;
            }

            case N_EDITMODE:
            {
                int val = getint(p);
                if(!d) break;
                if(val)
                {
                    d->editstate = d->state;
                    d->state = CS_EDITING;
                }
                else
                {
                    d->state = d->editstate;
                    if(d->state==CS_DEAD) deathstate(d, true);
                }
                break;
            }

            case N_SPECTATOR:
            {
                int sn = getint(p), val = getint(p);
                fpsent *s;
                if(sn==player1->clientnum)
                {
                    s = player1;
                    if(val && remote && player1->privilege < PRIV_MASTER) senditemstoserver = false;
                }
                else s = newclient(sn);
                if(!s) return;
                if(val)
                {
                    if(s==player1)
                    {
                        if(editmode) toggleedit();
                        if(s->state==CS_DEAD) showscores(false);
                        disablezoom();
                    }
                    s->state = CS_SPECTATOR;
                }
                else if(s->state==CS_SPECTATOR)
                {
                    if(s==player1) stopfollowing();
                    deathstate(s, true);
                }
                break;
            }

            case N_SETTEAM:
            {
                int wn = getint(p);
                getstring(text, p);
                int reason = getint(p);
                fpsent *w = getclient(wn);
                if(!w) return;
                filtertext(w->team, text, false, MAXTEAMLEN);
                static const char * const fmt[2] = { "%s switched to team %s", "%s forced to team %s"};
                if(reason >= 0 && size_t(reason) < sizeof(fmt)/sizeof(fmt[0]))
                    conoutf(fmt[reason], colorname(w), w->team);

                break;
            }

            case N_SETONFIRE:
            {
                int cattacker = getint(p);
                int cvictim = getint(p);
                int gun = getint(p);
                int on = getint(p);
                fpsent *fatt = getclient(cattacker);
                fpsent *fvic = getclient(cvictim);
                if (on) setonfire(fvic, fatt, gun, false);
                else fvic->onfire = false;
                break;
            }

            case N_INFECT:
            {
                int target = getint(p);
                int type = getint(p);
                fpsent *t = getclient(target);
                if(t)
                {
                    t->infectedType = type;
                }
                break;
            }

            case N_RADIOALL:
            case N_RADIOTEAM:
            {
                fpsent *sr = getclient(getint(p));
                getstring(text, p);
                filtertext(text, text, false);

                extern void sayradio(char *s, bool teamonly, fpsent *speaker);
                sayradio(text, false, sr);
                break;
            }

            case N_GUTS:
            {
                fpsent *cn = getclient(getint(p));
                int guts = getint(p);
                if (cn) printf("N_GUTS %i\n", cn->guts = guts);
                break;
            }

            // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
            case N_RPG_INV:
            {
                int level = getint(p), xp = getint(p);
                // Fixed 48-slot wire (Dec 1, protocol 276): the inventory
                // string is a fixed 48-entry serialisation (~1 KB worst
                // case), so it needs a 2048-char buffer, not a Cube
                // `string` (260) — getstring() stops early on overflow
                // WITHOUT consuming the rest of the packet, which would
                // desync the equipment string that follows.
                char invs[2048]; string eqs;
                getstring(invs, p);
                getstring(eqs, p);
                rpg::setinv(invs, eqs, level, xp);
                break;
            }
            case N_RPG_GOLD:
            {
                rpg::setclientcopper(getint(p));
                break;
            }
            case N_RPG_EMBERS: // Oct 31: PvP currency sync (Blasque shop display)
            {
                rpg::setclientembers(getint(p));
                break;
            }
            case N_RPG_NOTICE: // HUD notice (Insufficient Funds): big red fading text under the target area
            {
                string msg; getstring(msg, p);
                game::rpg_shownotice(msg);
                break;
            }
            case N_RPG_VENDOR: // v0.1.23: open vendor GUI (fresh inv sync first)
            {
                addmsg(N_RPG_INVL, "r");
                // Oct 31: the server now sends WHICH vendor (0 Glimmer,
                // 1 Blasque). Blasque opens his own menu; anything else
                // keeps the original Glimmer path, so old behavior is
                // unchanged when the id is 0 or the PvP alias is missing.
                int vendorid = getint(p);
                if(vendorid == 1 && identexists("rpgvendor_pvpopen")) execute("rpgvendor_pvpopen");
                else if(identexists("rpgvendoropen")) execute("rpgvendoropen");
                else showgui("rpgvendor");
                break;
            }
            case N_RPG_LOOT:
            {
                int idx = getint(p), item = getint(p);
                float x = getint(p)/DMF, y = getint(p)/DMF, z = getint(p)/DMF;
                rpg::setloot(idx, item, x, y, z);
                break;
            }
            case N_RPG_UNLOOT:
            {
                rpg::removeloot(getint(p));
                break;
            }
            case N_RPG_VWEP:
            {
                int cn = getint(p);
                string path; getstring(path, p);
                rpg::setvwep(cn, path);
                break;
            }
            case N_RPG_ARMOR:
            {
                int cn = getint(p);
                int slot = getint(p);
                string path; getstring(path, p);
                diaglog("N_RPG_ARMOR: clientnum=%d slot=%d path='%s'", cn, slot, path);
                if(slot == rpg::SLOT_CAPE) rpg::setcape(cn, path);
                else if(slot == rpg::SLOT_SHOULDER) rpg::setshoulder(cn, path);
                else if(slot == rpg::SLOT_OFFHAND)
                {
                    rpg::setoffhand(cn, path);
                    // Note 119: the sheet reads the off-hand from clequip
                    // (N_RPG_INV only), so mirror the attach here for the
                    // local player so the sheet and the world cannot diverge.
                    if(cn == player1->clientnum) rpg::setclientoffhand(path);
                }
                else rpg::setarmor(cn, slot, path);
                break;
            }
            case N_RPG_APPEAR:
            {
                int cn = getint(p);
                int pm = getint(p);
                fpsent *d = getclient(cn);
                if(d && pm >= 0 && pm < NUMPLAYERMODELS) d->playermodel = pm;
                break;
            }
            case N_RPG_MANA:
            {
                int mana = getint(p), maxmana = getint(p);
                rpg::setmana(mana, maxmana);
                break;
            }
            case N_RPG_BREATH:
            {
                // Breath meter sync (Dec 26): server-authoritative,
                // display only (fps.cpp drawrpghud).
                int breathms = getint(p), maxms = getint(p), submerged = getint(p);
                game::rpg_breathsync(breathms, maxms, submerged);
                break;
            }
            case N_RPG_CD:
            {
                int ability = getint(p), waitms = getint(p);
                rpg::setcooldown(ability, waitms, totalmillis);
                // Magi AoE (Nov 29): a cooldown on the placing ability
                // cancels placing (the cast went through elsewhere, or
                // the server put it on cooldown).
                if(rpg_placing == ability) { rpg_placing = -1; rpg_placevalid = false; }
                // RPG attack animation (Issue 5): this message is only sent
                // from the server's validated rpg_cast(), so the cast landed.
                // The RPG cast path never touches lastaction, which is why no
                // attack animation ever played on RPG maps; stamping it here
                // makes renderclient play ANIM_ATTACK1+gunselect ("attack 1"
                // = sword swing on all 4 Quaternius player models) for the
                // attackdelay window. Cosmetic only: nothing on the RPG path
                // derives damage, cooldown or targeting from lastaction, and
                // the mapactive gate keeps stock modes untouched.
                if(player1 && player1->state == CS_ALIVE && rpg::mapactive(getclientmap()))
                {
                    player1->lastaction = lastmillis;
                    // Arrow Shot (ability 5) / Venom Shot (ability 6): force
                    // the bow-draw anim (attack 7, slot index 6) instead of
                    // the weapon-based slot. renderplayer honors lastattackgun
                    // for the body anim on RPG maps (v0.1.8 fix).
                    // v0.1.10 fix 7: Ice Bolt (ability 4) had no cast anim;
                    // force the spell-cast (attack 2, slot index 1) like the
                    // other Magi spells should show.
                    // Nov 18 (.143, Note 264): the bow window in renderplayer
                    // is 2000ms, but rpg_facetarget only held facing for 1000ms,
                    // so the ranger turned back to the camera halfway through
                    // the draw. Extend the hold to cover the full window, timed
                    // from this same N_RPG_CD arrival as lastaction, so the two
                    // cannot drift apart. Must match the 2000ms delay in
                    // renderplayer (render.cpp).
                    // Race/class anim scheme (Dec 17): attack 2 (slot 1)
                    // is the spell clip and attack 7 (slot 6) the bow
                    // draw on every race/class combo model, so every
                    // Magi cast forces slot 1 and every Ranger shot
                    // slot 6. The bow shots keep the 2000ms face hold
                    // matching renderplayer's bow window (Note 264).
                    if(ability == 5 || ability == 6 || ability == 13 || ability == 14 || ability == 15)
                    { player1->lastattackgun = 6; rpg_facetill = totalmillis + 2000; } // Arrow/Venom/Crippling Shot, Volley, Heartseeker: bow draw
                    else if(ability == 8 || ability == 9) player1->lastattackgun = 0; // Quick Shot / Quick Slash: attack 1 (Release clip / Sword_Regular_A, v0.1.146)
                    else if(ability == 1 || ability == 3 || ability == 4 || ability == 10 || ability == 11 || ability == 12)
                        player1->lastattackgun = 1; // Spark/Arcane/Ice Bolt, Arcane Nova, Flamestrike, Blizzard: spell clip
                    // Warrior trio (Nov 30, fix 3): wire each ability to its
                    // anims.cfg slot (0-based) so the cast plays its own clip
                    // instead of the generic gunselect 1H swing.
                    else if(ability == 16) player1->lastattackgun = 6; // Shield Smash: attack 7 (AttackShield01)
                    else if(ability == 17) player1->lastattackgun = 4; // Concussive Blow: attack 5 (Attack1H01_L)
                    else if(ability == 18) player1->lastattackgun = 1; // Sweeping Blow: attack 2 (Attack1H02_R)
                    // Dec 1 .157 playtest: every dwarf attack read as a
                    // shield attack. Basic (2) / Power Strike (0) / Rend
                    // (7) are sword swings: attack 1 (Attack1H01_R).
                    // Shield stays only on 16 (Shield Smash) and 17
                    // (Concussive Blow) above.
                    else if(ability == 0 || ability == 2 || ability == 7) player1->lastattackgun = 0;
                    else player1->lastattackgun = player1->gunselect;
                }
                break;
            }
            case N_RPG_PROJ:
            {
                // Server spawned a bolt: render the flight. (castercn is for
                // a future cast-flash; unused for now.)
                rpg_projfx fx;
                fx.id = getint(p);
                int castercn = getint(p); (void)castercn;
                fx.targetcn = getint(p);
                fx.ability = getint(p);
                fx.pos.x = getint(p)/DMF; fx.pos.y = getint(p)/DMF; fx.pos.z = getint(p)/DMF;
                fx.prev = fx.pos;
                rpg_projfxs.add(fx);
                break;
            }
            case N_RPG_PROJHIT:
            {
                int id = getint(p), tcn = getint(p), dmg = getint(p);
                (void)tcn; (void)dmg;
                loopvrev(rpg_projfxs) if(rpg_projfxs[i].id == id)
                {
                    // Arrow Shot / Quick Shot / Heartseeker: no impact splash
                    // (plain arrow thunk). Heartseeker (15, Ranger trio,
                    // Nov 29) is an arrow like the other two, not a spell.
                    if(rpg_projfxs[i].ability != 5 && rpg_projfxs[i].ability != 8 && rpg_projfxs[i].ability != 15)
                    {
                        vec col; int part;
                        rpg_projfxstyle(rpg_projfxs[i].ability, col, part);
                        particle_splash(PART_EXPLOSION_BLUE, 14, 300, rpg_projfxs[i].pos, part, 2.2f, 120, 2);
                        adddynlight(rpg_projfxs[i].pos, 170, col, 350, 0);
                    }
                    rpg_projfxs.remove(i);
                    break;
                }
                break;
            }
            case N_RPG_PROJFIZZLE:
            {
                int id = getint(p);
                loopvrev(rpg_projfxs) if(rpg_projfxs[i].id == id) { rpg_projfxs.remove(i); break; }
                break;
            }
            // --- RPG: Magi AoE (Nov 29, additive) ---
            // N_RPG_AOE: server created a delayed burst or lingering zone
            // (id, castercn, ability, x, y, z as DMF ints, delayms).
            // N_RPG_AOELAND: the delayed burst lands (burst particles).
            // N_RPG_AOEEND: the burst/zone is done (drop the visuals).
            // Purely cosmetic: the server owns damage and timing.
            case N_RPG_AOE:
            {
                rpg_aoefx fx;
                fx.id = getint(p);
                fx.castercn = getint(p);
                fx.ability = getint(p);
                fx.pos.x = getint(p)/DMF; fx.pos.y = getint(p)/DMF; fx.pos.z = getint(p)/DMF;
                fx.delayms = getint(p);
                fx.created = lastmillis;
                fx.landed = fx.delayms == 0;
                fx.landat = lastmillis + fx.delayms;
                const rpg::aoedef *ae = rpg::abilityaoe(fx.ability);
                int dur = ae ? ae->durationms : 0;
                fx.endat = fx.landat + dur + 2000; // fallback timeout (delay + duration + 2s)
                fx.nextemit = lastmillis;
                fx.efkhandle = -1;
#ifdef WITH_EFFEKSEER
                // Effekseer (Dec 8 Flamestrike proof, Dec 9 Arcane Nova):
                // play the ability's effect at the target point when it
                // has an efk path (see abilities.cpp). Flamestrike (11)
                // plays through its 1.2s telegraph and bursts on AOELAND;
                // Arcane Nova (10) is a self burst (delayms 0), so its
                // pulses start at frame 0, with the damage. Every other
                // ability stays effect-free until it gets a path.
                // (Blizzard 12 and Volley 14 later — this check does not
                // hardcode ability ids, so they need only the efk path.)
                if(rpg::validability(fx.ability))
                {
                    const char *efk = rpg::ability(fx.ability).efk;
                    if(efk && efk[0]) fx.efkhandle = effekseer_play_zup(efk, fx.pos.x, fx.pos.y, fx.pos.z);
                }
#endif
                // Replace a stale entry with the same id (should not happen;
                // the server never reuses an id, but a duplicate is harmless).
                loopvrev(rpg_aoefxs) if(rpg_aoefxs[i].id == fx.id)
                {
#ifdef WITH_EFFEKSEER
                    if(rpg_aoefxs[i].efkhandle >= 0) effekseer_stop(rpg_aoefxs[i].efkhandle);
#endif
                    rpg_aoefxs.remove(i);
                }
                rpg_aoefxs.add(fx);
                break;
            }
            case N_RPG_AOELAND:
            {
                int id = getint(p);
                loopvrev(rpg_aoefxs) if(rpg_aoefxs[i].id == id)
                {
                    rpg_aoefx &fx = rpg_aoefxs[i];
                    fx.landed = true;
                    // Volley (14, Ranger trio, Nov 29): no explosion — the
                    // arrows sticking in the ring ARE the landing visual.
                    if(fx.ability == 14) break;
                    vec col; int part; const char *tex;
                    rpg_aoetheme(fx.ability, col, part, tex);
                    particle_splash(PART_EXPLOSION_BLUE, 14, 300, fx.pos, part, 2.2f, 120, 2);
                    adddynlight(fx.pos, 170, col, 350, 0);
                    break;
                }
                break;
            }
            case N_RPG_AOEEND:
            {
                int id = getint(p);
                loopvrev(rpg_aoefxs) if(rpg_aoefxs[i].id == id)
                {
#ifdef WITH_EFFEKSEER
                    // Do NOT stop the effect here — for a one-shot burst
                    // AOEEND arrives in the same tick as AOELAND, so
                    // stopping now kills the burst before its first frame.
                    // Park the handle to play to its natural end
                    // (Flamestrike EndFrame 170, Arcane Nova EndFrame 180);
                    // updateaoefx stops it once finished, or at the 12s
                    // fallback. The entry / ground disc still drop now, so
                    // gameplay state is unchanged.
                    if(rpg_aoefxs[i].efkhandle >= 0)
                    {
                        rpg_efkparked pend;
                        pend.handle = rpg_aoefxs[i].efkhandle;
                        // Fallback stop, 12s: a leak guard only — the
                        // primary stop is Exists going false at the
                        // effect's natural end (Flamestrike EndFrame 170,
                        // 2.83s after Play at 60fps; Arcane Nova EndFrame
                        // 180, 3.0s). 12s covers the slow-clock case too: headless renders at ~5fps, so the effect
                        // clock runs ~20fps and natural end lands ~8.5s
                        // after Play; a 5s fallback cut the burst tail
                        // there (measured Dec 8). Never shorten this
                        // below the effect's natural length at the
                        // slowest supported frame rate.
                        pend.stopat = lastmillis + 12000;
                        rpg_efkpending.add(pend);
                    }
#endif
                    rpg_aoefxs.remove(i);
                    break;
                }
                break;
            }
            // Battlegrounds (v0.1.40): queue/start countdowns + floating
            // damage numbers. Countdowns are client-local from receipt
            // time; the queue display clears on the next map change.
            case N_BG_QUEUE:
            {
                int mode = getint(p), secs = getint(p);
                if(secs <= 0 || mode <= 0) { bgqueue_until = 0; bgqueue_mode = 0; }
                else { bgqueue_mode = mode; bgqueue_until = lastmillis + secs*1000; bgqueue_cancel_sent = false; } // fresh queue re-arms Cancel
                break;
            }
            case N_BG_START:
            {
                int secs = getint(p);
                bgstart_until = secs > 0 ? lastmillis + secs*1000 : 0;
                // Chips read 0 through the countdown (Dec 28, Scout
                // a153061): drop any capture progress already shown;
                // the N_BG_POINT handler below also suppresses
                // progress while the countdown runs, so queued stale
                // syncs from the load phase cannot repaint it.
                if(secs > 0) loopi(8) { bg_points[i].capteam = 0; bg_points[i].capprog = 0; }
                break;
            }
            case N_BG_LEFT:
            {
                // Leave ack (BG cluster, Nov 3): the server discarded our
                // pending tally; disconnect ourselves (voluntary leave,
                // not a kick). The confirm dialog already warned about
                // the forfeit. Disconnect during message processing has
                // precedent (auth certificate handler).
                // Leave fix (Ed, .46 notes): disconnect() alone is a
                // no-op for local (RPG) clients, which have no ENet
                // curpeer, so the .46 leave printed its message and
                // stayed in the match. localdisconnect() removes the
                // local engine client and calls gamedisconnect; it is
                // a no-op when there is no local client, so calling
                // both covers ENet and local play.
                conoutf("You left the battleground.");
                disconnect();
                localdisconnect();
                break;
            }
            case N_BG_REDIRECT:
            {
                // Battleground instances (Step D, Dec 8): the server is
                // moving us to another server (world -> instance at queue
                // end, instance -> world at match end). Drop the queue
                // overlay, disconnect, and connect to the new address.
                // bgredirect_pending survives the disconnect: the
                // SERVINFO handler on the new server re-enters with the
                // remembered character name (player1->name persists
                // through gamedisconnect). instance_id 0 = the world
                // server (no instance). The getstring/getint order must
                // match the server's sendf("risii"): ip, port, id. The
                // ip is copied to a local first: disconnect() runs
                // before connectserv() and must not be able to clobber
                // the handler's static text buffer.
                getstring(text, p);
                int port = getint(p), instance_id = getint(p);
                string redir_ip; copystring(redir_ip, text);
                bgqueue_until = 0; bgqueue_mode = 0;
                bgredirect_pending = true;
                // instance_id 0 = world server: this redirect is the
                // match-end return, arm the Abbott spawn (above).
                // Nonzero = into a battleground: disarm, so only a
                // real return can trigger it.
                bgreturn_abbott = (instance_id == 0);
                conoutf("Redirecting to battleground server %s:%d (instance %d)...", redir_ip, port, instance_id);
                disconnect();
                localdisconnect();
                connectserv(redir_ip, port, "");
                break;
            }
            case N_BG_POINT:
            {
                // KOTH/TFF point state (Nov 6): one message per point.
                // A mode change resets all points first, so a stale
                // match can never bleed into the next one.
                int mode = getint(p), s1 = getint(p), s2 = getint(p), idx = getint(p);
                int owner = getint(p), capteam = getint(p), prog = getint(p);
                if(mode != bg_point_mode)
                {
                    bg_point_mode = mode;
                    bg_npoints = 0;
                    loopi(8) { bg_points[i].owner = 0; bg_points[i].capteam = 0; bg_points[i].capprog = 0; }
                    bg_team_score[0] = bg_team_score[1] = 0;
                }
                bg_team_score[0] = s1;
                bg_team_score[1] = s2;
                if(idx >= 0 && idx < 8)
                {
                    bg_points[idx].owner = owner;
                    // Countdown freeze, display side (Dec 28, Scout
                    // a153061): progress stays 0 until the match
                    // starts, whatever a queued sync claims. The
                    // first sync after the countdown (<=1s) restores
                    // the live values.
                    if(bgstart_until > lastmillis) { capteam = 0; prog = 0; }
                    bg_points[idx].capteam = capteam;
                    bg_points[idx].capprog = clamp(prog, 0, 1000);
                    if(idx+1 > bg_npoints) bg_npoints = idx+1;
                }
                break;
            }
            case N_BG_STATS:
            {
                // BG scoreboard (protocol 288): authoritative match line.
                int cn = getint(p);
                int frags = getint(p), deaths = getint(p), assists = getint(p);
                int damage = getint(p), objectives = getint(p), embers = getint(p);
                fpsent *d = getclient(cn);
                if(d)
                {
                    d->frags = frags; d->deaths = deaths; d->assists = assists;
                    d->totaldamage = damage; d->objectives = objectives; d->bgembers = embers;
                }
                break;
            }
            case N_RPG_FLOATDMG:
            {
                int dmg = getint(p);
                vec pos(getint(p)/DMF, getint(p)/DMF, getint(p)/DMF);
                defformatstring(txt)("%d", dmg);
                // CTF crash diagnostic (Nov 8): log receipt so the next crash
                // log shows whether the client processed the floatdmg.
                conoutf("rpg: floatdmg recv %d at (%.0f, %.0f, %.0f)", dmg, pos.x, pos.y, pos.z);
                particle_textcopy(pos, txt, PART_TEXT, 1, 0xFFD24A, 2.0f, 0);
                break;
            }
            case N_RPG_HPMAX:
            {
                // RPG: engine max HP follows the stat formula (server-authoritative).
                // Same keep-current-HP rule as the server: full heal only when the
                // character was already full, clamp down otherwise.
                int maxhp = getint(p);
                if(player1 && maxhp > 0)
                {
                    if(player1->health >= player1->maxhealth) player1->health = maxhp;
                    else if(player1->health > maxhp) player1->health = maxhp;
                    player1->maxhealth = maxhp;
                }
                break;
            }
            case N_RPG_HP:
            {
                // RPG: server-authoritative current-HP sync (out-of-combat
                // regen push, Oct 20). Same trust model as N_RPG_HPMAX:
                // the server owns player health; the HUD reads player1.
                int hp = getint(p);
                if(player1 && hp > 0) player1->health = min(hp, player1->maxhealth);
                break;
            }
            case N_RPG_MOBHOME:
            {
                // RPG: ambient mob anchor (Oct 20). The spawnstate pipeline
                // parks remote ents at a player spawn; the server anchor is
                // the truth. Record it on the mob's AI state; the owning
                // client's behaviour think places and holds the mob there.
                int mcn = getint(p);
                int hx = getint(p);
                int hy = getint(p);
                int hz = getint(p);
                fpsent *d = getclient(mcn);
                if(!d) conoutf("rpg: N_RPG_MOBHOME dropped: no client %d", mcn);
                else if(d->ai.type != ai::AI_TYPE_MONSTER) conoutf("rpg: N_RPG_MOBHOME dropped: client %d is not a monster (ai.type %d)", mcn, (int)d->ai.type);
                else if(!d->ai.data) conoutf("rpg: N_RPG_MOBHOME dropped: monster client %d has no ai.data", mcn);
                else
                {
                    ai::monster::MonsterAiInfo *mai = (ai::monster::MonsterAiInfo *)d->ai.data;
                    mai->rpghome = vec((float)hx, (float)hy, (float)hz);
                    mai->rpghomeknown = true;
                    if(d->ai.local && d->state == CS_ALIVE)
                    {
                        // Nov 18 (.140, Note 208): the anchor z is the EYE
                        // position, not feet level (the server sends the
                        // spawn-table z, ground + eyeheight; the giant's
                        // anchor is 2224 = ground 2176 at the spawn points
                        // + eyeheight 50, less the +2 nudge below - Dec 13
                        // fix: the old 2176 anchor buried giants 48u).
                        // The old code added eyeheight again, so the mob
                        // floated eyeheight above the ground (the giant
                        // floated ~52u). Same double-eyeheight bug as the
                        // .139 monster.cpp rpgthink fix; only +2.0f stays.
                        d->o = vec((float)hx, (float)hy, (float)hz + 2.0f);
                        d->resetinterp(); // moveplayer(local) snaps o to newpos: keep them in sync
                        d->vel = vec(0, 0, 0);
                        d->falling = vec(0, 0, 0);
                    }
                }
                break;
            }
            // --- RPG: Shattered Shield quest chain v1 (additive) ---
            case N_RPG_QMSG:
            {
                string msg;
                getstring(msg, p);
                // quest dialogue / event lines print as "rpg: " lines, so the
                // chat box System tab picks them up via the existing tap.
                rpg_chat_event(CHAT_MSG_SYSTEM, NULL, msg);
                break;
            }
            case N_RPG_QUEST:
            {
                int qid = getint(p), st = getint(p), kills = getint(p), need = getint(p);
                int pool = getint(p); // protocol 279: server-derived quest pool
                rpg::setclientquest(qid, st, kills, need, pool);
                break;
            }
            case N_RPG_BUFFS: // bundle (Oct 28): active buff sync (attr, expires, mag; -1 = clear all). v0.1.37 adds mag; clear-all stays 2 ints so only read mag for real buffs.
            {
                int attr = getint(p), expires = getint(p);
                if(attr < 0) rpg::clearclientbuffs();
                else rpg::setclientbuff(attr, expires, getint(p));
                break;
            }
            case N_RPG_QTEXT: // quest engine v2: objective display text
            {
                int qid = getint(p);
                string text; getstring(text, p);
                rpg::setclientquesttext(qid, text);
                break;
            }
            case N_RPG_CRAFTRESULT: // v0.1.34: craft outcome for the in-window result line
            {
                int ok = getint(p);
                string msg; getstring(msg, p);
                rpg_craftresultok = ok;
                copystring(rpg_craftresult, msg, sizeof(string));
                rpg_craftresultset = true;
                // HUD notice for failures only (Nov 3, Ed: no easy way to
                // tell a craft failed): the specific server line, big and
                // red under the target area. Success stays in-window only.
                if(!ok) game::rpg_shownotice(msg);
                // v0.1.37 (Ed): the feed line for a successful craft comes
                // from the server's rpg_qmsg path (rpg_craftresult sends the
                // same line as N_RPG_QMSG, which the client prints as
                // "rpg: You craft ..."); the rpg_ownline "You craft"
                // exemption lets that line through to the top-left feed, so
                // leaving the Craft tab no longer hides the result. No
                // extra print here: one would double the feed line.
                // Failures qmsg their own message, which has no "You craft"
                // substring and stays out of the feed: no success line,
                // no spam.
                // Re-show the window: the result line lives in the
                // crafting panel, and the window must still be open
                // when the result arrives. Dec 11: Lua panel.
                execute("lua_ui_frame_craft");
                break;
            }
            case N_RPG_RECIPES: // crafting Phase 1: discovered recipes, \n-separated lines
            {
                // Phase 3: the server sends the list in chunks (an empty
                // message clears first, then each chunk appends), because
                // the full list outgrew the 260-char string buffer.
                string lines; getstring(lines, p);
                if(!lines[0]) { rpg_craftrecipen = 0; break; }
                char *cur = lines;
                while(cur && *cur && rpg_craftrecipen < 64)
                {
                    char *nl = strchr(cur, '\n');
                    if(nl) *nl = '\0';
                    copystring(rpg_craftrecipes[rpg_craftrecipen], cur, sizeof(string));
                    rpg_craftrecipen++;
                    cur = nl ? nl + 1 : NULL;
                }
                break;
            }
            case N_RPG_DIALOG: // quest engine v2: dialogue node (display only)
            {
                int nodeid = getint(p);
                string npcname;
                // Node text is unbounded now (any number of say lines);
                // the old 260-char string silently truncated long nodes.
                static char text[16384];
                getstring(npcname, p);
                getstring(text, p, sizeof(text));
                int nresp = getint(p);
                // protocol 291: exactly nresp response strings follow
                // (was a fixed 4, silently dropping extra buttons).
                // Negative/absurd counts are a corrupt packet, not a
                // content limit: refuse the node rather than allocate.
                std::vector<std::string> rs;
                if(nresp >= 0 && nresp <= 4096)
                {
                    rs.reserve(nresp);
                    loopi(nresp) { string r; getstring(r, p); rs.push_back(std::string(r)); }
                }
                else nresp = -1;
                // DIAGNOSTIC ONLY (v0.1.128, Maren crash): log the node the client received.
                diaglog("rpg: dlgdiag: client N_RPG_DIALOG nodeid %d npc '%s' nresp %d text '%s'", nodeid, npcname, nresp, text);
                if(nodeid < 0 || nresp < 0)
                {
                    // server closed the dialogue (or corrupt node refused)
                    if(rpg_dlg_open) cleargui(1);
                    rpg_dlg_open = false;
                    rpg_dlg_resps.clear(); rpg_dlg_resp_lines.clear();
                    rpg_dlg_npcidx = -1;
                }
                else
                {
                    copystring(rpg_dlg_npc, npcname);
                    // anchor by server-sent display name; -1 (no auto-close)
                    // if it matches no NPC def
                    rpg_dlg_npcidx = -1;
                    loopi(rpg::npccount())
                    {
                        const rpg::npcdef *nd = rpg::npcat(i);
                        if(nd && !strcmp(nd->name, npcname)) { rpg_dlg_npcidx = i; break; }
                    }
                    rpg_dlg_wrap(text);
                    rpg_dlg_resps = rs;
                    rpg_dlg_resp_lines.assign(rs.size(), std::vector<std::string>());
                    loopi((int)rs.size()) rpg_dlg_wrap_resp(i, rs[i].c_str());
                    rpg_dlg_open = true;
                    // Click-to-select ring (Nov 13): the dialogue's NPC
                    // gets the gold ring marker too, so F-talk with the
                    // -1/nearest fallback (which bypasses selection) still
                    // shows which NPC is being talked to.
                    if(rpg_dlg_npcidx >= 0) rpg::selectnpc(rpg_dlg_npcidx);
                    showgui("rpgdialog");
                    diaglog("rpg: dlgdiag: client showgui rpgdialog done"); // v0.1.137: diaglog, not conoutf (Note 174 spam)
                }
                break;
            }
            case N_RPG_CHAT: // Chat Phase B typed delivery (type, sender cn, tag, text, inform)
            {
                int chattype = getint(p), scn = getint(p);
                string tag, text;
                getstring(tag, p);
                getstring(text, p);
                int inform = getint(p);
                filtertext(text, text);
                if(chattype == CHAT_MSG_SYSTEM) { rpg_chat_event(CHAT_MSG_SYSTEM, NULL, text); break; }
                fpsent *d = getclient(scn);
                if(!d) break;
                if(chattype == CHAT_MSG_SAY && d->state!=CS_DEAD && d->state!=CS_SPECTATOR)
                    particle_textcopy(d->abovehead(), text, PART_TEXT, 2000, 0x32FF64, 4.0f, -8);
                if(chattype == CHAT_MSG_WHISPER || chattype == CHAT_MSG_WHISPER_INFORM)
                    copystring(rpg_lastwhisperfrom, d->name); // sticky partner, in or out
                rpg_chat_event(chattype, colorname(d), text, tag[0] ? tag : NULL);
                (void)inform; // type already splits whisper in vs inform copy
                break;
            }
            case N_RPG_GM: // GM support reply (kind 2, ticket, display-only text)
            {
                int kind = getint(p), ticket = getint(p);
                // bigstring, not string: GM answers run past 259 chars.
                // getstring now consumes the whole wire string either
                // way, and the server/bot chunk replies to <=200, but
                // a long line must display, never desync (Dec 12).
                bigstring text; getstring(text, p);
                filtertext(text, text, true, sizeof(text)-1);
                if(kind == 3) // whitelist unstuck assist: village spawn
                {
                    if(player1 && player1->state == CS_ALIVE)
                    {
                        findplayerspawn(player1);
                        player1->vel = vec(0, 0, 0);
                    }
                    rpg_gm_addline("GM Jarvis", text);
                }
                else if(kind == 4) // submit confirmation, distinct from GM reply
                {
                    if(ticket > 0) rpg_gm_ticket = ticket;
                    rpg_gm_addline("System", text);
                }
                else if(kind == 2)
                {
                    if(ticket > 0) rpg_gm_ticket = ticket;
                    rpg_gm_addline("GM Jarvis", text);
                    rpg_chat_event(CHAT_MSG_SYSTEM, NULL, text);
                }
                break;
            }
            case N_RPG_CLANCHAT: // legacy receive (harness probe); server sends typed
            {
                // clan channel: [TAG] Sender: text -> Clan tab (green)
                int scn = getint(p);
                string tag, text;
                getstring(tag, p);
                getstring(text, p);
                filtertext(text, text);
                fpsent *d = getclient(scn);
                if(d) rpg_chat_event(CHAT_MSG_GUILD, colorname(d), text, tag);
                break;
            }
            case N_RPG_WHISPER:
            {
                // WoW chat Phase 3 (Nov 25): whisper line (sender cn, text,
                // inform). inform 0 = incoming (CHAT_MSG_WHISPER), 1 =
                // outgoing copy from the server (CHAT_MSG_WHISPER_INFORM).
                // Incoming whispers remember the sender for /r (reply).
                int scn = getint(p);
                string text;
                getstring(text, p);
                int inform = getint(p);
                filtertext(text, text);
                fpsent *d = getclient(scn);
                if(!d) break;
                if(inform) { copystring(rpg_lastwhisperfrom, d->name); rpg_chat_event(CHAT_MSG_WHISPER_INFORM, colorname(d), text); }
                else
                {
                    copystring(rpg_lastwhisperfrom, d->name);
                    rpg_chat_event(CHAT_MSG_WHISPER, colorname(d), text);
                }
                break;
            }
            case N_RPG_CLAN:
            {
                int id = getint(p), rank = getint(p);
                string cname, ctag;
                getstring(cname, p);
                getstring(ctag, p);
                rpg::setclientclan(id, rank, cname, ctag);
                break;
            }
            case N_RPG_NAMEPLATE: // nameplate clan line (Dec 13): clientnum, clan name ("" = none)
            {
                int cn = getint(p);
                string cname;
                getstring(cname, p);
                filtertext(cname, cname);
                fpsent *d = getclient(cn);
                if(d) copystring(d->clanname, cname);
                break;
            }
            case N_RPG_PARTY: // party frames roster sync (Dec 16)
            {
                // Dec 29: a full 5-member roster payload runs well
                // past a 260-char `string`; getstring stops early on
                // overflow WITHOUT consuming the rest of the packet,
                // desyncing every following message. Read into the
                // same 2048 buffer the server builds in and the
                // parser copies into.
                char payload[2048];
                getstring(payload, p, sizeof(payload));
                game::rpg_partysync(payload);
                break;
            }
            case N_RPG_NPCPOS: // NPC patrol live position (Dec 16, protocol 285)
            {
                int ni = getint(p);
                float nx = getint(p) / DMF, ny = getint(p) / DMF, nz = getint(p) / DMF;
                float nyaw = getint(p) / DMF;
                int nmoving = getint(p);
                rpg::npcsetlive(ni, nx, ny, nz, nyaw, nmoving != 0, false);
                break;
            }
            case N_RPG_GATHERNODE: // mining node state (Dec 29, protocol 291): node id, active, charges; full sync on join, then on change
            {
                int nodeid = getint(p), active = getint(p), charges = getint(p);
                rpg_gather_nodesync(nodeid, active, charges);
                break;
            }
            case N_RPG_GATHERACT: // mining swing (Dec 29, protocol 291): clientnum, node id, state, duration ms, result
            {
                int cn = getint(p), nodeid = getint(p), state = getint(p), duration = getint(p), result = getint(p);
                rpg_gather_act(cn, nodeid, state, duration, result);
                break;
            }
            case N_RPG_SKILL: // skill sync (Dec 29, protocol 291): skill id, xp, level (0 = Mining)
            {
                int skill = getint(p), xp = getint(p), level = getint(p);
                rpg_gather_skill(skill, xp, level);
                break;
            }
            case N_RPG_SOCSYNC: // social window v1 (.148): chunked data sync
            {
                int kind = getint(p);
                string payload;
                getstring(payload, p);
                rpg::rpg_social_sync(kind, payload);
                break;
            }

            case N_RPG_LOGINOK: // Account login (protocol 280): username, token, resetcode ("" token = logout ack)
            {
                string user, token, resetcode;
                getstring(user, p);
                getstring(token, p);
                getstring(resetcode, p);
                bool bg = bgredirect_pending;
                if(bg) bgredirect_pending = false;
                rpg_on_loginok(user, token, resetcode, bg);
                if(bg && token[0])
                {
                    // Token login landed on the redirect target:
                    // re-enter as the remembered character now.
                    sendintro();
                    cleargui();
                }
                break;
            }

            case N_RPG_LOGINFAIL: // Account login (protocol 280): reason code string
            {
                string reason;
                getstring(reason, p);
                bool bg = bgredirect_pending;
                if(bg) bgredirect_pending = false;
                rpg_on_loginfaill(reason, bg);
                break;
            }

            case N_RPG_CHARLISTRES: // my account's characters from the server
            {
                string payload;
                getstring(payload, p);
                rpg_on_charlistres(payload);
                break;
            }

            case N_RPG_CHARCREATERES: // server create result (ok, reason)
            {
                int ok = getint(p);
                string reason;
                getstring(reason, p);
                rpg_on_charcreateres(ok, reason);
                break;
            }

            case N_RPG_CHARDELETERES: // server delete result (ok)
            {
                int ok = getint(p);
                rpg_on_chardeleteres(ok);
                break;
            }
            // (N_RPG_SALT / N_RPG_RESETOK / N_RPG_RESETFAIL stay
            // removed — no cases: an old server is refused at
            // N_SERVINFO by the protocol version check.)

            case N_BUY:
            {
                fpsent *cn = getclient(getint(p));
                int item = getint(p);
                int guts = getint(p);

                if (cn)
                {
                    printf("BUY %p %i %i\n", cn, item, guts);
                    cn->guts -= guts;
                    applyeffect(cn, item);
                }
                break;
            }

            case N_SHOPOPEN:
            {
                // intermission shop: open the buy menu automatically
                game::openshop(getint(p));
                break;
            }

            #define PARSEMESSAGES 1
            #include "gamemode/capture.h"
            #include "gamemode/ctf.h"
            #include "gamemode/infection.h"
            #include "gamemode/dmsp.h"
            #undef PARSEMESSAGES

            case N_ANNOUNCE:
            {
                int t = getint(p);
                if     (t==I_QUAD)  { playsound(S_V_QUAD10, NULL, NULL, 0, 0, 0, -1, 0, 3000);  conoutf(CON_GAMEINFO, "\f2quad damage will spawn in 10 seconds!"); }
                break;
            }

            case N_MAPVOTE:
            {
                int vn = getint(p);
                fpsent *v = game::getclient(vn);
                getstring(text, p);
                filtertext(text, text);
                int reqmode = getint(p);
                if(!v) break;
                vote(v, text, reqmode);
                break;
            }

            case N_CLEARVOTE:
            {
                int vn = getint(p);
                fpsent *v = game::getclient(vn);
                if(!v) break;
                clearvotes(v, true);
                break;
            }

            case N_NEWMAP:
            {
                int size = getint(p);
                if(size>=0) emptymap(size, true, NULL);
                else enlargemap(true);
                mapvotes.shrink(0);
                if(d && d!=player1)
                {
                    int newsize = 0;
                    while(1<<newsize < getworldsize()) newsize++;
                    conoutf(size>=0 ? "%s started a new map of size %d" : "%s enlarged the map to size %d", colorname(d), newsize);
                }
                break;
            }

            case N_INITAI:
            {
                int bn = getint(p), on = getint(p), type = getint(p), sk = clamp(getint(p), 1, 101), pm = getint(p), pc = getint(p);
                string name, team;
                getstring(text, p);
                filtertext(name, text, NAMEALLOWSPACES, MAXNAMELEN);
                getstring(text, p);
                filtertext(team, text, false, MAXTEAMLEN);
                fpsent *b = newclient(bn);
                if(!b) break;
                ai::init(b, (ai::AiType)type, on, sk, bn, pm, pc, name, team);
                break;
            }

            case N_SERVER_COMMAND:
            {
                int req = getint(p);
                getstring(text, p);
                loopv(commands)
                {
                    if(commands[i].req == req)
                    {
                        ident *id = newident("server_result");
                        identstack stack;

                        loopiter(id, stack, text);
                            execute(commands[i].callback);
                        loopend(id,     stack);

                        DELETEA(commands[i].callback);
                        commands.remove(i);
                        break;
                    }
                }
            }
            break;

            default:
                conoutf(CON_ERROR, "Invalid network type: %i from %i\n", type, cn);
                neterr("type", cn < 0);
                return;
        }
        if(initmap)
        {
            int mode = gamemode;
            const char *map = getclientmap();
            if((multiplayer(false) && !m_mp(mode)) || (mode!=1 && !map[0]))
            {
                mode = remote ? lobbymode : localmode;
                map = remote ? lobbymap : localmap;
            }
            changemap(map, mode);
        }
    }

    void receivefile(packetbuf &p)
    {
        int type;
        while(p.remaining()) switch(type = getint(p))
        {
            case N_DEMOPACKET: return;
            case N_SENDDEMO:
            {
                string mname;
                getstring(mname, p, MAXSTRLEN);

                static string buf;
                copystring(buf, demodir);
                if(demodir[0])
                {
                    int len = strlen(buf);
                    if(buf[len] != '/' && buf[len] != '\\' && len+1 < (int)sizeof(buf)) { buf[len] = '/'; buf[len+1] = '\0'; }
                    const char *dir = findfile(buf, "w");
                    if(!fileexists(dir, "w")) createdir(dir);
                }

                defformatstring(fname)("%s/%d_%s.dmo", demodir, lastmillis, mname);
                stream *demo = openrawfile(fname, "wb");
                if(!demo) return;
                conoutf("received demo \"%s\"", fname);
                ucharbuf b = p.subbuf(p.remaining());
                demo->write(b.buf, b.maxlen);
                delete demo;
                break;
            }

            case N_SENDMAP:
            {
                if(!m_edit) return;
                string oldname;
                copystring(oldname, getclientmap());
                defformatstring(mname)("getmap_%d", lastmillis);
                defformatstring(fname)("packages/base/%s.ogz", mname);
                stream *map = openrawfile(path(fname), "wb");
                if(!map) return;
                conoutf("received map");
                ucharbuf b = p.subbuf(p.remaining());
                map->write(b.buf, b.maxlen);
                delete map;
                if(load_world(mname, oldname[0] ? oldname : NULL))
                    entities::spawnitems(true);
                remove(findfile(fname, "rb"));
                break;
            }

            case N_BG_MAPSYNC: // BG map auto-sync (protocol 289): subtype 1 = server bundle push
            {
                int subtype = getint(p);
                if(subtype != 1) return;
                string mapname;
                getstring(mapname, p, MAXSTRLEN);
                uint serverhash = uint(getint(p));
                ucharbuf b = p.subbuf(p.remaining());
                if(!rpg::bgmap(mapname) || strcmp(mapname, getclientmap()))
                {
                    conoutf(CON_ERROR, "bgmapsync: ignoring bundle for %s, current map is %s",
                            mapname, getclientmap());
                    break;
                }
                if(serverhash == bgsync_appliedhash && !strcmp(mapname, bgsync_appliedmap))
                {
                    conoutf("bgmapsync: bundle %08x for %s already applied, ignoring duplicate push",
                            serverhash, mapname);
                    break;
                }
                std::vector<bgmapsync::bundlefile> files;
                std::string err;
                if(!bgmapsync::parse(b.buf, b.maxlen, mapname, files, err))
                {
                    conoutf(CON_ERROR, "bgmapsync: rejected bundle for %s: %s", mapname, err.c_str());
                    break;
                }
                if(bgmapsync::bundlehash(files) != serverhash)
                {
                    conoutf(CON_ERROR, "bgmapsync: bundle hash mismatch for %s (got %08x, header %08x), not applying",
                            mapname, bgmapsync::bundlehash(files), serverhash);
                    break;
                }
                // Verified in memory before touching disk. Write every
                // file to a temp sibling first, then rename over the
                // target, so a failure never leaves a half bundle.
                conoutf("bgmapsync: updating %s from server (%d files, hash %08x)",
                        mapname, (int)files.size(), serverhash);
                rpg_shownotice("Updating battleground map from server...");
                std::vector<std::string> tmps;
                bool ok = true;
                for(size_t i = 0; i < files.size() && ok; i++)
                {
                    std::string tmp = files[i].relpath + ".bgsync-tmp";
                    stream *f = openrawfile(tmp.c_str(), "wb");
                    if(!f) ok = false;
                    else
                    {
                        if(!files[i].data.empty() &&
                           f->write(&files[i].data[0], files[i].data.size()) != files[i].data.size())
                            ok = false;
                        delete f;
                    }
                    tmps.push_back(tmp);
                    if(!ok) conoutf(CON_ERROR, "bgmapsync: cannot write %s", tmp.c_str());
                }
                for(size_t i = 0; ok && i < files.size(); i++)
                {
                    // findfile() returns a static buffer: copy at once.
                    std::string src = findfile(tmps[i].c_str(), "rb");
                    std::string dst = findfile(files[i].relpath.c_str(), "w");
                    remove(dst.c_str()); // Windows rename() will not overwrite
                    if(rename(src.c_str(), dst.c_str()))
                    {
                        conoutf(CON_ERROR, "bgmapsync: cannot install %s", files[i].relpath.c_str());
                        ok = false;
                    }
                }
                for(size_t i = 0; i < tmps.size(); i++)
                    remove(std::string(findfile(tmps[i].c_str(), "rb")).c_str());
                if(!ok)
                {
                    conoutf(CON_ERROR, "bgmapsync: update of %s failed, keeping current map files", mapname);
                    break;
                }
                uint localhash = 0;
                if(!bgmapsync::localhash(mapname, localhash, err) || localhash != serverhash)
                {
                    conoutf(CON_ERROR, "bgmapsync: %s on disk hashes %08x, expected %08x, not reloading",
                            mapname, localhash, serverhash);
                    break;
                }
                copystring(bgsync_appliedmap, mapname);
                bgsync_appliedhash = serverhash;
                conoutf("bgmapsync: %s updated and verified (%08x), reloading map", mapname, serverhash);
                // Reload in place through the normal server map-change
                // path. Preserve the Abbott-return prev map/mode, which
                // changemapserv would otherwise overwrite with this
                // battleground map. After the reload the client reports
                // the now-matching hash and the server does nothing.
                string prevmap;
                copystring(prevmap, bgprevmap);
                int prevmode = bgprevmode;
                bgsync_forcereload = true;
                changemapserv(mapname, gamemode);
                copystring(bgprevmap, prevmap);
                bgprevmode = prevmode;
                break;
            }

            case N_AUTH_SERVER_HELLO:
            {
                if(connectionState != CONNECTION_STATE_SERVER_HELLO) return neterr("Unexpected N_AUTH_SERVER_HELLO");
                defformatstring(fname)("data/auth/current-server-%d.cert", lastmillis);
                stream *serverCertificate = openrawfile(fname, "w+b");
                if(serverCertificate)
                {
                    conoutf("received server certificate");
                    ucharbuf b = p.subbuf(p.remaining());
                    serverCertificate->write(b.buf, b.maxlen);

                    if(!auth::verifyCertificateWithCA(serverCertificate))
                    {
                        conoutf("\frserver is not correctly signed by CA");
                        return disconnect();
                    }

                    if(!auth::verifyNotInCRL(serverCertificate))
                    {
                        conoutf("\frserver's certificate is in the CRL");
                        return disconnect();
                    }
                }

                if(serverCertificate && auth::clientCertificate != NULL)
                {
                    auth::getRandom(&randomData);

                    uchar *out = NULL; int outSize = 0;
                    if(auth::encryptWithPublicCert(serverCertificate, randomData, sizeof(string), &out, &outSize))
                    {
                        conoutf("creating crypto challenge for the server. (%i %s)", outSize, out);
                        sendfile(-1, 2, auth::clientCertificate, "im+", N_CLIENT_AUTH, outSize, out);
                        delete [] out;
                    }
                    else
                    {
                        neterr("cannot encrypt data with server's public certificate");
                    }
                }
                else
                {
                    // We don't have a cert ourselves, ask the server for forgiveness
                    conoutf("Trying to connect without authentication");
                    addmsg(N_CLIENT_AUTH, "r");
                }

                connectionState = CONNECTION_STATE_CLIENT_AUTH;
                DELETEP(serverCertificate);
                remove(findfile(fname, "rb"));
            }
            break;

            case N_SERVER_AUTH:
            {
                if(connectionState != CONNECTION_STATE_CLIENT_AUTH) return neterr("Unexpected N_SERVER_AUTH");

                //Verify the challenge result
                {
                    int challengeResultLength = getint(p);
                    ucharbuf challengeResult = p.subbuf(challengeResultLength);
                    bool passed = false;

                    conoutf("Verifying server's result to our challenge (%i %lu)", challengeResultLength, sizeof(randomData));

                    if(challengeResultLength == sizeof(randomData))
                    {
                        passed = true;
                        for(int i = 0; i < sizeof(string); i++)
                        {
                            if(challengeResult.buf[i] != randomData[i])
                            {
                                passed = false;
                                break;
                            }
                        }
                    }

                    if(!passed)
                    {
                        defformatstring(errString)("Server did not pass our challenge (%i %lu).", challengeResultLength, sizeof(string));
                        return neterr(errString);
                    }
                }

                int encryptedRandomnessLength = getint(p);
                ucharbuf encryptedRandomness = p.subbuf(encryptedRandomnessLength);

                conoutf("Decrypting server's challenge (%i)", encryptedRandomnessLength);

                uchar *out = NULL; int outSize = 0;
                if(!auth::decryptWithPrivateCert(auth::clientCertificatePrivate, encryptedRandomness.buf, encryptedRandomness.maxlen, &out, &outSize))
                {
                    return neterr("Failed to decrypt the random data.");
                }
                else
                {
                    conoutf("Sending challenge result (%i)", outSize);
                    addmsg(N_AUTH_FINISH, "rm+", outSize, out);
                    delete[] out;
                }

                connectionState = CONNECTION_STATE_SERVER_AUTH;
            }
            break;
        }
        #undef FINISH_PACKAGE
    }

    VAR(dbgnetworkclient, 0, 0, 1);
    VAR(dbgnetworkclientignorepos, 0, 1, 1);
    void dumpReceivedPackage(int realSender, int chan, const packetbuf &p_)
    {
        if(dbgnetworkclientignorepos && chan == 0) return; //ignore N_POS
        ucharbuf p = p_;
        int sender = realSender;
        fpsent *ci = sender>=0 ? getclient(sender) : NULL, *cq = ci, *cm = ci;
        printf("%i(%i)[%i]->", sender, chan, connectionState);
        if(p_.packet->flags&ENET_PACKET_FLAG_UNSEQUENCED)
        {
            printf("<ignord: not sequenced>");
        }
        else if(chan > 2)
        {
            printf("<ignored: invalid channel>");
        }
        else
        {
            string str;
            int curmsg, type;
            while((curmsg = p.length()) < p.maxlen) switch(type = getint(p))
            {
                case N_SERVINFO:
                    printf("<N_CONNECT[%i], (cn:%i protocolVersion:%i sessionid:%i authmode:%i ", N_CONNECT, getint(p), getint(p), getint(p), getint(p));
                    getstring(str, p);
                    printf(" description:%s)>", str);
                    break;
                case N_PONG:
                    printf("<N_PONG[%i], %i>", N_PONG, getint(p));
                    break;
                case N_SERVMSG:
                    getstring(str, p);
                    filtertext(str, str);
                    printf("<N_SERVMSG[%i], %s>", N_SERVMSG, str);
                    break;
                case N_PAUSEGAME:
                    printf("<N_PAUSEGAME[%i] %i (by:%i)>", N_PAUSEGAME, getint(p), getint(p));
                    break;
                case N_INITAI:
                    printf("<N_INITAI[%i] %i (owner:%i type:%i skill:%i class:%i model:%i ",
                             N_INITAI, getint(p), getint(p), getint(p), getint(p), getint(p), getint(p));
                    getstring(str, p);
                    printf("name:%s ", str);
                    getstring(str, p);
                    printf("team:%s)>", str);
                    break;
                case N_INFECT:
                    printf("<N_INFECT[%i] (cn:%i type:%i)>", N_INFECT, getint(p), getint(p));
                    break;
                case N_SPAWNSTATE:
                    printf("<N_SPAWNSTATE[%i] %i (ls:%i guts:%i health:%i maxhealth:%i armour:%i armourtype:%i playerclass:%i playermodel:%i gunselect:%i weapons[%i]:[",
                           N_SPAWNSTATE, getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), getint(p), NUMWEAPS);
                    loopi(NUMWEAPS)
                    {
                        printf("%i,", getint(p));
                    }
                    printf("]>");

                    break;
                case N_DAMAGE:
                    printf("<N_DAMAGE[%i] (target:%i actor:%i damage:%i armour:%i health:%i gun:%i)>", N_DAMAGE, getint(p), getint(p), getint(p), getint(p), getint(p), getint(p));
                    break;
                case N_HITPUSH:
                    printf("<N_HITPUSH[%i] (target:%i gun:%i damage:%i v:(%i %i %i)>", N_HITPUSH, getint(p), getint(p), getint(p), getint(p), getint(p), getint(p));
                    break;
                case N_FROMAI:
                    printf("<N_FROMAI[%i] %i>", N_FROMAI, sender = getint(p));
                    break;
                case N_WELCOME:
                    printf("<N_WELCOME[%i] (allowedweaps:%i)>", N_WELCOME, getint(p));
                    break;
                case N_MAPCHANGE:
                    getstring(str, p);
                    printf("<N_MAPCHANGE[%i] %s (gamemode:%i notgotitems:%i)>", N_MAPCHANGE, str, getint(p), getint(p));
                    break;
                default:
                    printf("<unkown packet %i (n:%i)>", type, curmsg);
                    break;
            }
        }
        ucharbuf q = p_;
        while(q.remaining()) printf("%i|", getint(q));
        printf("\n");
    }
    
    // Battlegrounds KOTH/TFF point state (Nov 6): server-synced via
    // N_BG_POINT. The HUD banner (fps.cpp) and the scoreboard (via the
    // bgpointmode clientmode) read these. Point names are client-side
    // labels in the SAME order as the server's point tables — keep the
    // two in step (server.cpp bg_koth_points / bg_tff_points).
    int bg_point_mode = 0;
    int bg_team_score[2] = { 0, 0 };
    int bg_npoints = 0;
    bgpointinfo bg_points[8] = {};
    const char *bg_point_name(int idx)
    {
        static const char *kothnames[] = { "Island", "Farm", "Quarry" }; // Riverbend, server order (bg_koth_points)
        static const char *tffnames[] = { "Citadel", "Southwest", "Southeast", "Northeast", "Northwest" };
        if(bg_point_mode == BG_MODE_KOTH && idx >= 0 && idx < 3) return kothnames[idx];
        if(bg_point_mode == BG_MODE_TFF && idx >= 0 && idx < 5) return tffnames[idx];
        return "?";
    }
    int bg_team_score_for(const char *team)
    {
        if(bg_point_mode != BG_MODE_KOTH && bg_point_mode != BG_MODE_TFF) return -1;
        if(isteam(team, TEAM_0)) return bg_team_score[0];
        if(isteam(team, TEAM_1)) return bg_team_score[1];
        return -1;
    }

    void parsepacketclient(int chan, packetbuf &p)   // processes any updates from the server
    {
        if(dbgnetworkclient) dumpReceivedPackage(-1, chan, p);
        if(p.packet->flags&ENET_PACKET_FLAG_UNSEQUENCED) return;
        switch(chan)
        {
            case 0:
                parsepositions(p);
                break;

            case 1:
                parsemessages(-1, NULL, p);
                break;

            case 2:
                receivefile(p);
                break;
        }
    }

    void serverCommand(const char *callback, const char *arg1, const char *arg2, const char *arg3, const char *arg4, const char *arg5, const char *arg6, const char *arg7)
    {
        int argc;
        #define argif(i) if(arg##i != NULL && arg##i [0]) argc = i;
        argif(7)
        else argif(6)
        else argif(5)
        else argif(4)
        else argif(3)
        else argif(2)
        else argif(1)
        #undef argif
        else
        {
            conoutf(CON_ERROR, "calling server command with no arguments.");
            intret(0);
            return;
        }

        reqid++;

        ServerCommand *cmd = &commands.add();
        cmd->req = reqid;
        cmd->callback = newstring(callback);

        uchar buf [MAXTRANS];
        ucharbuf p = ucharbuf(buf, sizeof(buf));

        putint(p, N_SERVER_COMMAND);
        putint(p, reqid);
        putint(p, argc);
        if(argc > 0) sendstring(arg1, p);
        if(argc > 1) sendstring(arg2, p);
        if(argc > 2) sendstring(arg3, p);
        if(argc > 3) sendstring(arg4, p);
        if(argc > 4) sendstring(arg5, p);
        if(argc > 5) sendstring(arg6, p);
        if(argc > 6) sendstring(arg7, p);

        messages.put(buf, p.length());
    }
    COMMAND(serverCommand, "ssssssss");
    
    void getmap()
    {
        // BG map auto-sync: /getmap in a battleground manually
        // re-downloads the server map bundle (protocol 289).
        if(!m_edit && !rpg::bgmap(getclientmap()))
        {
            conoutf(CON_ERROR, "\"getmap\" only works in coop edit mode or a battleground");
            return;
        }
        conoutf("getting map...");
        addmsg(N_GETMAP, "r");
    }
    COMMAND(getmap, "");

    void stopdemo()
    {
        if(remote)
        {
            if(player1->privilege<PRIV_ADMIN) return;
            addmsg(N_STOPDEMO, "r");
        }
        else server::stopdemo();
    }
    COMMAND(stopdemo, "");

    void recorddemo(int val)
    {
        if(remote && player1->privilege<PRIV_ADMIN) return;
        addmsg(N_RECORDDEMO, "ri", val);
    }
    ICOMMAND(recorddemo, "i", (int *val), recorddemo(*val));

    void cleardemos(int val)
    {
        if(remote && player1->privilege<PRIV_ADMIN) return;
        addmsg(N_CLEARDEMOS, "ri", val);
    }
    ICOMMAND(cleardemos, "i", (int *val), cleardemos(*val));

    void getdemo(int i)
    {
        if(i<=0) conoutf("getting demo...");
        else conoutf("getting demo %d...", i);
        addmsg(N_GETDEMO, "ri", i);
    }
    ICOMMAND(getdemo, "i", (int *val), getdemo(*val));

    void listdemos()
    {
        conoutf("listing demos...");
        addmsg(N_LISTDEMOS, "r");
    }
    COMMAND(listdemos, "");

    void sendmap()
    {
        if(!m_edit || (player1->state==CS_SPECTATOR && remote && player1->privilege < PRIV_MASTER)) { conoutf(CON_ERROR, "\"sendmap\" only works in coop edit mode"); return; }
        conoutf("sending map...");
        defformatstring(mname)("sendmap_%d", lastmillis);
        save_world(mname, true);
        defformatstring(fname)("packages/base/%s.ogz", mname);
        stream *map = openrawfile(path(fname), "rb");
        if(map)
        {
            int len = map->size();
            if(len > 1024*1024) conoutf(CON_ERROR, "map is too large");
            else if(len <= 0) conoutf(CON_ERROR, "could not read map");
            else
            {
                sendfile(-1, 2, map);
                if(needclipboard >= 0) needclipboard++;
            }
            delete map;
        }
        else conoutf(CON_ERROR, "could not read map");
        remove(findfile(fname, "rb"));
    }
    COMMAND(sendmap, "");

    void gotoplayer(const char *arg)
    {
        if(player1->state!=CS_SPECTATOR && player1->state!=CS_EDITING) return;
        int i = parseplayer(arg);
        if(i>=0)
        {
            fpsent *d = getclient(i);
            if(!d || d==player1) return;
            player1->o = d->o;
            vec dir;
            vecfromyawpitch(player1->yaw, player1->pitch, 1, 0, dir);
            player1->o.add(dir.mul(-32));
            player1->resetinterp();
        }
    }
    COMMANDN(goto, gotoplayer, "s");

    void gotosel()
    {
        if(player1->state!=CS_EDITING) return;
        player1->o = getselpos();
        vec dir;
        vecfromyawpitch(player1->yaw, player1->pitch, 1, 0, dir);
        player1->o.add(dir.mul(-32));
        player1->resetinterp();
    }
    COMMAND(gotosel, "");
}

