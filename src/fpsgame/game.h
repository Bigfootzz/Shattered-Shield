#ifndef __GAME_H__
#define __GAME_H__

#include "cube.h"

// console message types

enum
{
    CON_CHAT       = 1<<8,
    CON_TEAMCHAT   = 1<<9,
    CON_GAMEINFO   = 1<<10,
    CON_FRAG_SELF  = 1<<11,
    CON_FRAG_OTHER = 1<<12,
    CON_TEAMKILL   = 1<<13,
    CON_WHISPER    = 1<<14, // WoW chat Phase 3 (Nov 25): whisper lines -> Whisper tab
    CON_PARTY      = 1<<15  // Party chat (Dec 22): party lines -> Party tab
};

// network quantization scale
#define DMF 16.0f                // for world locations
#define DNF 100.0f              // for normalized vectors
#define DVELF 1.0f              // for playerspeed based velocity vectors


enum                            // static entity types
{
    NOTUSED = ET_EMPTY,         // entity slot not in use in map
    LIGHT = ET_LIGHT,           // lightsource, attr1 = radius, attr2/3/4 = R/G/B 0..255
                               // attr5 (MAPVERSION 34 flags, see engine.h L_*):
                               //   bit0 L_NOSHADOW (1), bit1 L_NODYNSHADOW (2),
                               //   bits2-3 animation: 0 steady, 1 flicker (4), 2 pulse (8),
                               //   bit4 L_ANIMATED_SHADOW (16, animated light may use the
                               //   static shadow cache; clear = dynamic uncached, default).
                               //   So attr5 = 0 steady+shadow, 4 flicker+shadow, 8 pulse+shadow,
                               //   1 steady no-shadow. Maps v<=33 stored bit0 dynamic +
                               //   bits1-2 animation (1 steady, 3 flicker, 5 pulse);
                               //   fixent() in worldio.cpp remaps on load, save writes v34.
                               // attr1 <= 0 is the legacy sun entity (synthesized CSM sun).
    MAPMODEL = ET_MAPMODEL,     // attr1 = angle, attr2 = idx
    PLAYERSTART,                // attr1 = angle, attr2 = team
    ENVMAP = ET_ENVMAP,         // attr1 = radius
    PARTICLES = ET_PARTICLES,
    MAPSOUND = ET_SOUND,
    SPOTLIGHT = ET_SPOTLIGHT,
    I_AMMO, I_AMMO2, I_AMMO3, I_AMMO4,
    I_HEALTH, I_HEALTH2, I_HEALTH3, I_MORTAR,
    I_GREENARMOUR, I_YELLOWARMOUR,
    I_QUAD,
    TELEPORT,                   // attr1 = idx, attr2 = model, attr3 = tag
    TELEDEST,                   // attr1 = angle, attr2 = idx
    MONSTER,                    // attr1 = angle, attr2 = monstertype
    CARROT,                     // attr1 = tag, attr2 = type
    JUMPPAD,                    // attr1 = zpush, attr2 = ypush, attr3 = xpush
    BASE,
    RESPAWNPOINT,
    BOX,                        // attr1 = angle, attr2 = idx, attr3 = weight
    BARREL,                     // attr1 = angle, attr2 = idx, attr3 = weight, attr4 = health
    PLATFORM,                   // attr1 = angle, attr2 = idx, attr3 = tag, attr4 = speed
    ELEVATOR,                   // attr1 = angle, attr2 = idx, attr3 = tag, attr4 = speed
    FLAG,                       // attr1 = angle, attr2 = team
    CAMERA,                     // attr1 = cutscene id, attr2 = nth point
    MAXENTTYPES
};

enum
{
    TRIGGER_RESET = 0,
    TRIGGERING,
    TRIGGERED,
    TRIGGER_RESETTING,
    TRIGGER_DISAPPEARED
};

struct fpsentity : extentity
{
    int triggerstate, lasttrigger;

    fpsentity() : triggerstate(TRIGGER_RESET), lasttrigger(0) {}
};

enum { A_BLUE, A_GREEN, A_YELLOW };     // armour types... take 20/40/60 % off

enum {
    MONSTER_ZOMBIE_1,
    MONSTER_ZOMBIE_2,
    MONSTER_ZOMBIE_3,
    MONSTER_ZOMBIE_4,
    MONSTER_ZOMBIE_5,
    MONSTER_ZOMBIE_6,
    MONSTER_ZOMBIE_7,

    MONSTER_ZOMBIE_JUGGERNAUT,
};


#define WEAPONS_PER_CLASS            4

struct playerclassinfo
{
    short weap[WEAPONS_PER_CLASS], maxhealth, armourtype, armour, maxspeed;
    const char* name;
    int abilities;
};

struct playermodelinfo
{
    const char *ffa, *blueteam, *redteam, *hudguns,
    *vwep, *quad, *armour[3],
    *ffaicon, *blueicon, *redicon, *zombieHands;
    bool ragdoll, selectable;
    float radius, eyeheight, aboveeye;
    int weight;
};

struct fpsent;
struct fpsstate;

namespace rpg { struct npcdef; } // quest marker query (render.cpp)
namespace game
{
    extern const playermodelinfo &getplayermodelinfo(fpsstate *);
    extern const playerclassinfo &getplayerclassinfo(fpsstate *);
    extern const playermodelinfo *getplayermodelinfo(int n);
    extern const int NUMPLAYERMODELS;
    const char *rpg_npc_questmarker(int ni, const rpg::npcdef *nd);
    bool rpg_npc_questlocked(int ni);
    // Class from a model dir/path first '_' token (render.cpp):
    // "Ranger"/"Warrior"/"Magi" (wizard/sorceress -> Magi), NULL unknown.
    const char *rpg_classfrommodel(const char *path);
    void rpg_shownotice(const char *str); // HUD notice (fps.cpp): big red fading text under the target area
    void rpg_partysync(const char *payload); // party frames roster (fps.cpp), N_RPG_PARTY handler
    void rpg_breathsync(int breathms, int maxms, int submerged); // breath meter state (fps.cpp), N_RPG_BREATH handler; display only, server is authoritative
    void rpg_chat_event(int ev, const char *sender, const char *text, const char *tag = NULL); // WoW chat Phase 3 (fps.cpp): CHAT_MSG_* event -> tab + prefix, via conoutf
    const char *rpg_chatpromptlive(); // client.cpp: live sticky-channel prompt for the chat input field
};


namespace monster
{
    enum TypeTraitFlags
    {
        MONSTER_TYPE_TRAIT_RAT  = 1 << 0,
        MONSTER_TYPE_TRAIT_BOSS = 1 << 1,
    };

    struct MonsterType      // see docs for how these values modify behaviour
    {
        playerclassinfo classInfo;
        short freq, lag, rate, pain, loyalty;
        short painsound, diesound;
        uchar traits;
        playermodelinfo modelInfo;
    };

    extern const int NUMMONSTERTYPES;
    static const int TOTMFREQ = 14;

    extern const MonsterType &getMonsterType(int);
    extern bool isValidMonsterType(int);
    // Shattered Shield: RPG level per monster type (design ladder for the
    // Oct 20 mob-behaviour rules: level <= 10 world mobs are passive until
    // engaged). Data-only; stock modes never read it.
    extern int getMonsterLevel(int);
    extern void preloadMonsters();

    extern int getRandomTypeWithTrait(int);
    extern int getRandomType();

    extern bool shouldSpawnRat();

    extern bool providesGuts(fpsstate *state);
}

enum
{
    M_TEAM       = 1<<0,
    M_NOITEMS    = 1<<1,
    M_NOAMMO     = 1<<2,
    M_INSTA      = 1<<3,
    M_EFFICIENCY = 1<<4,
    M_TACTICS    = 1<<5,
    M_CAPTURE    = 1<<6,
    M_REGEN      = 1<<7,
    M_CTF        = 1<<8,
    M_PROTECT    = 1<<9,
    M_HOLD       = 1<<10,
    M_OVERTIME   = 1<<11,
    M_EDIT       = 1<<12,
    M_DEMO       = 1<<13,
    M_LOCAL      = 1<<14,
    M_LOBBY      = 1<<15,
    M_DMSP       = 1<<16,
    M_CLASSICSP  = 1<<17,
    M_SLOWMO     = 1<<18,
    M_INFECTION  = 1<<19,
    M_CLASSES    = 1<<20,
    M_WEAPONS    = 1<<21,
    M_SURVIVAL   = 1<<22,
    M_ONETEAM    = 1<<23,
    M_JUGGERNAUT = 1<<24,
    M_RPG        = 1<<25,
    M_KOTH       = 1<<26, // Shattered Shield battlegrounds (Nov 6): King of the Hill
    M_TFF        = 1<<27, // Shattered Shield battlegrounds (Nov 6): Team Free-For-All
};

struct Mutator
{
    int id;
    const char *description;
};

const static Mutator mutators[] =
{
    {M_TEAM,        "\fbTeamplay: "     "\frKill other teams' players to score points.\n"},
    {M_NOITEMS,     "\fbNo items: "     "\frThere are no pick up items.\n"},
    {M_NOAMMO,      "\fbNo ammo: "      "\frThere is no pick up ammo.\n"},
    {M_INSTA,       "\fbInsta: "        "\frOne shot kill.\n"},
    {M_EFFICIENCY,  "\fbEfficiency: "   "\frYou spawn with full health, armour and ammo.\n"},
    {M_TACTICS,     "\fbTactics: "      "\fr .\n"},
    {M_CAPTURE,     "\fbCapture: "      "\fr .\n"},
    {M_REGEN,       "\fbRegen: "        "\fr .\n"},
    {M_CTF,         "\fbCTF: "          "\frBring the enemies' flag to your base to score points.\n"},
    {M_KOTH,        "\fbKing of the Hill: " "\frHold the points to earn time. First to 4 minutes wins.\n"},
    {M_TFF,         "\fbTeam Free-For-All: " "\frKills and captured points score. First to 1000 wins.\n"},
    {M_PROTECT,     "\fbProtect: "      "\frTouch the enemies' flag to score points.\n"},
    {M_HOLD,        "\fbHold: "         "\frHold the flag for 10 seconds to score for your team.\n"},
    {M_EDIT,        "\fbCoop-edit: "    "\frEdit maps with other players.\n"},
    {M_SURVIVAL,    "\fbSurvival: "     "\frSurvive as many rounds as you can against the zombies.\n"},
    {M_INFECTION,   "\fbInfection: "    "\frPlayers kill infectees to score points. Infectees tag players to transfer infection.\n"},
    {M_ONETEAM,     "\fbOne team: "     "\frAll players are on the same team.\n"}
};

#define RR_FOREACH_MUTATOR loopi(sizeof(mutators)/sizeof(Mutator))

