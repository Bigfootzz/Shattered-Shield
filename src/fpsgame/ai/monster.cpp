// monster.h: implements AI for single player monsters, currently client only
#include "game.h"
#include <cstring>
#include "rpg/rpg.h"
#include "rpg/navmesh.h" // Shattered Shield: RPG map gate + mob-behaviour constants
#include "../diaglog.h" // TEMP diagnostics (Nov 18 .141): bite/spawn logging, remove when bugs are closed

extern int physsteps;

namespace monster
{
    static const MonsterType monstertypes[] =
    {
        {
            //PlayerClassInfo:
            //weap[4]                                       health, armourtype, armour, maxspeed,   name,       abilities
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 1", 0},
            // freq,    lag,    rate,   pain,   loyalty,    painsound,  diesound, traits, 
               3,       0,      100,    400,    1,          S_PAINB,    S_DEATHB, 0,
            //ModelInfo:
            // ffa,                             blueteam,   redteam,    hudguns,    vwep,   quad,   armour[3],              ffaicon,        blueicon,   redicon,    zombieHands,        ragdoll,    selectable, radius, eyeheight,  aboveeye,   weight
            { "playermodels/zombies/zombie1",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "classicb_64",  NULL,       NULL,       "hudguns/zombie",   false,      true,       3.5f,   16.5f,      1.0f,       0},
        },
        {
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 2", 0},
               3,       0,      100,    400,    1,          S_PAINB,    S_DEATHB, 0,
            { "playermodels/zombies/zombie2",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "zclassic",     NULL,       NULL,       "hudguns/zombie",   false,      true,       3.8f,   14.0f,      1.0f,       0 },
        },
        { 
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 3", 0},
               3,       0,      100,    400,    1,          S_PAINR,    S_DEATHR, 0,
            { "playermodels/zombies/zombie3",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "classicd_64",  NULL,       NULL,       "hudguns/zombie",   false,      true,       3.8f,   15.8f,      1.0f,       0 },
        },
        { 
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 4", 0},
               3,       0,      100,    400,    1,          S_PAINR,    S_DEATHR, 0,
            { "playermodels/zombies/zombie4",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "zjhon",        NULL,       NULL,       "hudguns/zombie",   false,      true,       3.8f,   17.0f,      1.0f,       0 },
        },
        { 
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 5", 0},
               3,       0,      100,    400,    1,          S_PAINH,    S_DEATHH, 0,
            { "playermodels/zombies/zombie5",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "classicc",     NULL,       NULL,       "hudguns/zombie",   false,      true,       3.8f,   15.5f,      1.0f,       0 },
        },
        {
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 6", 0},
               3,       0,      100,    400,    1,          S_PAINH,    S_DEATHH, 0,
            { "playermodels/zombies/zombie6",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "skeleton_64",  NULL,       NULL,       "hudguns/zombie",   false,      true,       3.8f,   15.5f,      1.0f,       0 },
        },
        {
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 180,    0,          0,      72,         "zombie 7", 0},
               3,       0,      100,    400,    1,          S_PAIND,    S_DEATHD, 0,
            { "playermodels/zombies/zombie7",   NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "heavy_64",     NULL,       NULL,       "hudguns/zombie",   false,      true,       4.5f,   17.0f,      1.0f,       0 },
        },
        {
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 40,     0,          0,      130,        "rat",      0},
               0,       0,      100,    400,    1,          S_PAINR,    S_DEATHR,  MONSTER_TYPE_TRAIT_RAT,
            { "playermodels/zombies/rat",       NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "rat",          NULL,       NULL,       NULL,               false,      true,       3.0f,   3.0f,       0.5f,       0 },
        },
        {
            { {WEAP_SLIME, WEAP_BITE, WEAP_NONE, WEAP_NONE}, 400,    A_YELLOW,   100,    28,         "juggernaut", 0},
               0,       0,      100,    400,    1,          S_PAINH,    S_DEATHH, MONSTER_TYPE_TRAIT_BOSS,
            { "playermodels/zombies/juggernaut",NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "juggernaut",   NULL,       NULL,       "hudguns/zombie",   false,      true,       7.0f,   22.0f,      3.0f,       0 },
        },
        {
            // Bestiary (Shattered Shield): fast skirmisher, between a zombie
            // (180 HP) and the Rotting Champion (400 HP). freq 0: named types
            // never enter the random "zombie" pool; they spawn only where the
            // RPG spawn table names them (rpg_resolvespawntype).
            // TUNING Oct 21 (user-approved): 90 HP, not 200 - the
            // weakest ambient mob and the q1 hunt target was unwinnable
            // for a level-1 character.
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 90,     0,          0,      116,        "imp",      0},
               0,       0,      100,    400,    1,          S_PAINB,    S_DEATHB, 0,
            { "playermodels/imp",               NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "imp",          NULL,       NULL,       "hudguns/zombie",   false,      true,       3.2f,   14.0f,      1.0f,       0 },
        },
        {
            // Bestiary (Shattered Shield): slow brute, tankier than a zombie,
            // below the champion. freq 0 for the same reason as the imp.
            // Dec 16 (Ed): speed 90 -> 105. At 90 (81 effective) a puglin
            // could not catch a fleeing player (90) even on flat ground;
            // 105 (94.5 effective) closes slowly without outrunning anyone.
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 300,    0,          0,      105,        "puglin",   0},
               0,       0,      100,    400,    1,          S_PAINH,    S_DEATHH, 0,
            { "playermodels/puglin",            NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   "puglin",       NULL,       NULL,       "hudguns/zombie",   false,      true,       4.2f,   13.0f,      1.0f,       0 },
        },
        {
            // Forest Giant (Shattered Shield): "Forest Monster" by CDmir
            // (OpenGameArt, CC0). WORLD mob, 3x player size (Ed, Nov 17):
            // native height 41.24u incl. tree, mdlscale 468 -> ~193u tall.
            // Lives in the clearing just outside the village (4 spawns in
            // the RPG spawn table, GPS from Ed Nov 17); level 14, so the
            // stock AI hunts on sight (AGGRESSIVE, Ed's call). freq 0:
            // named types never enter the random pool; it spawns only
            // where the RPG spawn table names it. Radius/eyeheight follow
            // the codebase's own ratios (juggernaut-scaled); tune after
            // playtest.
            { {WEAP_BITE, WEAP_NONE, WEAP_NONE, WEAP_NONE}, 300,    0,          0,      45,         "forest giant", 0},
               0,       0,      100,    400,    1,          S_PAINH,    S_DEATHH, 0,
            { "playermodels/forest_giant",      NULL,       NULL,       NULL,       NULL,   NULL,   { NULL, NULL, NULL },   NULL,           NULL,       NULL,       "hudguns/zombie",   false,      true,       15.0f,  50.0f,      1.0f,       0 },
        }
        /* TODO
        { 
            //  gun,        speed   health, freq, lag, rate, pain, loyalty, bscale, weight, painsound, diesound, name, *mdlname, *vwepname uchar traits; playermodelinfo
            WEAP_SLUGSHOT,  13,     200, 0, 0,      2,      400,    0,      13,     75, S_PAIN4, S_DIE2,    "support trooper sg",   "ogro2",                        "ogro/vwep",    0,
            {}
        },
        { 
            //  gun,        speed   health, freq, lag, rate, pain, loyalty, bscale, weight, painsound, diesound, name, *mdlname, *vwepname uchar traits; playermodelinfo
            WEAP_ROCKETL,   13,     200, 0, 0,      2,      400,    0,      13,     75, S_PAIN4, S_DIE2,    "support trooper rl",   "ogro2",                        "ogro/vwep",    0,
            {}
        },*/
    };

    const int NUMMONSTERTYPES = sizeof(monstertypes)/sizeof(monstertypes[0]);

    const MonsterType &getMonsterType(int id)
    {
        return monstertypes[id % NUMMONSTERTYPES];
    }

    bool isValidMonsterType(int id)
    {
        return id >= 0 && id < NUMMONSTERTYPES;
    }

    // Shattered Shield RPG levels, parallel to monstertypes[] above. The
    // ladder follows max HP: rat 1, zombies 2, imp 4, puglin 6, juggernaut
    // 10, forest giant 14. All types run rpgthink on RPG maps (Phase 1:
    // react/leash/roam data in rpg::mobbehavior, level drives aggro
    // radius scaling). Data-only: stock modes never read it.
    static const int monsterlevels[] = { 2, 2, 2, 2, 2, 2, 2, 1, 10, 4, 6, 14 };

    int getMonsterLevel(int id)
    {
        if(id < 0 || id >= NUMMONSTERTYPES) return 1;
        return monsterlevels[id];
    }

    int getRandomType()
    {
        int n = rnd(::monster::TOTMFREQ), type;
        for(int i = rnd(::monster::NUMMONSTERTYPES); ; i = (i+1) % ::monster::NUMMONSTERTYPES)
        {
            if((n -= ::monster::getMonsterType(i).freq)<0)
            {
                type = i; break;
            }
        }

        return type;
    }

    int getRandomTypeWithTrait(int traits)
    {
        vector<int> types;
        loopi(NUMMONSTERTYPES)
        {
            if(getMonsterType(i).traits & traits)
            {
                types.add(i);
            }
        }

        int amount = types.length(); 
        switch(amount)
        {
            case 0: return -1;
            case 1: return types[0];
            default:

                int n = rnd(::monster::TOTMFREQ), type;
                for(int i = rnd(amount); ; i = (i+1) % amount)
                {
                    if((n -= ::monster::getMonsterType(types[i]).freq)<0)
                    {
                        type = types[i]; break;
                    }
                }

            return type;
        }
    }

    bool shouldSpawnRat()
    {
        return rnd(8) == 0;
    }