inline void getMutators(int gameModeFlags, vector<const Mutator *> &mutatorList)
{
    RR_FOREACH_MUTATOR
    {
        if(gameModeFlags & mutators[i].id)
        {
            mutatorList.add(&mutators[i]);
        }
    }
}


struct GameMode
{
    int id;
    int flags;
    const char *name;
    const char *shortName;
    const char *description;
};

enum
{
    MIN_GAMEMODE = -3,
    MAX_GAMEMODE = 18
};

const static GameMode gameModes[] =
{
    {-3,    M_LOCAL | M_CLASSICSP,                                  "SP",                   "sp",           NULL },
    {-2,    M_DMSP,                                                 "DMSP",                 "dmsp",         NULL },
    {-1,    M_DEMO | M_LOCAL,                                       "demo",                 "demo",         NULL },
    {0,     M_LOBBY,                                                "ffa",                  "ffa",          "\fbFFA: \frFrag everyone to score points.\n" },
    {1,     M_EDIT,                                                 "coop edit",            "coop",         NULL },
    {2,     M_TEAM | M_OVERTIME,                                    "teamplay",             "teamplay",     NULL },
    {3,     M_NOITEMS | M_EFFICIENCY,                               "efficiency",           "effic",        NULL },
    {4,     M_NOITEMS | M_EFFICIENCY | M_TEAM | M_OVERTIME,         "efficiency team",      "efficteam",    NULL },
    {5,     M_NOAMMO | M_TACTICS | M_CAPTURE | M_TEAM | M_OVERTIME, "capture",              "capture",      NULL },
    {6,     M_NOITEMS | M_CAPTURE | M_REGEN | M_TEAM | M_OVERTIME,  "regen capture",        "regen",        NULL },
    {7,     M_CTF | M_TEAM,                                         "ctf",                  "ctf",          NULL },
    {8,     M_CTF | M_PROTECT | M_TEAM,                             "protect",              "protect",      NULL },
    {9,     M_CTF | M_HOLD | M_TEAM | M_CLASSES,                    "hold",                 "hold",         NULL },
    {10,    M_NOITEMS | M_EFFICIENCY | M_CTF | M_TEAM,              "efficiency ctf",       "efficctf",     NULL },
    {11,    M_NOITEMS | M_EFFICIENCY | M_CTF | M_PROTECT | M_TEAM,  "efficiency protect",   "efficprotect", NULL },
    {12,    M_TEAM | M_INFECTION,                                   "infection",            "infection",    NULL },
    {13,    M_TEAM | M_INFECTION | M_JUGGERNAUT,                    "juggernaut",           "juggernaut",   NULL },
    {14,    M_SURVIVAL | M_ONETEAM | M_OVERTIME,                    "survival",             "survival",     NULL },
    {15,    M_NOITEMS | M_EFFICIENCY | M_CTF | M_HOLD | M_TEAM,     "efficiency hold",      "effichold",    NULL },
    {16,    M_RPG | M_NOITEMS,                                      "RPG",                  "rpg",          NULL }, // .232 no FPS pickups in RPG; BG 17/18 unchanged
    {17,    M_TEAM | M_KOTH,                                      "koth",                 "koth",         NULL },
    {18,    M_TEAM | M_TFF,                                       "tff",                  "tff",          NULL },
};

#define RR_NUM_GAMEMODE (sizeof(gameModes)/sizeof(GameMode))
#define RR_FOREACH_GAMEMODE loopi(RR_NUM_GAMEMODE)
#define RR_FOREACH_GAMEMODEk loopk(RR_NUM_GAMEMODE)

inline const GameMode *getGameMode(int id)
{
    RR_FOREACH_GAMEMODE
    {
        if(gameModes[i].id == id)
        {
            return &gameModes[i];
        }
    }

    return NULL;
}

inline const GameMode *getGameMode(const char *name)
{
    RR_FOREACH_GAMEMODE
    {
        if(strcmp(gameModes[i].name, name) == 0)
        {
            return &gameModes[i];
        }
    }

    return NULL;
}

inline const GameMode *getGameModeS(const char *shortName)
{
    RR_FOREACH_GAMEMODE
    {
        if(strcmp(gameModes[i].shortName, shortName) == 0)
        {
            return &gameModes[i];
        }
    }

    return NULL;
}

#define DEFAULT_MAP "rpg_01"
#define DEFAULT_MODE 16

#ifdef CLIENT

/**
 * Paths to the models
 */
#define RR_MODEL_FLAG_NEUTRAL  "gamemodels/flags/neutral"
#define RR_MODEL_FLAG_RED      "gamemodels/flags/red"
#define RR_MODEL_FLAG_BLUE     "gamemodels/flags/blue"

#define RR_MODEL_BASE_NEUTRAL  "gamemodels/base/neutral"
#define RR_MODEL_BASE_BLUE     "gamemodels/base/blue"
#define RR_MODEL_BASE_RED      "gamemodels/base/red"
#endif

#define m_valid(mode)          (getGameMode(mode) != NULL)
#define m_check(mode, flag)    (m_valid(mode) && getGameMode(mode)->flags & (flag))
#define m_checknot(mode, flag) (m_valid(mode) && !(getGameMode(mode)->flags & (flag)))
#define m_checkall(mode, flag) (m_valid(mode) && (getGameMode(mode)->flags & (flag )) == (flag))

#define m_noitems      (m_check(gamemode, M_NOITEMS))
//(m_check(gamemode, M_NOAMMO|M_NOITEMS))
#define m_noammo       (m_check(gamemode, M_NOAMMO|M_NOITEMS))
#define m_noweapons    (m_check(gamemode, M_NOAMMO|M_NOITEMS))
#define m_insta        (m_check(gamemode, M_INSTA))
#define m_classes      (m_checknot(gamemode, M_INSTA))
#define m_tactics      (m_check(gamemode, M_TACTICS))
#define m_efficiency   (m_check(gamemode, M_EFFICIENCY))
#define m_capture      (m_check(gamemode, M_CAPTURE))
#define m_regencapture (m_checkall(gamemode, M_CAPTURE | M_REGEN))
#define m_ctf          (m_check(gamemode, M_CTF))
#define m_koth         (m_check(gamemode, M_KOTH))
#define m_tff          (m_check(gamemode, M_TFF))
// Shattered Shield battleground mode ids (Nov 6): 7 CTF, 17 KOTH, 18 TFF.
// The queue/load/score flows key off these ids, not the M_CTF flag, so
// the stock CTF variants (8-11, 15) never enter the battleground flow.
#define BG_MODE_CTF 7
#define BG_MODE_KOTH 17
#define BG_MODE_TFF 18
inline bool bg_isbgmode(int mode) { return mode == BG_MODE_CTF || mode == BG_MODE_KOTH || mode == BG_MODE_TFF; }
#define m_protect      (m_checkall(gamemode, M_CTF | M_PROTECT))
#define m_hold         (m_checkall(gamemode, M_CTF | M_HOLD))
#define m_infection    (m_check(gamemode, M_INFECTION))
#define m_juggernaut   (m_check(gamemode, M_JUGGERNAUT))
#define m_survival     (m_check(gamemode, M_SURVIVAL))
#define m_teammode     (m_check(gamemode, M_TEAM))
#define m_oneteam      (m_check(gamemode, M_ONETEAM))
#define m_overtime     (m_check(gamemode, M_OVERTIME))
#define m_survivalb    (m_check(gamemode, M_SURVIVAL | M_DMSP))

#define isteam(a,b)    ((m_oneteam || m_teammode) && strcmp(a, b)==0)

#define m_demo         (m_check(gamemode, M_DEMO))
#define m_edit         (m_check(gamemode, M_EDIT))
#define m_lobby        (m_check(gamemode, M_LOBBY))
#define m_timed        (m_checknot(gamemode, M_DEMO|M_DMSP|M_EDIT|M_LOCAL|M_RPG))
#define m_botmode      (m_checknot(gamemode, M_DEMO|M_LOCAL))
#define m_mp(mode)     (m_checknot(mode, M_LOCAL))

#define m_sp           (m_check(gamemode, M_DMSP | M_CLASSICSP))
#define m_dmsp         (m_check(gamemode, M_DMSP))
#define m_classicsp    (m_check(gamemode, M_CLASSICSP))

enum { MM_AUTH = -1, MM_OPEN = 0, MM_VETO, MM_LOCKED, MM_PRIVATE, MM_PASSWORD, MM_START = MM_AUTH };

static const char * const mastermodenames[] =  { "auth",   "open",   "veto",       "locked",     "private",    "password" };
static const char * const mastermodecolors[] = { "",       "\f0",    "\f2",        "\f2",        "\f3",        "\f3" };
static const char * const mastermodeicons[] =  { "server", "server", "serverlock", "serverlock", "serverpriv", "serverpriv" };

// hardcoded sounds, defined in sounds.cfg
enum
{
    // player
    S_JUMP = 0, S_LAND,

    // zombie pain sounds
    S_PAIN1, S_PAIN2, S_PAIN3,
    S_PAIN4, S_PAIN5,

    // player pain sounds
    S_PAIN_ALAN,
    S_PAIN_SWAT,
    S_PAIN_THIEF,
    S_PAIN_ANETA,
    S_PAIN_ADVENT,

    S_DIE1, S_DIE2,

    S_SPLASH1, S_SPLASH2,

    S_GRUNT1, S_GRUNT2,

    S_TRANSFORM,

    // weapon
    S_SG,
    S_CG,
    S_RLFIRE,
    S_RIFLE,
    S_FLAUNCH,
    S_FLAME,
    S_CBOW,
    S_PISTOL,
    S_PUNCH1,

    S_KNIFE,

    S_ZOMBIE_ATTACK,
    S_ZOMBIE_IDLE,

    S_NOAMMO,
    S_RLHIT,
    S_FEXPLODE,
    S_WEAPLOAD,

    S_ICEBALL,
    S_SLIMEBALL,

    // fx
    S_ITEMAMMO, S_ITEMHEALTH, S_ITEMARMOUR,
    S_ITEMPUP, S_ITEMSPAWN, S_TELEPORT,
    S_PUPOUT, S_RUMBLE, S_JUMPPAD,
    S_HIT, S_BURN,
    S_SPLOSH, S_SPLOSH2, S_SPLOSH3,

    // monster
    S_PAINO,
    S_PAINR, S_DEATHR,
    S_PAINE, S_DEATHE,
    S_PAINS, S_DEATHS,
    S_PAINB, S_DEATHB,
    S_PAINP, S_PIGGR2,
    S_PAINH, S_DEATHH,
    S_PAIND, S_DEATHD,
    S_PIGR1,