#ifndef STANDALONE
    void preloadMonsters()
    {
        // Shattered Shield (load-time fix, Oct 22): on RPG maps only warm
        // the monster types that can actually appear. The quest champion
        // draws from the random (freq>0) pool and ambient spawns resolve by
        // name against the RPG spawn table (rpg_resolvespawntype); anything
        // else (e.g. the juggernaut: freq 0, FPS-mode-only) can never spawn
        // on an RPG map. FPS maps unchanged.
        bool rpgmap = rpg::mapactive(game::getincomingmapname());
        loopi(NUMMONSTERTYPES)
        {
            if(rpgmap)
            {
                const MonsterType &mt = monstertypes[i];
                bool needed = mt.freq > 0;
                if(!needed)
                {
                    loopj(rpg::spawnpointcount())
                    {
                        const rpg::spawndef *sp = rpg::spawnpoint(j);
                        if(sp && sp->type && !strcmp(sp->type, mt.classInfo.name)) { needed = true; break; }
                    }
                }
                if(!needed) continue;
            }
            // Dec 28 load: monster bodies stream in on RPG maps
            // (priority 2) instead of blocking the loading screen;
            // first sight before the slice loads synchronously.
            if(rpgmap) preloadmodeldeferred(monstertypes[i].modelInfo.ffa, 2);
            else preloadmodel(monstertypes[i].modelInfo.ffa);
        }
    }
#endif

    bool providesGuts(fpsstate *state)
    {
        return state->ai.type==ai::AI_TYPE_MONSTER;
    }
}

#ifndef STANDALONE
VAR(dbgmonster, 0, 0, 2);
namespace ai
{
    namespace monster
    {
        using namespace game;

        void MonsterAiInfo::transition(fpsent *d, int _state, int _moving, int n, int r) // n = at skill 0, n/2 = at skill 10, r = added random factor
        {
            monsterstate = _state;
            d->move = _moving;
            n = n*130/100;
            // FIX (Nov 17, mob AI proposal 2): the timing formula is only
            // defined for skill 0..10 (n at skill 0, ~n/2 at skill 10).
            // RPG ambient mobs spawn at skill 50, where n - 50*(n/16) goes
            // NEGATIVE, so the trigger lands in the past and every state
            // ends the same tick it starts (machine-gun state flips).
            // Clamp the skill the formula sees to its designed max of 10;
            // skill 50 then behaves like skill 10 (fastest intended).
            int skill = min(d->ai.skill, 10);
            trigger = lastmillis+n-skill*(n/16)+rnd(r+1);
        }

        inline MonsterAiInfo *getMonsterState(fpsent *d)
        {
            ASSERT(d->ai.local);
            ASSERT(d->ai.type == AI_TYPE_MONSTER);
            ASSERT(d->ai.data);
            return (MonsterAiInfo *)d->ai.data;
        }

        void MonsterAi::destroy(fpsent *d)
        {
            d->ai.local = false;
            ASSERT(d->ai.data);
            delete (MonsterAiInfo *)d->ai.data;
            d->ai.data = NULL;
        }

        void MonsterAi::create(fpsent *d)
        {
            d->ai.local = true;
            d->ai.data = new MonsterAiInfo;
        }

        void MonsterAi::collide(fpsent *d, physent *o, const vec &dir)
        {
            // Dec 15: non-owner clients know the mob is a monster
            // (.199 replication) but hold no MonsterAiInfo; only the
            // owning client may touch it (mirrors BotAi::killed).
            if(!d->ai.local || !d->ai.data) return;
            if(dir.z > 0)
            {
                MonsterAiInfo *ai = getMonsterState(d);
                ai->stacked = o;
                ai->stackpos = o->o;
            }
        }

        void MonsterAi::hit(fpsent *d, fpsent *actor, int damage, const vec &vel, int gun)
        {
            MonsterAiInfo *ai = getMonsterState(d);
            const ::monster::MonsterType &monsterType = ::monster::getMonsterType(d->getMonsterType());
            if(actor)
            {
                if(actor->isInfected())     // a monster hit us
                {
                    if(d!=actor && monsterType.loyalty)            // guard for RL guys shooting themselves :)
                    {
                        ai->anger++;     // don't attack straight away, first get angry
                        int _anger = actor->ai.type == AI_TYPE_MONSTER && actor->isInfected() ? ai->anger/2 : ai->anger;
                        if(_anger>=monsterType.loyalty) ai->enemy = actor;     // monster infight if very angry
                    }
                }
                else
                {
                    ai->anger = 0;
                    if (monsterType.loyalty)
                    {
                        ai->enemy = d;
                        if (!bestenemy || bestenemy->state==CS_DEAD) bestenemy = d;
                    }
                    monsterhurt = true;
                    monsterhurtpos = d->o;
                }
            }
            if(d->health > 0)
            {
                ai->transition(d, M_PAIN, 0, monsterType.pain, 200);      // in this state monster won't attack
                playsound(monsterType.painsound, &d->o);
            }
        }

        void MonsterAi::killed(fpsent *d, fpsent *e)
        {
            // Dec 15: guard non-owners (ai.data is NULL there); the
            // owner still runs guts/tag exactly as before .199.
            if(d->ai.type == AI_TYPE_MONSTER && d->ai.local && d->ai.data)
            {
                MonsterAiInfo *ai = getMonsterState(d);
                const ::monster::MonsterType &monsterType = ::monster::getMonsterType(d->getMonsterType());
                if (monsterType.freq) e->guts += (3/monsterType.freq) * (5*d->maxhealth/10);

                defformatstring(id)("monster_dead_%d", ai->tag);
                if(identexists(id)) execute(id);
            }
        }