    // voice
    S_V_BASECAP, S_V_BASELOST,
    S_V_FIGHT,
    S_V_BOOST, S_V_BOOST10,
    S_V_QUAD, S_V_QUAD10,
    S_V_RESPAWNPOINT,
    S_V_ROUNDOVER, S_V_ROUNDDRAW,

    // ctf
    S_FLAGPICKUP,
    S_FLAGDROP,
    S_FLAGRETURN,
    S_FLAGSCORE,
    S_FLAGRESET,
    S_FLAGFAIL,
};

// network messages codes, c2s, c2c, s2c

enum
{
    PRIV_NONE = 0,

    PRIV_PLAYER,

    //When not claimed master
    PRIV_MODERATOR_INACTIVE,
    PRIV_DEVELOPER_INACTIVE,
    PRIV_CREATOR_INACTIVE,

    PRIV_ADMIN_INACTIVE,

    PRIV_MASTER,
    PRIV_MODERATOR,

    PRIV_DEVELOPER,
    PRIV_CREATOR,

    PRIV_ADMIN
};

inline int getUpgradedPrivilege(int privilege)
{
    switch(privilege)
    {
        case PRIV_PLAYER:
        case PRIV_NONE:
            return PRIV_MASTER;

        case PRIV_MODERATOR_INACTIVE:
            return PRIV_MODERATOR;

        case PRIV_DEVELOPER_INACTIVE:
            return PRIV_DEVELOPER;

        case PRIV_CREATOR_INACTIVE:
            return PRIV_CREATOR;

        case PRIV_ADMIN_INACTIVE:
            return PRIV_ADMIN;

        case PRIV_MASTER:
        case PRIV_MODERATOR:
        case PRIV_DEVELOPER:
        case PRIV_CREATOR:
        case PRIV_ADMIN:
        default:
            return privilege;
    }
}

inline int getDowngradedPrivilege(int privilege)
{
    switch(privilege)
    {
        case PRIV_MASTER:
        case PRIV_PLAYER:
        case PRIV_NONE:
            return PRIV_NONE;

        case PRIV_MODERATOR:
            return PRIV_MODERATOR_INACTIVE;

        case PRIV_DEVELOPER:
            return PRIV_DEVELOPER_INACTIVE;

        case PRIV_CREATOR:
            return PRIV_CREATOR_INACTIVE;

        case PRIV_ADMIN:
            return PRIV_ADMIN_INACTIVE;

        case PRIV_MODERATOR_INACTIVE:
        case PRIV_DEVELOPER_INACTIVE:
        case PRIV_CREATOR_INACTIVE:
        default:
            return privilege;
    }
}

inline const char *getPrivilegeName(int privilege)
{
    switch(privilege)
    {
        case PRIV_NONE:
            return "none";
            break;

        case PRIV_ADMIN_INACTIVE:
        case PRIV_CREATOR_INACTIVE:
        case PRIV_DEVELOPER_INACTIVE:
        case PRIV_MODERATOR_INACTIVE:
        case PRIV_PLAYER:
            return "player";
            break;

        case PRIV_MASTER:
            return "master";
            break;

        case PRIV_MODERATOR:
            return "moderator";
            break;

        case PRIV_DEVELOPER:
            return "developer";
            break;

        case PRIV_CREATOR:
            return "creator";
            break;

        case PRIV_ADMIN:
            return "admin";
            break;

        default:
            return "unkown";
            break;
    }
}

inline const char *getPrivilegeIcon(int privilege)
{
    switch(privilege)
    {
        case PRIV_NONE:
        case PRIV_MASTER:
        case PRIV_ADMIN_INACTIVE:
        case PRIV_ADMIN:
        default:
            return NULL;
            break;

        case PRIV_MODERATOR_INACTIVE:
        case PRIV_MODERATOR:
            return "privs/moderator.png";
            break;

        case PRIV_DEVELOPER_INACTIVE:
        case PRIV_DEVELOPER:
            return "privs/developer.png";
            break;

        case PRIV_CREATOR_INACTIVE:
        case PRIV_CREATOR:
            return "privs/creator.png";
            break;
    }
}

inline int getPrivilegeColor(int privilege)
{
    if(privilege >= PRIV_ADMIN)
    {
        return 0xFF8000;
    }
    else if(privilege >= PRIV_MASTER)
    {
        return 0x40FF80;
    }
    return -1;
}

enum
{
    CONNECTION_STATE_NONE = 0,

    /**
     * N_AUTH_SERVER_HELLO
     * The server sends its certificate
     */
    CONNECTION_STATE_SERVER_HELLO,

    /**
     * N_CLIENT_AUTH
     * The client sends its certificate
     * and some encrypted random data for the server to decrypt with its private key
     */
    CONNECTION_STATE_CLIENT_AUTH,

    /**
     * N_SERVER_AUTH
     * The server sends the result of the challenge
     * aswell as some random data for the client to decrypt with its private key
     */
    CONNECTION_STATE_SERVER_AUTH,

    /**
     * N_AUTH_FINISH (or when certificates are disabled)
     * The client sends the result of the challenge
     */
    CONNECTION_STATE_CONNECTED
};

// Shattered Shield chat tabs (WoW chat Phase 3, Nov 25): shared by the chat
// box (fps.cpp) and the slash parser (client.cpp). Order is the tab-strip
// order; the values are UI ids, not wire values, so appending is safe.
enum
{
    RPG_CHAT_WORLD = 0,
    RPG_CHAT_CLAN = 1,
    RPG_CHAT_PARTY = 2,   // Dec 22: party channel tab (sticky routing + unread)
    RPG_CHAT_WHISPER = 3,
    RPG_CHAT_SYSTEM = 4,
    RPG_CHAT_NTABS = 5
};

// WoW chat Phase 3 (Nov 25): CHAT_MSG_* events (research report §7.4).
// rpg_chat_event() (fps.cpp) maps each event to its tab + prefix; the
// print goes through conoutf so the Phase 2 filter hook and per-tab
// persistence apply unchanged.
enum
{
    CHAT_MSG_SAY = 0,            // World channel (typed N_RPG_CHAT)
    CHAT_MSG_GUILD,              // Clan channel (typed N_RPG_CHAT)
    CHAT_MSG_WHISPER,            // incoming whisper (typed, inform 0)
    CHAT_MSG_WHISPER_INFORM,     // outgoing whisper copy (typed, inform 1)
    CHAT_MSG_SYSTEM,             // system lines (typed, sender cn -1)
    CHAT_MSG_PARTY               // party channel (typed, protocol 286; appended, no wire value moves)
};