        // --- RPG: Shattered Shield world-mob behaviour (Phase 1, Dec 16) ---
        // MaNGOS concepts reimplemented (no GPL code): react state, threat
        // table, evade state machine, assist, flee, anti-kite. Threat and
        // mode live on the OWNING client (movement is client-AI driven);
        // the server owns HP/reset and mirrors leash/evade from the same
        // rpg::mobbehavior table. Known limits: assist only reaches mobs
        // owned by this same client, remote players' levels are not
        // replicated (aggro scaling uses the local player's real level,
        // equal-level for others), and two-client threat is unproven
        // until a party playtest.
        enum { RPGHOOK_AGGRO = 0, RPGHOOK_EVADE, RPGHOOK_HOME, RPGHOOK_HP50, RPGHOOK_HP20 };
        // Event hook stub (MaNGOS EventAI concept): one place scripted
        // per-type behaviours (giant roar, imp summon) will hang later.
        // Today it only logs under dbgmonster; no gameplay effect.
        static void rpgmobhook(fpsent *d, int event)
        {
            if(!dbgmonster) return;
            static const char *names[] = { "on-aggro", "on-evade", "on-home", "on-hp50", "on-hp20" };
            conoutf("rpgbehav: hook %s '%s'", names[event], d->name);
        }
        static void rpgthreatclear(MonsterAiInfo *ai)
        {
            loopi(8) { ai->rpgthreat[i].foe = NULL; ai->rpgthreat[i].clientnum = -1; ai->rpgthreat[i].threat = 0; }
        }
        static void rpgthreatadd(MonsterAiInfo *ai, fpsent *foe, float amount)
        {
            if(!foe || amount <= 0) return;
            int slot = -1;
            loopi(8)
            {
                if(ai->rpgthreat[i].foe == foe && ai->rpgthreat[i].clientnum == foe->clientnum) { slot = i; break; }
                if(slot < 0 && !ai->rpgthreat[i].foe) slot = i;
            }
            if(slot < 0) // table full: evict the lowest-threat entry
            {
                slot = 0;
                loopi(8) if(ai->rpgthreat[i].threat < ai->rpgthreat[slot].threat) slot = i;
            }
            if(ai->rpgthreat[slot].foe != foe || ai->rpgthreat[slot].clientnum != foe->clientnum)
            {
                ai->rpgthreat[slot].foe = foe;
                ai->rpgthreat[slot].clientnum = foe->clientnum;
                ai->rpgthreat[slot].threat = 0;
            }
            ai->rpgthreat[slot].threat += amount;
            ai->rpgthreat[slot].lasttime = lastmillis;
        }
        // Call for assistance: same-family mobs within MOB_ASSIST_RADIUS
        // join after MOB_ASSIST_DELAY_MS. Only mobs owned by this client
        // carry MonsterAiInfo here, so only they can be scheduled.
        static void rpgcallassist(fpsent *d, fpsent *foe)
        {
            const rpg::MobBehavior &beh = rpg::mobbehavior(d->getMonsterType());
            if(beh.flags & rpg::MOB_FLAG_NO_CALL_ASSIST) return;
            if(!beh.family || !foe) return;
            loopv(players)
            {
                fpsent *other = players[i];
                if(!other || other == d || other->state != CS_ALIVE) continue;
                if(other->ai.type != AI_TYPE_MONSTER || !other->ai.local || !other->ai.data) continue;
                const rpg::MobBehavior &obeh = rpg::mobbehavior(other->getMonsterType());
                if(obeh.family != beh.family || (obeh.flags & rpg::MOB_FLAG_NO_JOIN_ASSIST)) continue;
                if(obeh.react == rpg::MOB_REACT_PASSIVE) continue;
                MonsterAiInfo *oai = (MonsterAiInfo *)other->ai.data;
                if(oai->rpgmode != MonsterAiInfo::RPGMODE_ROAM && oai->rpgmode != MonsterAiInfo::RPGMODE_PATROL) continue;
                float hdist = vec(d->o.x - other->o.x, d->o.y - other->o.y, 0).magnitude();
                if(hdist > rpg::MOB_ASSIST_RADIUS) continue;
                if(oai->rpgassistfoe) continue; // already answering a call
                oai->rpgassistfoe = foe;
                oai->rpgassistclientnum = foe->clientnum;
                oai->rpgassisttime = lastmillis + rpg::MOB_ASSIST_DELAY_MS;
            }
        }
        // Enter combat against foe (sight / retaliation / assist). Seeds
        // initial threat, fires on-aggro, calls assistance. No-op for
        // passive types and while evading (damage must not re-engage).
        static void rpgengage(fpsent *d, MonsterAiInfo *ai, fpsent *foe, const char *why)
        {
            const rpg::MobBehavior &beh = rpg::mobbehavior(d->getMonsterType());
            if(beh.react == rpg::MOB_REACT_PASSIVE || !foe || foe->state != CS_ALIVE) return;
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE) return;
            rpgthreatadd(ai, foe, rpg::MOB_THREAT_INITIAL);
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE || ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE)
            {
                if(!ai->enemy) ai->enemy = foe;
                return;
            }
            ai->rpgmode = MonsterAiInfo::RPGMODE_CHASE;
            ai->enemy = foe;
            ai->rpgfoe = NULL;
            ai->rpgfleed = false;
            ai->rpghphookfired = 0;
            ai->rpgbestclosedist = vec(d->o.x - foe->o.x, d->o.y - foe->o.y, 0).magnitude();
            ai->rpglastclose = lastmillis;
            ai->transition(d, M_HOME, 1, 100, 100);
            conoutf("rpgbehav: '%s' engages '%s' (%s)", d->name, foe->name, why);
            rpgmobhook(d, RPGHOOK_AGGRO);
            rpgcallassist(d, foe);
        }
        // Enter evade: threat wiped, no re-aggro, walk home; the server
        // resets full HP once home with no fresh fight stamps.
        static void rpgevade(fpsent *d, MonsterAiInfo *ai, const char *why)
        {
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE) return;
            ai->rpgmode = MonsterAiInfo::RPGMODE_EVADE;
            ai->rpgevadesince = lastmillis;
            ai->enemy = NULL;
            ai->rpgfoe = NULL;
            ai->rpgassistfoe = NULL;
            rpgthreatclear(ai);
            ai->wproute.setsize(0);
            ai->transition(d, M_SEARCH, 1, 100, 100); // M_SEARCH here = returning home
            conoutf("rpgbehav: '%s' evades (%s)", d->name, why);
            rpgmobhook(d, RPGHOOK_EVADE);
        }
        // game::damaged records the human attacker here: damage adds
        // threat 1:1 and engages (aggressive + neutral; passive ignores;
        // evading stamps the clock but never re-engages).
        void notedamage(fpsent *d, fpsent *actor, int damage)
        {
            if(!d || !actor || d == actor) return;
            if(d->ai.type != AI_TYPE_MONSTER || !d->ai.local || !d->ai.data) return;
            if(actor->isInfected()) return; // monster-on-monster damage is dropped server-side on RPG maps anyway
            MonsterAiInfo *ai = (MonsterAiInfo *)d->ai.data;
            ai->rpglastdamage = lastmillis;
            const rpg::MobBehavior &beh = rpg::mobbehavior(d->getMonsterType());
            if(beh.react == rpg::MOB_REACT_PASSIVE) return;
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE) return; // evade immunity (client side)
            rpgthreatadd(ai, actor, (float)max(damage, 1));
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_ROAM || ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL)
                rpgengage(d, ai, actor, "damaged");
        }
        void noteheal(fpsent *d, fpsent *healer, int amount)
        {
            if(!d || !healer || amount <= 0) return;
            if(d->ai.type != AI_TYPE_MONSTER || !d->ai.local || !d->ai.data) return;
            MonsterAiInfo *ai = (MonsterAiInfo *)d->ai.data;
            if(ai->rpgmode != MonsterAiInfo::RPGMODE_CHASE && ai->rpgmode != MonsterAiInfo::RPGMODE_FLEE) return;
            rpgthreatadd(ai, healer, amount*0.5f); // healing threat at half rate (MaNGOS concept)
        }

        // Contour steering (Dec 16): probe candidate headings around the
        // direct line to dest and return the yaw offset whose ground a
        // short step ahead is walkable (floor normal steepness, rise no
        // more than the mob's step-up, no cliff drop) and which makes the
        // best progress toward dest. Replaces the random +/-45/60 steer,
        // which turned into the hump half the time (Ed: the field puglin
        // would not cross slight terrain at all). Returns 0 when the
        // direct line is already walkable.
        static float rpgcontoursteer(fpsent *d, const vec &dest)
        {
            float baseyaw = -atan2(dest.x - d->o.x, dest.y - d->o.y)/RAD;
            float feetz = d->o.z - d->eyeheight;
            static const float offsets[] = { 0, 30, -30, 60, -60, 90, -90 };
            float bestoffset = 0, bestscore = 1e18f;
            loopi(7)
            {
                float yaw = (baseyaw + offsets[i])*RAD;
                vec probe(d->o.x - sinf(yaw)*14.0f, d->o.y + cosf(yaw)*14.0f, d->o.z + 24.0f);
                vec floornormal;
                float down = rayfloor(probe, floornormal, RAY_CLIPMAT, 0);
                if(down < 0) continue; // no ground there at all
                float groundz = probe.z - down;
                float rise = groundz - feetz;
                if(floornormal.z < 0.5f) continue;      // steeper than walkable slope
                if(rise > d->stepheight) continue;      // lip too tall to step up
                if(rise < -24.0f) continue;             // cliff edge, do not walk off
                float score = vec(probe.x - dest.x, probe.y - dest.y, 0).magnitude()
                            + fabsf(offsets[i])*0.05f   // prefer straighter lines
                            + max(rise, 0.0f)*0.5f;     // prefer gentler climbs
                if(score < bestscore) { bestscore = score; bestoffset = offsets[i]; }
            }
            return bestoffset;
        }

        // Replaces stock think() for ALL monsters on RPG maps (Phase 1:
        // the level<=10 gate is gone; per-type react/leash/roam data in
        // rpg::mobbehavior decides behaviour, giant included). Modes:
        // ROAM/PATROL idle at home, CHASE threat target, FLEE to help at
        // low HP (puglin), EVADE return home immune/no re-aggro until
        // reset. Sight aggro is level-scaled with LOS; threat target
        // switches only at 110% melee / 130% ranged; leash, foe-range
        // and unreachable timers all funnel into EVADE. Movement and the
        // bite flow deliberately mirror the stock M_HOME / M_AIMING path
        // so attacks land through the exact same shoot() plumbing.
        // Waypoint routing (Nov 17, proposal 5) IS used when chasing a foe
        // with no line of sight, reusing the stock Level 2 routing; it
        // falls back to the beeline when no .wpt graph exists for the map.
        // The blocked-hop + wall-slide below covers lips and steps.
        void MonsterAi::rpgthink(fpsent *d, MonsterAiInfo *ai, const ::monster::MonsterType &monsterType)
        {
            // Leash / roam distances are horizontal: the anchor z is a feet
            // level while d->o rides at eye height, so a 3D distance would
            // carry a constant eye-height bias.
            #define RPGDH(v) (vec((v).x - ai->rpghome.x, (v).y - ai->rpghome.y, 0).magnitude())
            const rpg::MobBehavior &beh = rpg::mobbehavior(d->getMonsterType());
            const int moblevel = ::monster::getMonsterLevel(d->getMonsterType());
            const float homeradius = max(beh.roam, 8.0f); // arrival/return radius (giant roam is 0)
            // Dec 16: mobs step up 10u lips (players stay 4.1) so slight
            // terrain humps no longer wall them off. Still no jumping.
            d->stepheight = 10.0f;
            // (Re)spawn or server reset: a new lifesequence means a fresh
            // life, anchored wherever the server placed the mob.
            if(ai->rpglifeseq != d->lifesequence)
            {
                ai->rpglifeseq = d->lifesequence;
                if(!ai->rpghomeknown) ai->rpghome = d->o;
                else if(RPGDH(d->o) > rpg::MOB_ROAM_RADIUS)
                {
                    // The spawnstate pipeline parks remote ents at a player
                    // spawn; the server anchor (N_RPG_MOBHOME) is the truth.
                    // As the movement authority for this mob, place it home.
                    // Nov 18 (.139, Note 196): the anchor z is the EYE
                    // position, not a feet level (the server sends sp->z,
                    // which is ground + eyeheight, and its own reset adds
                    // only +2.0f). The old code added eyeheight again, so
                    // the mob floated eyeheight above the ground (the giant
                    // floated ~52u). Only the +2.0f lift stays.
                    d->o = vec(ai->rpghome.x, ai->rpghome.y, ai->rpghome.z + 2.0f);
                    d->resetinterp(); // moveplayer(local) snaps o to newpos: keep them in sync
                    d->vel = vec(0, 0, 0);
                    d->falling = vec(0, 0, 0);
                }
                ai->rpgfoe = NULL;
                ai->enemy = NULL;
                ai->anger = 0;
                ai->wproute.setsize(0);
                // Phase 1 fresh-life state: threat/mode wiped, respawn
                // aggro delay (sight only; retaliation still works).
                ai->rpgmode = ai->rpgpatrolcount > 0 ? MonsterAiInfo::RPGMODE_PATROL : MonsterAiInfo::RPGMODE_ROAM;
                rpgthreatclear(ai);
                ai->rpgassistfoe = NULL;
                ai->rpgaggrodelayuntil = lastmillis + rpg::MOB_RESPAWN_AGGRO_DELAY_MS;
                ai->rpgfleed = false;
                ai->rpghphookfired = 0;
                ai->rpgbestclosedist = 1e18f;
                ai->rpglastclose = lastmillis;
                ai->transition(d, M_SLEEP, 0, 100, 100);
            }

            // Stuck detection (Nov 17 proposal 4, Dec 16 progress-based):
            // sideways sliding along a hump used to count as "moving", so
            // a mob could shove against terrain forever. Now stuck means
            // no PROGRESS toward the current target (foe, else home) over
            // half a second while trying to move. Recovery is contour
            // steering (probe walkable headings) instead of a random
            // side; the offset decays while the mob moves freely. No
            // jumping on RPG maps (Nov 18, Note 198).
            if(d->move && lastmillis >= ai->rpgstucktimer)
            {
                vec target = ai->enemy ? ai->enemy->o : ai->rpghome;
                float hdist = vec(d->o.x - target.x, d->o.y - target.y, 0).magnitude();
                if(ai->rpgstucktimer > 0 && ai->rpgprogressdist >= 0
                   && hdist > 14.0f && ai->rpgprogressdist - hdist < 1.0f)
                {
                    float steer = rpgcontoursteer(d, target);
                    ai->rpgsteeroffset = steer ? steer : (rnd(2) ? 60 : -60);
                    ai->rpgwanderyaw = rnd(360);
                    if(!rpg::mapactive(getclientmap())) d->jumping = true;
                }
                ai->rpgprogressdist = hdist;
                ai->rpgstuckpos = d->o;
                ai->rpgstucktimer = lastmillis + 500;
            }
            if(!d->move) ai->rpgprogressdist = -1;
            if(!d->blocked && ai->rpgsteeroffset != 0)
            {
                float decay = curtime*0.06f; // ~60 deg/sec back to straight
                if(ai->rpgsteeroffset > 0) { ai->rpgsteeroffset -= decay; if(ai->rpgsteeroffset < 0) ai->rpgsteeroffset = 0; }
                else { ai->rpgsteeroffset += decay; if(ai->rpgsteeroffset > 0) ai->rpgsteeroffset = 0; }
            }

            // Threat target selection (Phase 1): prune dead/gone entries,
            // engage from idle if threat exists (retaliation), switch in
            // combat only past the 110% melee / 130% ranged threshold.
            {
                fpsent *bestfoe = NULL;
                float bestthreat = 0, curthreat = 0;
                loopi(8)
                {
                    MonsterAiInfo::RpgThreat &t = ai->rpgthreat[i];
                    if(!t.foe) continue;
                    if(t.foe->clientnum != t.clientnum || t.foe->state != CS_ALIVE)
                    { t.foe = NULL; t.clientnum = -1; t.threat = 0; continue; }
                    if(ai->enemy && t.foe == ai->enemy) curthreat = t.threat;
                    if(t.threat > bestthreat) { bestthreat = t.threat; bestfoe = t.foe; }
                }
                if(ai->rpgmode == MonsterAiInfo::RPGMODE_ROAM || ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL)
                {
                    if(bestfoe) rpgengage(d, ai, bestfoe, "threat");
                }
                else if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE || ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE)
                {
                    if(!ai->enemy || ai->enemy->state != CS_ALIVE)
                    {
                        ai->enemy = bestfoe;
                        if(!ai->enemy)
                        {
                            // Fight over (target died/left, nobody else on
                            // threat): back to idle; steering walks it home.
                            ai->rpgmode = MonsterAiInfo::RPGMODE_ROAM;
                            ai->transition(d, M_SLEEP, 0, 100, 100);
                        }
                        else { ai->rpgbestclosedist = 1e18f; ai->rpglastclose = lastmillis; }
                    }
                    else if(bestfoe && bestfoe != ai->enemy)
                    {
                        float hdist = vec(d->o.x - bestfoe->o.x, d->o.y - bestfoe->o.y, 0).magnitude();
                        bool melee = hdist <= d->radius + bestfoe->radius + 8.0f;
                        if(rpg::mobthreatswitch(curthreat, bestthreat, melee))
                        {
                            conoutf("rpgbehav: '%s' switches target '%s' -> '%s' (threat %.0f > %.0f)", d->name, ai->enemy->name, bestfoe->name, bestthreat, curthreat);
                            ai->enemy = bestfoe;
                            ai->rpgbestclosedist = 1e18f;
                            ai->rpglastclose = lastmillis;
                        }
                    }
                }
            }

            // Call-for-assistance join (Phase 1): a scheduled same-family
            // call fires after its delay if still idle and foe still alive.
            if(ai->rpgassistfoe && lastmillis >= ai->rpgassisttime
               && (ai->rpgmode == MonsterAiInfo::RPGMODE_ROAM || ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL))
            {
                fpsent *foe = ai->rpgassistfoe;
                int foecn = ai->rpgassistclientnum;
                ai->rpgassistfoe = NULL;
                if(foe->clientnum == foecn && foe->state == CS_ALIVE) rpgengage(d, ai, foe, "assist");
            }
            if(ai->rpgassistfoe && (ai->rpgassistfoe->clientnum != ai->rpgassistclientnum || ai->rpgassistfoe->state != CS_ALIVE))
                ai->rpgassistfoe = NULL;

            // Aggro on sight (Phase 1): aggressive react only, level-scaled
            // radius (any-angle / front cone), LOS required, foe inside the
            // leash+foeextra home bound (giant perimeter preserved), and
            // suppressed during respawn delay / post-evade grace. Remote
            // player levels are not replicated: the local player uses its
            // real level, others count as equal level (documented limit).
            if((ai->rpgmode == MonsterAiInfo::RPGMODE_ROAM || ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL)
               && beh.react == rpg::MOB_REACT_AGGRESSIVE && !(beh.flags & rpg::MOB_FLAG_NO_AGGRO)
               && !editmode && lastmillis >= ai->rpgleashgrace && lastmillis >= ai->rpgaggrodelayuntil)
            {
                fpsent *best = NULL;
                float bestdist = 1e18f;
                loopv(players)
                {
                    fpsent *cand = players[i];
                    if(!cand || cand == d || cand->state != CS_ALIVE) continue;
                    if(cand->ai.type == AI_TYPE_MONSTER || cand->isInfected()) continue;
                    if(RPGDH(cand->o) > beh.leash + beh.foeextra) continue;
                    int candlevel = moblevel;
                    if(cand == player1) { int xp = 0; if(rpg::getclientstats(candlevel, xp) && candlevel < 1) candlevel = 1; }
                    float anyrange = rpg::mobaggroany(moblevel, candlevel);
                    float farrange = rpg::mobaggrofar(moblevel, candlevel);
                    float hdist = vec(d->o.x - cand->o.x, d->o.y - cand->o.y, 0).magnitude();
                    if(hdist > farrange || hdist >= bestdist) continue;
                    if(hdist > anyrange)
                    {
                        float foeyaw = -atan2(cand->o.x - d->o.x, cand->o.y - d->o.y)/RAD;
                        float anglediff = foeyaw - d->yaw;
                        while(anglediff > 180) anglediff -= 360;
                        while(anglediff < -180) anglediff += 360;
                        if(fabsf(anglediff) >= 135) continue; // behind it: only the close radius aggros
                    }
                    vec lostarget;
                    if(!raycubelos(d->o, cand->o, lostarget)) continue;
                    best = cand;
                    bestdist = hdist;
                }
                if(best) rpgengage(d, ai, best, "sight");
            }

            // HP-threshold hooks + flee-to-assistance (Phase 1, puglin):
            // at <=20% HP once per fight, run to the nearest same-family
            // mob (or away from the foe if none in seek range) for
            // MOB_FLEE_MS; reaching help calls assistance and turns back.
            if((ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE || ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE) && d->maxhealth > 0)
            {
                int hppct = d->health*100/d->maxhealth;
                if(hppct <= 50 && !(ai->rpghphookfired & 1)) { ai->rpghphookfired |= 1; rpgmobhook(d, RPGHOOK_HP50); }
                if(hppct <= 20 && !(ai->rpghphookfired & 2)) { ai->rpghphookfired |= 2; rpgmobhook(d, RPGHOOK_HP20); }
                if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && (beh.flags & rpg::MOB_FLAG_FLEE_TO_ASSIST)
                   && !ai->rpgfleed && hppct <= rpg::MOB_FLEE_HP_PCT && ai->enemy)
                {
                    ai->rpgfleed = true;
                    ai->rpgmode = MonsterAiInfo::RPGMODE_FLEE;
                    ai->rpgfleetime = lastmillis + rpg::MOB_FLEE_MS;
                    fpsent *ally = NULL;
                    float allydist = rpg::MOB_FLEE_SEEK_RADIUS;
                    loopv(players)
                    {
                        fpsent *other = players[i];
                        if(!other || other == d || other->state != CS_ALIVE) continue;
                        if(other->ai.type != AI_TYPE_MONSTER) continue;
                        if(rpg::mobbehavior(other->getMonsterType()).family != beh.family) continue;
                        float hd = vec(d->o.x - other->o.x, d->o.y - other->o.y, 0).magnitude();
                        if(hd < allydist) { allydist = hd; ally = other; }
                    }
                    if(ally) ai->rpgfleedest = ally->o;
                    else
                    {
                        vec away(d->o.x - ai->enemy->o.x, d->o.y - ai->enemy->o.y, 0);
                        if(away.magnitude() < 0.01f) away = vec(1, 0, 0);
                        away.normalize().mul(60.0f);
                        ai->rpgfleedest = vec(d->o.x + away.x, d->o.y + away.y, d->o.z);
                    }
                    conoutf("rpgbehav: '%s' flees for help (%d%% hp)", d->name, hppct);
                }
                else if(ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE)
                {
                    bool reachedhelp = false;
                    loopv(players)
                    {
                        fpsent *other = players[i];
                        if(!other || other == d || other->state != CS_ALIVE) continue;
                        if(other->ai.type != AI_TYPE_MONSTER) continue;
                        if(rpg::mobbehavior(other->getMonsterType()).family != beh.family) continue;
                        float hd = vec(d->o.x - other->o.x, d->o.y - other->o.y, 0).magnitude();
                        if(hd < rpg::MOB_FLEE_SEEK_RADIUS) ai->rpgfleedest = other->o; // track the ally
                        if(hd <= 20.0f) reachedhelp = true;
                    }
                    if(reachedhelp || lastmillis >= ai->rpgfleetime)
                    {
                        if(reachedhelp && ai->enemy) rpgcallassist(d, ai->enemy);
                        ai->rpgmode = MonsterAiInfo::RPGMODE_CHASE;
                        ai->rpgbestclosedist = 1e18f; // fleeing is not kiting: reset anti-kite
                        ai->rpglastclose = lastmillis;
                    }
                }
            }

            // Evade triggers (Phase 1 state machine, replaces leash-break):
            // mob past its leash from home; every threat foe past
            // leash+foeextra with 5s no damage (ranged pulls still work);
            // or unreachable anti-kite: no closing progress for
            // MOB_UNREACHABLE_MS while out of bite range (a level-3 Magi
            // kiting a giant now gets an evade/reset, not a free kill).
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE || ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE)
            {
                if(RPGDH(d->o) > beh.leash) rpgevade(d, ai, "leash");
                else if(ai->enemy && lastmillis - ai->rpglastdamage > 5000)
                {
                    bool anyinrange = false;
                    loopi(8) if(ai->rpgthreat[i].foe && RPGDH(ai->rpgthreat[i].foe->o) <= beh.leash + beh.foeextra) anyinrange = true;
                    if(!anyinrange && RPGDH(ai->enemy->o) > beh.leash + beh.foeextra) rpgevade(d, ai, "foe out of range");
                }
                if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && ai->enemy)
                {
                    float hdist = vec(d->o.x - ai->enemy->o.x, d->o.y - ai->enemy->o.y, 0).magnitude();
                    float dz = fabsf((d->o.z - d->eyeheight) - (ai->enemy->o.z - ai->enemy->eyeheight));
                    float effdist = hdist + max(dz - 14.0f, 0.0f)*2.0f; // unreachable height counts against closing
                    float biterange = d->radius + ai->enemy->radius + 2.5f;
                    if(effdist <= biterange + 1.0f || effdist < ai->rpgbestclosedist - 2.0f)
                    {
                        ai->rpgbestclosedist = min(ai->rpgbestclosedist, effdist);
                        ai->rpglastclose = lastmillis;
                    }
                    else if(lastmillis - ai->rpglastclose > rpg::MOB_UNREACHABLE_MS && effdist > biterange + 4.0f)
                        rpgevade(d, ai, "unreachable");
                }
            }
            // Evade completion / stuck-evade timeout: home = reset point
            // (server restores full HP; sight grace stops instant re-aggro
            // on a player camping the spawn). A mob that cannot get home
            // in 25s snaps home, mirroring the server backstop reset.
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE)
            {
                if(RPGDH(d->o) <= homeradius)
                {
                    ai->rpgmode = MonsterAiInfo::RPGMODE_ROAM;
                    ai->rpgleashgrace = lastmillis + rpg::MOB_RESPAWN_AGGRO_DELAY_MS;
                    ai->transition(d, M_SLEEP, 0, 100, 100);
                    rpgmobhook(d, RPGHOOK_HOME);
                }
                else if(lastmillis - ai->rpgevadesince > 25000)
                {
                    d->o = vec(ai->rpghome.x, ai->rpghome.y, ai->rpghome.z + 2.0f);
                    d->resetinterp();
                    d->vel = vec(0, 0, 0);
                    ai->rpgmode = MonsterAiInfo::RPGMODE_ROAM;
                    ai->rpgleashgrace = lastmillis + rpg::MOB_RESPAWN_AGGRO_DELAY_MS;
                    ai->transition(d, M_SLEEP, 0, 100, 100);
                    rpgmobhook(d, RPGHOOK_HOME);
                }
            }

            // Steering dest by mode (Phase 1): chase the threat target,
            // flee to help, evade/return home, patrol points if provided,
            // else idle roam (wander yaw in the state switch below).
            vec dest;
            bool havedest = false;
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE) { dest = ai->rpgfleedest; havedest = true; }
            else if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && ai->enemy) { dest = ai->enemy->o; havedest = true; }
            else if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE) { dest = ai->rpghome; havedest = true; }
            else if(ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL && ai->rpgpatrolcount > 0)
            {
                dest = ai->rpgpatrol[ai->rpgpatrolidx % ai->rpgpatrolcount];
                havedest = true;
                if(vec(d->o.x - dest.x, d->o.y - dest.y, 0).magnitude() <= 8.0f)
                    ai->rpgpatrolidx = (ai->rpgpatrolidx + 1) % ai->rpgpatrolcount;
            }
            else if(RPGDH(d->o) > homeradius) { dest = ai->rpghome; havedest = true; }
            // Navmesh steering (Dec 17): Detour path waypoints replace the
            // beeline dest when a baked .nav exists and CRC matches the
            // map; giants use the large-radius mesh. No path / stale nav /
            // partial (unreachable) falls through to waypoint routing +
            // contour steering below, unchanged.
            if(havedest && rpg::navload(getclientmap()))
            {
                float finaldist = vec(d->o.x - dest.x, d->o.y - dest.y, 0).magnitude();
                bool giant = d->radius > 8.0f;
                if(finaldist > 16.0f)
                {
                    int interval = ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE ? 750 : 2000;
                    if(lastmillis >= ai->rpgnavrepath || vec(dest.x - ai->rpgnavdest.x, dest.y - ai->rpgnavdest.y, 0).magnitude() > 48.0f)
                    {
                        ai->rpgnavrepath = lastmillis + interval;
                        ai->rpgnavdest = dest;
                        float pts[32][3];
                        int n = rpg::navpath(d->o.x, d->o.y, d->o.z - d->eyeheight,
                                             dest.x, dest.y, dest.z - (ai->enemy && dest == ai->enemy->o ? ai->enemy->eyeheight : 0),
                                             pts, 32, giant);
                        ai->rpgnavcount = n; ai->rpgnavidx = 0;
                        loopi(n) ai->rpgnavpoints[i] = vec(pts[i][0], pts[i][1], pts[i][2] + d->eyeheight);
                        // skip the start point we are standing on
                        while(ai->rpgnavidx < ai->rpgnavcount &&
                              vec(d->o.x - ai->rpgnavpoints[ai->rpgnavidx].x, d->o.y - ai->rpgnavpoints[ai->rpgnavidx].y, 0).magnitude() < 6.0f)
                            ai->rpgnavidx++;
                    }
                    while(ai->rpgnavidx < ai->rpgnavcount &&
                          vec(d->o.x - ai->rpgnavpoints[ai->rpgnavidx].x, d->o.y - ai->rpgnavpoints[ai->rpgnavidx].y, 0).magnitude() < 6.0f)
                        ai->rpgnavidx++;
                    if(ai->rpgnavidx < ai->rpgnavcount) dest = ai->rpgnavpoints[ai->rpgnavidx];
                }
                else ai->rpgnavcount = 0;
            }
            // Waypoint routing (proposal 5): when chasing a foe with no
            // line of sight, steer along the waypoint graph instead of
            // beelining into the wall between the mob and the foe. This
            // reuses the stock Level 2 routing (ai::route / closestwaypoint
            // / wproute, replanned at most once a second). With no .wpt
            // graph for this map, closestwaypoint returns -1 and it falls
            // back to the beeline, so behaviour is unchanged until
            // rpg_01.wpt exists. The graph itself is the remaining piece.
            if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && ai->enemy)
            {
                vec lostarget;
                // Dec 16: route on the waypoint graph not only without
                // line of sight, but also when contour steering says the
                // direct line is blocked by terrain (steer offset active)
                // even though the foe is visible across the hump.
                if(!raycubelos(d->o, ai->enemy->o, lostarget) || fabsf(ai->rpgsteeroffset) >= 45)
                {
                    bool routed = false;
                    if(!ai->wproute.empty())
                    {
                        int node = ai->wproute.last();
                        if(iswaypoint(node))
                        {
                            if(d->o.squaredist(waypoints[node].o) < (WAYPOINTRADIUS*1.5f)*(WAYPOINTRADIUS*1.5f))
                            {
                                ai->wproute.pop(); // reached this node, aim for the next one
                                routed = !ai->wproute.empty();
                            }
                            else routed = true;
                            if(routed) { node = ai->wproute.last(); dest = waypoints[node].o; havedest = true; }
                        }
                        else ai->wproute.setsize(0);
                    }
                    if(!routed && lastmillis-ai->lastrouteplan >= 1000)
                    {
                        ai->lastrouteplan = lastmillis;
                        int from = closestwaypoint(d->o, SIGHTMAX, true);
                        int goal = closestwaypoint(ai->enemy->o, SIGHTMAX, true);
                        if(iswaypoint(from) && iswaypoint(goal) && from != goal)
                        {
                            if(route(d, from, goal, ai->wproute, obstacles)) { int node = ai->wproute.last(); dest = waypoints[node].o; havedest = true; }
                            else ai->wproute.setsize(0);
                        }
                        else ai->wproute.setsize(0);
                    }
                }
                else ai->wproute.setsize(0); // clear line: beeline, drop any stale route
            }
            if(havedest)
            {
                ai->targetyaw = -atan2(dest.x - d->o.x, dest.y - d->o.y)/RAD;
                // Wall-slide (proposal 4): angle off the direct line by the
                // steer offset, so a mob sliding along a wall keeps moving
                // instead of pushing straight into it.
                ai->targetyaw += ai->rpgsteeroffset;
                normalizeYaw(d->yaw, ai->targetyaw);
                if(ai->targetyaw > d->yaw) { d->yaw += curtime*0.5f; if(ai->targetyaw < d->yaw) d->yaw = ai->targetyaw; }
                else { d->yaw -= curtime*0.5f; if(ai->targetyaw > d->yaw) d->yaw = ai->targetyaw; }
                float dd = d->o.dist(dest);
                if(dd > 0.01f) d->pitch = asin(clamp((dest.z - d->o.z)/dd, -1.0f, 1.0f))/RAD;
            }

            if(d->blocked) // ran into scenery: hop it (returning or chasing)
            {
                d->blocked = false;
                // Wall-slide (proposal 4, Dec 16 contour): angle along
                // the obstacle on a probed walkable heading instead of a
                // random side. Set the steer offset if none is active.
                if(!ai->rpgsteeroffset)
                {
                    float steer = havedest ? rpgcontoursteer(d, dest) : 0;
                    ai->rpgsteeroffset = steer ? steer : (rnd(2) ? 45 : -45);
                }
                if(!rpg::mapactive(getclientmap()) && !rnd(20000/max(monsterType.classInfo.maxspeed/4, 1))) d->jumping = true;
                // v0.1.26 (item 5): idle wander hopped "like on drugs".
                // Was !rnd(3): while blocked on uneven ground, an idle
                // imp jumped on ~1 in 3 think ticks — machine-gun hopping
                // against every terrain lip, tree and rock. Now 1 in 30:
                // still clears a genuine step within about a second of
                // trying, but no longer bounces constantly. Combat hop
                // (first branch, chasing a foe) is untouched.
                else if(!ai->enemy && !rpg::mapactive(getclientmap()) && !rnd(30)) d->jumping = true;
            }

            float dist = ai->enemy ? ai->enemy->o.dist(d->o) : 0;
            switch(ai->monsterstate)
            {
                case M_AIMING: // delay between wanting to bite and biting (stock flow)
                    if(ai->rpgmode != MonsterAiInfo::RPGMODE_CHASE) ai->transition(d, M_SEARCH, 1, 100, 100);
                    else if(ai->enemy && ai->trigger < lastmillis && lastmillis-d->lastaction >= d->gunwait)
                    {
                        d->attacking = true;
                        shoot(d, ai->attacktarget);
                        ai->transition(d, M_ATTACKING, 0, 600, 0);
                        ai->lastshot = lastmillis;
                    }
                    else if(!ai->enemy) ai->transition(d, M_SLEEP, 0, 100, 100);
                    break;
                case M_ATTACKING:
                case M_PAIN:
                    if(ai->trigger < lastmillis) ai->transition(d, ai->enemy ? M_HOME : M_SLEEP, ai->enemy ? 1 : 0, 100, 100);
                    break;
                case M_HOME: // chasing the foe
                {
                    if(ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE || ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE)
                    { d->move = 1; break; } // running to help / home: no bite
                    if(!ai->enemy) { ai->transition(d, M_SLEEP, 0, 100, 100); break; }
                    // Bite range (Nov 17 proposal 1, Dec 16 horizontal):
                    // the old 3D dist<=10 gate let slope height eat the
                    // whole budget (horiz 8 + dz 6 = 10), so on a hump the
                    // mob shoved instead of biting. Now the gate is the
                    // horizontal gap against a radius-aware range, with a
                    // generous height tolerance; the 12u bite ray still
                    // has to reach, which the LOS check below covers.
                    float hdist = vec(d->o.x - ai->enemy->o.x, d->o.y - ai->enemy->o.y, 0).magnitude();
                    float biterange = d->radius + ai->enemy->radius + 2.5f;
                    float dz = fabsf((d->o.z - d->eyeheight) - (ai->enemy->o.z - ai->enemy->eyeheight));
                    d->move = hdist > biterange ? 1 : 0;
                    if(ai->trigger < lastmillis)
                    {
                        vec target;
                        if(raycubelos(d->o, ai->enemy->o, target))
                        {
                            if(hdist <= biterange + 1.0f && dz <= 14.0f && ai->enemy->state == CS_ALIVE) // bite trigger
                            {
                                ai->attacktarget = rnd(100) < 20*aiSkillToLevel(d->ai.skill) ? ai->enemy->headpos() : target;
                                ai->transition(d, M_AIMING, 0, monsterType.lag, 10);
                            }
                            else ai->transition(d, M_HOME, 1, monsterType.rate, 0);
                        }
                        else ai->transition(d, M_HOME, 1, 800, 500); // no line of sight: keep homing (open fields)
                    }
                    break;
                }
                case M_SEARCH: // returning home (evade / fight over)
                    if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && ai->enemy) { ai->transition(d, M_HOME, 1, 100, 100); break; }
                    if(RPGDH(d->o) <= homeradius) { d->move = 0; ai->transition(d, M_SLEEP, 0, 100, 100); }
                    else d->move = 1;
                    break;
                case M_SLEEP:
                default: // idle at home: slow wander within roam radius (v0.1.18, Ed: slower)
                    if(ai->rpgmode == MonsterAiInfo::RPGMODE_CHASE && ai->enemy) { ai->transition(d, M_HOME, 1, 100, 100); break; }
                    if(ai->rpgmode == MonsterAiInfo::RPGMODE_EVADE || ai->rpgmode == MonsterAiInfo::RPGMODE_FLEE)
                    { d->move = 1; break; }
                    if(ai->rpgmode == MonsterAiInfo::RPGMODE_PATROL && ai->rpgpatrolcount > 0)
                    { d->move = 1; break; }
                    if(RPGDH(d->o) > homeradius) { ai->transition(d, M_SEARCH, 1, 100, 100); break; }
                    if(beh.roam <= 0) { d->move = 0; break; } // giant: stands at home, no wander
                    if(lastmillis >= ai->rpgwandertimer)
                    {
                        ai->rpgwanderyaw = rnd(360);
                        ai->rpgwandertimer = lastmillis + 6000 + rnd(4000);
                        // start a fresh move phase with each new direction
                        ai->rpgmoving = true;
                        ai->rpgmovetimer = lastmillis + 2000;
                    }
                    // v0.1.18: intermittent move/pause cycle - 2s walk, 3s stand (Ed: still too fast)
                    // v0.1.26 (item 5): 2s walk, 5s stand — idle imps spend
                    // more time standing and less time running around,
                    // calming the patrol without touching combat movement.
                    if(lastmillis >= ai->rpgmovetimer)
                    {
                        ai->rpgmoving = !ai->rpgmoving;
                        ai->rpgmovetimer = lastmillis + (ai->rpgmoving ? 2000 : 5000);
                    }
                    float yawdiff = ai->rpgwanderyaw - d->yaw;
                    while(yawdiff > 180) yawdiff -= 360;
                    while(yawdiff < -180) yawdiff += 360;
                    d->yaw += yawdiff * min(1.0f, curtime*2.0f/1000.0f);
                    d->move = ai->rpgmoving ? 1 : 0;
                    break;
            }

            // movement tail, same as stock think()
            if(d->move || d->maymove() || (ai->stacked && (ai->stacked->state!=CS_ALIVE || ai->stackpos != ai->stacked->o)))
            {
                if(physsteps > 0) ai->stacked = NULL;
                moveplayer(d, 1, true);
                entities::checkitems(d);
                if(cmode) cmode->checkitems(d);
            }
        }

        void MonsterAi::think(fpsent *d, bool run)
        {
            MonsterAiInfo *ai = getMonsterState(d);
            const ::monster::MonsterType &monsterType = ::monster::getMonsterType(d->getMonsterType());

            // --- RPG: Shattered Shield world-mob behaviour (Phase 1) ---
            // On RPG maps ALL monsters run rpgthink (react/leash/roam are
            // per-type data in rpg::mobbehavior; the giant's perimeter is
            // its leash there). This replaces both the level<=10 gate and
            // the stock-hunt giant leash/perimeter hacks. Everywhere else
            // stock think() below is untouched.
            if(d->state==CS_ALIVE && rpg::mapactive(getclientmap()))
            {
                rpgthink(d, ai, monsterType);
                return;
            }

            if(d->state==CS_ALIVE)
            {
                if (!ai->enemy || ai->enemy->state==CS_DEAD)
                {
                    if (bestenemy && bestenemy->state == CS_ALIVE) ai->enemy = bestenemy;
                    else
                    {
                        float bestdist = 9999999999, dist = 0;
                        // Find best monsters
                        if(!monsterType.loyalty)
                        {
                            loopv(players)
                            {
                                if(players[i] && players[i]->isInfected())
                                {
                                    const ::monster::MonsterType &otherMonsterType = ::monster::getMonsterType(players[i]->getMonsterType());
                                    if (players[i]->state == CS_ALIVE && otherMonsterType.loyalty && (dist = d->o.squaredist(players[i]->o)) < bestdist)
                                    {
                                        ai->enemy = players[i];
                                        bestdist = dist;
                                    }
                                }
                            }
                        }
                        // Find best players
                        else
                        {
                            loopv(players)
                            {
                                bool isHuman = !players[i]->isInfected();
                                if(!isHuman) isHuman = !::monster::getMonsterType(players[i]->getMonsterType()).loyalty;
                                if (isHuman && players[i]->state == CS_ALIVE && (dist = d->o.squaredist(players[i]->o)) < bestdist)
                                {
                                    ai->enemy = players[i];
                                    bestdist = dist;
                                }
                            }
                        }
                        return;
                    }
                }

                if(ai->enemy && ai->enemy->state==CS_DEAD)
                {
                    ai->enemy = monsterType.loyalty ? (player1->isInfected() ? NULL : player1) : bestenemy;
                    ai->anger = 0;
                }

                if(ai->enemy)
                {
                    normalizeYaw(d->yaw, ai->targetyaw);
                    if(ai->targetyaw > d->yaw)             // slowly turn monster towards his target
                    {
                        d->yaw += curtime*0.5f;
                        if(ai->targetyaw < d->yaw) d->yaw = ai->targetyaw;
                    }
                    else
                    {
                        d->yaw -= curtime*0.5f;
                        if(ai->targetyaw > d->yaw) d->yaw = ai->targetyaw;
                    }
                    float dist = ai->enemy->o.dist(d->o);
                    if(ai->monsterstate != M_SLEEP) d->pitch = asin((ai->enemy->o.z - d->o.z) / dist) / RAD; 

                    if(d->blocked)                                                              // special case: if we run into scenery
                    {
                        d->blocked = false;
                        if(!rpg::mapactive(getclientmap()) && !rnd(20000/(monsterType.classInfo.maxspeed/4)))  // try to jump over obstackle (rare; never on RPG maps, Note 198)
                        {
                            d->jumping = true;
                        }
                        else if(!ai->wproute.empty())
                        {
                            // following a waypoint route: the blocker is usually a step or lip the graph crosses, so hop again rather than spinning off course
                            // (never on RPG maps, Note 198: mobs do not jump)
                            if(!rpg::mapactive(getclientmap()) && !rnd(3)) d->jumping = true;
                        }
                        else if(ai->trigger < lastmillis && (ai->monsterstate != M_HOME || !rnd(5)))  // search for a way around (common)
                        {
                            ai->targetyaw += 90+rnd(180);                                        // patented "random walk" AI pathfinding (tm) ;)
                            ai->transition(d, M_SEARCH, 1, 100, 1000);
                        }
                    }

                    float enemyyaw = -atan2(ai->enemy->o.x - d->o.x, ai->enemy->o.y - d->o.y)/RAD;

                    switch(ai->monsterstate)
                    {
                        case M_PAIN:
                        case M_ATTACKING:
                        case M_SEARCH:
                            if(ai->trigger < lastmillis) ai->transition(d, M_HOME, 1, 100, 200);
                            break;

                        case M_SLEEP:                       // state classic sp monster start in, wait for visual contact
                        {
                            if(editmode) break;
                            normalizeYaw(d->yaw, enemyyaw);
                            float angle = (float)fabs(enemyyaw-d->yaw);
                            bool inperimeter = true; // RPG maps run rpgthink; stock path has no perimeter
                            if(inperimeter && (dist<32                   // the better the angle to the player, the further the monster can see/hear
                                ||(dist<64 && angle<135)
                                ||(dist<128 && angle<90)
                                ||(dist<256 && angle<45)
                                || angle<10
                                || (monsterhurt && d->o.dist(monsterhurtpos)<128)))
                            {
                                vec target;
                                if(raycubelos(d->o, ai->enemy->o, target))
                                {
                                    ai->transition(d, M_HOME, 1, 500, 200);
                                    playsound(S_GRUNT1+rnd(2), &d->o);
                                }
                            }
                            break;
                        }

                        case M_AIMING:                      // this state is the delay between wanting to shoot and actually firing
                            if(ai->trigger < lastmillis && lastmillis-d->lastaction >= d->gunwait)
                            {
                                d->attacking = true;
                                if(rnd(100) < 20*aiSkillToLevel(d->ai.skill)) ai->attacktarget = ai->enemy->headpos();
                                // TEMP diagnostic (Nov 18 .141, Note 229): log
                                // melee bites so the giant fix can be verified
                                // from diaglog.txt. Throttled to 1/sec globally
                                // so a biting mob does not flood the log.
                                if(d->gunselect == WEAP_BITE || d->gunselect == WEAP_FIST)
                                {
                                    static int diag_bite_last = 0;
                                    if(totalmillis - diag_bite_last >= 1000)
                                    {
                                        diag_bite_last = totalmillis;
                                        float hd = ai->enemy ? vec(d->o.x - ai->enemy->o.x, d->o.y - ai->enemy->o.y, 0).magnitude() : -1;
                                        diaglog("rpg: bite '%s' hdist=%.1f enemy='%s'", monsterType.classInfo.name ? monsterType.classInfo.name : "?", hd, ai->enemy ? ai->enemy->name : "?");
                                    }
                                }
                                shoot(d, ai->attacktarget);
                                ai->transition(d, M_ATTACKING, !monsterType.loyalty, 600, 0);
                                ai->lastshot = lastmillis;
                            }
                            break;

                        case M_HOME:                        // monster has visual contact, heads straight for player and may want to shoot at any time
                        {
                            // Level 2 waypoint routing: with no line of sight to the enemy, steer along the
                            // waypoint graph instead of beelining into the wall between monster and player.
                            bool routed = false;
                            if(!ai->wproute.empty())
                            {
                                int node = ai->wproute.last();
                                if(iswaypoint(node))
                                {
                                    if(d->o.squaredist(waypoints[node].o) < (WAYPOINTRADIUS*1.5f)*(WAYPOINTRADIUS*1.5f))
                                    {
                                        ai->wproute.pop();          // reached this node, aim for the next one
                                        routed = !ai->wproute.empty();
                                    }
                                    else routed = true;
                                    if(routed)
                                    {
                                        node = ai->wproute.last();
                                        ai->targetyaw = -atan2(waypoints[node].o.x - d->o.x, waypoints[node].o.y - d->o.y)/RAD;
                                    }
                                }
                                else ai->wproute.setsize(0);
                            }
                            if(!routed) ai->targetyaw = enemyyaw;
                            if(ai->trigger < lastmillis)
                            {
                                vec target;
                                if(!raycubelos(d->o, ai->enemy->o, target))    // no visual contact anymore, route through the waypoint graph and keep homing
                                {
                                    if(lastmillis-ai->lastrouteplan >= 1000)    // replan at most once a second per monster
                                    {
                                        ai->lastrouteplan = lastmillis;
                                        int from = closestwaypoint(d->o, SIGHTMAX, true);
                                        int goal = closestwaypoint(ai->enemy->o, SIGHTMAX, true);
                                        if(iswaypoint(from) && iswaypoint(goal) && from != goal)
                                        {
                                            if(!route(d, from, goal, ai->wproute, obstacles)) ai->wproute.setsize(0);
                                        }
                                        else ai->wproute.setsize(0);    // no graph coverage here: classic beeline/search behaviour below
                                    }
                                    ai->transition(d, M_HOME, 1, 800, 500);
                                }
                                else 
                                {
                                    ai->wproute.setsize(0);
                                    bool melee = false, longrange = false;
                                    switch(d->gunselect)
                                    {
                                        case WEAP_BITE:
                                        case WEAP_FIST: melee = true; break;
                                        case WEAP_SNIPER: longrange = true; break;
                                    }

                                    // Nov 18 (.141, Note 229): melee range is
                                    // horizontal, not 3D. The Forest Giant's
                                    // eye is 50u up vs the player's 15u, so
                                    // the 3D eye-to-eye distance is >=35u even
                                    // when the bodies touch (19.1u apart at
                                    // collision: giant radius 15 + player
                                    // 4.1) — the dist<20 gate could never fire
                                    // and the bite ray could never reach. The
                                    // horizontal gap is the real closing
                                    // distance; the bite ray (range 48) covers
                                    // the 3D eye-to-eye span.
                                    float hdist = vec(d->o.x - ai->enemy->o.x, d->o.y - ai->enemy->o.y, 0).magnitude();
                                    // the closer the monster is the more likely he wants to shoot, 
                                    if((!melee || hdist<20) && !rnd(longrange ? (int)dist/12+1 : min((int)dist/12+1,6)) && ai->enemy->state==CS_ALIVE)      // get ready to fire
                                    { 
                                        ai->attacktarget = target;
                                        ai->transition(d, M_AIMING, 0, monsterType.lag, 10);
                                    }
                                    else                                                        // track player some more
                                    {
                                        ai->transition(d, M_HOME, 1, monsterType.rate, 0);
                                    }
                                }
                            }
                        }
                        break;
                    }
                }
#if 1
                // TODO - Done elsewhere now monsters are players?
                if(d->move || d->maymove() || (ai->stacked && (ai->stacked->state!=CS_ALIVE || ai->stackpos != ai->stacked->o)))
                {
                    vec pos = d->feetpos();
//                     loopv(teleports) // equivalent of player entity touch, but only teleports are used
//                     {
//                         entity &e = *entities::ents[teleports[i]];
//                         float dist = e.o.dist(pos);
//                         if(dist<16) entities::teleport(teleports[i], d);
//                     }

                    if(physsteps > 0) ai->stacked = NULL;
                    moveplayer(d, 1, true);        // use physics to move monster
                    entities::checkitems(d);
                    if(cmode) cmode->checkitems(d);
                }

                if (d->onfire && lastmillis-d->lastburnpain >= 1000)
                {
                    d->lastburnpain = lastmillis;
                    float mdagamemul = 1.5; // does more damage to monsters than players
                    // TODO d->monsterpain((int)((float)weapons[WEAP_FLAMEJET].damage*(mdagamemul*1000.f/max((float)(lastmillis-d->burnmillis), 1000.f))), (fpsent*)d->fireattacker);
                }
#endif
            }
            else if(d->state==CS_DEAD)
            {
                if(lastmillis-d->lastpain<2000)
                {
                    d->move = d->strafe = 0;
                    moveplayer(d, 1, true);
                }
                else
                {
                    if (bestenemy == d) bestenemy = NULL;
                    return;
                }
            }
            //TODO: move to better location
            if (d->onfire && (lastmillis-d->burnmillis > 4000 || d->inwater))
            {
                d->onfire = false;
            }
        }

        void MonsterAi::clear()     // called after map start or when toggling edit mode to reset/spawn all monsters to initial state
        {
            removetrackedparticles();
            removetrackeddynlights();
            cleardynentcache();
            monsterhurt = false;

            if(m_classicsp)
            {
                loopv(entities::ents)
                {
                    extentity &e = *entities::ents[i];
                    if(e.type!=MONSTER) continue;
                    //monster *m = new monster(e.attr2, e.attr1, e.attr3, M_SLEEP, 100, 0);  
                    // TODO
                    // monsters.add(m);
//                     m->o = e.o;
//                     entinmap(m);
//                     updatedynentcache(m);
                }
            }
        }
        
        void MonsterAi::startThink()
        {
            monsterwashurt = monsterhurt;
        }

        void MonsterAi::endThink()
        {
            if(monsterwashurt)
            {
                monsterhurt = false;
                monsterwashurt = false;
            }
        }

        static const char * const stnames [] = {
            "M_NONE", "M_SEARCH", "M_HOME", "M_ATTACKING", "M_PAIN", "M_SLEEP", "M_AIMING"
        };
        
        void MonsterAi::render(fpsent *d, float i)
        {
            MonsterAiInfo *ai = getMonsterState(d);
            vec pos = d->abovehead();
            pos.z += 3;

            defformatstring(s)(
                "%s%s (%d ms %d) (%i)",
                "\fg",
                stnames[ai->monsterstate],
                lastmillis - ai->trigger,
                lastmillis - ai->lastshot,
                d->ai.skill
            );

            particle_textcopy(pos, s, PART_TEXT, 1);
            pos.z += 2;
        }
    }
}
#endif