enum
{
    N_CONNECT = 0, N_SERVINFO, N_WELCOME, N_INITCLIENT, N_POS, N_TEXT, N_SOUND, N_CDIS,
    N_SHOOT, N_EXPLODE, N_SUICIDE,
    N_DIED, N_DAMAGE, N_HITPUSH, N_SHOTFX, N_EXPLODEFX,
    N_TRYSPAWN, N_SPAWNSTATE, N_SPAWN, N_FORCEDEATH,
    N_GUNSELECT, N_TAUNT,
    N_MAPCHANGE, N_MAPVOTE, N_CLEARVOTE, N_ITEMSPAWN, N_ITEMPICKUP, N_ITEMACC, N_TELEPORT, N_JUMPPAD,
    N_PING, N_PONG, N_CLIENTPING,
    N_TIMEUP, N_MAPRELOAD, N_FORCEINTERMISSION,
    N_SERVMSG, N_ITEMLIST, N_RESUME,
    N_EDITMODE, N_EDITENT, N_EDITF, N_EDITT, N_EDITM, N_FLIP, N_COPY, N_PASTE, N_ROTATE, N_REPLACE, N_DELCUBE, N_REMIP, N_NEWMAP, N_GETMAP, N_SENDMAP, N_CLIPBOARD, N_EDITVAR,
    N_MASTERMODE, N_KICK, N_CLEARBANS, N_CURRENTMASTER, N_SPECTATOR, N_SETMASTER, N_SETTEAM,
    N_BASES, N_BASEINFO, N_BASESCORE, N_REPAMMO, N_BASEREGEN, N_ANNOUNCE,
    N_LISTDEMOS, N_SENDDEMOLIST, N_GETDEMO, N_SENDDEMO,
    N_DEMOPLAYBACK, N_RECORDDEMO, N_STOPDEMO, N_CLEARDEMOS,
    N_TAKEFLAG, N_RETURNFLAG, N_RESETFLAG, N_INVISFLAG, N_TRYDROPFLAG, N_DROPFLAG, N_SCOREFLAG, N_INITFLAGS,
    N_SAYTEAM,
    N_CLIENT,
    N_AUTH_SERVER_HELLO, N_CLIENT_AUTH, N_SERVER_AUTH, N_AUTH_FINISH, // 90
    N_PAUSEGAME, N_GAMESPEED,
    N_REQADDAI, N_REQDELAI, N_INITAI, N_FROMAI, N_BOTLIMIT, N_BOTBALANCE,
    N_MAPCRC, N_CHECKMAPS,
    N_SWITCHNAME, N_SWITCHTEAM,
    N_ONFIRE, N_SETONFIRE, N_EFFECT,
    N_INFECT, N_INITINF, N_RADIOTEAM, N_RADIOALL,
    N_ROUNDINFO,
    N_SURVINIT, N_SURVREASSIGN, N_SURVSPAWNSTATE, N_SURVNEWROUND, N_SURVROUNDOVER,
    N_GUTS, N_BUY, N_SHOPOPEN,
    N_SERVER_COMMAND,
    N_DEMOPACKET,
    N_RPG_CAST, // Shattered Shield: client->server ability cast request (ability id, client-advisory yaw)
    // Shattered Shield inventory & equipment v1 (milestone step 4, additive)
    N_RPG_EQUIP,   // c->s: equip request (item id string)
    N_RPG_UNEQUIP, // c->s: unequip request (slot int)
    N_RPG_USE,     // c->s: use consumable (item id string)
    N_RPG_DROP,    // c->s: drop item into the world (item id string)
    N_RPG_INVL,    // c->s: request inventory+equipment sync (no args)
    N_RPG_INV,     // s->c: inventory sync (inv string, equip string)
    N_RPG_GOLD,    // s->c: copper sync (total copper int) — v0.1.23 currency
    N_RPG_VENDOR,  // s->c: open vendor GUI (vendor id int: 0 Glimmer, 1 Blasque) — v0.1.23 vendor, id added Oct 31
    N_RPG_BUY,     // c->s: buy item from vendor (item id string) — v0.1.23
    N_RPG_SELL,    // c->s: sell item to vendor (item id string) — v0.1.23
    N_RPG_LOOT,    // s->c: loot drop spawned (idx, item, x, y, z as DMF ints)
    N_RPG_UNLOOT,  // s->c: loot drop removed (idx)
    N_RPG_VWEP,    // s->c: equipped weapon model for a client (clientnum, path; "" clears)
    N_RPG_APPEAR,  // s->c: appearance/playermodel change for a client (clientnum, playermodel index) — outfit equip/unequip, Nov 10
    N_RPG_ARMOR,   // s->c: equipped armor attach for a client (clientnum, slot, path; "" clears) — armor attach, Nov 10
    N_RPG_MANA,    // s->c: mana update for the caster (mana, maxmana)
    N_RPG_CD,      // s->c: ability cooldown started (ability, waitms)
    N_RPG_HPMAX,   // s->c: RPG engine max-HP sync (maxhp)
    // Shattered Shield quest engine v2 (additive, Oct 21)
    N_RPG_TALK,    // c->s: talk to an NPC (npc index); server replies with N_RPG_DIALOG
    N_RPG_QMSG,    // s->c: quest dialogue/event line for the System tab (string)
    N_RPG_QUEST,   // s->c: per-quest sync (qid, stage, progress, target, pool)
    N_RPG_DIALOG,  // s->c: dialogue node (nodeid, npcname, text, nresp, nresp responses - variable since protocol 291, was fixed 4); nodeid -1 = close
    N_RPG_RESPOND, // c->s: dialogue response button index
    N_RPG_QTEXT,   // s->c: quest objective display text (qid, text)
    // Shattered Shield clan system v1 (additive, Oct 19)
    N_RPG_CLANCHAT, // s->c: clan chat line (sender cn, tag, text)
    N_RPG_CLAN,     // s->c: clan membership sync (clan id, rank, name, tag; id 0 = none)
    N_RPG_HP,       // s->c: RPG current-HP sync (health) - out-of-combat regen push
    N_RPG_MOBHOME,  // s->c: RPG ambient mob anchor (cn, x, y, z) - spawn-point placement for the owning client
    // Shattered Shield projectile spells (Oct 21, additive): target-following
    // bolts. Server is authoritative for movement + hit; clients render.
    N_RPG_PROJ,     // s->c: projectile spawned (projid, castercn, targetcn, ability, x, y, z)
    N_RPG_PROJHIT,  // s->c: projectile landed (projid, targetcn, damage)
    N_RPG_PROJFIZZLE, // s->c: projectile fizzled, target gone (projid)
    // Shattered Shield crafting Phase 1 (additive, Oct 27)
    N_RPG_CRAFT,    // c->s: craft request (item id string, item id string)
    N_RPG_CRAFTL,   // c->s: request discovered-recipe list (no args)
    N_RPG_RECIPES,  // s->c: discovered recipes, one formatted line per recipe, \n-separated
    N_RPG_CRAFTRESULT, // s->c: craft result (success int, message string) — v0.1.34
    N_RPG_BUFFS,    // s->c: active buff sync (attr, expires unix, mag; attr -1 = clear all, 2 ints) — bundle, Oct 28; mag added v0.1.37
    // Battlegrounds (v0.1.40)
    N_BG_QUEUE,     // s->c: battleground queue status (mode int, seconds remaining; seconds <= 0 = clear)
    N_BG_START,     // s->c: match start countdown (seconds)
    N_BG_CANCEL,    // c->s: leave the battleground queue (no args) — v0.1.41, Ed's Cancel button pick
    N_BG_LEAVE,     // c->s: leave the battleground match (no args) — BG cluster, Nov 3, per-player
    N_BG_LEFT,      // s->c: leave ack, client disconnects itself (no args) — BG cluster, Nov 3
    N_RPG_FLOATDMG, // s->c: floating damage number (damage, x, y, z as DMF ints) -- to the attacker only
    N_RPG_EMBERS, // s->c: Embers sync (total Embers int) — Oct 31, Blasque shop
    N_RPG_NOTICE, // s->c: HUD notice (string) — appended last so no existing wire value moves
    N_BG_POINT,   // s->c: battleground point state (mode, score1, score2, point idx, owner, capteam, cap progress 0..1000) — Nov 6, KOTH/TFF
    // WoW chat Phase 3 (Nov 25): appended last so no existing wire value moves.
    N_RPG_WHISPER, // c->s: whisper send (target name, text); s->c: whisper line (sender cn, text, inform 0 = incoming / 1 = outgoing copy)
    N_RPG_CLANSAY, // c->s: clan send (text); server fans out as N_RPG_CLANCHAT
    // Shattered Shield social window v1 (.148, Nov 25): appended last so no
    // existing wire value moves. One request packet + one sync packet, kind-
    // tagged (SOC_* below). Payloads are \n-separated lines, fields
    // separated by \x1f (same precedent as N_RPG_RECIPES, one line per
    // recipe) — no new packet per list, and no fixed-size arrays.
    N_RPG_SOCREQ, // c->s: social data request (kind int, arg string)
    N_RPG_SOCSYNC, // s->c: social data sync (kind int, payload string)
    // Account login (protocol 280, Dec 12): online-only accounts,
    // reusing the v0.1.162-removed LOGIN wire values so no later
    // value moves. LOGIN c->s: mode int, username, secret, extra,
    // clientid strings. Modes: 0 login (secret=password), 1 create
    // account (secret=password), 2 token login (secret=token),
    // 3 reset (secret=reset code, extra=new password), 4 logout
    // (secret=token, revokes it). LOGINOK s->c: username, token,
    // resetcode (resetcode only on create/reset, else ""; token ""
    // is the logout ack). LOGINFAIL s->c: reason code string.
    // Characters are owned by "acct:<username>"; CHARLIST/CREATE/
    // DELETE and entering the world require a logged-in account.
    N_RPG_SALTREQ, // REMOVED v0.1.162: was c->s salt request (account name)
    N_RPG_SALT,    // REMOVED v0.1.162: was s->c salt for the account
    N_RPG_LOGIN,   // c->s: account login/create/token/reset/logout (above)
    N_RPG_LOGINOK, // s->c: login accepted (username, token, resetcode)
    N_RPG_LOGINFAIL, // s->c: login refused (reason code string)
    // MMO phase 2 recovery code (Nov 28): REMOVED v0.1.162 with the
    // login system (see above). Enum value kept, no handler.
    N_RPG_RECOVERYACK, // REMOVED v0.1.162: was c->s recovery-code confirm
    // Password reset with recovery code (Nov 28): REMOVED v0.1.162
    // with the login system (see above). Enum values kept, no handler.
    N_RPG_RESETREQ, // REMOVED v0.1.162: was c->s password reset
    N_RPG_RESETOK, // REMOVED v0.1.162: was s->c reset accepted
    N_RPG_RESETFAIL, // REMOVED v0.1.162: was s->c reset refused
    // Magi AoE (Nov 29): appended last so no existing wire value moves.
    // CASTGROUND: client asks for a ground AoE (ability, x, y, z DMF ints).
    // AOE: server announces an AoE (aoeid, castercn, ability, x, y, z, delayms).
    // AOELAND: the delayed burst lands (aoeid). AOEEND: the AoE ends (aoeid).
    N_RPG_CASTGROUND, // c->s: ground AoE cast request (ability, x, y, z)
    N_RPG_AOE, // s->c: AoE announced (aoeid, castercn, ability, x, y, z, delayms)
    N_RPG_AOELAND, // s->c: delayed AoE burst lands (aoeid)
    N_RPG_AOEEND, // s->c: AoE ends (aoeid)
    N_RPG_INVMOVE, // c->s: move one inventory slot (from, to slot indices 0..47; fixed slots, Dec 1)
    // No-login character registration (v0.1.162, Dec 3, Ed: remove the
    // sign-in system). Appended last so no existing wire value moves.
    // The client is identified by a persistent per-install client id
    // (rpg_clientid, stored in the engine home dir, NOT a password):
    // HELLO registers it before N_CONNECT; the character NAME is the
    // unique key in the server's characters table (PRIMARY KEY), so
    // creation enforces name uniqueness and deletion frees the name.
    // CHARLIST carries the client's local character names so the server
    // can claim pre-removal legacy rows (owner empty) for this client.
    // CHARCREATE replies "not available" when the name is taken.
    N_RPG_HELLO, // c->s: register client id (clientid string), before N_CONNECT; no charlist until LOGINOK
    N_RPG_CHARLIST, // c->s: request my account's characters (clientid, local import entries \x1f-separated); login required
    N_RPG_CHARLISTRES, // s->c: my characters (one "name|level|arch|model" per char, \x1f-separated; "" = none)
    N_RPG_CHARCREATE, // c->s: create character under the account (name, archetype, model, clientid); login required
    N_RPG_CHARCREATERES, // s->c: create result (ok int, reason string: "" or "not available" / "slots full")
    N_RPG_CHARDELETE, // c->s: delete my account's character (name, clientid); login required
    N_RPG_CHARDELETERES, // s->c: delete result (ok int)
    // Battleground instances (Step D, Dec 8): appended last so no
    // existing wire value moves. s->c: redirect to a battleground
    // instance (ip string, port int, instance_id int; instance_id 0
    // = return to the world server). The client disconnects and
    // connects to the given address, re-entering as the same
    // character (see N_BG_REDIRECT in client.cpp).
    N_BG_REDIRECT,
    // Quest pools + abandon (Dec 11): appended last so no existing
    // wire value moves. N_RPG_QUEST also grew a pool int (protocol
    // 279). c->s: abandon an active quest by id; server validates
    // and re-syncs quest state either way.
    N_RPG_QABANDON, // c->s: abandon quest (qid)
    // Chat Phase B (protocol 281): one typed chat packet for every
    // channel, appended last so no existing wire value moves.
    // c->s: type int (CHAT_MSG_SAY/GUILD/WHISPER; SYSTEM is read-only
    // and refused), target string (whisper name, else ""), text string.
    // s->c: type int (CHAT_MSG_*), sender cn int (-1 = system), tag
    // string (clan tag for GUILD, else ""), text string, inform int
    // (whisper 0 = incoming / 1 = outgoing copy, else 0). The sender
    // receives the server copy on every channel (no local echo), so a
    // flood-muted or rejected line never shows as sent. Legacy
    // N_TEXT/N_SAYTEAM/N_RPG_WHISPER/N_RPG_CLANSAY sends stay accepted
    // server-side (slash commands ride N_TEXT) and fan out typed.
    N_RPG_CHAT,
    // GM support Phase 1 (protocol 282, Dec 12): support icon window
    // ticket chat. c->s: kind int (0 question, 1 bug), ticket int
    // (0 new / open ticket id), text string. s->c: kind 2 reply,
    // ticket id, display-only text. Server bridges to the VPS GM
    // service on localhost; Discord token never reaches a client.
    N_RPG_GM,
    // Nameplates (protocol 283, Dec 13, Ed): s->c clan name for one
    // client (clientnum, clan name string; "" = no clan), so every
    // client can draw "<name>\n<clan>" over other players. Appended
    // last so no existing wire value moves.
    N_RPG_NAMEPLATE,
    // Party frames (protocol 284, Dec 16, Ed): s->c party roster sync
    // (payload string; "" = no party and no pending invite). First
    // line "party\x1f<id>\x1f<leader>" or "invite\x1f<leader>",
    // then one line per member: name, leader 0/1, hp, maxhp, mana,
    // maxmana, level, modeldir, online 0/1 (\x1f-separated).
    // Appended last so no existing wire value moves.
    N_RPG_PARTY,
    // NPC patrol (protocol 285, Dec 16, Ed): s->c live patrol NPC
    // position (npc index, x/y/z/yaw as DMF ints, moving 0/1), sent
    // ~5x/sec for patrolling NPCs only. Appended last so no existing
    // wire value moves.
    N_RPG_NPCPOS,
    // Breath/drowning (protocol 287, Dec 26): s->c breath meter sync
    // (breathms, maxms, submerged 0/1), sent to the owning client
    // only while breath is draining/refilling or on state change.
    // Server-authoritative (server.cpp env tick); the client only
    // draws the meter. Appended last so no existing wire value moves.
    N_RPG_BREATH,
    // Battleground scoreboard stats (protocol 288, Dec 29): s->c one
    // player's real match line (clientnum, kills, deaths, assists,
    // damage, objectives, match Embers earned). Appended last.
    N_BG_STATS,
    // Battleground map auto-sync (protocol 289, Dec 29, Ed): one
    // message both directions, subtype int. c->s subtype 0: mapname,
    // bundle hash (sent after loading a battleground map). s->c
    // subtype 1: channel-2 file packet, mapname, bundle hash, then
    // the map bundle payload (see fpsgame/bgmapsync.h). Appended last.
    N_BG_MAPSYNC,
    // Gathering / mining (protocol 291, Dec 29, Ed): shared world nodes,
    // rotating active subset, server-authoritative channel. Formats are
    // documented in src/rpg/gathering.h. Appended last so no existing
    // wire value moves.
    N_RPG_GATHER,     // c->s: gather request / stop toggle (nodeid)
    N_RPG_GATHERNODE, // s->c: node state (nodeid, active, charges)
    N_RPG_GATHERACT,  // s->c: channel action (clientnum, nodeid, state, durationms, result)
    N_RPG_SKILL,      // s->c: skill sync to owner (skill, xp, level)
    N_RPG_QSHARE, // c->s: quest sharing (action, qid) Dec 29 audit, protocol 291
    NUMSV
};

// Social sync kinds (N_RPG_SOCREQ / N_RPG_SOCSYNC), .148 Nov 25.
enum
{
    SOC_ROSTER = 0, // clan roster + header (motd/info/counts/my privs)
    SOC_FRIENDS,    // friend list
    SOC_WHO,        // online-player list (arg = zone filter substring, "" = all)
    SOC_LOG,        // clan action log (newest first)
    SOC_RANKS,      // clan rank list (rank, name, privs)
    SOC_IGNORE,     // ignore list (mute/block rows)
    SOC_CLANRESULT  // clan-create result push (ok int field, message); s->c only, no request
};

static const int msgsizes[] =               // size inclusive message token, 0 for variable or not-checked sizes
{
    N_CONNECT, 0, N_SERVINFO, 0, N_WELCOME, 2, N_INITCLIENT, 0, N_POS, 0, N_TEXT, 0, N_SOUND, 2, N_CDIS, 2,
    N_SHOOT, 0, N_EXPLODE, 0, N_SUICIDE, 2,
    N_DIED, 6, N_DAMAGE, 7, N_HITPUSH, 7, N_SHOTFX, 0, N_EXPLODEFX, 4,
    N_TRYSPAWN, 3, N_SPAWNSTATE, 14, N_SPAWN, 3, N_FORCEDEATH, 2,
    N_GUNSELECT, 2, N_TAUNT, 1,
    N_MAPCHANGE, 0, N_MAPVOTE, 0, N_CLEARVOTE, 0, N_ITEMSPAWN, 2, N_ITEMPICKUP, 2, N_ITEMACC, 3,
    N_PING, 2, N_PONG, 2, N_CLIENTPING, 2,
    N_TIMEUP, 2, N_MAPRELOAD, 1, N_FORCEINTERMISSION, 1,
    N_SERVMSG, 0, N_ITEMLIST, 0, N_RESUME, 0,
    N_EDITMODE, 2, N_EDITENT, 11, N_EDITF, 16, N_EDITT, 16, N_EDITM, 16, N_FLIP, 14, N_COPY, 14, N_PASTE, 14, N_ROTATE, 15, N_REPLACE, 17, N_DELCUBE, 14, N_REMIP, 1, N_NEWMAP, 2, N_GETMAP, 1, N_SENDMAP, 0, N_EDITVAR, 0,
    N_MASTERMODE, 2, N_KICK, 2, N_CLEARBANS, 1, N_CURRENTMASTER, 4, N_SPECTATOR, 3, N_SETMASTER, 0, N_SETTEAM, 0,
    N_BASES, 0, N_BASEINFO, 0, N_BASESCORE, 0, N_REPAMMO, 1, N_BASEREGEN, 6, N_ANNOUNCE, 2,
    N_LISTDEMOS, 1, N_SENDDEMOLIST, 0, N_GETDEMO, 2, N_SENDDEMO, 0,
    N_DEMOPLAYBACK, 3, N_RECORDDEMO, 2, N_STOPDEMO, 1, N_CLEARDEMOS, 2,
    N_TAKEFLAG, 3, N_RETURNFLAG, 4, N_RESETFLAG, 6, N_INVISFLAG, 3, N_TRYDROPFLAG, 1, N_DROPFLAG, 7, N_SCOREFLAG, 10, N_INITFLAGS, 0,
    N_SAYTEAM, 0,
    N_CLIENT, 0,
    N_AUTH_SERVER_HELLO, 0, N_CLIENT_AUTH, 0, N_SERVER_AUTH, 0, N_AUTH_FINISH, 0,
    N_PAUSEGAME, 0, N_GAMESPEED, 0,
    N_REQADDAI, 3, N_REQDELAI, 2, N_INITAI, 0, N_FROMAI, 2, N_BOTLIMIT, 2, N_BOTBALANCE, 2,
    N_MAPCRC, 0, N_CHECKMAPS, 1,
    N_SWITCHNAME, 0, N_SWITCHTEAM, 0,
    N_ONFIRE, 0/*4*/, N_SETONFIRE, 0/*4*/,
    N_INFECT, 0, N_INITINF, 0, N_RADIOTEAM, 0, N_RADIOALL, 0,
    N_SURVINIT, 0, N_SURVREASSIGN, 0, N_SURVSPAWNSTATE, 0, N_SURVNEWROUND, 0, N_SURVROUNDOVER, 2,
    N_GUTS, 3, N_BUY, 0, N_SHOPOPEN, 2, N_SERVER_COMMAND, 0,
    N_DEMOPACKET, 0,
    N_RPG_CAST, 4, // (ability id, client-advisory yaw, advisory selected target, -1 = none)
    N_RPG_EQUIP, 0, N_RPG_UNEQUIP, 2, N_RPG_USE, 0, N_RPG_DROP, 0, N_RPG_INVL, 1,
    N_RPG_INV, 0, N_RPG_GOLD, 2, N_RPG_VENDOR, 2, N_RPG_BUY, 0, N_RPG_SELL, 0, N_RPG_LOOT, 6, N_RPG_UNLOOT, 2, N_RPG_VWEP, 0, N_RPG_APPEAR, 3, N_RPG_ARMOR, 0, N_RPG_MANA, 3, N_RPG_CD, 3, N_RPG_HPMAX, 2,
    N_RPG_TALK, 2, N_RPG_QMSG, 0, N_RPG_QUEST, 6, N_RPG_DIALOG, 0, N_RPG_RESPOND, 2, N_RPG_QTEXT, 0, N_RPG_CLANCHAT, 0, N_RPG_CLAN, 0, N_RPG_HP, 2, N_RPG_MOBHOME, 5,
    N_RPG_PROJ, 8, N_RPG_PROJHIT, 4, N_RPG_PROJFIZZLE, 2,
    N_RPG_CRAFT, 0, N_RPG_CRAFTL, 1, N_RPG_RECIPES, 0, N_RPG_CRAFTRESULT, 0,
    N_BG_QUEUE, 3, N_BG_START, 2, N_BG_CANCEL, 1, N_BG_LEAVE, 1, N_BG_LEFT, 1, N_RPG_FLOATDMG, 5, N_RPG_EMBERS, 2, N_RPG_NOTICE, 0, N_BG_POINT, 8, N_RPG_WHISPER, 0, N_RPG_CLANSAY, 0, N_RPG_SOCREQ, 0, N_RPG_SOCSYNC, 0,
    N_RPG_SALTREQ, 0, N_RPG_SALT, 0, N_RPG_LOGIN, 0, N_RPG_LOGINOK, 0, N_RPG_LOGINFAIL, 0,
    N_RPG_RECOVERYACK, 1, N_RPG_RESETREQ, 0, N_RPG_RESETOK, 0, N_RPG_RESETFAIL, 0,
    N_RPG_CASTGROUND, 5, N_RPG_AOE, 8, N_RPG_AOELAND, 2, N_RPG_AOEEND, 2, N_RPG_INVMOVE, 3,
    N_RPG_HELLO, 0, N_RPG_CHARLIST, 0, N_RPG_CHARLISTRES, 0, N_RPG_CHARCREATE, 0, N_RPG_CHARCREATERES, 0, N_RPG_CHARDELETE, 0, N_RPG_CHARDELETERES, 0,
    N_BG_REDIRECT, 3,
    N_RPG_QABANDON, 2,
    N_RPG_CHAT, 0,
    N_RPG_GM, 0,
    N_RPG_NAMEPLATE, 0,
    N_RPG_PARTY, 0,
    N_RPG_NPCPOS, 7,
    N_RPG_BREATH, 4,
    N_BG_STATS, 8,
    N_BG_MAPSYNC, 0,
    N_RPG_GATHER, 2,
    N_RPG_GATHERNODE, 4,
    N_RPG_GATHERACT, 6,
    N_RPG_SKILL, 4,
    N_RPG_QSHARE, 3, // quest sharing (Dec 29 audit, protocol 291): action 0 share qid / 1 accept / 2 decline
    -1
};

#define RR_LANINFO_PORT 16959
#define RR_SERVER_PORT 16960
#define RR_SERVINFO_PORT 16961

#define RR_MASTER_PORT 16963
// SS dedicated-server master: PUBLIC route (Dec 11, Ed: tailnet-only is
// dumb, real players are not on our tailnet). Default master is the game
// PC's public address; router forwards TCP 16963 (master) and UDP
// 16980-16993 (world + battlegrounds + info) to the PC. The public IP is
// dynamic (changed .62 -> .38 between Dec 2 and Dec 11), so this wants a
// DDNS hostname once Ed picks one; until then update on change. Defaults
// only: mastername / masterport remain user-overridable, and
// rpg_autoconnect migrates a saved tailnet mastername to this default.
#define RR_MASTER_HOST "135.126.196.208"

#define PROTOCOL_VERSION 291            // bump when protocol changes (291: gathering/mining N_RPG_GATHER/GATHERNODE/GATHERACT/SKILL + quest/dialogue system fully dynamic, no quest limit - N_RPG_DIALOG responses variable-length + N_RPG_QSHARE quest sharing, Dec 29; 289: BG map auto-sync N_BG_MAPSYNC bundle hash + server push, Dec 29; 288: BG scoreboard N_BG_STATS real K/D/A/damage/objectives/Embers sync, Dec 29; 287: breath/drowning N_RPG_BREATH meter sync, Dec 26; 286: party chat CHAT_MSG_PARTY typed channel + Party tab, Dec 22; 285: NPC patrol N_RPG_NPCPOS live position, Dec 16; 284: party frames N_RPG_PARTY roster sync, Dec 16; 283: nameplate clan sync N_RPG_NAMEPLATE, Dec 13; 282: GM support N_RPG_GM ticket chat, Dec 12; 281: Chat Phase B typed N_RPG_CHAT + SOC_CLANRESULT clan-create result, Dec 12; 280: account login reusing N_RPG_LOGIN/LOGINOK/LOGINFAIL, online-only characters owned by acct:<user>, Dec 12; 279: quest pools + abandon — N_RPG_QUEST grew a pool int, N_RPG_QABANDON added, Dec 11; 278: battleground instances, Dec 8; an old client refuses a newer server at N_SERVINFO, and the dedicated server must be rebuilt for it)
#define DEMO_VERSION 1                  // bump when demo format changes
#define DEMO_MAGIC "REVREV_DEMO"

struct demoheader
{
    char magic[16];
    int version, protocol;
};

#define NAMEALLOWSPACES true
#define MAXNAMELEN 15
#define MAXTEAMLEN 10

#define TEAM_0 "wolf" // BG teams: Wolf (blue) vs Raven (red), Ed .46 notes
#define TEAM_1 "raven"

#define TEAM_0_COLOR_TEXT "\fb"
#define TEAM_1_COLOR_TEXT "\fr"
#define TEAM_COLOR_TEXT2(team, pre, post) (isteam(team, TEAM_0) ? pre TEAM_0_COLOR_TEXT post : pre TEAM_1_COLOR_TEXT post)
#define TEAM_COLOR_TEXT(team) TEAM_COLOR_TEXT2(team, , )

enum
{
    HICON_BLUE_ARMOUR = 0,
    HICON_GREEN_ARMOUR,
    HICON_YELLOW_ARMOUR,

    HICON_HEALTH,

    HICON_FIST,
    HICON_SG,
    HICON_CG,
    HICON_RL,
    HICON_RIFLE,
    HICON_GL,
    HICON_FT,
    HICON_HEAL,
    HICON_CB,
    HICON_PISTOL,

    HICON_QUAD,

    HICON_RED_FLAG,
    HICON_BLUE_FLAG,
    HICON_NEUTRAL_FLAG,

    HICON_AMMO,
    HICON_BITE,
    HICON_BARREL,
    HICON_ZOMBIE,
    HICON_KNIFE,
    HICON_SAWBLADE,
    HICON_INSANITY,

    HICON_X       = 20,
    HICON_Y       = 1650,
    HICON_TEXTY   = 1644,
    HICON_STEP    = 490,
    HICON_SIZE    = 120,
    HICON_SPACE   = 40
};

static struct itemstat { int add, max, sound; const char *name; int icon, info; } itemstats[] =
{
    {10,    1000,    S_ITEMAMMO,   "A1", HICON_AMMO,   1},
    {20,    1000,    S_ITEMAMMO,   "A2", HICON_AMMO,   2},
    {5,     1000,    S_ITEMAMMO,   "A3", HICON_AMMO,   3},
    {5,     1000,    S_ITEMAMMO,   "A4", HICON_AMMO,   4},

    {10,    1000,   S_ITEMHEALTH,  "H1", HICON_HEALTH, 1},
    {25,    1000,   S_ITEMHEALTH,  "H2", HICON_HEALTH, 2},
    {50,    1000,   S_ITEMHEALTH,  "H3", HICON_HEALTH, 3},
    {2,     1000,   S_ITEMAMMO,    "MT", HICON_AMMO,   4},

    {100,   100,   S_ITEMARMOUR, "GA", HICON_GREEN_ARMOUR, A_GREEN},
    {200,   200,   S_ITEMARMOUR, "YA", HICON_YELLOW_ARMOUR, A_YELLOW},
    {20000, 30000, S_ITEMPUP,     "Q", HICON_QUAD},
};

#include "weapons.h"
#include "ai/ai.h"

// inherited by fpsent and server clients
struct fpsstate
{
    int health, maxhealth;
    int armour, armourtype;
    int quadmillis;
    int gunselect, gunwait, hudgun;
    int ammo[NUMWEAPS+1];//+1 -> WEAP_NONE TODO: find a cleaner way of doing this
    ai::AiState ai;
    int playerclass, playermodel;
    int guts; // regenmillis;

    //infectedType = monsterTypeID + 1
    int infectedType;
    
    WeaponEffect effects;

    fpsstate() : maxhealth(100), ai(), playerclass(-1), playermodel(-1), guts(0), infectedType(0), effects(WE_NONE) {}

    virtual void updateEffects()
    {
        
    }

    inline bool isInfected()
    {
        return infectedType > 0;
    }

    virtual int getMonsterType()
    {
        return infectedType - 1;
    }

    bool hasmaxammo(int type = I_AMMO)
    {
        if(type<I_AMMO || type>I_QUAD) return false;

        const playerclassinfo &pci = game::getplayerclassinfo(this);
        switch(type)
        { //TODO: for all items
            case I_HEALTH: return health<maxhealth;
            case I_AMMO: case I_AMMO2: case I_AMMO3: case I_AMMO4:
                loopi(WEAPONS_PER_CLASS)
                {
                    if (ammo[pci.weap[i]]<GUN_AMMO_MAX(pci.weap[i])) return true;
                }
                return false;
        }
        return false;
    }

    bool canpickup(int type, int attr = 0)
    {
        if(isInfected()) return false;
        if(type<I_AMMO || type>I_QUAD) return false;
        itemstat &is = itemstats[type-I_AMMO];
        switch(type)
        {
            case I_HEALTH: case I_HEALTH2: case I_HEALTH3: return health<maxhealth;
            case I_GREENARMOUR:
                // (100h/100g only absorbs 200 damage)
                if(armourtype==A_YELLOW && armour>=100) return false;
            case I_YELLOWARMOUR: return !armourtype || armour<is.max;
            case I_QUAD: return quadmillis<is.max;
            case I_MORTAR: return ammo[WEAP_MORTAR]<MORTAR_MAX_AMMO;
            default:
            {
                return hasmaxammo();
            }
        }
    }

    void pickup(int type, int attr = 0)
    {
        if(type<I_AMMO || type>I_QUAD) return;
        itemstat &is = itemstats[type-I_AMMO];
        switch(type)
        {
            case I_HEALTH: case I_HEALTH2: case I_HEALTH3:
                health = min(health+is.add, maxhealth);
                break;
            case I_GREENARMOUR:
            case I_YELLOWARMOUR:
                armour = min(armour+is.add, is.max);
                armourtype = is.info;
                break;
            case I_QUAD:
                quadmillis = min(quadmillis+is.add, is.max);
                break;
            case I_MORTAR:
                ammo[WEAP_MORTAR] = MORTAR_MAX_AMMO;
                break;
            default:
            {
                const playerclassinfo &pci = game::getplayerclassinfo(this);
                loopi(WEAPONS_PER_CLASS)
                {
                    ammo[pci.weap[i]] = max(min(ammo[pci.weap[i]]+max(ammo[pci.weap[i]] < 1 ? 1 : 0, GUN_AMMO_ADD(pci.weap[i], is.info-1)), GUN_AMMO_MAX(pci.weap[i])), 0);
                }
                break;
            }
        }
    }

    void respawn()
    {
        health = maxhealth;
        armour = 0;
        armourtype = A_BLUE;
        quadmillis = 0;
        gunselect = WEAP_PISTOL;
        gunwait = 0;
        loopi(NUMWEAPS+1) ammo[i] = 0;
        hudgun = gunselect;
    }

    void spawnstate(int gamemode)
    {
        if(m_demo)
        {
            gunselect = WEAP_FIST;
        }
        else
        {
            const playerclassinfo &pci = game::getplayerclassinfo(this);
            loopi(WEAPONS_PER_CLASS)
            {
                ammo[pci.weap[i]] = m_efficiency ? 999 : max(1, GUN_AMMO_ADD(pci.weap[i],1));
            }
            health = maxhealth = pci.maxhealth;
            armourtype = pci.armourtype;
            armour = pci.armour;
            gunselect = pci.weap[0];
        }
    }

    // just subtract damage here, can set death, etc. later in code calling this
    int dodamage(int damage)
    {
        if (damage > 0)
        {
            int ad = damage*(armourtype+1)*25/100; // let armour absorb when possible
            if(ad>armour) ad = armour;
            armour -= ad;
            damage -= ad;
        }
        health = min(health-damage, maxhealth);
        return damage;
    }

    int hasammo(int gun, int exclude = -1)
    {
        return gun >= 0 && gun < NUMWEAPS && gun != exclude && ammo[gun] > 0;
    }
};

struct fpsent : dynent, fpsstate
{
    // Magi AoE (Nov 29): Blizzard movement slow, percent of maxspeed lost
    // while WE_SLOWED is active. Marginal by design (Ed: ~3% for 5s);
    // tuneable. Shared by the client prediction (updateEffects below) and
    // the server physics (server.cpp updateEffects).
    static const int RPG_SLOW_PCT = 3;
    // Ranger trio (Nov 29): Crippling Shot movement slow, ~5% (Ed).
    // Separate bit (WE_SLOWED_STRONG); the two slows do not stack, the
    // stronger one wins (updateEffects below).
    static const int RPG_SLOW_STRONG_PCT = 5;
    static const int RPG_SLOW_DURATIONMS = 5000; // refreshed by each Blizzard tick while inside
    int weight;                         // affects the effectiveness of hitpush
    int clientnum, privilege, lastupdate, plag, ping;
    int lifesequence;                   // sequence id for each respawn, used in damage test
    int respawned, suicided;
    int lastpain;
    int lastaction, lastattackgun;
    bool attacking, altfire, wasattacking;
    int attacksound, attackchan, idlesound, idlechan;
    int lasttaunt;
    int lastpickup, lastpickupmillis, lastbase, lastrepammo, flagpickup;
    int frags, flags, deaths, totaldamage, totalshots;
    int assists, objectives, bgembers; // BG scoreboard (protocol 288): server-synced match stats
    editinfo *edit;
    float deltayaw, deltapitch, deltaroll, newyaw, newpitch, newroll;
    int smoothmillis;
    // Godot item 23: snapshot-interval EMA for adaptive smoothing.
    int snaplastmillis; float snapinterval;

    int initialSpeed;
    
    int follow;
    string name, team, info;
    string clanname; // nameplate clan line (Dec 13, Ed): synced per client via N_RPG_NAMEPLATE, "" = no clan
    int ownernum, lastnode;

    vec muzzle;
    vec pvpglowpos; // PvP weapon tip, read from the vwep's tag_tip during render (sentinel = no glow)

    fpsent() :
        weight(100),
        clientnum(-1), privilege(PRIV_NONE), lastupdate(0), plag(0), ping(0),
        lifesequence(0),
        respawned(-1), suicided(-1),
        lastpain(0),
        //
        altfire(false), wasattacking(false),
        attacksound(-1), attackchan(-1), idlesound(-1), idlechan(-1),
        //
        frags(0), flags(0), deaths(0), totaldamage(0), totalshots(0), assists(0), objectives(0), bgembers(0),
        edit(NULL),
        deltayaw(0), deltapitch(0), newyaw(0), newpitch(0),
        smoothmillis(-1), snaplastmillis(0), snapinterval(0),
        
        initialSpeed(-1),
        
        follow(-1),
        ownernum(-1),
        muzzle(-1, -1, -1),
        pvpglowpos(-1, -1, -1)
    {
        name[0] = team[0] = info[0] = clanname[0] = 0;
        respawn(0);
    }
    ~fpsent()
    {
        freeeditinfo(edit);
        if(attackchan >= 0) stopsound(attacksound, attackchan);
        if(idlechan >= 0) stopsound(idlesound, idlechan);
    }
    void updateEffects()
    {
        if(effects & WE_SLIMED)
        {
            maxspeed = initialSpeed/2;
        }
        else
        {
            maxspeed = initialSpeed;
        }
        // Magi AoE (Nov 29): Blizzard slow, applied after the slime halving
        // so the two stack multiplicatively. 3% is marginal by design.
        // Ranger trio (Nov 29): Crippling Shot slow is stronger (5%,
        // WE_SLOWED_STRONG) and does NOT stack with the 3% slow — the
        // stronger one wins, so standing in both a Blizzard and a net
        // slows 5%, not 8%.
        if(effects & WE_SLOWED_STRONG)
        {
            maxspeed = maxspeed * (100 - RPG_SLOW_STRONG_PCT) / 100;
        }
        else if(effects & WE_SLOWED)
        {
            maxspeed = maxspeed * (100 - RPG_SLOW_PCT) / 100;
        }
    }
    void hitpush(int damage, const vec &dir, fpsent *actor, int gun)
    {
        vec push(dir);
        push.mul(80*damage/weight);
        if(WEAP_IS_EXPLOSIVE(gun)) push.mul(actor==this ? 5 : (type==ENT_AI ? 3 : 2));
        vel.add(push);
    }

    void stopattacksound()
    {
        if(attackchan >= 0) stopsound(attacksound, attackchan, 250);
        attacksound = attackchan = -1;
    }

    void stopidlesound()
    {
        if(idlechan >= 0) stopsound(idlesound, idlechan, 100);
        idlesound = idlechan = -1;
    }

    void respawn(int gamemode)
    {
        dynent::reset();
        fpsstate::respawn();
        // Walk speed -5% (Ed, Nov 13) then another -5% (Ed, Nov 14):
        // the walk anim plays slow but the character moved fast, so the
        // feet slid. Scaling the base speed here covers every fpsent
        // (players, bots, monsters) because they all respawn through
        // this path; updateEffects() derives maxspeed from initialSpeed,
        // so the reduction carries through. Total -10%: 100 -> 90,
        // 80 -> 72, 75 -> 67, 115 -> 103.
        initialSpeed = maxspeed = int((!m_classes ? 100 : game::getplayerclassinfo(this).maxspeed) * 0.90f);
        respawned = suicided = -1;
        lastaction = 0;
        lastattackgun = gunselect;
        attacking = false;
        lasttaunt = 0;
        lastpickup = -1;
        lastpickupmillis = 0;
        lastbase = lastrepammo = -1;
        flagpickup = 0;
        stopattacksound();
        lastnode = -1;
        onfire = 0;
        irsm = 0;

        //Reset to defaults
        radius = 4.1f;
        eyeheight = 14;
        aboveeye = 1;
        weight = 100;

        const playermodelinfo &mdl = game::getplayermodelinfo(this);
        radius = (mdl.radius > 0.f) ? mdl.radius : radius;
        eyeheight = (mdl.eyeheight > 0.f) ? mdl.eyeheight : eyeheight;
        aboveeye = (mdl.aboveeye > 0.f) ? mdl.aboveeye : aboveeye;
        weight = (mdl.weight > 0) ? mdl.weight : weight;

        xradius = yradius = radius;
    }
};

struct teamscore
{
    const char *team;
    int score;
    teamscore() {}
    teamscore(const char *s, int n) : team(s), score(n) {}

    static bool compare(const teamscore &x, const teamscore &y)
    {
        if(x.score > y.score) return true;
        if(x.score < y.score) return false;
        return strcmp(x.team, y.team) < 0;
    }
};

static inline uint hthash(const teamscore &t) { return hthash(t.team); }
static inline bool htcmp(const char *key, const teamscore &t) { return htcmp(key, t.team); }

namespace client
{
    extern void clearvotes(fpsent *d, bool msg = false);
}

namespace entities
{
    extern vector<extentity *> ents;

    extern const char *entmdlname(int type);
    extern const char *itemname(int i);
    extern int itemicon(int i);

    extern void preloadentities();
    extern void renderentities();
    extern void resettriggers();
    extern void checktriggers();
    extern void checkitems(fpsent *d);
    extern void checkquad(int time, fpsent *d);
    extern void resetspawns();
    extern void spawnitems(bool force = false);
    extern void putitems(packetbuf &p);
    extern void setspawn(int i, bool on);
    extern void teleport(int n, fpsent *d);
    extern void pickupeffects(int n, fpsent *d);
    extern void teleporteffects(fpsent *d, int tp, int td, bool local = true);
    extern void jumppadeffects(fpsent *d, int jp, bool local = true);

    extern void repammo(fpsent *d, int type, bool local = true);

    extern int findcamera(int id);
}

namespace game
{
    struct clientmode
    {
        virtual ~clientmode() {}

        virtual void preload() {}
        virtual void drawhud(fpsent *d, int w, int h) {}
        virtual void rendergame() {}
        virtual void respawned(fpsent *d) {}
        virtual void setup() {}
        virtual void checkitems(fpsent *d) {}
        virtual int respawnwait(fpsent *d) { return 0; }
        virtual int respawnmillis(fpsent *d) { return 0; }
        virtual void pickspawn(fpsent *d) { findplayerspawn(d); }
        virtual void senditems(packetbuf &p) {}
        virtual const char *prefixnextmap() { return ""; }
        virtual void removeplayer(fpsent *d) {}
        virtual void gameover() {}
        virtual bool hidefrags() { return false; }
        virtual bool needsminimap() { return true; }
        virtual void drawblips(fpsent *d, int w, int h, int x, int y, int s, float rscale) {}
        virtual int getteamscore(const char *team) { return 0; }
        virtual void getteamscores(vector<teamscore> &scores) {}
        // Battlegrounds (v0.1.40): CTF banner data. Defaults mean "no flag info".
        virtual int getteamscoreflag(int team) { return 0; }
        virtual int getflagstatus(int team) { return -1; } // -1 none; 0 at base, 1 carried, 2 dropped
        virtual fpsent *getclient(int cn) { return NULL; }
        virtual void update(int curtime) {}
        virtual void message(int type, ucharbuf &p) {}
        virtual void printScores() {}

        virtual int getRound() { return 0; }
        virtual int getRemain() { return 0; }
        virtual int getTotal() { return 0; }
        
        virtual ai::bot::BotGameMode *getBotGameMode() { return NULL; }
        virtual const vector<dynent *> &getdynents() { static vector<dynent *> emptyvec; return emptyvec; }
    };

    extern clientmode *cmode;
    extern void setclientmode();

    // fps
    extern int gamemode, nextmode;
    extern int localmode;
    extern string clientmap;
    extern bool intermission;
    extern int maptime, maprealtime, maplimit;
    extern fpsent *player1;
    extern int sessionid; // MMO phase 2 (Nov 27): defined in client.cpp; fps.cpp needs it for the login challenge answer
    extern vector<fpsent *> players, clients;
    extern int lastspawnattempt;
    extern int lasthit;
    extern int respawnent;
    extern int following;
    extern int smoothmove, smoothdist;
    extern bool inputenabled;
    struct hudevent { int type, millis; hudevent(int _type, int _millis): type(_type), millis(_millis) {} };
    extern vector<hudevent> hudevents;
    extern void endsp(bool allkilled);

    enum hudeventtypes
    {
        HET_HEADSHOT,
        HET_DIRECTHIT,
        HET_KILL,
    };

    extern bool clientoption(const char *arg);
    extern fpsent *getclient(int cn);
    extern fpsent *newclient(int cn);
    extern const char *colorname(fpsent *d, const char *name = NULL, const char *prefix = "", const char *suffix = "", const char *alt = NULL);
    extern const char *teamcolorname(fpsent *d, const char *alt = "you");
    extern const char *teamcolor(const char *name, bool sameteam, const char *alt = NULL);
    extern const char *teamcolor(const char *name, const char *team, const char *alt = NULL);
    extern fpsent *pointatplayer();
    extern fpsent *hudplayer();
    extern fpsent *followingplayer();
    extern void stopfollowing();
    extern void clientdisconnected(int cn, bool notify = true);
    extern void clearclients(bool notify = true);
    extern void updatetargeting(); // RPG mouse & targeting v1 (client.cpp)
    extern void startgame();
    extern void spawnplayer(fpsent *);
    extern void deathstate(fpsent *d, bool restore = false);
    extern void damaged(int damage, fpsent *d, fpsent *actor, bool local = true, int gun = -1);
    extern void killed(fpsent *d, fpsent *actor, int gun = -1, int special = 0);
    extern void timeupdate(int timeremain);
    extern void msgsound(int n, physent *d = NULL);
    extern void drawicon(int icon, float x, float y, float sz = 120);
    extern void drawroundicon(int w, int h);
    const char *mastermodecolor(int n, const char *unknown);
    const char *mastermodeicon(int n, const char *unknown);

    extern void predictplayer(fpsent *d, bool move);

    extern float calcradarscale();
    extern void drawminimap(fpsent *d, float x, float y, float s);
    extern void drawradar(float x, float y, float s);
    extern void drawblip(fpsent *d, float x, float y, float s, const vec &pos, bool flagblip, float maxdist = 0.86f);
    // Battlegrounds (v0.1.40): RPG minimap fan rect, for CTF blip re-targeting on RPG maps.
    extern void getrpgminimaprect(int w, int h, float &s, float &x, float &y);
    // Battlegrounds (v0.1.40): queue/start countdown ends (lastmillis; 0 = inactive), queue mode, prev map/mode for the Abbott return spawn.
    extern int bgqueue_until, bgqueue_mode, bgstart_until, bgprevmode;
    extern bool bgqueue_cancel_sent; // Cancel sent for the current queue (blocks double-sends; re-armed by N_BG_QUEUE)
    extern string bgprevmap;
    // Battlegrounds KOTH/TFF point state (Nov 6): synced from the server
    // via N_BG_POINT. Team scores are the mode score (KOTH hold seconds,
    // TFF points); index 0 = team 1 (Blue/Wolf), 1 = team 2 (Red/Raven).
    // capprog is per-mille of the point's capture time (0..1000).
    // Defined in client.cpp; the server never references these.
    struct bgpointinfo { int owner, capteam, capprog; }; // owner/capteam: 0 neutral, 1 Blue, 2 Red
    extern int bg_point_mode;
    extern int bg_team_score[2];
    extern int bg_npoints;
    extern bgpointinfo bg_points[8];
    extern const char *bg_point_name(int idx);
    extern int bg_team_score_for(const char *team); // mode team score, or -1 when no point-mode state
    extern void drawprogress(int x, int y, float start, float length, float size, bool left, bool sec, bool millis = false, const vec &colour = vec(1, 1, 1), float fade = 1, float skew = 1, float textscale = 1, const char *text = NULL, ...) PRINTFARGS(13, 14);


    enum buyables
    {
        BA_AMMO = 0,
        BA_AMMOD,
        BA_HEALTH,
        BA_HEALTHD,
        BA_ARMOURG,
        BA_ARMOURY,
        BA_QUAD,
        BA_QUADD,
        BA_SUPPORT,
        BA_SUPPORTD,
        BA_DAMAGE,      // +10% damage per level, stackable (price scales)
        BA_EXTRALIFE,   // banked extra life, consumed on death instead of game over
        BA_QUADR,       // quad damage armed for the NEXT round start (nothing wasted in the shop)
        BA_NUM
    };
    extern const char *buyablesnames[];
    extern const int buyablesprices[];
    extern void applyeffect(fpsent *d, int item);
    extern int shopend;
    extern void openshop(int millis);
    extern bool shopopen();
    extern void applyitem(fpsent *d, int item);

    // client
    extern bool remote, demoplayback;
    extern string servinfo;
    extern char *demodir;

    extern int parseplayer(const char *arg);
    extern void addmsg(int type, const char *fmt = NULL, ...);
    extern void switchname(const char *name);
    extern void sendintro(); // N_CONNECT sender (client.cpp); sent from rpg_enterworld once a character is chosen, never at SERVINFO time
    extern void switchteam(const char *name);
    // No-login character registration (v0.1.162, Dec 3): the client is
    // identified by a persistent per-install client id, NOT an account.
    // rpg_clientid() loads it (generating + saving it on first run);
    // the SERVINFO handler sends it with rpg_send_hello() before
    // N_CONNECT. rpg_on_charlistres / rpg_on_charcreateres /
    // rpg_on_chardeleteres handle the server's character replies.
    // rpg_introsent() reports whether sendintro() has run on the
    // current connection.
    extern const char *rpg_clientid();
    // Account login (protocol 280): rpg_send_hello registers the
    // client id and auto-logs-in with the remembered token
    // (rpg_account.txt) when one is saved; returns true when a
    // token login was sent (the BG redirect waits for LOGINOK
    // before re-entering). rpg_on_loginok / rpg_on_loginfaill
    // handle the replies; bgredirect suppresses the menu gui so
    // the redirect re-enter is not yanked back to main/login.
    extern bool rpg_send_hello();
    extern void rpg_on_loginok(const char *username, const char *token, const char *resetcode, bool bgredirect);
    extern void rpg_on_loginfaill(const char *reason, bool bgredirect);
    extern void rpg_menu_disconnected(bool bgredirect = false); // clear menu/account session state on disconnect (bgredirect keeps the session for token re-login)
    extern void rpg_on_charlistres(const char *payload);
    extern void rpg_on_charcreateres(int ok, const char *reason);
    extern void rpg_on_chardeleteres(int ok);
    extern void rpg_tutorial_maybe_show(const char *name); // spawn handler: open tutorial for a pending new character
    extern bool rpg_introsent();
    extern int rpg_talkingnpc(); // NPC index with open dialogue, -1 none (client.cpp); render plays ANIM_TALK
    extern void rpg_drawaoe(); // .232: deferred FX stage (rendergl.cpp), true 3D volume
    extern void rpg_drawprojectilearrows(); // .232: queued arrow models, FX stage
    extern void sendmapinfo();
    extern void stopdemo();
    extern void changemap(const char *name, int mode);
    // Incoming map for preload-time gating (load-time fix, Oct 22):
    // game::preload() runs inside load_world(), before game::startmap()
    // publishes the new clientmap — so preload-time RPG gating keys off
    // this (set in changemapserv from the incoming map name), not
    // getclientmap() which still holds the previous map at that point.
    extern const char *getincomingmapname();
    extern void c2sinfo(bool force = false);
    extern void sendposition(fpsent *d, packetbuf &q);
    extern void sendposition(fpsent *d, bool reliable = false);

    void sendpositions();

    // movable
    struct movable;
    extern vector<movable *> movables;

    extern void clearmovables();
    extern void stackmovable(movable *d, physent *o);
    extern void updatemovables(int curtime);
    extern void rendermovables();
    extern void suicidemovable(movable *m);
    extern void hitmovable(int damage, movable *m, fpsent *at, const vec &vel, int gun);

    // weapon
    extern void shoot(fpsent *d, const vec &targ);
    extern void shoteffects(int gun, const vec &from, const vec &to, fpsent *d, bool local, int id, int prevaction);
    extern void explode(bool local, fpsent *owner, const vec &v, dynent *safe, int dam, int gun);
    extern void explodeeffects(int gun, fpsent *d, bool local, int id = 0);
    extern void damageeffect(int damage, fpsent *d, bool thirdperson = true, bool player = true);
    extern void gibeffect(int damage, const vec &vel, fpsent *d);
    extern float intersectdist;
    extern bool intersect(dynent *d, const vec &from, const vec &to, float &dist = intersectdist);
    extern dynent *intersectclosest(const vec &from, const vec &to, fpsent *at, float &dist = intersectdist);
    extern void clearbouncers();
    extern void updatebouncers(int curtime);
    extern void removebouncers(fpsent *owner);
    extern void renderbouncers();
    extern void clearprojectiles();
    extern void updateprojectiles(int curtime);
    extern void removeprojectiles(fpsent *owner);
    extern void renderprojectiles();
    extern void preloadprojmodels();
    extern void removeweapons(fpsent *owner);
    extern void updateweapons(int curtime);
    extern void gunselect(int gun, fpsent *d);
    extern void avoidweapons(ai::avoidset &obstacles, float radius);
    extern void setonfire(dynent *d, dynent *attacker, int gun, bool local = true, int projid = -1);
    extern bool isheadshot(dynent *d, vec from, vec to);
    extern int getdamageranged(int damage, int gun, bool headshot, bool quad, vec from, vec to);
    extern int getradialdamage(int damage, int gun, bool headshot, bool quad, float distmul);

    extern ivec shotraysm[GUN_MAX_RAYS];
    extern vec shotrays[GUN_MAX_RAYS];
    extern int allowedweaps;

    // scoreboard
    struct scoregroup : teamscore
    {
        vector<fpsent *> players;
    };
    extern vector<scoregroup *> groups;

    extern int groupplayers();
    extern void showscores(bool on);
    extern bool bgscoreboardopen(); // BG scoreboard overlay open (Tab or intermission): default HUD hides behind it (Ed Dec 28)
    extern const char *scoreboardclassname(fpsent *o);
    extern const char *bgmapdisplayname();
    extern bool respawn(); // v0.1.24: death window Respawn button (defined in fps.cpp)
    extern void getbestplayers(vector<fpsent *> &best);
    extern void getbestteams(vector<const char *> &best);

    // render
    extern int playermodel, playerclass, teamskins, testteam;

    extern void saveragdoll(fpsent *d);
    extern void clearragdolls();
    extern void moveragdolls();
    extern void changedplayermodel();
    extern int chooserandomplayermodel(int seed);
    extern void swayhudgun(int curtime);
    extern vec hudgunorigin(int gun, const vec &from, const vec &to, fpsent *d);
    extern int hudgunfm, hudgunfade;
    extern float mwaiti();
    extern void renderhitbox(fpsent *d);
}

namespace server
{
    extern const char *modename(int n, const char *unknown = "unknown");
    extern const char *mastermodename(int n, const char *unknown = "unknown");
    extern void startintermission();
    extern bool bg_bot_held(int cn); // BG fillbot hold gate for ai::update (BG cluster, Nov 3)
    extern void stopdemo();
    extern void forcemap(const char *map, int mode);
    extern void forcepaused(bool paused);
    extern void forcegamespeed(int speed);
    extern void hashpassword(int cn, int sessionid, const char *pwd, char *result, int maxlen = MAXSTRLEN);
    extern int msgsizelookup(int msg);
    extern bool serveroption(const char *arg);
    extern bool delayspawn(int type);

    struct clientinfo;
    // Returns true when the damage actually landed; false when a gate
    // dropped it entirely (no-PvP world, monster friendly fire, evade
    // immunity), so ability callers never claim a hit that did not land.
    extern bool dodamage(clientinfo *target, clientinfo *actor, int damage, int gun, const vec &hitpush = vec(0, 0, 0), bool special = false, int envdamage = 0); // envdamage: SUICIDE_TYPE_DROWN/ENVFALL or 0 - % of max HP, armour pool does not absorb it; N_DIED carries the type

    struct clientinfo;
    extern void flushevents(clientinfo *ci, int millis);
    extern clientinfo *getinfo(int n);
}

#endif

